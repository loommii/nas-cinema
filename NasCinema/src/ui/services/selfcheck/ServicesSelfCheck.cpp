// SPDX-License-Identifier: AGPL-3.0-or-later
// 服务层桌面自测（cl 直编控制台程序；带 FNT_SERVICES_SELFCHECK_MAIN 才编出 main）。
//
// 覆盖（对应 t67 验收项）：
//   1) Authx：固定 nonce/timestamp/body 向量，把 C# FnAuthx 的拼接规则在测试里重算一遍；
//      向量来源 = 用 .NET MD5 按 FnAuthx/FnApiClient 规则预生成。
//   2) JSON：合法/非法样本（中文、转义、代理对、科学计数、大数组、深嵌套、截断）。
//   3) 领域模型：首页分区/库/目录(parent_guid)/详情/季集/搜索/播放记录。
//   4) 存储：session/accounts/servers/searchHistory 的键名与语义；Clear() 只删 token。
//   5) 图片：真实 WebP 样本解码（宽高/BGRA/stride）、缓存硬上限与 LRU 淘汰、并发 ≤ 3。
//   6) QR：规范经典样例（01234567 1-M）矩阵 + ZXing 独立参考矩阵（含哈希对照）。
//   7) mDNS：查询报文与合成响应解析（含压缩指针）。
//   8) IVodApi：用假 HTTP 传输层验证「每请求重签 / token 头 / Cookie / code=-2 只处理一次」。
//
// 素材（tmp/ 不入库）：
//   <repo>/tmp/参考项目/_apktool/res/mipmap-hdpi/ic_launcher.webp            480x480 有损
//   <repo>/tmp/svc-ref/lossless.webp                               480x480 无损（ffmpeg 生成）
//   <repo>/tmp/probe-test.mp4 之类不需要。
// 用法：build-services-selfcheck.cmd [webp路径]

#ifdef FNT_SERVICES_SELFCHECK_MAIN

#include "ui/contracts/IVodApi.h"
#include "ui/contracts/IUiServices.h"
#include "ui/services/ApiCore.h"
#include "ui/services/AccountSettingsModel.h"
#include "ui/services/AssetLoader.h"
#include "ui/services/Authx.h"
#include "ui/services/ImageBlur.h"
#include "ui/services/LruCache.h"
#include "ui/services/Json.h"
#include "ui/services/Mdns.h"
#include "ui/services/ModelMapper.h"
#include "ui/services/Models.h"
#include "ui/services/PngDecode.h"
#include "ui/services/PosterLoader.h"
#include "ui/services/Qr.h"
#include "ui/services/SessionFacade.h"
#include "ui/services/Stores.h"
#include "ui/services/TextUtil.h"
#include "ui/services/VodApi.h"
#include "ui/services/WebpDecoder.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif

namespace
{

int g_failures = 0;
int g_checks = 0;

void Check(bool condition, const char* what, std::string const& detail = std::string())
{
  ++g_checks;
  std::printf("[%s] %s%s%s\n", condition ? "PASS" : "FAIL", what,
              detail.empty() ? "" : " — ", detail.c_str());
  if (!condition)
    ++g_failures;
}

void CheckEq(std::string const& actual, std::string const& expected, const char* what)
{
  if (actual == expected)
  {
    Check(true, what);
    return;
  }
  Check(false, what, "actual=[" + actual + "] expected=[" + expected + "]");
}

void Section(char const* title) { std::printf("\n== %s ==\n", title); }

std::string ReadFile(std::string const& path, bool& ok)
{
  std::ifstream file(path, std::ios::binary);
  if (!file)
  {
    ok = false;
    return std::string();
  }
  std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  ok = !bytes.empty();
  return bytes;
}

std::shared_ptr<const ui::ImageBuffer> MakeImage(int width, int height, uint8_t fill)
{
  auto image = std::make_shared<ui::ImageBuffer>();
  image->width = width;
  image->height = height;
  image->stride = width * 4;
  image->bgra = std::make_shared<const std::string>(static_cast<size_t>(width) * height * 4,
                                                    static_cast<char>(fill));
  return image;
}

// ---------------- 存储替身 ----------------

class MemoryStorage final : public ui::IStorage
{
public:
  bool GetString(std::string_view key, std::string& out) const override
  {
    auto it = values.find(std::string(key));
    if (it == values.end())
      return false;
    out = it->second;
    return true;
  }
  void SetString(std::string_view key, std::string const& value) override
  {
    values[std::string(key)] = value;
  }
  void Remove(std::string_view key) override { values.erase(std::string(key)); }
  bool ReadFile(std::string_view name, std::string& out) const override
  {
    auto it = files.find(std::string(name));
    if (it == files.end())
      return false;
    out = it->second;
    return true;
  }
  bool WriteFile(std::string_view name, std::string const& data) override
  {
    files[std::string(name)] = data;
    return true;
  }

  std::map<std::string, std::string> values;
  std::map<std::string, std::string> files;
};

// ---------------- HTTP 替身 ----------------

class FakeHttpClient final : public ui::IHttpClient
{
public:
  struct Call
  {
    ui::HttpRequest request;
  };

  uint64_t SendAsync(ui::HttpRequest const& request, Callback cb) override
  {
    ui::HttpResponse response;
    uint64_t id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex);
      calls.push_back(Call{request});
      if (handler)
        response = handler(request);
      else
        response.error = "no handler";
      id = nextId++;
    }
    // 契约要求回调在工作线程；自测用同步回调（VodApi 不依赖线程切换）。
    // 回调在锁外触发：登录链路会在回调里再发请求。
    cb(std::move(response));
    return id;
  }

  void Cancel(uint64_t) override {}

  Call const* Find(std::string const& suffix) const
  {
    for (auto it = calls.rbegin(); it != calls.rend(); ++it)
    {
      auto const& call = *it;
      if (call.request.url.find(suffix) != std::string::npos)
        return &call;
    }
    return nullptr;
  }

  std::function<ui::HttpResponse(ui::HttpRequest const&)> handler;
  std::vector<Call> calls;
  std::mutex mutex;
  uint64_t nextId = 1;
};

ui::HttpResponse JsonResponse(int code, std::string const& dataJson,
                              std::string const& msg = std::string())
{
  ui::HttpResponse response;
  response.transportOk = true;
  response.status = 200;
  response.body = std::string("{\"code\":") + std::to_string(code) + ",\"msg\":\"" + msg +
                  "\",\"data\":" + (dataJson.empty() ? "null" : dataJson) + "}";
  return response;
}

// ---------------- 海报门面的替身（t84） ----------------

class FakeBitmap final : public ui::IBitmap
{
public:
  FakeBitmap(int width, int height) : m_width(width), m_height(height) {}
  int Width() const override { return m_width; }
  int Height() const override { return m_height; }

private:
  int m_width = 0;
  int m_height = 0;
};

class FakeBitmapFactory final : public ui::IBitmapFactory
{
public:
  std::shared_ptr<ui::IBitmap> CreateFromBgra(ui::ImageBuffer const& image) override
  {
    ++uploads;
    return std::make_shared<FakeBitmap>(image.width, image.height);
  }
  std::shared_ptr<ui::IBitmap> CreateSolid(ui::Color const&) override { return nullptr; }

  std::atomic<int> uploads{0};
};

class FakeImageDecoder final : public ui::IImageDecoder
{
public:
  void DecodeAsync(std::shared_ptr<const std::string> encoded, int maxWidth, int maxHeight,
                   Callback cb) override
  {
    ++decodeCalls;
    m_lastMaxWidth = maxWidth;
    m_lastMaxHeight = maxHeight;
    if (gateEnabled)
    {
      std::unique_lock<std::mutex> lock(mutex);
      condition.wait(lock, [this]() { return gateOpen; });
    }
    if (delayMs > 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    ui::ImageBuffer image;
    if (syntheticPixels)
    {
      image = *syntheticPixels;
      image.bgra = std::make_shared<const std::string>(*syntheticPixels->bgra);
    }
    else
    {
      image.width = 10;
      image.height = 10;
      image.stride = 40;
      image.bgra = std::make_shared<const std::string>(400, 'x');
    }
    m_lastEncodedSize = encoded ? encoded->size() : 0;
    if (cb)
      cb(image);
  }

  void OpenGate()
  {
    {
      std::lock_guard<std::mutex> lock(mutex);
      gateOpen = true;
    }
    condition.notify_all();
  }

  std::atomic<int> decodeCalls{0};
  std::atomic<size_t> m_lastEncodedSize{0};
  std::atomic<int> m_lastMaxWidth{-1};
  std::atomic<int> m_lastMaxHeight{-1};
  // 非空时用这组像素代替默认 10×10：模糊测试要量「边缘像素被平滑 vs 保持硬边」。
  std::shared_ptr<ui::ImageBuffer> syntheticPixels;
  bool gateEnabled = false;
  int delayMs = 0;
  std::mutex mutex;
  std::condition_variable condition;
  bool gateOpen = false;
};

// 最小 IUiServices 装配（Images/Qr/Discovery/Bitmaps 只做占位，VodApi 不用它们）。
class TestServices final : public ui::IUiServices
{
public:
  explicit TestServices(MemoryStorage& storage) : m_storage(storage) {}
  ui::IHttpClient& Http() override { return http; }
  ui::IJsonReader& Json() override { return json; }
  ui::IStorage& Storage() override { return m_storage; }
  ui::IImageDecoder& Images() override { return images; }
  ui::IQrEncoder& Qr() override { return qr; }
  ui::IServerDiscovery& Discovery() override { return discovery; }
  ui::IBitmapFactory& Bitmaps() override { return bitmaps; }
  ui::IPosterLoader& Posters() override { return posters; }

  struct NullImages final : ui::IImageDecoder
  {
    void DecodeAsync(std::shared_ptr<const std::string>, int, int, Callback) override {}
  };
  struct NullQr final : ui::IQrEncoder
  {
    ui::QrMatrix Encode(std::string_view) override { return ui::QrMatrix{}; }
  };
  struct NullDiscovery final : ui::IServerDiscovery
  {
    void DiscoverAsync(int, Callback) override {}
  };
  struct NullBitmaps final : ui::IBitmapFactory
  {
    std::shared_ptr<ui::IBitmap> CreateFromBgra(ui::ImageBuffer const&) override { return nullptr; }
    std::shared_ptr<ui::IBitmap> CreateSolid(ui::Color const&) override { return nullptr; }
  };

  FakeHttpClient http;
  ui::services::JsonReader json;
  MemoryStorage& m_storage;
  NullImages images;
  NullQr qr;
  NullDiscovery discovery;
  NullBitmaps bitmaps;
  ui::NullPosterLoader posters; // 默认空实现：只验证 IUiServices::Posters 暴露面
};

// ---------------- 1) Authx ----------------

void TestAuthx()
{
  Section("Authx 固定向量（与 C# FnAuthx 逐字节对照）");
  ui::services::AuthxCredentials credentials;
  credentials.apiKey = "012345678901234567890123456789";
  credentials.apiSecret = "11111111-2222-3333-4444-555555555555";
  ui::services::Authx authx(credentials);
  const std::string nonce = "123456";
  const std::string timestamp = "1700000000000";

  struct Vector
  {
    char const* name;
    char const* pathAndQuery;
    char const* body;
    char const* payload;
    char const* expectedSign;
  };
  const Vector vectors[] = {
      {"GET 无 query、无 body", "/v/api/v1/sys/config", "", "",
       "87e00630f85a1dc1c22e21239831efcf"},
      {"POST JSON body（ASCII）", "/v/api/v1/login", "{\"username\":\"admin\",\"password\":\"abc\"}",
       "{\"username\":\"admin\",\"password\":\"abc\"}",
       "4cb51fe02c3c9e0df77f356cf162df09"},
      {"POST JSON body（UTF-8 中文）", "/v/api/v1/play/record",
       "{\"item_guid\":\"g1\",\"title\":\"中文片名\"}",
       "{\"item_guid\":\"g1\",\"title\":\"中文片名\"}",
       "67672cf800f782815df6837ff27d5177"},
      {"GET 单参数（解码后中文）", "/v/api/v1/search/list?q=%E5%AD%A6%E7%94%9F", "", "q=学生",
       "292cc6fa8fbbfca819230cf3b9628703"},
      {"GET 多参数（解码 + key 升序）", "/v/api/v1/tag/list?z=1&a=%E4%B8%AD%E6%96%87&m=x%20y", "",
       "a=中文&m=x y&z=1", "aca816b20437f9679f34899489f1c550"},
      {"GET 无 = 的项", "/v/api/v1/tag/list?flag&a=1", "", "a=1&flag",
       "fdf8a2e3ec4ee079ece55ea93b501603"},
      {"GET 同名参数保持相对顺序", "/v/api/v1/item/list?x=1&tag=b&tag=a", "",
       "tag=b&tag=a&x=1", "9f50b5db63add6533e5f827f64708f85"},
  };

  for (auto const& vector : vectors)
  {
    // 1) 我们的实现：输入 URL 形式，解码/排序由实现负责。
    const std::string header =
        authx.HeaderWith(vector.pathAndQuery, vector.body, nonce, timestamp);
    const std::string expected =
        std::string("nonce=") + nonce + "&timestamp=" + timestamp + "&sign=" +
        vector.expectedSign;
    CheckEq(header, expected, (std::string("Authx 实现 — ") + vector.name).c_str());

    // 2) 把 C# 的拼接规则在测试里重算一遍（payload 用预生成的期望值）：
    const std::string pathOnly = [&]() {
      std::string path = vector.pathAndQuery;
      const size_t q = path.find('?');
      if (q != std::string::npos)
        path.resize(q);
      return path;
    }();
    const std::string reference =
        credentials.apiKey + "_" + pathOnly + "_" + nonce + "_" + timestamp + "_" +
        ui::services::Md5Hex(vector.payload) + "_" + credentials.apiSecret;
    CheckEq(ui::services::Md5Hex(reference), vector.expectedSign,
            (std::string("C# 规则重算 — ") + vector.name).c_str());
  }

  // 每请求单独签名：nonce/timestamp 每次新取，不复用。
  const std::string first = authx.Header("/v/api/v1/sys/config", "");
  const std::string second = authx.Header("/v/api/v1/sys/config", "");
  Check(first != second, "每请求单独签名（两次 Header 不同）", first + " / " + second);
  const size_t nonceAt = first.find("nonce=");
  const size_t amp = first.find('&');
  const std::string nonceText =
      nonceAt == std::string::npos || amp == std::string::npos
          ? std::string()
          : first.substr(nonceAt + 6, amp - nonceAt - 6);
  const int nonceValue = std::atoi(nonceText.c_str());
  Check(nonceValue >= 100000 && nonceValue <= 999999, "nonce 范围 100000..999999", nonceText);

  // 工具算法已知向量。
  CheckEq(ui::services::Md5Hex(""), "d41d8cd98f00b204e9800998ecf8427e", "MD5 空串");
  CheckEq(ui::services::Md5Hex("abc"), "900150983cd24fb0d6963f7d28e17f72", "MD5 abc");
  CheckEq(ui::services::Sha256Hex("abc"),
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 abc");
  CheckEq(ui::services::Base64Encode("hello"), "aGVsbG8=", "Base64 hello");
  CheckEq(ui::services::PercentDecode("a%20b%E4%B8%AD+"), "a b中+", "百分号解码（+ 不转空格）");
  // 与 kodi/input/Url.cpp 的同一批固定向量（代码评审 P1-3）：两份 SortedQueryPayload
  // 曾分叉（kodi 侧不解码 key、按编码后排序、无值项补 `=`）。这四条任何一边改坏都会红。
  CheckEq(ui::services::SortedQueryPayload("b=2&a=1"), "a=1&b=2", "sorted: 普通键值");
  CheckEq(ui::services::SortedQueryPayload("a%20b=1&a=2"), "a=2&a b=1",
          "sorted: 编码 key 先解码再排");
  CheckEq(ui::services::SortedQueryPayload("flag&a=1"), "a=1&flag", "sorted: 无值项不补等号");
  CheckEq(ui::services::SortedQueryPayload(""), "", "sorted: 空 query");
  CheckEq(ui::services::SortedQueryPayload("x=1&tag=b&tag=a"), "tag=b&tag=a&x=1",
          "sorted: 同名参数保持相对顺序");
  CheckEq(ui::services::PercentDecode("a%20"), "a ", "percent decode: 尾部 %XX");
  CheckEq(ui::services::PercentDecode("a%2"), "a%2", "percent decode: 不完整的 %X 原样保留");
  CheckEq(ui::services::UrlEncode("a b中/+"), "a%20b%E4%B8%AD%2F%2B", "百分号编码");
}

// ---------------- 2) JSON ----------------

void TestJson()
{
  Section("JSON 解析");
  {
    auto root = ui::services::ParseJson(
        "{\"msg\":\"\",\"code\":0,\"data\":{\"list\":[{\"guid\":\"g1\",\"title\":\"中文标题\","
        "\"vote_average\":8.5}]}}");
    Check(root != nullptr && root->IsObject(), "合法：顶层对象");
    auto const* data = root ? root->Find("data") : nullptr;
    auto const* list = data ? data->Find("list") : nullptr;
    Check(list != nullptr && list->IsArray() && list->Size() == 1, "合法：嵌套数组");
    auto const* item = list && list->Size() > 0 ? &list->At(0) : nullptr;
    Check(item && item->Find("title") && item->Find("title")->AsString() == "中文标题",
          "合法：UTF-8 中文");
    Check(item && item->Find("vote_average") &&
              std::fabs(item->Find("vote_average")->AsNumber() - 8.5) < 1e-9,
          "合法：小数");
  }
  {
    auto root = ui::services::ParseJson(
        "{\"s\":\"a\\\"b\\\\c\\/d\\b\\f\\n\\r\\t\",\"u\":\"\\u4e2d\\u6587\","
        "\"pair\":\"\\ud83d\\ude00\"}");
    auto const* s = root ? root->Find("s") : nullptr;
    Check(s && s->AsString() == "a\"b\\c/d\b\f\n\r\t", "合法：转义序列");
    auto const* u = root ? root->Find("u") : nullptr;
    Check(u && u->AsString() == "中文", "合法：\\uXXXX");
    auto const* pair = root ? root->Find("pair") : nullptr;
    Check(pair && pair->AsString() == "\xF0\x9F\x98\x80", "合法：代理对 → UTF-8");
  }
  {
    auto root = ui::services::ParseJson("{\"a\":1e3,\"b\":-2.5E-2,\"c\":0.0,\"d\":-0}");
    Check(root && root->Find("a")->AsNumber() == 1000.0, "合法：1e3");
    Check(root && std::fabs(root->Find("b")->AsNumber() + 0.025) < 1e-12, "合法：-2.5E-2");
    Check(root && root->Find("c")->AsNumber() == 0.0, "合法：0.0");
  }
  {
    // 深嵌套（20 层）
    std::string text;
    for (int i = 0; i < 20; ++i)
      text += "{\"a\":";
    text += "1";
    for (int i = 0; i < 20; ++i)
      text += "}";
    Check(ui::services::ParseJson(text) != nullptr, "合法：20 层嵌套");
  }
  {
    // 大数组 100000 项
    std::string text = "[";
    for (int i = 0; i < 100000; ++i)
    {
      if (i)
        text += ',';
      text += std::to_string(i);
    }
    text += "]";
    auto root = ui::services::ParseJson(text);
    Check(root && root->IsArray() && root->Size() == 100000, "合法：100000 元素数组");
    Check(root && root->At(99999).AsNumber() == 99999.0, "合法：大数组末元素");
  }

  struct Invalid
  {
    char const* name;
    char const* text;
  };
  const Invalid invalid[] = {
      {"空串", ""},
      {"未闭合对象", "{"},
      {"尾逗号数组", "[1,]"},
      {"缺值", "{\"a\":}"},
      {"尾逗号对象", "{\"a\":1,}"},
      {"坏字面量", "tru"},
      {"短 \\u", "\"\\u12\""},
      {"多余尾随", "{\"a\":1} x"},
      {"字符串内裸换行", "\"a\nb\""},
      {"前导 +", "+1"},
      {"前导零", "01"},
      {"缺小数位", "1."},
      {"缺整数位", ".5"},
      {"孤立低代理", "\"\\udc00\""},
      {"坏转义", "\"\\q\""},
  };
  for (auto const& sample : invalid)
    Check(ui::services::ParseJson(sample.text) == nullptr, sample.name);

  std::string deep;
  for (int i = 0; i < 300; ++i)
    deep += '[';
  Check(ui::services::ParseJson(deep) == nullptr, "非法：超深嵌套不崩");

  std::string binary("\x00\x01\xFF\xFE" "{}", 6);
  Check(ui::services::ParseJson(binary) == nullptr, "非法：二进制垃圾不崩");
}

// ---------------- 3) 领域模型 ----------------

void TestModels()
{
  Section("领域模型映射");
  {
    auto libs = ui::services::ParseJson(
        "[{\"guid\":\"lib1\",\"title\":\"电影库\",\"posters\":[\"/p1.webp\",\"/p2.webp\"]}]");
    auto mapped = ui::services::MapLibraries(libs.get());
    Check(mapped.size() == 1 && mapped[0].guid == "lib1" && mapped[0].title == "电影库" &&
              mapped[0].posters.size() == 2,
          "库列表字段");
  }
  {
    auto data = ui::services::ParseJson(
        "{\"total\":12,\"mdb_name\":\"其他视频\",\"mdb_category\":\"Others\",\"list\":["
        "{\"guid\":\"d1\",\"title\":\"目录 A\",\"type\":\"Directory\","
        "\"poster_list\":[\"/a.webp\",\"/b.webp\"],\"parent_guid\":\"p1\"},"
        "{\"guid\":\"v1\",\"title\":\"影片 B\",\"type\":\"Video\",\"poster\":\"/v.webp\","
        "\"release_date\":\"2023-05-01\",\"duration\":7200,\"watch\":1,\"watched\":true,"
        "\"is_favorite\":1,\"vote_average\":\"8.5\","
        "\"media_stream\":{\"resolutions\":[\"4K\",\"1080P\"]}}]}");
    auto page = ui::services::MapItemPage(data.get());
    Check(page.total == 12 && page.title == "其他视频" && page.category == "Others", "分页头字段");
    Check(page.items.size() == 2, "目录列表条目数");
    Check(page.items[0].IsDirectory() && page.items[0].parentGuid == "p1" &&
              page.items[0].posterList.size() == 2,
          "目录条目（parent_guid + poster_list）");
    Check(page.items[1].type == "Video" && page.items[1].duration == 7200 &&
              page.items[1].watched && page.items[1].favorite &&
              std::fabs(page.items[1].voteAverage - 8.5) < 1e-9 &&
              page.items[1].releaseDate == "2023-05-01" &&
              page.items[1].resolutions.size() == 2,
          "视频条目字段");
  }
  {
    auto detail = ui::services::ParseJson(
        "{\"guid\":\"g1\",\"title\":\"详情\",\"type\":\"TV\",\"overview\":\"简介\","
        "\"posters\":\"/p.webp\",\"backdrops\":\"/b.webp\",\"release_date\":\"2021-09-01\","
        "\"logos\":\"/l.webp\",\"ancestor_name\":\"动漫\",\"original_title\":\"Original\","
        "\"production_countries\":[\"JP\"],\"number_of_seasons\":2,"
        "\"local_number_of_seasons\":1,\"local_number_of_episodes\":5,\"play_item_guid\":\"e1\","
        "\"can_play\":1,"
        "\"runtime\":112,\"content_ratings\":\"PG-13\",\"vote_average\":\"7.2\","
        "\"is_watched\":1,\"is_favorite\":true,\"genres\":[{\"id\":\"1\",\"name\":\"剧情\"},12],"
        "\"media_stream\":{\"resolutions\":[\"1080P\"]}}");
    auto item = ui::services::MapMediaItem(*detail);
    Check(item.title == "详情" && item.type == "TV" && item.overview == "简介", "详情基本字段");
    Check(item.genreNames.size() == 1 && item.genreNames[0] == "剧情" && item.genreIds.size() == 2,
          "详情 genres（对象 name + 数字 id）");
    Check(static_cast<int>(item.runtimeMinutes) == 112 && item.contentRating == "PG-13",
          "详情 runtime/content_ratings");
    Check(std::fabs(item.voteAverage - 7.2) < 1e-9, "详情 vote_average 字符串");
    Check(item.watched && item.favorite, "详情看/收藏标记");
    Check(item.logo == "/l.webp" && item.ancestorName == "动漫" &&
              item.originalTitle == "Original" && item.productionCountries.size() == 1 &&
              item.productionCountries[0] == "JP",
          "详情 TV 页字段（logos/ancestor/original/countries）");
    Check(item.numberOfSeasons == 2 && item.localNumberOfSeasons == 1 &&
              item.localNumberOfEpisodes == 5 && item.playItemGuid == "e1" && item.canPlay,
          "详情 TV 页季集字段（local_seasons/local_episodes/play_item/can_play）");
  }
  {
    auto values = ui::services::ParseJson(
        "{\"a\":\"8.5\",\"b\":8.5,\"c\":\"0\",\"d\":\" 8.5 \",\"e\":\"+8.5\","
        "\"f\":\"1e2\",\"g\":\"nan\",\"h\":\"abc\",\"i\":\"1e999\"}");
    auto num = [&values](char const* key) {
      return ui::services::json::NumText(values.get(), key);
    };
    Check(std::fabs(num("a") - 8.5) < 1e-9, "NumText：字符串小数");
    Check(std::fabs(num("b") - 8.5) < 1e-9, "NumText：JSON number");
    Check(num("c") == 0.0, "NumText：字符串 0");
    Check(std::fabs(num("d") - 8.5) < 1e-9, "NumText：首尾空白");
    Check(std::fabs(num("e") - 8.5) < 1e-9, "NumText：正号");
    Check(std::fabs(num("f") - 100.0) < 1e-9, "NumText：科学计数");
    Check(num("g") == 0.0 && num("h") == 0.0 && num("i") == 0.0,
          "NumText：非法/非有限/溢出归零");
  }
  {
    auto seasons = ui::services::ParseJson(
        "[{\"guid\":\"s1\",\"title\":\"\",\"season_number\":2,\"poster\":\"/s.webp\"}]");
    auto mapped = ui::services::MapSeasons(seasons.get());
    Check(mapped.size() == 1 && mapped[0].seasonNumber == 2 && mapped[0].guid == "s1", "季列表");
    auto episodes = ui::services::ParseJson(
        "[{\"guid\":\"e1\",\"title\":\"第一集\",\"episode_number\":1,\"duration\":2700,"
        "\"is_watched\":1,\"poster\":\"/e.webp\"}]");
    auto eps = ui::services::MapEpisodes(episodes.get());
    Check(eps.size() == 1 && eps[0].episodeNumber == 1 && eps[0].duration == 2700 &&
              eps[0].watched,
          "集列表");
  }
  {
    auto search = ui::services::ParseJson(
        "{\"list\":[{\"guid\":\"x1\",\"title\":\"搜索结果\",\"type\":\"Movie\","
        "\"ancestor_name\":\"电影库\",\"poster\":\"/x.webp\"}]}");
    // 搜索接口有时返回数组、有时 {list}；两种都要覆盖。
    auto direct = ui::services::ParseJson(
        "[{\"guid\":\"x2\",\"title\":\"直接数组\",\"type\":\"Movie\",\"poster\":\"/y.webp\"}]");
    Check(ui::services::MapSearchResult(search.get()).items.size() == 1, "搜索 {list}");
    Check(ui::services::MapSearchResult(direct.get()).items.size() == 1, "搜索数组");
  }
  {
    auto records = ui::services::ParseJson(
        "[{\"guid\":\"c1\",\"title\":\"继续看\",\"poster\":\"/c.webp\",\"ts\":123,"
        "\"watched\":1,\"is_favorite\":1,\"parent_guid\":\"s1\",\"media_guid\":\"m1\"}]");
    auto mapped = ui::services::MapPlayRecords(records.get());
    Check(mapped.size() == 1 && mapped[0].ts == 123 && mapped[0].watched && mapped[0].favorite,
          "播放记录");
    Check(mapped.size() == 1 && mapped[0].parentGuid == "s1" && mapped[0].mediaGuid == "m1",
          "播放记录：issue #85 parent_guid / media_guid 映射（菜单跳转与从头播放用）");
  }
  {
    auto libraries = ui::services::ParseJson("[{\"guid\":\"lib1\",\"title\":\"电影库\"}]");
    auto plays = ui::services::ParseJson("[{\"guid\":\"c1\",\"title\":\"继续看\"}]");
    auto fav = ui::services::ParseJson("{\"movieCount\":1,\"tvCount\":2,\"epiCount\":3,"
                                       "\"personCount\":4}");
    auto home = ui::services::MapHome(libraries.get(), plays.get(), fav.get());
    Check(home.libraries.size() == 1 && home.continueWatching.size() == 1 &&
              home.favoriteCount == 10,
          "首页分区聚合");
  }
}

// ---------------- 4) 存储 ----------------

void TestStores()
{
  Section("存储（键名与 C# 版一致）");
  MemoryStorage storage;
  ui::services::SessionStore session(storage);
  int savedCount = 0;
  session.SetSavedHandler([&savedCount]() { ++savedCount; });

  Check(session.Host().empty() && session.Token().empty() && !session.HasSession(), "初始为空");
  session.Save("http://192.168.1.10:45346", "alice", "token-1");
  Check(storage.values[ui::services::kKeyHost] == "http://192.168.1.10:45346",
        "Save 写 fn_host");
  Check(storage.values[ui::services::kKeyToken] == "token-1", "Save 写 fn_token");
  Check(savedCount == 1, "Save 触发 Saved 事件（复位 token 失效标记）");

  session.Clear();
  Check(session.Host() == "http://192.168.1.10:45346" && session.User() == "alice",
        "Clear 保留 host/user（N2）");
  Check(session.Token().empty(), "Clear 只删 token");
  Check(savedCount == 1, "Clear 不触发 Saved 事件");

  session.UpdateToken("token-2");
  Check(session.Token() == "token-2", "UpdateToken");

  // ServerStore：fromLocal 持久化（手动添加保持旧格式、发现后保存追加 |0）+ 旧格式兼容。
  {
    ui::services::ServerStore store(storage);
    store.Add("http://192.168.1.20:8005", "fnv", false);
    store.Add("http://192.168.1.21:5667", "手动", true);
    auto entries = store.Load();
    Check(entries.size() == 2 && entries[0].fromLocal && entries[0].name == "手动" &&
              !entries[1].fromLocal && entries[1].name == "fnv",
          "ServerStore 持久化 fromLocal（新条目插最前：手动=1 / 发现=0）");
    storage.SetString(ui::services::kKeyKnownServers, "192.168.1.30:5667|老服务器");
    entries = store.Load();
    Check(entries.size() == 1 && entries[0].fromLocal && entries[0].name == "老服务器",
          "旧格式 host|name 按手动添加读");
    Check(ui::services::JoinHostPort("http://192.168.1.10:45346", 45346) ==
              "192.168.1.10:45346",
          "JoinHostPort：host 已带端口不再重复拼");
    Check(ui::services::JoinHostPort("192.168.1.10", 45346) == "192.168.1.10:45346",
          "JoinHostPort：裸 host 拼上端口");

    // issue #134：IServerBook::Remove 传裸 host:port，落盘条目带 scheme，必须归一化后比较。
    storage.SetString(ui::services::kKeyKnownServers,
                      "http://192.168.1.40:5667|带协议\n192.168.1.41:5667|裸地址");
    store.Remove("192.168.1.40:5667");
    entries = store.Load();
    Check(entries.size() == 1 && entries[0].name == "裸地址",
          "ServerStore::Remove 归一化 host：裸 host:port 能删掉带 http:// 的条目");
    store.Remove("192.168.1.41:5667");
    Check(store.Load().empty(), "ServerStore::Remove 裸地址旧条目也能删");
  }

  // issue #137 P3：真实 IServerBook::Remove（ServerBookImpl）→ SplitHostPort → ServerStore::Remove 串联。
  {
    MemoryStorage bookStorage;
    TestServices bookServices(bookStorage);
    bookStorage.SetString(ui::services::kKeyKnownServers,
                          "http://192.168.1.60:5667|甲\nhttp://192.168.1.61:8005|乙");
    auto book = ui::CreateServerBook(bookServices);
    Check(book != nullptr && book->List().size() == 2,
          "ServerBook 链路：初始读出 2 台带 scheme 落盘条目");
    // ServerListScreen::ConfirmRemoveServer 传给 IServerBook::Remove 的是裸 host:port。
    book->Remove("192.168.1.60:5667");
    Check(book->List().size() == 1 && book->List()[0].host == "192.168.1.61" &&
              book->List()[0].port == 8005,
          "ServerBook::Remove 裸 host:port 经 SplitHostPort/JoinHostPort 删掉目标条目");
    Check(ui::services::ServerStore(bookStorage).Load().size() == 1,
          "ServerBook::Remove 已同步落盘到 ServerStore");
    book->Remove("http://192.168.1.61:8005");
    Check(book->List().empty() && ui::services::ServerStore(bookStorage).Load().empty(),
          "ServerBook::Remove 带 scheme 地址同样可删并清空落盘");
  }

}

// ---------------- 8) IVodApi（假传输层） ----------------

std::string ExtractHeader(ui::HttpRequest const& request, std::string const& name)
{
  for (auto const& header : request.headers)
  {
    if (header.first == name)
      return header.second;
  }
  return std::string();
}

void TestVodApi()
{
  Section("IVodApi（假 HTTP 传输层）");
  MemoryStorage storage;
  TestServices services(storage);
  auto session = ui::CreateSession(services);
  ui::services::AuthxCredentials credentials{"key-0123456789", "secret-abcdef"};
  auto api = ui::services::CreateVodApiWithCredentials(services, *session, credentials);

  std::atomic<int> authFailedCount{0};
  api->SetAuthFailedHandler([&authFailedCount]() { ++authFailedCount; });

  services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
    if (request.url.find("/v/api/v1/sys/version") != std::string::npos)
      return JsonResponse(0, "{\"version\":\"0.9.8\"}");
    if (request.url.find("/v/api/v1/sys/config") != std::string::npos)
      return JsonResponse(0, "{\"server_name\":\"fnOS\"}");
    if (request.url.find("/v/api/v2/user/loginByPassword") != std::string::npos)
    {
      // 密码必须是 SHA-256 小写十六进制（v2 协议）
      if (request.body.find(ui::services::Sha256Hex("pw")) != std::string::npos)
        return JsonResponse(0, "{\"token\":\"tok1\",\"valid\":true}");
      return JsonResponse(-1, "null", "Invalid Params");
    }
    if (request.url.find("/v/api/v1/mediadb/list") != std::string::npos)
      return JsonResponse(
          0, "[{\"guid\":\"lib1\",\"title\":\"电影库\",\"category\":\"Movie\",\"posters\":[\"/p.webp\"]}]");
    if (request.url.find("/v/api/v1/play/list") != std::string::npos)
      return JsonResponse(0, "[{\"guid\":\"c1\",\"title\":\"继续看\",\"poster\":\"/c.webp\"}]");
    if (request.url.find("/v/api/v1/item/list") != std::string::npos)
      return JsonResponse(0,
                          "{\"total\":2,\"list\":[{\"guid\":\"g1\",\"title\":\"影片\","
                          "\"type\":\"Movie\",\"poster\":\"/g.webp\","
                          "\"media_stream\":{\"resolutions\":[\"4K\"]}}]}");
    if (request.url.find("/v/api/v1/favorite/list") != std::string::npos)
      return JsonResponse(0, "{\"total\":1,\"list\":[]}");
    if (request.url.find("/v/api/v1/item/g1") != std::string::npos)
      return JsonResponse(0,
                          "{\"guid\":\"g1\",\"title\":\"影片\",\"type\":\"TV\",\"overview\":\"简介\","
                          "\"posters\":\"/g.webp\",\"backdrops\":\"/b.webp\","
                          "\"logos\":\"/l.webp\",\"ancestor_name\":\"动漫\","
                          "\"original_title\":\"Original\",\"production_countries\":[\"JP\"],"
                          "\"release_date\":\"2022-01-02\",\"air_date\":\"2022-01-03\","
                          "\"number_of_seasons\":2,\"local_number_of_seasons\":1,"
                          "\"local_number_of_episodes\":5,\"play_item_guid\":\"e1\","
                          "\"can_play\":1,\"vote_average\":8.0}");
    if (request.url.find("/v/api/v1/season/list/g1") != std::string::npos)
      return JsonResponse(0, "[{\"guid\":\"s1\",\"season_number\":1,\"vote_average\":\"4\"}]");
    if (request.url.find("/v/api/v1/episode/list/s1") != std::string::npos)
      return JsonResponse(0, "[{\"guid\":\"e1\",\"episode_number\":3,\"duration\":1500}]");
    if (request.url.find("/v/api/v1/search/list") != std::string::npos)
      return JsonResponse(0, "[{\"guid\":\"x1\",\"title\":\"搜索\",\"poster\":\"/x.webp\"}]");
    if (request.url.find("/v/api/v1/play/info") != std::string::npos)
      return JsonResponse(0,
                          "{\"media_guid\":\"m1\",\"ts\":12.5,\"video_guid\":\"v1\","
                          "\"audio_guid\":\"a1\",\"subtitle_guid\":\"_no_display_\","
                          "\"direct_link_audio_index\":2,\"parent_guid\":\"s1\","
                          "\"type\":\"Episode\","
                          "\"play_config\":{\"skip_opening\":90,\"skip_ending\":45},"
                          "\"item\":{\"duration\":7200,\"watched_ts\":12.5,"
                          "\"title\":\"集名\",\"tv_title\":\"剧名\",\"episode_number\":3,"
                          "\"season_number\":2,\"number_of_seasons\":4}}");
    if (request.url.find("/v/api/v1/favorite/sum") != std::string::npos)
      return JsonResponse(0, "{\"movieCount\":1,\"tvCount\":2}");
    if (request.url.find("/v/api/v1/user/info") != std::string::npos)
    {
      if (ExtractHeader(request, "Authorization").find("expired") != std::string::npos)
        return JsonResponse(-2, "null", "Auth Failed");
      return JsonResponse(0,
                          "{\"username\":\"alice\",\"is_admin\":1,"
                          "\"lan\":\"zh-CN\",\"audio_lan\":\"\"}");
    }
    if (request.url.find("/v/api/v1/server/info") != std::string::npos)
      return JsonResponse(0,
                          "{\"guid\":\"srv-1\",\"name\":\"fnOS\",\"lan\":\"zh-CN\","
                          "\"supported_languages\":[\"zh-CN\",\"en\"]}");
    if (request.url.find("/v/api/v1/person/list/g1") != std::string::npos)
      return JsonResponse(0,
                          "{\"list\":[{\"person_guid\":\"p1\",\"name\":\"演员\","
                          "\"role\":\"主角\",\"profile_path\":\"/a.webp\"}]}");
    return JsonResponse(0, "null");
  };

  // 登录（v2 + SHA-256），成功后写 session 与服务器簿记。
  bool loginDone = false;
  api->LoginAsync("192.168.1.10:45346", "alice", "pw",
                  [&loginDone](ui::ApiResult result) { loginDone = result.transportOk && result.code == 0; });
  Check(loginDone, "登录成功");
  {
    auto const* loginRequest = services.http.Find("/v/api/v2/user/loginByPassword");
    Check(loginRequest &&
              ExtractHeader(loginRequest->request, "Content-Type").find("application/json") !=
                  std::string::npos,
          "POST 带 Content-Type: application/json");
  }
  auto const* loginCall = services.http.Find("/v/api/v2/user/loginByPassword");
  Check(loginCall != nullptr, "登录走 v2（服务器 0.9.8 ≥ 0.9.5）");
  if (loginCall)
  {
    Check(loginCall->request.method == "POST" && !loginCall->request.body.empty(), "登录 POST body");
    Check(ExtractHeader(loginCall->request, "Cookie") == "mode=relay", "Cookie: mode=relay");
    Check(!ExtractHeader(loginCall->request, "Authx").empty(), "登录请求带 Authx");
  }
  Check(session->Host() == "192.168.1.10:45346", "ISession::Host 不含 scheme", session->Host());
  Check(session->User() == "alice" && session->HasToken(), "登录写入 host/user/token");
  Check(storage.values[ui::services::kKeyHost] == "http://192.168.1.10:45346",
        "底层存储沿用 C# 的带 scheme 形态");
  Check(storage.values[ui::services::kKeyToken] == "tok1", "token 已保存");
  CheckEq(storage.values[ui::services::kKeyKnownAccounts],
          "http://192.168.1.10:45346|alice|tok1|1", "密码登录写账号簿记（规范名 + admin）");

  // 每请求重签 + 请求头：用记录下来的 nonce/timestamp 重算签名。
  api->GetUserInfoAsync([](ui::ApiResult, ui::UserInfo) {});
  auto const* infoCall = services.http.Find("/v/api/v1/user/info");
  Check(infoCall != nullptr, "user/info 已发出");
  if (infoCall)
  {
    const std::string authx = ExtractHeader(infoCall->request, "Authx");
    const size_t nonceAt = authx.find("nonce=");
    const size_t tsAt = authx.find("&timestamp=");
    const size_t signAt = authx.find("&sign=");
    Check(nonceAt == 0 && tsAt != std::string::npos && signAt != std::string::npos,
          "Authx 头格式 nonce=…&timestamp=…&sign=…", authx);
    if (nonceAt == 0 && tsAt != std::string::npos && signAt != std::string::npos)
    {
      const std::string nonce = authx.substr(6, tsAt - 6);
      const std::string timestamp = authx.substr(tsAt + 11, signAt - tsAt - 11);
      const std::string expected = ui::services::Authx(credentials)
                                       .HeaderWith("/v/api/v1/user/info", "", nonce, timestamp);
      CheckEq(authx, expected, "Authx 与按记录值重算一致（每请求签名）");
    }
    Check(ExtractHeader(infoCall->request, "Authorization") == "tok1", "Authorization 带 token");
    Check(ExtractHeader(infoCall->request, "Content-Type").empty(), "GET 不带 Content-Type");
  }

  // 浏览：首页分区、库、目录、详情、季集、搜索、播放记录、播放地址。
  {
    bool done = false;
    std::vector<ui::MediaSection> sections;
    api->GetHomeSectionsAsync([&](ui::ApiResult result, std::vector<ui::MediaSection> value) {
      done = result.code == 0;
      sections = std::move(value);
    });
    Check(done && sections.size() == 2, "首页分区数（继续播放 + 库）");
    if (sections.size() == 2)
    {
      Check(sections[0].title == "继续播放" && sections[0].items.size() == 1, "继续播放分区");
      Check(sections[1].title == "电影库" && sections[1].items.size() == 1, "库分区");
      Check(sections[1].items[0].posterUrl ==
                "http://192.168.1.10:45346/v/api/v1/sys/img/g.webp?w=400",
            "卡片海报 URL（host + sys/img + w=400）", sections[1].items[0].posterUrl);
      Check(sections[1].items[0].badge == "4K", "分辨率角标 4K");
    }
  }
  {
    bool done = false;
    std::vector<ui::MediaCard> cards;
    api->GetMediaLibrariesAsync([&](ui::ApiResult result, std::vector<ui::MediaCard> value) {
      done = result.code == 0;
      cards = std::move(value);
    });
    Check(done && cards.size() == 1 && cards[0].title == "电影库", "库列表（mediadb/list）");
    Check(cards.size() == 1 && cards[0].libraryKind == ui::LibraryKind::Movie,
          "库列表带 category → LibraryKind");
  }
  {
    bool done = false;
    std::vector<ui::MediaCard> cards;
    ui::ItemListQuery query = ui::MakeFolderQuery("d1");
    api->GetItemsAsync(query, [&](ui::ApiResult result, std::vector<ui::MediaCard> value, int) {
      done = result.code == 0;
      cards = std::move(value);
    });
    auto const* call = services.http.Find("/v/api/v1/item/list");
    Check(done && cards.size() == 1, "目录列表");
    Check(call && call->request.body.find("\"parent_guid\":\"d1\"") != std::string::npos,
          "目录列表 body 用 parent_guid（AGENTS 规则 7c）", call ? call->request.body : "");
    Check(call && call->request.body.find("ancestor_guid") == std::string::npos,
          "目录列表不带 ancestor_guid");
    Check(call && call->request.body.find("exclude_grouped_video") == std::string::npos,
          "目录列表不带 exclude_grouped_video");
  }
  {
    // 首页每库行：官方 body 是五类 type + exclude + page_size 22 + create_time/DESC。
    bool done = false;
    api->GetItemsAsync(ui::MakeHomeRowQuery("lib1"),
                       [&](ui::ApiResult result, std::vector<ui::MediaCard>, int) {
                         done = result.code == 0;
                       });
    auto const* call = services.http.Find("/v/api/v1/item/list");
    const std::string body = call ? call->request.body : "";
    Check(done, "首页每库行请求成功");
    Check(body.find("\"ancestor_guid\":\"lib1\"") != std::string::npos,
          "首页行 body 用 ancestor_guid", body);
    Check(body.find("\"type\":[\"Directory\",\"Movie\",\"Video\",\"TV\",\"LiveChannel\"]") !=
              std::string::npos,
          "首页行 tags.type 五类", body);
    Check(body.find("\"exclude_grouped_video\":1") != std::string::npos,
          "首页行 exclude_grouped_video=1", body);
    Check(body.find("\"page_size\":22") != std::string::npos, "首页行 page_size=22", body);
    Check(body.find("\"sort_column\":\"create_time\",\"sort_type\":\"DESC\"") != std::string::npos,
          "首页行 create_time/DESC", body);
  }
  {
    bool done = false;
    api->GetItemsAsync(ui::MakeLibraryRootQuery("lib1", ui::LibraryKind::Tv),
                       [&](ui::ApiResult result, std::vector<ui::MediaCard>, int) {
                         done = result.code == 0;
                       });
    auto const* call = services.http.Find("/v/api/v1/item/list");
    const std::string body = call ? call->request.body : "";
    Check(done, "库根请求成功");
    Check(body.find("\"type\":[\"Movie\",\"TV\",\"Directory\",\"Video\"]") != std::string::npos,
          "库根 tags.type 四类", body);
    Check(body.find("\"exclude_grouped_video\":1") != std::string::npos,
          "库根 exclude_grouped_video=1", body);
    Check(body.find("\"page_size\":50") != std::string::npos, "库根 page_size=50", body);
  }
  {
    bool done = false;
    api->GetItemsAsync(ui::MakeCategoryQuery("Video"),
                       [&](ui::ApiResult result, std::vector<ui::MediaCard>, int) {
                         done = result.code == 0;
                       });
    auto const* call = services.http.Find("/v/api/v1/item/list");
    const std::string body = call ? call->request.body : "";
    Check(done, "分类「其他」请求成功");
    Check(body.find("\"type\":[\"Directory\",\"Video\"]") != std::string::npos,
          "分类「其他」tags.type 两类", body);
    Check(body.find("\"exclude_grouped_video\":1") != std::string::npos,
          "分类「其他」exclude_grouped_video=1", body);
    Check(body.find("ancestor_guid") == std::string::npos &&
              body.find("parent_guid") == std::string::npos,
          "分类「其他」不带 guid", body);
  }
  {
    // 收藏列表：官方 `favorite/list` 只认 `tags.type`（字符串数组）；顶层 type 会被忽略。
    // 排序走 `sort_column`/`sort_type`（官方 `C1909o30.c`），与 item/list 同一套字段名。
    bool done = false;
    api->GetFavoriteListAsync("Movie", 1, 50, ui::LibrarySort::Name, true, {},
                              [&](ui::ApiResult result, std::vector<ui::MediaCard>, int total) {
                                done = result.code == 0 && total == 1;
                              });
    auto const* call = services.http.Find("/v/api/v1/favorite/list");
    const std::string body = call ? call->request.body : "";
    Check(done, "收藏列表请求成功");
    Check(body.find("\"tags\":{\"type\":[\"Movie\"]}") != std::string::npos,
          "收藏列表 body：type 放进 tags 且是字符串数组（服务端按它过滤）", body);
    Check(body.find("\"type\":\"Movie\"") == std::string::npos,
          "收藏列表 body：type 不在顶层（顶层会被忽略）", body);
    Check(body.find("\"sort_column\":\"sort_title\",\"sort_type\":\"ASC\"") != std::string::npos,
          "收藏列表 body：排序字段/方向来自调用方（按标题升序）", body);

    bool allDone = false;
    api->GetFavoriteListAsync("", 1, 50, ui::LibrarySort::DateAdded, false, {},
                              [&](ui::ApiResult result, std::vector<ui::MediaCard>, int total) {
                                allDone = result.code == 0 && total == 1;
                              });
    auto const* allCall = services.http.Find("/v/api/v1/favorite/list");
    Check(allDone, "收藏列表（全部）请求成功");
    Check(allCall && allCall->request.body.find("\"tags\"") == std::string::npos,
          "收藏列表 body：全部不带 tags（返回全部收藏）",
          allCall ? allCall->request.body : "");
    Check(allCall &&
              allCall->request.body.find("\"sort_column\":\"create_time\",\"sort_type\":\"DESC\"") !=
                  std::string::npos,
          "收藏列表 body：默认按收藏日期降序",
          allCall ? allCall->request.body : "");
  }
  {
    bool done = false;
    ui::MediaDetail detail;
    api->GetItemDetailAsync("g1", [&](ui::ApiResult result, ui::MediaDetail value) {
      done = result.code == 0;
      detail = std::move(value);
    });
    Check(done && detail.title == "影片" && detail.type == "TV" && detail.year == 2022 &&
              std::fabs(detail.rating - 8.0) < 1e-9,
          "详情字段");
    Check(detail.posterUrl.find("/sys/img/g.webp?w=400") != std::string::npos &&
              detail.backdropUrl.find("/sys/img/b.webp?w=1920") != std::string::npos,
          "详情海报/背景 URL");
    Check(detail.logoUrl.find("/sys/img/l.webp") != std::string::npos &&
              detail.ancestorName == "动漫" && detail.originalTitle == "Original" &&
              detail.countries.size() == 1 && detail.countries[0] == "JP",
          "详情 TV 页字段（logo/ancestor/original/countries）");
    Check(detail.numberOfSeasons == 2 && detail.localNumberOfSeasons == 1 &&
              detail.localNumberOfEpisodes == 5 && detail.playItemGuid == "e1" &&
              detail.canPlay && detail.year == 2022,
          "详情 TV 页季集字段（local_seasons/local_episodes/play_item/can_play）");
  }
  {
    bool done = false;
    std::vector<ui::MediaCard> seasons;
    api->GetSeasonsAsync("g1", [&](ui::ApiResult result, std::vector<ui::MediaCard> value) {
      done = result.code == 0;
      seasons = std::move(value);
    });
    Check(done && seasons.size() == 1 && seasons[0].title == "第 1 季", "季列表（标题回退）");
    Check(done && seasons.size() == 1 && seasons[0].type == "Season" &&
              std::fabs(seasons[0].rating - 4.0) < 1e-9,
          "季卡：type=Season + vote_average 映射");
    bool episodesDone = false;
    std::vector<ui::EpisodeItem> episodes;
    api->GetEpisodesAsync("s1", [&](ui::ApiResult result, std::vector<ui::EpisodeItem> value) {
      episodesDone = result.code == 0;
      episodes = std::move(value);
    });
    Check(episodesDone && episodes.size() == 1 && episodes[0].index == 3, "集列表");
  }
  {
    bool done = false;
    std::vector<ui::MediaCard> cards;
    api->SearchAsync("学生", [&](ui::ApiResult result, std::vector<ui::MediaCard> value) {
      done = result.code == 0;
      cards = std::move(value);
    });
    Check(done && cards.size() == 1, "搜索");
    auto const* call = services.http.Find("/v/api/v1/search/list");
    Check(call && call->request.url.find("q=%E5%AD%A6%E7%94%9F") != std::string::npos,
          "搜索 q 用 UTF-8 百分号编码（签名按解码后的值）", call ? call->request.url : "");
  }
  {
    bool done = false;
    std::vector<ui::MediaCard> cards;
    api->GetPlayListAsync([&](ui::ApiResult result, std::vector<ui::MediaCard> value) {
      done = result.code == 0;
      cards = std::move(value);
    });
    Check(done && cards.size() == 1, "继续观看列表");
  }
  {
    bool done = false;
    ui::PlayUrl play;
    ui::PlayInfoRequest request;
    request.itemGuid = "g1";
    request.mediaGuid = "m1";
    request.videoGuid = "v1";
    request.audioGuid = "a1";
    request.subtitleGuid = "sub2";
    api->GetPlayUrlAsync(request, [&](ui::ApiResult result, ui::PlayUrl value) {
      done = result.code == 0;
      play = std::move(value);
    });
    Check(done && play.url == "http://192.168.1.10:45346/v/api/v1/media/range/m1",
          "播放地址 = host + media/range/{media_guid}", play.url);
    Check(play.startMs == 12500, "续播起点 ts(秒) → startMs(毫秒)");
    Check(play.mediaGuid == "m1" && play.videoGuid == "v1" && play.audioGuid == "a1" &&
              play.subtitleGuid == "_no_display_" && play.directLinkAudioIndex == 2 &&
              play.durationSec == 7200,
          "play/info 会话字段（上报用）");
    Check(play.parentGuid == "s1", "play/info parent_guid（选集 tab 判据）");
    Check(play.type == "Episode" && play.skipOpeningSec == 90 && play.skipEndingSec == 45 &&
              play.hasPlayConfig,
          "play/info type + play_config（片头/片尾跳过 + hasPlayConfig）");
    Check(play.itemTitle == "集名" && play.tvTitle == "剧名" && play.episodeNumber == 3 &&
              play.seasonNumber == 2 && play.numberOfSeasons == 4,
          "play/info item 标题字段（播放页两行）");
    bool hasToken = false;
    for (auto const& header : play.headers)
      hasToken = hasToken || (header.first == "Authorization" && header.second == "tok1");
    Check(hasToken, "播放头带 Authorization");
    // 官方 `PlayInfoRequest` 的 5 个 guid 必须原样进 body（详情页的音轨/字幕选择靠它上报，
    // 起播后再在客户端切轨已经晚了）。
    auto const* infoCall = services.http.Find("/v/api/v1/play/info");
    const std::string infoBody = infoCall ? infoCall->request.body : std::string();
    Check(infoBody.find("\"item_guid\":\"g1\"") != std::string::npos &&
              infoBody.find("\"media_guid\":\"m1\"") != std::string::npos &&
              infoBody.find("\"video_guid\":\"v1\"") != std::string::npos &&
              infoBody.find("\"audio_guid\":\"a1\"") != std::string::npos &&
              infoBody.find("\"subtitle_guid\":\"sub2\"") != std::string::npos,
          "play/info body 带 5 个 guid（官方 PlayInfoRequest）", infoBody);
  }
  {
    // 续播夹逼：watched_ts == duration（看完重播）时从 0 起（官方 PlayInfoModel.getStartTimestamp）。
    auto const defaultHandler = services.http.handler;
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/play/info") != std::string::npos)
        return JsonResponse(0, "{\"media_guid\":\"m1\",\"ts\":7200,"
                               "\"item\":{\"duration\":7200,\"watched_ts\":7200}}");
      return JsonResponse(0, "null");
    };
    ui::PlayUrl play;
    ui::PlayInfoRequest request;
    request.itemGuid = "g1";
    api->GetPlayUrlAsync(request, [&](ui::ApiResult, ui::PlayUrl value) {
      play = std::move(value);
    });
    Check(play.startMs == 0 && play.durationSec == 7200 && !play.hasPlayConfig,
          "续播夹逼：watched_ts >= duration 时从 0 起；play_config 缺失时 hasPlayConfig=false");
    // 恢复默认 handler，后面的用例（收藏计数等）仍按原响应走。
    services.http.handler = defaultHandler;
  }
  {
    // 多媒体文件条目：`stream/list` 把每个文件的音轨/字幕都返回，必须按 media_guid 过滤
    // （官方 `MediaStreamInfoModel.subtitleData/audioData`）。素材取自实机：
    // 一集两个文件（TV 放送版 / 限制解除版），各带 2 条字幕、1 条音轨。
    auto const defaultHandler = services.http.handler;
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/stream/list/g2") != std::string::npos)
        return JsonResponse(0, R"({
          "video_streams":[
            {"guid":"vf0","media_guid":"mfile0","codec_name":"h264","resolution_type":"1080p","height":1080,"bps":5000000},
            {"guid":"vf1","media_guid":"mfile1","codec_name":"h264","resolution_type":"1080p","height":1080,"bps":4000000}],
          "audio_streams":[
            {"guid":"af0","media_guid":"mfile0","language":"jpn","is_default":1,"index":1},
            {"guid":"af1","media_guid":"mfile1","language":"jpn","is_default":1,"index":1}],
          "subtitle_streams":[
            {"guid":"sf0a","media_guid":"mfile0","language":"chi","format":"mov_text","is_default":1,"index":2},
            {"guid":"sf1a","media_guid":"mfile1","language":"chi","format":"mov_text","is_default":1,"index":2},
            {"guid":"sf0b","media_guid":"mfile0","language":"chi","format":"mov_text","is_default":0,"index":3,"title":" 1"},
            {"guid":"sf1b","media_guid":"mfile1","language":"chi","format":"mov_text","is_default":0,"index":3,"title":" 1"}],
          "files":[
            {"guid":"mfile0","path":"/v/limitless.mp4","size":100},
            {"guid":"mfile1","path":"/v/tv.mp4","size":200}]})");
      return JsonResponse(0, "null");
    };

    // 不带过滤键：退回首个视频流的 media_guid（官方详情页 `MoviesViewModel.j` 的兜底）。
    ui::MediaStreams fallback;
    api->GetMediaStreamsAsync("g2", [&](ui::ApiResult, ui::MediaStreams value) {
      fallback = std::move(value);
    });
    Check(fallback.subtitleOptions.size() == 2 && fallback.audioOptions.size() == 1,
          "多文件：无过滤键时按首个视频流的 media_guid 过滤",
          std::to_string(fallback.subtitleOptions.size()));
    Check(fallback.mediaGuid == "mfile0" && fallback.filePath == "/v/limitless.mp4",
          "多文件：文件信息取匹配文件（不是盲目 files[0]）");

    // 显式给第二个文件：只留它自己的轨与文件。
    ui::MediaStreams second;
    api->GetMediaStreamsForMediaAsync("g2", "mfile1", [&](ui::ApiResult, ui::MediaStreams value) {
      second = std::move(value);
    });
    Check(second.subtitleOptions.size() == 2 && second.audioOptions.size() == 1 &&
              second.mediaGuid == "mfile1" && second.filePath == "/v/tv.mp4",
          "多文件：按指定 media_guid 过滤（含文件信息）",
          std::to_string(second.subtitleOptions.size()));
    if (second.subtitleOptions.size() == 2)
    {
      Check(second.subtitleOptions[0].guid == "sf1a" && second.subtitleOptions[1].guid == "sf1b" &&
                second.subtitleOptions[0].selected,
            "多文件：字幕保序、默认项是 is_default 那条");
    }

    // 老服务端不给 media_guid：不能把整组流过滤空。
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/stream/list/g3") != std::string::npos)
        return JsonResponse(0, R"({
          "video_streams":[{"guid":"v","codec_name":"hevc","height":2160}],
          "audio_streams":[{"guid":"a","language":"jpn"}],
          "subtitle_streams":[{"guid":"s1","language":"chi"},{"guid":"s2","language":"eng"}],
          "files":[{"guid":"f","path":"/v/one.mp4"}]})");
      return JsonResponse(0, "null");
    };
    ui::MediaStreams legacy;
    api->GetMediaStreamsForMediaAsync("g3", "whatever", [&](ui::ApiResult, ui::MediaStreams value) {
      legacy = std::move(value);
    });
    Check(legacy.subtitleOptions.size() == 2 && legacy.audioOptions.size() == 1 &&
              legacy.videoHeight == 2160,
          "缺 media_guid 的老服务端：不过滤，整组保留");
    services.http.handler = defaultHandler;
  }
  {
    // 播放信息面板的视频/音频列：`stream/list` 的原值字段（官方 `PlayerInfoView.setVideoInfo`）。
    // 官方读 `width` / `avg_frame_rate` / `pix_fmt` / `wrapper`，音频列读**选中轨**的
    // `channels` / `sample_rate` / `bps`（所以规格字段挂在每条 StreamOption 上）。
    auto const defaultHandler = services.http.handler;
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/stream/list/g-info") != std::string::npos)
        return JsonResponse(0, R"json({
          "video_streams":[{"guid":"v0","media_guid":"m0","codec_name":"hevc","height":2160,
            "width":3840,"avg_frame_rate":"24000/1001","pix_fmt":"yuv420p10le",
            "wrapper":"matroska","bit_depth":10,"bps":20000000,
            "color_range_type":"HDR10","resolution_type":"4k"}],
          "audio_streams":[
            {"guid":"a1","media_guid":"m0","codec_name":"truehd","channels":8,
             "sample_rate":"48000","bps":"3500000","index":1,"is_default":1},
            {"guid":"a2","media_guid":"m0","codec_name":"aac","channels":2,
             "sample_rate":"44100","bps":"128000","index":2,"is_default":0}],
          "subtitle_streams":[],
          "files":[{"guid":"m0","path":"/v/x.mkv","size":123456789}]})json");
      return JsonResponse(0, "null");
    };
    ui::MediaStreams info;
    api->GetMediaStreamsForMediaAsync("g-info", std::string(),
                                      [&](ui::ApiResult, ui::MediaStreams value) {
                                        info = std::move(value);
                                      });
    Check(info.videoWidth == 3840 && info.videoHeight == 2160 &&
              info.videoFrameRate == "24000/1001" && info.videoPixFmt == "yuv420p10le" &&
              info.videoWrapper == "matroska" && info.videoBitDepth == 10,
          "播放信息：视频列原值（width/avg_frame_rate/pix_fmt/wrapper/bit_depth）");
    Check(info.audioOptions.size() == 2 && info.audioOptions[0].channels == 8 &&
              info.audioOptions[0].sampleRate == 48000 && info.audioOptions[0].bps == 3500000,
          "播放信息：音频列按每条轨带规格（channels/sample_rate/bps，字符串转 int）");
    // 「查看全部」弹窗（issue #87）：三组全量流按服务端原始顺序保留、不按 media_guid 过滤
    // （官方 `VideoInfoView.dispatchKeyEvent` 直接列 `MediaStreamInfoModel` 的全量数组）。
    Check(info.videoStreams.size() == 1 && info.videoStreams[0].width == 3840 &&
              info.videoStreams[0].height == 2160 && info.videoStreams[0].profile.empty() &&
              info.videoStreams[0].hasBitDepth && info.videoStreams[0].bitDepth == 10 &&
              info.videoStreams[0].hasBps && info.videoStreams[0].bps == 20000000 &&
              !info.videoStreams[0].hasRefs && info.videoStreams[0].pixFmt == "yuv420p10le",
          "查看全部：视频流全量字段（含 hasBps/hasBitDepth/hasRefs 区分缺失）");
    Check(info.audioStreams.size() == 2 && info.audioStreams[0].language.empty() &&
              info.audioStreams[0].sampleRate == "48000" && info.audioStreams[0].bps == "3500000" &&
              info.audioStreams[0].hasChannels && info.audioStreams[0].channels == 8 &&
              info.audioStreams[0].isDefault && !info.audioStreams[1].isDefault &&
              info.audioStreams[1].sampleRate == "44100" && info.audioStreams[1].bps == "128000",
          "查看全部：音频流全量字段（sample_rate/bps 保留原文本，字符串或数字都收）");
    services.http.handler = defaultHandler;
  }
  {
    // 「查看全部」弹窗（issue #87）：全量流不按媒体文件过滤（多文件条目里两个文件的流都列），
    // 字幕的 is_default / forced / is_external 各自映射。
    auto const defaultHandler = services.http.handler;
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/stream/list/g-all") != std::string::npos)
        return JsonResponse(0, R"json({
          "video_streams":[{"guid":"v0","media_guid":"m0","codec_name":"hevc","width":1920,"height":1080},
                           {"guid":"v1","media_guid":"m1","codec_name":"h264","width":1280,"height":720}],
          "audio_streams":[{"guid":"a0","media_guid":"m0","language":"chi","sample_rate":48000,"bps":640000,"is_default":1},
                           {"guid":"a1","media_guid":"m1","language":"jpn","sample_rate":"44100","bps":128000}],
          "subtitle_streams":[
            {"guid":"s0","media_guid":"m0","language":"chi","codec_name":"ass","is_default":1,"forced":1,"is_external":0},
            {"guid":"s1","media_guid":"m1","language":"eng","codec_name":"srt","is_default":0,"forced":0,"is_external":1}],
          "files":[{"guid":"m0","path":"/v/a.mkv","size":1}]})json");
      return JsonResponse(0, "null");
    };
    ui::MediaStreams all;
    api->GetMediaStreamsForMediaAsync("g-all", std::string(),
                                      [&](ui::ApiResult, ui::MediaStreams value) {
                                        all = std::move(value);
                                      });
    Check(all.videoStreams.size() == 2 && all.audioStreams.size() == 2 &&
              all.subtitleStreams.size() == 2 && all.audioOptions.size() == 1 &&
              all.subtitleOptions.size() == 1,
          "查看全部：全量流不按 media_guid 过滤（2/2/2），过滤后的下拉仍按单文件（1/1）");
    if (all.subtitleStreams.size() == 2)
    {
      Check(all.subtitleStreams[0].language == "chi" && all.subtitleStreams[0].codecName == "ass" &&
                all.subtitleStreams[0].isDefault && all.subtitleStreams[0].isForced &&
                !all.subtitleStreams[0].isExternal && all.subtitleStreams[1].isExternal &&
                !all.subtitleStreams[1].isDefault && !all.subtitleStreams[1].isForced,
            "查看全部：字幕 default/forced/external 三位各自映射");
    }
    if (all.audioStreams.size() == 2)
    {
      Check(all.audioStreams[0].sampleRate == "48000" && all.audioStreams[0].bps == "640000" &&
                all.audioStreams[1].language == "jpn",
            "查看全部：sample_rate/bps 数字字段也转成文本（48000 / 640000）");
    }
    services.http.handler = defaultHandler;
  }
  {
    // 音轨 `title` 必须映射：实测 8 条音轨的 language 全是 chi，
    // `[国语] DTS环绕声` / `[日语] 标准音效` 只能靠 title 区分。官方播放页
    // `CS.java:390-407` 的右侧说明是 codec + channelLayout + title；
    // 丢了 title，8 行会全部渲染成「中文」。
    auto const defaultHandler = services.http.handler;
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/stream/list/g-title") != std::string::npos)
        return JsonResponse(0, R"json({
          "video_streams":[{"guid":"v0","media_guid":"m0","codec_name":"hevc","height":1080}],
          "audio_streams":[
            {"guid":"a1","media_guid":"m0","language":"chi","title":"[国语] DTS环绕声","codec_name":"dts","channel_layout":"5.1(side)","index":1,"is_default":1},
            {"guid":"a2","media_guid":"m0","language":"chi","title":"[日语] 标准音效","codec_name":"aac","channel_layout":"stereo","index":5,"is_default":0}],
          "subtitle_streams":[],
          "files":[{"guid":"m0","path":"/v/x.mkv","size":1}]})json");
      return JsonResponse(0, "null");
    };
    ui::MediaStreams streams;
    api->GetMediaStreamsForMediaAsync("g-title", std::string(),
                                      [&](ui::ApiResult, ui::MediaStreams value) {
                                        streams = std::move(value);
                                      });
    Check(streams.audioOptions.size() == 2, "音轨 title：两条轨");
    if (streams.audioOptions.size() == 2)
    {
      Check(streams.audioOptions[0].title == "[国语] DTS环绕声" &&
                streams.audioOptions[1].title == "[日语] 标准音效",
            "音轨 title：服务端 title 已映射（同 language 多条轨靠它区分）");
      Check(streams.audioOptions[0].languageName == "chi" &&
                streams.audioOptions[1].languageName == "chi",
            "音轨 title：language 仍是原始码（行标题用 languageName，不吃 title）");
    }
    services.http.handler = defaultHandler;
  }
  {
    // 进度上报：body 是官方 PlayingRecordParams 的子集，且绝不带 watched
    // （写 0 会把已看状态清掉，见 FnApiClient.PlayRecordAsync 的注释）。
    ui::PlayRecordReport report;
    report.itemGuid = "g1";
    report.ts = 125;
    report.mediaGuid = "m1";
    report.playLink = "/v/api/v1/media/range/m1";
    report.resolution = "1080";
    report.bitrate = 5998061;
    report.subtitleGuid = "_no_display_";
    bool done = false;
    api->ReportPlayRecordAsync(report, [&done](ui::ApiResult result) {
      done = result.transportOk && result.code == 0;
    });
    auto const* call = services.http.Find("/v/api/v1/play/record");
    Check(done && call != nullptr, "进度上报走 POST play/record");
    if (call)
    {
      Check(call->request.method == "POST", "进度上报是 POST");
      const std::string& body = call->request.body;
      Check(body.find("\"item_guid\":\"g1\"") != std::string::npos &&
                body.find("\"ts\":125") != std::string::npos &&
                body.find("\"media_guid\":\"m1\"") != std::string::npos &&
                body.find("\"play_link\":\"/v/api/v1/media/range/m1\"") != std::string::npos &&
                body.find("\"resolution\":\"1080\"") != std::string::npos &&
                body.find("\"bitrate\":5998061") != std::string::npos,
            "进度上报字段", body);
      Check(body.find("watched") == std::string::npos, "进度上报不带 watched（不覆盖已看）");
      Check(body.find("direct_link_audio_index") == std::string::npos,
            "directLinkAudioIndex<0 时不带该字段");
    }
  }
  {
    // issue #86：POST play/setConfigByItem，body 字段照官方 PlayConfig（guid 原名、skip_* snake_case）。
    ui::PlayConfig config;
    config.guid = "s1";
    config.skipOpeningSec = 90;
    config.skipEndingSec = 45;
    bool done = false;
    api->SetPlayConfigAsync(config, [&done](ui::ApiResult result) {
      done = result.transportOk && result.code == 0;
    });
    auto const* call = services.http.Find("/v/api/v1/play/setConfigByItem");
    Check(done && call != nullptr, "片头片尾保存走 POST play/setConfigByItem");
    if (call)
    {
      Check(call->request.method == "POST", "setConfigByItem 是 POST");
      const std::string& body = call->request.body;
      Check(body == "{\"guid\":\"s1\",\"skip_opening\":90,\"skip_ending\":45}",
            "setConfigByItem body（guid/skip_opening/skip_ending）", body);
    }
  }
  {
    // 心跳撞上过期 token：报告 authExpired，但不能触发「回登录屏」（抑制 authFailed）。
    // 服务端用 handler 按 Authorization 回 -2（与 user/info 的过期判定同一规则）。
    const int before = authFailedCount.load();
    auto const defaultHandler = services.http.handler;
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (ExtractHeader(request, "Authorization").find("expired") != std::string::npos)
        return JsonResponse(-2, "null", "Auth Failed");
      return JsonResponse(0, "true");
    };
    session->Set("192.168.1.10:45346", "alice", "tok-expired");
    ui::PlayRecordReport report;
    report.itemGuid = "g1";
    report.ts = 60;
    bool sawExpired = false;
    api->ReportPlayRecordAsync(report, [&sawExpired](ui::ApiResult result) {
      sawExpired = result.authExpired;
    });
    Check(sawExpired, "progress 上报：code=-2 仍回调 authExpired");
    Check(authFailedCount.load() == before, "progress 上报不触发回登录屏");
    services.http.handler = defaultHandler;
    // 恢复会话 token（NotifyTokenIfChanged 会复位失效标记），后续用例继续按 tok1 走。
    session->Set("192.168.1.10:45346", "alice", "tok1");
    api->GetUserInfoAsync([](ui::ApiResult, ui::UserInfo) {});
  }
  {
    bool done = false;
    api->GetFavoriteSumAsync([&](ui::ApiResult result, int count) {
      done = result.code == 0 && count == 3;
    });
    Check(done, "收藏计数（totalCount 缺失时求和）");
    bool userDone = false;
    ui::UserInfo user;
    api->GetUserInfoAsync([&](ui::ApiResult result, ui::UserInfo value) {
      userDone = result.code == 0;
      user = value;
    });
    Check(userDone && user.username == "alice" && user.admin, "账号信息");
    Check(user.lan == "zh-CN" && user.hasAudioLan && user.audioLan.empty(),
          "账号信息：lan 与 audio_lan（空串非 null）");
    Check(authFailedCount.load() == 0, "账号信息请求未触发 authFailed");

    // issue #63：POST user/info 两套 body；GET server/info 解析 supported_languages。
    {
      const size_t before = services.http.calls.size();
      bool subDone = false;
      ui::UserLanguageUpdate sub;
      sub.audio = false;
      sub.value = "en";
      api->UpdateUserLanguageAsync(sub, [&](ui::ApiResult result) {
        subDone = result.transportOk && result.code == 0;
      });
      Check(subDone && services.http.calls.size() == before + 1,
            "POST user/info 字幕偏好已发出");
      auto const* subCall = services.http.Find("/v/api/v1/user/info");
      if (subCall)
      {
        Check(subCall->request.method == "POST", "字幕偏好走 POST");
        Check(subCall->request.body == "{\"lan\":\"en\"}", "字幕 body 只有 lan",
              subCall->request.body);
        Check(ExtractHeader(subCall->request, "Content-Type").find("application/json") !=
                  std::string::npos,
              "POST 带 Content-Type: application/json");
        Check(ExtractHeader(subCall->request, "Authorization") == "tok1", "POST 带 token");
      }
      bool audioDone = false;
      ui::UserLanguageUpdate audio;
      audio.audio = true;
      audio.value = "ja-JP";
      audio.cachedLan = "zh-CN";
      api->UpdateUserLanguageAsync(audio, [&](ui::ApiResult result) {
        audioDone = result.transportOk && result.code == 0;
      });
      Check(audioDone, "POST user/info 音频偏好回调成功");
      auto const* audioCall = services.http.Find("/v/api/v1/user/info");
      if (audioCall)
        Check(audioCall->request.body == "{\"audio_lan\":\"ja-JP\",\"lan\":\"zh-CN\"}",
              "音频 body 含 audio_lan + 缓存 lan", audioCall->request.body);
      // 缓存 lan 为空时照样发空串（官方 DS.java 的兜底）。
      audio.cachedLan.clear();
      api->UpdateUserLanguageAsync(audio, [&](ui::ApiResult) {});
      if (auto const* emptyLanCall = services.http.Find("/v/api/v1/user/info"))
        Check(emptyLanCall->request.body == "{\"audio_lan\":\"ja-JP\",\"lan\":\"\"}",
              "音频 body：缓存 lan 为空发空串", emptyLanCall->request.body);

      bool serverDone = false;
      ui::ServerInfo server;
      api->GetServerInfoAsync([&](ui::ApiResult result, ui::ServerInfo value) {
        serverDone = result.transportOk && result.code == 0;
        server = std::move(value);
      });
      Check(serverDone && server.name == "fnOS" && server.guid == "srv-1" &&
                server.hasSupportedLanguages && server.supportedLanguages.size() == 2 &&
                server.supportedLanguages[0] == "zh-CN" && server.supportedLanguages[1] == "en",
            "GET server/info 解析 supported_languages");

      // audio_lan 为 null / 缺失 → hasAudioLan=false（隐藏音频组），与空串区分开。
      const auto savedHandler = services.http.handler;
      services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
        if (request.url.find("/v/api/v1/user/info") != std::string::npos)
          return JsonResponse(0, "{\"username\":\"alice\",\"lan\":\"zh-CN\",\"audio_lan\":null}");
        if (request.url.find("/v/api/v1/server/info") != std::string::npos)
          return JsonResponse(0, "{\"name\":\"fnOS\"}");
        return JsonResponse(0, "null");
      };
      ui::UserInfo nullAudio;
      bool nullDone = false;
      api->GetUserInfoAsync([&](ui::ApiResult result, ui::UserInfo value) {
        nullDone = result.code == 0;
        nullAudio = value;
      });
      Check(nullDone && nullAudio.lan == "zh-CN" && !nullAudio.hasAudioLan,
            "GET user/info：audio_lan=null → hasAudioLan=false");
      ui::ServerInfo noSupported;
      api->GetServerInfoAsync([&](ui::ApiResult result, ui::ServerInfo value) {
        noSupported = value;
      });
      Check(!noSupported.hasSupportedLanguages && noSupported.supportedLanguages.empty(),
            "GET server/info：缺 supported_languages → hasSupportedLanguages=false");

      // POST 失败（传输层）与业务错误码：仍回调给调用方决定 toast/回显。
      services.http.handler = [](ui::HttpRequest const&) -> ui::HttpResponse {
        ui::HttpResponse response;
        response.transportOk = false;
        response.error = "connection refused";
        return response;
      };
      ui::ApiResult failedUpdate;
      bool updateDone = false;
      ui::UserLanguageUpdate failUpdate;
      api->UpdateUserLanguageAsync(failUpdate, [&](ui::ApiResult result) {
        updateDone = true;
        failedUpdate = result;
      });
      Check(updateDone && !failedUpdate.transportOk && failedUpdate.code != 0,
            "POST user/info 传输失败仍回调且非成功");
      services.http.handler = savedHandler;
      session->Set("192.168.1.10:45346", "alice", "tok1");
    }
    bool actorDone = false;
    std::vector<ui::PersonInfo> persons;
    api->GetActorListAsync("g1", [&](ui::ApiResult result, std::vector<ui::PersonInfo> value) {
      actorDone = result.code == 0;
      persons = std::move(value);
    });
    Check(actorDone && persons.size() == 1 && persons[0].name == "演员" &&
              persons[0].avatarUrl.find("/sys/img/a.webp?w=400") != std::string::npos,
          "演职员列表");
  }

  // issue #62：user/getData 与 user/setData（账号级列表偏好）。
  {
    auto const savedHandler = services.http.handler;
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/user/getData") != std::string::npos)
        return JsonResponse(0,
                            "{\"key\":\"mdb:list:setting\",\"mdb_guid\":\"lib1\","
                            "\"value\":\"{\\\"sort_type\\\":\\\"ASC\\\",\\\"sort_field\\\":\\\"sort_title\\\",\\\"view_type\\\":\\\"list\\\"}\"}");
      if (request.url.find("/v/api/v1/user/setData") != std::string::npos)
        return JsonResponse(0, "{\"key\":\"x\",\"mdb_guid\":\"\",\"value\":\"{}\"}");
      return JsonResponse(0, "null");
    };
    bool getDone = false;
    ui::AccountSetting got;
    api->GetAccountSettingAsync("mdb:list:setting", "lib1",
                                [&](ui::ApiResult result, ui::AccountSetting value) {
                                  getDone = result.transportOk && result.code == 0;
                                  got = std::move(value);
                                });
    Check(getDone && got.hasValue && got.key == "mdb:list:setting" && got.mdbGuid == "lib1",
          "getData：回包解析 key/mdb_guid/hasValue");
    auto const* getCall = services.http.Find("/v/api/v1/user/getData");
    if (getCall)
    {
      Check(getCall->request.method == "POST", "getData 走 POST");
      Check(getCall->request.body.find("\"key\":\"mdb:list:setting\"") != std::string::npos &&
                getCall->request.body.find("\"mdb_guid\":\"lib1\"") != std::string::npos &&
                getCall->request.body.find("\"value\":null") != std::string::npos,
            "getData body：key/mdb_guid/value=null", getCall->request.body);
    }
    using namespace ui::services::accountsettings;
    const auto decoded = ParseListPreference(got.value);
    Check(decoded.hasValue && decoded.sortType == "ASC" && decoded.sortField == "sort_title" &&
              decoded.viewType == "list",
          "getData：value 的 JSON-in-string 解出排序/版式");

    // code=-6 Not Found → hasValue=false、code=-6 交回调用方。
    services.http.handler = [](ui::HttpRequest const&) -> ui::HttpResponse {
      return JsonResponse(-6, "null", "Not Found");
    };
    bool notFoundDone = false;
    ui::AccountSetting missing;
    api->GetAccountSettingAsync("list:card:setting", "",
                                [&](ui::ApiResult result, ui::AccountSetting value) {
                                  notFoundDone = result.code == -6;
                                  missing = std::move(value);
                                });
    Check(notFoundDone && !missing.hasValue, "getData：code=-6 Not Found → hasValue=false");

    // setData body：key/mdb_guid/value（value 是整条 JSON 字符串，必须转义进 JSON 串）。
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      return JsonResponse(0, "{\"key\":\"x\",\"mdb_guid\":\"\",\"value\":\"{}\"}");
    };
    bool setDone = false;
    ui::AccountSetting setting;
    setting.key = "mdb:list:setting";
    setting.mdbGuid = "lib1";
    ListPreference pref;
    pref.sortType = "DESC";
    pref.sortField = "vote_average";
    pref.viewType = "horizontal_poster";
    pref.hasValue = true;
    setting.value = SerializeListPreference(pref);
    api->SetAccountSettingAsync(setting, [&](ui::ApiResult result) {
      setDone = result.transportOk && result.code == 0;
    });
    Check(setDone, "setData：code=0 回调成功");
    auto const* setCall = services.http.Find("/v/api/v1/user/setData");
    if (setCall)
    {
      Check(setCall->request.method == "POST", "setData 走 POST");
      Check(setCall->request.body.find("\"key\":\"mdb:list:setting\"") != std::string::npos &&
                setCall->request.body.find("\"mdb_guid\":\"lib1\"") != std::string::npos,
            "setData body：key/mdb_guid", setCall->request.body);
      // value 是字符串字段，内部的引号必须是转义的（不能是裸的 "sort_type":"DESC"）。
      Check(setCall->request.body.find("\\\"sort_type\\\"") != std::string::npos,
            "setData body：value 为 JSON 字符串（内部引号已转义）", setCall->request.body);
    }

    // 合并写：按旧串只改一个字段，其余保留。
    {
      std::string oldValue =
          "{\"sort_type\":\"DESC\",\"sort_field\":\"vote_average\",\"view_type\":\"list\"}";
      auto merged = MergeListField(oldValue, "sort_type", "ASC");
      Check(merged.sortType == "ASC" && merged.sortField == "vote_average" &&
                merged.viewType == "list",
            "合并写：只改 sort_type，sort_field/view_type 保留");
      auto formatted = ParseListPreference(SerializeListPreference(merged));
      Check(formatted.sortType == "ASC" && formatted.sortField == "vote_average" &&
                formatted.viewType == "list",
            "合并写：序列化后回读一致");
      auto card = MergeCardField("{\"score\":false,\"watched\":true,\"resolution\":true}",
                                 "resolution", false);
      Check(!card.score && card.watched && !card.resolution, "卡片样式合并写：只改 resolution");
      auto cardDefault = ParseCardStyle("");
      Check(cardDefault.score && cardDefault.watched && cardDefault.resolution &&
                !cardDefault.hasValue,
            "卡片样式：空串非法 JSON → 默认全开（hasValue=false）");
      Check(ParseListPreference("{\"sort_type\":\"asc\"}").sortType == "ASC",
            "sort_type 归一化：小写 asc 也认");
      Check(ParseListPreference("{}", true).sortType == "ASC" &&
                ParseListPreference("{}", true).sortField == "sort_title",
            "目录默认：ASC / sort_title");
      Check(ParseListPreference("{}").sortType == "DESC" &&
                ParseListPreference("{}").sortField == "create_time",
            "库根默认：DESC / create_time");
      Check(FavoriteKey("") == "favorite:list:setting:all" &&
                FavoriteKey("Movie") == "favorite:list:setting:movie" &&
                FavoriteKey("LiveChannel") == "favorite:list:setting:livechannel",
            "收藏 key：favorite:list:setting:<小写 type / all>");
    }
    services.http.handler = savedHandler;
  }

  // token 失效：每个登录周期只处理一次；token 变化后复位。
  authFailedCount = 0;
  session->Set("192.168.1.10:45346", "alice", "tok-expired");
  for (int i = 0; i < 2; ++i)
  {
    bool done = false;
    api->GetUserInfoAsync([&](ui::ApiResult result, ui::UserInfo) {
      done = true;
      Check(result.authExpired, "code=-2 → ApiResult::authExpired");
    });
    Check(done, "token 失效请求仍回调");
  }
  Check(authFailedCount.load() == 1, "同一登录周期 AuthFailed 只触发一次",
        std::to_string(authFailedCount.load()));
  session->Set("192.168.1.10:45346", "alice", "tok-expired-2");
  {
    api->GetUserInfoAsync([&](ui::ApiResult, ui::UserInfo) {});
  }
  Check(authFailedCount.load() == 2, "新登录周期复位后可再触发一次",
        std::to_string(authFailedCount.load()));

  // ---- t109：分辨率切换（play/quality + play/play）----
  session->Set("192.168.1.10:45346", "alice", "tok1");
  {
    auto handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/play/quality") != std::string::npos)
        return JsonResponse(0,
                            "[{\"resolution\":\"2160\",\"bitrate\":15000000,"
                            "\"progressive\":true,\"is_m3u8\":false},"
                            "{\"resolution\":\"1080\",\"bitrate\":5998061,"
                            "\"progressive\":true,\"is_m3u8\":false},"
                            "{\"resolution\":\"\",\"bitrate\":400000}]");
      if (request.url.find("/v/api/v1/play/play") != std::string::npos)
        return JsonResponse(0, "{\"play_link\":\"/v/media/hash/preset.m3u8\",\"media_guid\":\"m1\"}");
      return JsonResponse(0, "null");
    };
    const auto defaultHandler = services.http.handler;
    services.http.handler = handler;

    bool qualitiesDone = false;
    std::vector<ui::PlayQuality> qualities;
    api->GetPlayQualitiesAsync("m1", [&](ui::ApiResult result, std::vector<ui::PlayQuality> value) {
      qualitiesDone = result.code == 0;
      qualities = std::move(value);
    });
    Check(qualitiesDone && qualities.size() == 2, "play/quality：空 resolution 的档位被丢弃");
    if (qualities.size() == 2)
    {
      Check(qualities[0].resolution == "2160" && qualities[0].bitrate == 15000000 &&
                qualities[0].progressive && !qualities[0].isM3u8,
            "play/quality：2160/15M/progressive");
      Check(qualities[1].resolution == "1080" && qualities[1].bitrate == 5998061,
            "play/quality：1080/5998061");
    }
    auto const* qualityCall = services.http.Find("/v/api/v1/play/quality");
    Check(qualityCall && qualityCall->request.method == "POST" &&
              qualityCall->request.body.find("\"media_guid\":\"m1\"") != std::string::npos,
          "play/quality：body 用 media_guid（不是 item guid）");

    bool streamDone = false;
    ui::PlayStream stream;
    api->GetPlayStreamAsync("m1", "v1", "a1", "_no_display_", "1080", 5998061, 125000,
                            [&](ui::ApiResult result, ui::PlayStream value) {
                              streamDone = result.code == 0;
                              stream = std::move(value);
                            });
    Check(streamDone && stream.url == "http://192.168.1.10:45346/v/media/hash/preset.m3u8" &&
              stream.playLink == "/v/media/hash/preset.m3u8",
          "play/play：play_link 相对路径拼 base", stream.url);
    auto const* playCall = services.http.Find("/v/api/v1/play/play");
    if (playCall)
    {
      const std::string& body = playCall->request.body;
      Check(body.find("\"resolution\":\"1080\"") != std::string::npos &&
                body.find("\"bitrate\":5998061") != std::string::npos &&
                body.find("\"start_timestamp\":125") != std::string::npos &&
                body.find("\"video_guid\":\"v1\"") != std::string::npos &&
                body.find("\"audio_guid\":\"a1\"") != std::string::npos &&
                body.find("\"subtitle_guid\":\"_no_display_\"") != std::string::npos,
            "play/play：resolution/bitrate/start_timestamp(秒)/轨道 guid", body);
      Check(body.find("video_encoder") == std::string::npos,
            "issue #104：8 参重载不带 video_encoder（默认自动）", body);
    }

    // issue #104：9 参重载带 `video_encoder`（服务端只认蛇形；`hevc` / `h264` 合法）。
    {
      const size_t before = services.http.calls.size();
      bool encDone = false;
      ui::PlayStream encStream;
      api->GetPlayStreamAsync(
          "m1", "v1", "a1", "_no_display_", "1080", 5998061, 125000, "hevc",
          [&](ui::ApiResult result, ui::PlayStream value) {
            encDone = result.code == 0;
            encStream = std::move(value);
          });
      Check(encDone && encStream.playLink == "/v/media/hash/preset.m3u8",
            "issue #104：带 video_encoder=hevc 的 play/play 成功");
      bool foundBody = false;
      for (size_t i = before; i < services.http.calls.size(); ++i)
      {
        auto const& call = services.http.calls[i];
        if (call.request.url.find("/v/api/v1/play/play") == std::string::npos) continue;
        foundBody = true;
        Check(call.request.body.find("\"video_encoder\":\"hevc\"") != std::string::npos,
              "issue #104：9 参重载 body 带蛇形 video_encoder=hevc", call.request.body);
        Check(call.request.body.find("videoEncoder") == std::string::npos,
              "issue #104：不带驼峰 videoEncoder（服务端忽略）", call.request.body);
      }
      Check(foundBody, "issue #104：9 参重载确实发了 play/play");
      // 空 encoder 与 8 参等价：不写字段。
      api->GetPlayStreamAsync("m1", "v1", "a1", "_no_display_", "1080", 5998061, 125000,
                              std::string(), [&](ui::ApiResult, ui::PlayStream) {});
      auto const* lastPlay = &services.http.calls.back();
      Check(lastPlay->request.body.find("video_encoder") == std::string::npos,
            "issue #104：9 参重载空 encoder 不写 video_encoder", lastPlay->request.body);
    }

    // 原画：不发 play/play，直接回直连地址（官方 `PlayPlayModel.originalLink()`）。
    const size_t playCallsBefore = services.http.calls.size();
    bool originalDone = false;
    ui::PlayStream original;
    api->GetPlayStreamAsync("m1", "v1", "a1", "_no_display_", std::string(), 0, 125000,
                            [&](ui::ApiResult result, ui::PlayStream value) {
                              originalDone = result.code == 0;
                              original = std::move(value);
                            });
    size_t playCalls = 0;
    for (size_t i = playCallsBefore; i < services.http.calls.size(); ++i)
      if (services.http.calls[i].request.url.find("/v/api/v1/play/play") != std::string::npos)
        ++playCalls;
    Check(originalDone &&
              original.url == "http://192.168.1.10:45346/v/api/v1/media/range/m1" &&
              playCalls == 0,
          "原画：不发 play/play，回 media/range", original.url);

    // -7015：STRM 无转码权限（官方 `TRIM_ERROR_STRM_NO_PERMISSION`）。
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/play/play") != std::string::npos)
        return JsonResponse(-7015, "null", "no permission");
      return JsonResponse(0, "null");
    };
    bool deniedDone = false;
    ui::PlayStream denied;
    api->GetPlayStreamAsync("m1", "v1", "a1", "_no_display_", "720", 3000000, 0,
                            [&](ui::ApiResult, ui::PlayStream value) {
                              deniedDone = true;
                              denied = std::move(value);
                            });
    Check(deniedDone && denied.noStrmPermission, "play/play：-7015 → noStrmPermission");
    services.http.handler = defaultHandler;
  }

  // ---- issue #95/#96：/v/api/v1/stream（云盘信息 / 直连档位 / 播放 header）----
  {
    const auto defaultHandler = services.http.handler;
    const std::string strmReply =
        "{\"file_stream\":{\"guid\":\"m-strm\"},"
        "\"video_stream\":{\"width\":0,\"height\":0,\"codec_name\":\"\"},"
        "\"cloud_storage_info\":{\"dav_username\":\"\",\"valid\":true,\"disabled\":false,"
        "\"cloud_storage_type\":9001,\"cloud_nick_name\":\"strm文件\",\"is_vip\":false},"
        "\"header\":{\"User-Agent\":[\"trim_player\"]},"
        "\"direct_link_qualities\":[{\"bitrate\":0,\"resolution\":\"原画\","
        "\"progressive\":false,\"url\":\"https://example.invalid/direct/strm.mkv?sign=abc\","
        "\"is_m3u8\":false}]}";
    const std::string normalReply =
        "{\"file_stream\":{\"guid\":\"m-normal\"},"
        "\"video_stream\":{\"width\":1920,\"height\":1080,\"codec_name\":\"hevc\"},"
        "\"audio_streams\":[],\"subtitle_streams\":[],\"qualities\":[],"
        "\"cloud_storage_info\":null}";
    services.http.handler = [strmReply, normalReply](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/stream") != std::string::npos &&
          request.url.find("/v/api/v1/stream/list") == std::string::npos)
      {
        if (request.body.find("m-strm") != std::string::npos) return JsonResponse(0, strmReply);
        if (request.body.find("m-401") != std::string::npos) return JsonResponse(-7015, "null", "no permission");
        if (request.body.find("m-multi") != std::string::npos)
          return JsonResponse(0,
                              "{\"cloud_storage_info\":{\"cloud_storage_type\":4,"
                              "\"cloud_nick_name\":\"夸克网盘\",\"is_vip\":true},"
                              "\"header\":{\"User-Agent\":[\"A\",\"B\"],\"Referer\":\"https://example.invalid/r\"},"
                              "\"direct_link_qualities\":[{\"resolution\":\"原画\",\"bitrate\":0,"
                              "\"url\":\"https://example.invalid/q1.mkv\"},"
                              "{\"resolution\":\"1080\",\"bitrate\":4000000,\"progressive\":true,"
                              "\"is_m3u8\":true,\"url\":\"https://example.invalid/q2.m3u8\"}]}");
        return JsonResponse(0, normalReply);
      }
      return JsonResponse(0, "null");
    };

    bool done = false;
    ui::PlayStreamInfo strm;
    api->GetPlayStreamInfoAsync("m-strm", [&](ui::ApiResult result, ui::PlayStreamInfo value) {
      done = result.code == 0;
      strm = std::move(value);
    });
    Check(done && strm.cloud.present && strm.cloud.isStrm() && strm.cloud.cloudStorageType == 9001 &&
              strm.cloud.cloudNickName == "strm文件" && strm.cloud.valid && !strm.cloud.disabled &&
              !strm.cloud.isVip,
          "stream：STRM 回包 → cloud_storage_info（类型 9001 / 昵称 / valid）");
    Check(strm.directLinkQualities.size() == 1 &&
              strm.directLinkQualities[0].resolution == "原画" &&
              strm.directLinkQualities[0].url == "https://example.invalid/direct/strm.mkv?sign=abc" &&
              !strm.directLinkQualities[0].isM3u8,
          "stream：direct_link_qualities 原画档（外链 + 字段）");
    Check(strm.headers.size() == 1 && strm.headers[0].first == "User-Agent" &&
              strm.headers[0].second == "trim_player",
          "stream：header 数组值拼成 User-Agent: trim_player");
    auto const* call = services.http.Find("/v/api/v1/stream");
    const std::string streamBody = call ? call->request.body : std::string();
    const size_t ipPos = streamBody.find("\"ip\":\"");
    Check(call && call->request.method == "POST" &&
              streamBody.find("\"media_guid\":\"m-strm\"") != std::string::npos &&
              streamBody.find("\"level\":1") != std::string::npos &&
              streamBody.find("\"User-Agent\":[\"trim_player\"]") != std::string::npos &&
              ipPos != std::string::npos && ipPos + 6 < streamBody.size() &&
              streamBody[ipPos + 6] != '"',
          "stream：body 带 media_guid / ip(device id) / 固定 UA / level=1", streamBody);

    bool normalDone = false;
    ui::PlayStreamInfo normal;
    api->GetPlayStreamInfoAsync("m-normal", [&](ui::ApiResult result, ui::PlayStreamInfo value) {
      normalDone = result.code == 0;
      normal = std::move(value);
    });
    Check(normalDone && !normal.cloud.present && !normal.cloud.isStrm() &&
              normal.directLinkQualities.empty() && normal.headers.empty(),
          "stream：普通媒体 cloud=null → 无云盘、无直连档位");

    bool multiDone = false;
    ui::PlayStreamInfo multi;
    api->GetPlayStreamInfoAsync("m-multi", [&](ui::ApiResult result, ui::PlayStreamInfo value) {
      multiDone = result.code == 0;
      multi = std::move(value);
    });
    Check(multiDone && multi.cloud.present && multi.cloud.cloudStorageType == 4 &&
              !multi.cloud.isStrm() && multi.cloud.isVip &&
              multi.directLinkQualities.size() == 2 &&
              multi.directLinkQualities[1].isM3u8 && multi.directLinkQualities[1].progressive &&
              multi.headers.size() == 2 && multi.headers[0].second == "A B" &&
              multi.headers[1].first == "Referer",
          "stream：多值 header 用空格拼、非 STRM 云盘档位原样返回");

    bool failedDone = false;
    ui::ApiResult failedResult;
    api->GetPlayStreamInfoAsync("m-401", [&](ui::ApiResult result, ui::PlayStreamInfo value) {
      failedDone = result.code == -7015;
      failedResult = result;
      (void)value;
    });
    Check(failedDone && failedResult.code == -7015, "stream：-7015 错误码透传给调用方");
    services.http.handler = defaultHandler;
  }
  {
    // 切音轨：`/v/api/v1/media/p` + `media.resetAudio`。
    // 官方 `ResetAudioReqParams`：audioEncoder 恒空串（字段必须在）、audioIndex、
    // startTimestamp 单位是秒、playLink 原样、req 常量。
    auto const defaultHandler = services.http.handler;
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/media/p") != std::string::npos)
        return JsonResponse(0, "{\"result\":\"succ\",\"updateM3U8\":true}");
      return JsonResponse(0, "null");
    };
    bool resetDone = false;
    ui::SubtitleResetResult reset;
    api->ResetAudioAsync("/v/media/hash/preset.m3u8", 125900, 3,
                         [&](ui::ApiResult result, ui::SubtitleResetResult value) {
                           resetDone = result.code == 0;
                           reset = value;
                         });
    Check(resetDone && reset.ok && reset.updateM3u8, "resetAudio：result=succ / updateM3U8");
    auto const* resetCall = services.http.Find("/v/api/v1/media/p");
    if (resetCall)
    {
      const std::string& body = resetCall->request.body;
      Check(body.find("\"audioEncoder\":\"\"") != std::string::npos &&
                body.find("\"audioIndex\":3") != std::string::npos &&
                body.find("\"startTimestamp\":125") != std::string::npos &&
                body.find("\"playLink\":\"/v/media/hash/preset.m3u8\"") != std::string::npos &&
                body.find("\"req\":\"media.resetAudio\"") != std::string::npos,
            "resetAudio：body 五字段（encoder 空串 / index / 秒 / playLink / req）", body);
    }
    // playLink 为空 = 不是转码会话：不发请求，直接失败（调用方应走客户端切轨）。
    const size_t callsBefore = services.http.calls.size();
    bool emptyFail = false;
    api->ResetAudioAsync(std::string(), 1000, 0, [&](ui::ApiResult result, ui::SubtitleResetResult) {
      emptyFail = !result.transportOk || result.code != 0;
    });
    Check(emptyFail && services.http.calls.size() == callsBefore,
          "resetAudio：playLink 为空不发请求");
    services.http.handler = defaultHandler;
  }
  {
    // 转码统计（播放信息面板列 B）：`/v/api/v1/media/p` + `media.transcodeStatis`。
    // body 只有 playLink（相对路径原样）与 req；回包 8 个字段 + video/audio 子对象。
    auto const defaultHandler = services.http.handler;
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/media/p") != std::string::npos)
        return JsonResponse(
            0,
            "{\"result\":\"succ\",\"reqid\":\"r-1\",\"resolution\":\"1920x1080\","
            "\"bitrate\":3590000,\"transcoded\":true,\"transcodingReason\":[1,3],"
            "\"video\":{\"encoder\":\"hevc\",\"dynamicRange\":\"SDR\","
            "\"transcodingRate\":\"359 fps\",\"selectedGpu\":\"1\",\"droppedFrames\":2,"
            "\"corruptedFrames\":0,\"decodeMethod\":1,\"encodeMethod\":2},"
            "\"audio\":{\"encoder\":\"aac\",\"channels\":2}}");
      return JsonResponse(0, "null");
    };
    bool statsDone = false;
    ui::TranscodeStatis stats;
    api->TranscodeStatisAsync("/v/media/hash/preset.m3u8",
                              [&](ui::ApiResult result, ui::TranscodeStatis value) {
                                statsDone = result.code == 0;
                                stats = std::move(value);
                              });
    Check(statsDone && stats.result == "succ" && stats.transcoded &&
              stats.resolution == "1920x1080" && stats.bitrate == 3590000 &&
              stats.transcodingReason.size() == 2 && stats.transcodingReason[1] == 3,
          "transcodeStatis：顶层字段（result/transcoded/resolution/bitrate/reason[]）");
    Check(stats.video.encoder == "hevc" && stats.video.dynamicRange == "SDR" &&
              stats.video.transcodingRate == "359 fps" && stats.video.selectedGpu == "1" &&
              stats.video.droppedFrames == 2 && stats.video.corruptedFrames == 0 &&
              stats.video.decodeMethod == 1 && stats.video.encodeMethod == 2 &&
              stats.audio.encoder == "aac" && stats.audio.channels == 2,
          "transcodeStatis：video/audio 子对象 10 个字段");
    auto const* statsCall = services.http.Find("/v/api/v1/media/p");
    if (statsCall)
    {
      const std::string& body = statsCall->request.body;
      Check(body.find("\"playLink\":\"/v/media/hash/preset.m3u8\"") != std::string::npos &&
                body.find("\"req\":\"media.transcodeStatis\"") != std::string::npos,
            "transcodeStatis：body 两字段（playLink 原样 / req）", body);
    }
    // 服务端缺字段时按 -1 / 空串透出，由屏决定显示「-」还是隐藏（不在这里兜 0）。
    services.http.handler = [](ui::HttpRequest const&) -> ui::HttpResponse {
      return JsonResponse(0, "{\"result\":\"succ\"}");
    };
    ui::TranscodeStatis bare;
    api->TranscodeStatisAsync("/v/media/hash/preset.m3u8",
                              [&](ui::ApiResult, ui::TranscodeStatis value) { bare = std::move(value); });
    Check(bare.video.droppedFrames == -1 && bare.video.decodeMethod == -1 &&
              bare.video.encoder.empty() && bare.audio.channels == 0,
          "transcodeStatis：缺字段透出 -1 / 空串（不臆造 0）");
    // playLink 为空 = 原画/直连会话：官方根本不发这个请求。
    const size_t statsCalls = services.http.calls.size();
    bool bareFail = false;
    api->TranscodeStatisAsync(std::string(), [&](ui::ApiResult result, ui::TranscodeStatis) {
      bareFail = !result.transportOk || result.code != 0;
    });
    Check(bareFail && services.http.calls.size() == statsCalls,
          "transcodeStatis：playLink 为空不发请求");
    services.http.handler = defaultHandler;
  }
  {
    // ISO639 语言表（官方 `SK.w` → `/tag/iso6392` + `/tag/iso6391`，落盘缓存）。
    // 第一次调用拉两张表并合并；第二次命中内存缓存不再发请求。
    auto const defaultHandler = services.http.handler;
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/tag/iso6392") != std::string::npos)
        return JsonResponse(0,
                            "[{\"key\":\"chi\",\"value\":\"中文\"},"
                            "{\"key\":\"vie\",\"value\":\"越南语\"},"
                            "{\"key\":\"tur\",\"value\":\"土耳其语\"}]");
      if (request.url.find("/v/api/v1/tag/iso6391") != std::string::npos)
        return JsonResponse(0, "[{\"key\":\"en\",\"value\":\"英语\"},{\"key\":\"zh\",\"value\":\"中文\"}]");
      return JsonResponse(0, "null");
    };
    std::map<std::string, std::string> names;
    bool done = false;
    api->GetLanguageTableAsync([&](ui::ApiResult result, std::map<std::string, std::string> value) {
      done = result.transportOk && result.code == 0;
      names = std::move(value);
    });
    Check(done && names.size() == 5 && names["vie"] == "越南语" && names["en"] == "英语",
          "语言表：iso6392 + iso6391 合并", std::to_string(names.size()));
    // 第二次：命中内存缓存，不再发请求（统计 iso6392 调用次数）。
    int before = 0;
    for (auto const& call : services.http.calls)
      if (call.request.url.find("/v/api/v1/tag/iso6392") != std::string::npos) ++before;
    api->GetLanguageTableAsync([&](ui::ApiResult, std::map<std::string, std::string> value) {
      names = std::move(value);
    });
    int after = 0;
    for (auto const& call : services.http.calls)
      if (call.request.url.find("/v/api/v1/tag/iso6392") != std::string::npos) ++after;
    Check(after == before && names.size() == 5, "语言表：第二次命中缓存不再发请求");
    services.http.handler = defaultHandler;
  }
}

// ---------------- 5) WebP + 缓存 ----------------

void TestImages(std::string const& lossyPath, std::string const& losslessPath)
{
  Section("WebP 解码（libavcodec ff_webp_decoder）");
  Check(ui::services::WebpDecoder::Available(), "libavcodec 已编入 WebP 解码器");

  bool ok = false;
  const std::string lossy = ReadFile(lossyPath, ok);
  Check(ok, "读到有损 WebP 样本", lossyPath);
  if (ok)
  {
    ui::ImageBuffer image;
    std::string error;
    Check(ui::services::WebpDecoder::Decode(lossy, 0, 0, image, &error), "有损 WebP 解码",
          error);
    Check(image.width == 480 && image.height == 480, "有损宽高 480x480",
          std::to_string(image.width) + "x" + std::to_string(image.height));
    Check(image.stride == 1920 && image.bgra && image.bgra->size() == 921600,
          "BGRA stride/字节数");
    if (image.bgra && image.bgra->size() >= 4)
    {
      const auto* pixels = reinterpret_cast<const uint8_t*>(image.bgra->data());
      Check(pixels[3] == 255, "BGRA alpha=255");
      // 首像素与 ffmpeg CLI `-f rawvideo -pix_fmt bgra` 的输出一致（实测）。
      Check(pixels[0] == 220 && pixels[1] == 116 && pixels[2] == 48,
            "首像素 B,G,R = 220,116,48",
            std::to_string(pixels[0]) + "," + std::to_string(pixels[1]) + "," +
                std::to_string(pixels[2]));
    }
    ui::ImageBuffer scaled;
    Check(ui::services::WebpDecoder::Decode(lossy, 200, 200, scaled, &error), "按最大宽高缩放");
    Check(scaled.width == 200 && scaled.height == 200 && scaled.stride == 800, "缩放后 200x200");
  }

  bool losslessOk = false;
  const std::string lossless = ReadFile(losslessPath, losslessOk);
  if (losslessOk)
  {
    ui::ImageBuffer image;
    std::string error;
    Check(ui::services::WebpDecoder::Decode(lossless, 0, 0, image, &error), "无损 WebP 解码",
          error);
    Check(image.width == 480 && image.height == 480 && image.stride == 1920, "无损宽高/stride");
  }
  else
  {
    std::printf("[SKIP] 无损样本缺失：%s\n", losslessPath.c_str());
  }

  {
    ui::ImageBuffer image;
    std::string error;
    const std::string garbage = "not a webp at all";
    Check(!ui::services::WebpDecoder::Decode(garbage, 0, 0, image, &error), "非法数据不崩");
    // PNG 走 WIC；libavcodec 里没有 png 解码器，喂 PNG 就应当失败，不能「假装成功」。
    const std::string png = std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, '\0');
    Check(!ui::services::WebpDecoder::Decode(png, 0, 0, image, &error), "PNG 不被 WebP 解码器接受");
  }

  Section("LruCache（LRU + 硬上限；PosterLoader 的淘汰策略）");
  {
    // ImageCache/ImageLoader 已删除（代码评审 P1-6，无生产调用点），
    // 它们当年验证的淘汰策略就是 PosterLoader 用的这份 LruCache，断言全部平移过来。
    auto sizeOf = [](std::shared_ptr<const ui::ImageBuffer> const& image) -> size_t {
      return image && image->bgra ? image->bgra->size() : 0;
    };
    ui::services::LruCache<std::shared_ptr<const ui::ImageBuffer>> cache(3, 1024 * 1024, sizeOf);
    cache.Put("a", MakeImage(4, 4, 1));
    cache.Put("b", MakeImage(4, 4, 2));
    cache.Put("c", MakeImage(4, 4, 3));
    Check(cache.Count() == 3 && cache.Evictions() == 0, "插入 3 张不淘汰");
    cache.Put("d", MakeImage(4, 4, 4));
    Check(cache.Count() == 3 && cache.Evictions() == 1, "插入第 4 张淘汰 1 张",
          "count=" + std::to_string(cache.Count()) + " evictions=" +
              std::to_string(cache.Evictions()));
    Check(cache.Get("a") == nullptr, "最旧的 a 被淘汰");
    Check(cache.Get("d") != nullptr, "最新的 d 保留");
    // LRU：访问 b 后续再插 e，应淘汰 c 而不是 b
    Check(cache.Get("b") != nullptr, "b 命中");
    cache.Put("e", MakeImage(4, 4, 5));
    Check(cache.Get("b") != nullptr && cache.Get("c") == nullptr, "LRU 淘汰最久未用（c）");
  }
  {
    auto sizeOf = [](std::shared_ptr<const ui::ImageBuffer> const& image) -> size_t {
      return image && image->bgra ? image->bgra->size() : 0;
    };
    ui::services::LruCache<std::shared_ptr<const ui::ImageBuffer>> cache(96, 1000, sizeOf);
    cache.Put("a", MakeImage(10, 10, 1)); // 400 字节
    cache.Put("b", MakeImage(10, 10, 1));
    Check(cache.Bytes() == 800 && cache.Count() == 2, "字节上限前 2 张");
    cache.Put("c", MakeImage(10, 10, 1)); // 第三张会超 1000 → 淘汰最旧
    Check(cache.Bytes() == 800 && cache.Count() == 2 && cache.Evictions() == 1,
          "字节上限触发淘汰", "bytes=" + std::to_string(cache.Bytes()));
    cache.Put("huge", MakeImage(100, 100, 1)); // 40000 字节 > 上限
    Check(cache.Get("huge") == nullptr, "单张超上限不入缓存");
  }
}

// ---------------- 6) QR ----------------

void TestQr()
{
  Section("QR（规范经典样例 01234567 1-M）");
  static const char* kClassic[21] = {
      "111111100011101111111", "100000101110001000001", "101110100110001011101",
      "101110100101101011101", "101110101101101011101", "100000100001001000001",
      "111111101010101111111", "000000000000000000000", "101010100010100010010",
      "110100001011010100010", "000110111011011101110", "110011010101110110010",
      "001001110111011100001", "000000001010001000010", "111111100000100010001",
      "100000100010001001011", "101110101110101011101", "101110100101010101110",
      "101110101101011100101", "100000100001110111000", "111111101001011100101"};

  const auto matrix = ui::services::QrEncoder::EncodeWithOptions("01234567", 1); // 1 = M
  Check(matrix.size == 21, "经典样例尺寸 21", std::to_string(matrix.size));
  if (matrix.size == 21)
  {
    bool same = true;
    std::string diff;
    for (int y = 0; y < 21; ++y)
    {
      for (int x = 0; x < 21; ++x)
      {
        const char actual = matrix.modules[static_cast<size_t>(y) * 21 + x] ? '1' : '0';
        if (actual != kClassic[y][x])
        {
          same = false;
          diff += "(" + std::to_string(x) + "," + std::to_string(y) + ")";
          break;
        }
      }
      if (!same)
        break;
    }
    Check(same, "与规范/Zxing 参考矩阵逐位一致（21×21）", diff);
  }

  struct HashVector
  {
    char const* name;
    std::string text;
    bool usePayload;
    int ecl;
    int mask;
    int size;
    char const* sha256;
  };
  // 参考值由 ZXing.Net 0.16.9（独立实现）生成；mask 由 ZXing 选定后显式传入。
  const HashVector vectors[] = {
      {"HELLO WORLD 1-Q", "HELLO WORLD", false, 2, 6, 21,
       "453d0cc77a27d60d29801fcff544b4230f4e83183ac83d8ea4836c75c67f2ae5"},
      {"A*100 8-H", std::string(100, 'A'), false, 3, -1, 49,
       "b6a6a6d338e8260f855a047d3f7143affbbd6764362c0d44bc0b19c8ea8fce8c"},
      {"扫码深链 payload 15-H", std::string(), true, 3, 2, 77,
       "308b5be126fa4b9bf82ff1a6ff6295042b922d495c61811449004f2ed0b32ddd"},
  };
  // 扫码 payload 单独算（需要 BuildQrPayload）
  const std::string payload = ui::services::BuildQrPayload("29ccadfbbe624dc89c12e37a7c35ccfb", "fnOS");
  CheckEq(payload,
          "Zm46Ly9jb20udHJpbS50di90cmltLm1lZGlhLWNlbnRlcj9wbGF0Zm9ybT1BbmRyb2lkVFYmb3N2ZXI9"
          "MzQmY2xpZW50TmFtZT1OQVMg5b2x6ZmiJmNvZGU9MjljY2FkZmJiZTYyNGRjODljMTJlMzdhN2MzNWNj"
          "ZmImZXZlbnQ9c2NhbkxvZ2luJmRldmljZU5hbWU9Zm5PUw==",
          "扫码深链 Base64（含中文 clientName）");

  for (auto const& vector : vectors)
  {
    const std::string text = vector.usePayload ? payload : vector.text;
    const auto qr = ui::services::QrEncoder::EncodeWithOptions(text, vector.ecl, 1, 40,
                                                              vector.mask);
    std::string joined;
    for (int y = 0; y < qr.size; ++y)
    {
      for (int x = 0; x < qr.size; ++x)
        joined += qr.modules[static_cast<size_t>(y) * qr.size + x] ? '1' : '0';
      if (y + 1 < qr.size)
        joined += '\n';
    }
    Check(qr.size == vector.size, (std::string(vector.name) + " 尺寸").c_str(),
          std::to_string(qr.size));
    CheckEq(ui::services::Sha256Hex(joined), vector.sha256,
            (std::string(vector.name) + " 矩阵哈希").c_str());
  }

  Check(ui::services::QrEncoder::Encode("").size == 0, "空文本 → 空矩阵");
  Check(ui::services::QrEncoder::Encode(std::string(10000, 'A')).size == 0,
        "超长文本 → 空矩阵（不崩）");
  const auto generated = ui::services::QrEncoder::Encode(payload);
  Check(generated.size > 0 && generated.modules.size() ==
                                  static_cast<size_t>(generated.size) * generated.size,
        "二维码模块数 = size²（无 quiet zone）");
}

// ---------------- 7) mDNS ----------------

void TestMdns()
{
  Section("mDNS（报文构造/解析）");
  const auto query = ui::services::BuildMdnsPtrQuery();
  Check(query.size() > 12, "PTR 查询非空", std::to_string(query.size()));
  Check(query[4] == 0 && query[5] == 1, "QDCOUNT=1");
  Check(query[query.size() - 4] == 0 && query[query.size() - 3] == 12, "TYPE=PTR");
  Check(query[query.size() - 2] == 0x80 && query.back() == 1,
        "QCLASS=0x8001（IN + QU：要求单播回源端口）");

  // 合成一个响应：1 个问题（提供可被压缩指针引用的服务名）+ PTR/SRV/A 三条应答。
  std::vector<uint8_t> packet(12, 0);
  packet[4] = 0;
  packet[5] = 1; // QDCOUNT=1
  packet[6] = 0;
  packet[7] = 3; // ANCOUNT=3
  auto writeU16 = [&packet](int value) {
    packet.push_back(static_cast<uint8_t>(value >> 8));
    packet.push_back(static_cast<uint8_t>(value & 0xFF));
  };
  auto writeU32 = [&packet](uint32_t value) {
    packet.push_back(static_cast<uint8_t>(value >> 24));
    packet.push_back(static_cast<uint8_t>(value >> 16));
    packet.push_back(static_cast<uint8_t>(value >> 8));
    packet.push_back(static_cast<uint8_t>(value));
  };
  auto writeName = [&packet](std::string const& name) {
    size_t start = 0;
    while (start <= name.size())
    {
      const size_t dot = name.find('.', start);
      const std::string label = name.substr(
          start, dot == std::string::npos ? std::string::npos : dot - start);
      packet.push_back(static_cast<uint8_t>(label.size()));
      packet.insert(packet.end(), label.begin(), label.end());
      if (dot == std::string::npos)
        break;
      start = dot + 1;
    }
    packet.push_back(0);
  };
  auto writePointer = [&packet](uint16_t offset) {
    packet.push_back(static_cast<uint8_t>(0xC0 | (offset >> 8)));
    packet.push_back(static_cast<uint8_t>(offset & 0xFF));
  };

  // question：_trim_media._tcp.local IN PTR
  writeName("_trim_media._tcp.local");
  const size_t serviceOffset = 12;
  writeU16(12);
  writeU16(1);
  const std::string instance = "Zm5PUw._trim_media._tcp.local";

  // PTR：owner 指向 service，rdata 指向稍后写入的实例名
  writePointer(static_cast<uint16_t>(serviceOffset));
  writeU16(12);
  writeU16(1);
  writeU32(120);
  const size_t ptrLengthAt = packet.size();
  writeU16(0);
  const size_t instanceOffset = packet.size();
  writeName(instance);
  packet[ptrLengthAt] = static_cast<uint8_t>((packet.size() - instanceOffset) >> 8);
  packet[ptrLengthAt + 1] = static_cast<uint8_t>((packet.size() - instanceOffset) & 0xFF);

  // SRV：owner 指向实例名，target = nas.local
  writePointer(static_cast<uint16_t>(instanceOffset));
  writeU16(33);
  writeU16(1);
  writeU32(120);
  const size_t srvLengthAt = packet.size();
  writeU16(0);
  const size_t srvDataAt = packet.size();
  writeU16(0); // priority
  writeU16(0); // weight
  writeU16(45346);
  writeName("nas.local");
  packet[srvLengthAt] = static_cast<uint8_t>((packet.size() - srvDataAt) >> 8);
  packet[srvLengthAt + 1] = static_cast<uint8_t>((packet.size() - srvDataAt) & 0xFF);

  // A：owner = nas.local（压缩指向 SRV target），rdata = 192.168.1.10
  const size_t targetOffset = srvDataAt + 6;
  writePointer(static_cast<uint16_t>(targetOffset));
  writeU16(1);
  writeU16(1);
  writeU32(120);
  writeU16(4);
  packet.push_back(192);
  packet.push_back(168);
  packet.push_back(1);
  packet.push_back(10);

  const std::string view(reinterpret_cast<const char*>(packet.data()), packet.size());
  auto servers = ui::services::ParseMdnsResponse(view);
  Check(servers.size() == 1, "解析出 1 台服务器", std::to_string(servers.size()));
  if (servers.size() == 1)
  {
    Check(servers[0].name == "fnOS", "服务名 Base64 解码", servers[0].name);
    Check(servers[0].host == "192.168.1.10", "A 记录 IPv4（压缩指针）", servers[0].host);
    Check(servers[0].port == 45346, "SRV 端口", std::to_string(servers[0].port));
  }

  // 解名兜底：合法 Base64 解码、非法/控制字符/空返回空串（页面显示「未命名服务器」）。
  Check(ui::services::DecodeMdnsServerName("Zm52._trim_media._tcp.local") == "fnv",
        "Base64 解码 fnv");
  Check(ui::services::DecodeMdnsServerName("!!!._trim_media._tcp.local").empty(),
        "非法 Base64 → 空串");
  Check(ui::services::DecodeMdnsServerName("AQI=._trim_media._tcp.local").empty(),
        "控制字符 → 空串");
  Check(ui::services::DecodeMdnsServerName("").empty(), "空实例名 → 空串");

  // host:port 统一拼接（IVodApi.h）：保留 SRV 端口、已带端口不重复拼。
  Check(ui::JoinHostPortText("192.168.1.20", 8005) == "192.168.1.20:8005",
        "JoinHostPortText：带 SRV 端口");
  Check(ui::JoinHostPortText("192.168.1.20", 0) == "192.168.1.20",
        "JoinHostPortText：port=0 不加冒号");
  Check(ui::JoinHostPortText("", 8005).empty(), "JoinHostPortText：空 host 返回空");

  // 多实例 / TXT 忽略 / 缺 A 跳过 / 同名不同端口保留 / 解名失败留空名。
  {
    std::vector<uint8_t> p2(12, 0);
    p2[7] = 10; // ANCOUNT=10
    auto w16 = [&p2](int v) {
      p2.push_back(static_cast<uint8_t>(v >> 8));
      p2.push_back(static_cast<uint8_t>(v & 0xFF));
    };
    auto w32 = [&p2](uint32_t v) {
      p2.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
      p2.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
      p2.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
      p2.push_back(static_cast<uint8_t>(v & 0xFF));
    };
    auto wname = [&p2](std::string const& name) {
      size_t start = 0;
      while (start <= name.size())
      {
        const size_t dot = name.find('.', start);
        const std::string label = name.substr(
            start, dot == std::string::npos ? std::string::npos : dot - start);
        p2.push_back(static_cast<uint8_t>(label.size()));
        p2.insert(p2.end(), label.begin(), label.end());
        if (dot == std::string::npos)
          break;
        start = dot + 1;
      }
      p2.push_back(0);
    };
    auto beginRec = [&](std::string const& owner, int type) {
      wname(owner);
      w16(type);
      w16(1);
      w32(120);
      const size_t at = p2.size();
      w16(0);
      return at;
    };
    auto endRec = [&p2](size_t at) {
      const size_t len = p2.size() - (at + 2);
      p2[at] = static_cast<uint8_t>(len >> 8);
      p2[at + 1] = static_cast<uint8_t>(len & 0xFF);
    };
    const std::string svc = "_trim_media._tcp.local";
    const std::string instA = "Zm52._trim_media._tcp.local";   // fnv
    const std::string instB = "!!!._trim_media._tcp.local";    // 非法 Base64
    const std::string instC = "Zm9v._trim_media._tcp.local";   // foo，缺 A
    {
      size_t at = beginRec(svc, 12);
      wname(instA);
      endRec(at);
    }
    {
      size_t at = beginRec(instA, 33);
      w16(0);
      w16(0);
      w16(8005);
      wname("nas-a.local");
      endRec(at);
    }
    {
      size_t at = beginRec(instA, 16); // TXT（应被忽略）
      p2.push_back(3);
      p2.push_back('a');
      p2.push_back('=');
      p2.push_back('b');
      endRec(at);
    }
    {
      size_t at = beginRec("nas-a.local", 1);
      p2.push_back(192);
      p2.push_back(168);
      p2.push_back(1);
      p2.push_back(20);
      endRec(at);
    }
    {
      size_t at = beginRec(svc, 12);
      wname(instB);
      endRec(at);
    }
    {
      size_t at = beginRec(instB, 33);
      w16(0);
      w16(0);
      w16(45346);
      wname("nas-b.local");
      endRec(at);
    }
    {
      size_t at = beginRec("nas-b.local", 1);
      p2.push_back(192);
      p2.push_back(168);
      p2.push_back(1);
      p2.push_back(21);
      endRec(at);
    }
    {
      size_t at = beginRec(svc, 12);
      wname(instC);
      endRec(at);
    }
    {
      size_t at = beginRec(instC, 33);
      w16(0);
      w16(0);
      w16(1234);
      wname("nas-c.local");
      endRec(at);
    }
    {
      size_t at = beginRec(instA, 33); // 同名第二个端口
      w16(0);
      w16(0);
      w16(8006);
      wname("nas-a.local");
      endRec(at);
    }
    const std::string v2(reinterpret_cast<const char*>(p2.data()), p2.size());
    auto multi = ui::services::ParseMdnsResponse(v2);
    Check(multi.size() == 3, "多实例/TXT/缺A/同名不同端口 → 3 台",
          std::to_string(multi.size()));
    auto find = [&multi](std::string const& host, uint16_t port) -> ui::DiscoveredServer const* {
      for (auto const& s : multi)
        if (s.host == host && s.port == port)
          return &s;
      return nullptr;
    };
    const auto* a1 = find("192.168.1.20", 8005);
    const auto* a2 = find("192.168.1.20", 8006);
    const auto* b1 = find("192.168.1.21", 45346);
    Check(a1 && a1->name == "fnv", "实例 A 8005 解名 fnv");
    Check(a2 && a2->name == "fnv", "同名不同端口 8006 保留");
    Check(b1 && b1->name.empty(), "非法 Base64 实例保留且名字为空");
    Check(find("192.168.1.22", 1234) == nullptr, "缺 A 记录的实例被跳过");
  }

  Check(ui::services::ParseMdnsResponse("").empty(), "空报文返回空");
  Check(ui::services::ParseMdnsResponse(std::string(5, '\0')).empty(), "短报文返回空");
  std::string truncated = view.substr(0, view.size() / 2);
  ui::services::ParseMdnsResponse(truncated); // 不崩即可
  Check(true, "截断报文不崩");
}

// ---------------- 5b) 海报门面（t84） ----------------

void TestPosterLoader()
{
  Section("海报门面 IPosterLoader（t84）");
  MemoryStorage storage;
  storage.SetString(ui::services::kKeyToken, "tok-img");

  FakeHttpClient http;
  std::mutex requestMutex;
  std::string capturedAuthx;
  std::string capturedAuthorization;
  std::string capturedCookie;
  std::atomic<int> httpCalls{0};
  http.handler = [&](ui::HttpRequest const& request) {
    ++httpCalls;
    {
      std::lock_guard<std::mutex> lock(requestMutex);
      capturedAuthx = ExtractHeader(request, "Authx");
      capturedAuthorization = ExtractHeader(request, "Authorization");
      capturedCookie = ExtractHeader(request, "Cookie");
    }
    ui::HttpResponse response;
    response.transportOk = true;
    response.status = 200;
    response.body = "webp-bytes";
    return response;
  };
  ui::services::AuthxCredentials credentials{"key-0123456789", "secret-abcdef"};

  auto waitUntil = [](std::function<bool()> predicate, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!predicate() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return predicate();
  };

  const std::string url =
      "http://192.168.1.10:45346/v/api/v1/sys/img/poster.webp?w=400";

  // A) 同一 URL 并发 5 次：只解码 1 次、只上传 1 次，5 个回调都拿到位图。
  {
    FakeImageDecoder decoder;
    FakeBitmapFactory bitmaps;
    decoder.gateEnabled = true; // 卡住解码，让 5 个请求都进入 inflight
    ui::services::PosterLoaderImpl loader(http, decoder, bitmaps, storage, credentials, 3);

    std::mutex mutex;
    std::condition_variable condition;
    int callbacks = 0;
    int nonNull = 0;
    for (int i = 0; i < 5; ++i)
    {
      loader.Request(url, 400, 0, [&](std::shared_ptr<ui::IBitmap> bitmap) {
        {
          std::lock_guard<std::mutex> lock(mutex);
          ++callbacks;
          if (bitmap)
            ++nonNull;
        }
        condition.notify_all();
      });
    }
    const bool sameInflight =
        waitUntil([&]() { return decoder.decodeCalls.load() >= 1; }, 2000);
    Check(sameInflight, "5 个并发请求进入同一 inflight（解码调用 1 次）",
          std::to_string(decoder.decodeCalls.load()));
    decoder.OpenGate();
    {
      std::unique_lock<std::mutex> lock(mutex);
      condition.wait_for(lock, std::chrono::seconds(3), [&]() { return callbacks == 5; });
    }
    Check(callbacks == 5 && nonNull == 5, "5 个等待者都收到非空位图",
          std::to_string(callbacks) + "/" + std::to_string(nonNull));
    Check(decoder.decodeCalls.load() == 1, "只解码 1 次", std::to_string(decoder.decodeCalls.load()));
    Check(bitmaps.uploads.load() == 1, "只上传纹理 1 次", std::to_string(bitmaps.uploads.load()));

    const auto stats = loader.GetStats();
    Check(stats.cached == 1 && stats.bytes == 400 && stats.evictions == 0,
          "Stats cached/bytes/evictions",
          std::to_string(stats.cached) + "/" + std::to_string(stats.bytes) + "/" +
              std::to_string(stats.evictions));

    // 请求头：Authx（按完整 URL 的 path+query 重算）、Authorization、Cookie。
    {
      std::lock_guard<std::mutex> lock(requestMutex);
      Check(!capturedAuthx.empty(), "海报请求带 Authx", capturedAuthx);
      Check(capturedAuthorization == "tok-img", "海报请求带 Authorization",
            capturedAuthorization);
      Check(capturedCookie == "mode=relay", "海报请求带 Cookie: mode=relay", capturedCookie);
    }

    // B) 完成后再次请求同一 URL：命中缓存，不再取图/解码/上传。
    std::atomic<int> cacheCallbacks{0};
    std::atomic<bool> cacheBitmapOk{false};
    loader.Request(url, 400, 0, [&](std::shared_ptr<ui::IBitmap> bitmap) {
      cacheBitmapOk = bitmap != nullptr;
      ++cacheCallbacks;
    });
    Check(waitUntil([&]() { return cacheCallbacks.load() == 1; }, 2000) && cacheBitmapOk.load(),
          "缓存命中回调非空位图");
    Check(decoder.decodeCalls.load() == 1 && bitmaps.uploads.load() == 1 && httpCalls.load() == 1,
          "缓存命中不再取图/解码/上传",
          "http=" + std::to_string(httpCalls.load()) + " decode=" +
              std::to_string(decoder.decodeCalls.load()) + " upload=" +
              std::to_string(bitmaps.uploads.load()));
  }

  // C) 超上限淘汰：cacheEntries=2，依次请求 3 个不同 URL → cached=2、evictions=1。
  {
    FakeImageDecoder decoder;
    FakeBitmapFactory bitmaps;
    ui::services::PosterLoaderImpl loader(http, decoder, bitmaps, storage, credentials, 3, 2,
                                          100ull * 1024 * 1024);
    for (int i = 0; i < 3; ++i)
    {
      const std::string itemUrl =
          "http://192.168.1.10:45346/v/api/v1/sys/img/item" + std::to_string(i) + ".webp?w=400";
      std::atomic<int> callbacks{0};
      loader.Request(itemUrl, 400, 0, [&](std::shared_ptr<ui::IBitmap> bitmap) {
        if (bitmap)
          ++callbacks;
      });
      Check(waitUntil([&]() { return callbacks.load() == 1; }, 2000),
            ("第 " + std::to_string(i + 1) + " 张回调").c_str());
    }
    const auto stats = loader.GetStats();
    Check(stats.cached == 2 && stats.evictions == 1, "超上限淘汰 1 次",
          "cached=" + std::to_string(stats.cached) + " evictions=" +
              std::to_string(stats.evictions));
  }

  // D) Cancel 后不得再回调（解码已开始也算）。
  {
    FakeImageDecoder decoder;
    FakeBitmapFactory bitmaps;
    decoder.gateEnabled = true;
    ui::services::PosterLoaderImpl loader(http, decoder, bitmaps, storage, credentials, 3);
    std::atomic<bool> cancelledCallback{false};
    const auto token = loader.Request(url, 400, 0, [&](std::shared_ptr<ui::IBitmap>) {
      cancelledCallback = true;
    });
    Check(waitUntil([&]() { return decoder.decodeCalls.load() == 1; }, 2000),
          "Cancel 前请求已进入解码");
    loader.Cancel(token);
    decoder.OpenGate();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    Check(!cancelledCallback.load(), "Cancel 后回调不再触发");
  }

  // E) 缓存键含尺寸（对齐官方 Glide 的 EngineKey）：同一 URL 按两种 clamp 请求，
  //    不得命中彼此的解码结果；同尺寸再请求才是缓存命中。
  {
    FakeImageDecoder decoder;
    FakeBitmapFactory bitmaps;
    ui::services::PosterLoaderImpl loader(http, decoder, bitmaps, storage, credentials, 3);
    auto requestAndWait = [&](int width, int height) {
      std::atomic<int> callbacks{0};
      loader.Request(url, width, height, [&](std::shared_ptr<ui::IBitmap> bitmap) {
        if (bitmap)
          ++callbacks;
      });
      return waitUntil([&]() { return callbacks.load() == 1; }, 2000);
    };
    Check(requestAndWait(400, 600), "键含尺寸：400x600 首次请求");
    Check(requestAndWait(980, 560), "键含尺寸：980x560 首次请求（不同尺寸）");
    Check(decoder.decodeCalls.load() == 2 && bitmaps.uploads.load() == 2,
          "同 URL 不同尺寸各解码/上传一次",
          "decode=" + std::to_string(decoder.decodeCalls.load()) + " upload=" +
              std::to_string(bitmaps.uploads.load()));
    const auto stats = loader.GetStats();
    Check(stats.cached == 2, "同 URL 不同尺寸各缓存一份", std::to_string(stats.cached));
    Check(requestAndWait(400, 600), "同尺寸再请求");
    Check(decoder.decodeCalls.load() == 2 && bitmaps.uploads.load() == 2,
          "同尺寸命中缓存、不再解码/上传",
          "decode=" + std::to_string(decoder.decodeCalls.load()) + " upload=" +
              std::to_string(bitmaps.uploads.load()));
  }

  // F) inflight 去重也按「URL + 尺寸」键：卡住第一次解码，趁它未完成发第二个不同尺寸的请求，
  //    必须各自起一次解码。用例 E 的两次请求是串行的，抓不到「缓存键改了、inflight 仍按 URL」
  //    这种半修复（实测：退回 inflight 索引后 E 仍全过，本用例才会失败）。
  {
    FakeImageDecoder decoder;
    FakeBitmapFactory bitmaps;
    decoder.gateEnabled = true;
    ui::services::PosterLoaderImpl loader(http, decoder, bitmaps, storage, credentials, 3);
    std::atomic<int> callbacks{0};
    loader.Request(url, 400, 600, [&](std::shared_ptr<ui::IBitmap> bitmap) {
      if (bitmap)
        ++callbacks;
    });
    Check(waitUntil([&]() { return decoder.decodeCalls.load() == 1; }, 2000),
          "inflight 键：第一个请求已进入解码");
    loader.Request(url, 980, 560, [&](std::shared_ptr<ui::IBitmap> bitmap) {
      if (bitmap)
        ++callbacks;
    });
    Check(waitUntil([&]() { return decoder.decodeCalls.load() == 2; }, 2000),
          "inflight 键：不同尺寸各自起解码（未被错误合并）",
          std::to_string(decoder.decodeCalls.load()));
    decoder.OpenGate();
    Check(waitUntil([&]() { return callbacks.load() == 2; }, 3000),
          "inflight 键：两个等待者都拿到位图", std::to_string(callbacks.load()));
    Check(decoder.decodeCalls.load() == 2 && bitmaps.uploads.load() == 2,
          "inflight 键：共解码/上传 2 次",
          "decode=" + std::to_string(decoder.decodeCalls.load()) + " upload=" +
              std::to_string(bitmaps.uploads.load()));
  }

  // H) issue #83：模糊变体 RequestBlurred（官方 Glide BlurTransformation(radius, sampling)）。
  //    · 解码尺寸 = 目标尺寸 / sampling（1920×1080 / 3 → 640×360；人物页 / 10 → 192×108）；
  //    · 小图上做高斯近似：左半纯白、右半纯黑的硬边经过模糊后，接缝两侧像素被拉向中间值；
  //    · 缓存键含 radius/sampling：同 URL 同尺寸的清晰请求与模糊请求各缓存一份、互不串用。
  {
    FakeImageDecoder decoder;
    FakeBitmapFactory bitmaps;
    ui::ImageBuffer src;
    src.width = 32;
    src.height = 8;
    src.stride = 32 * 4;
    auto pixels = std::make_shared<std::string>(static_cast<size_t>(src.stride) * src.height, '\0');
    for (int y = 0; y < src.height; ++y)
    {
      for (int x = 0; x < 32; ++x)
      {
        const uint8_t v = x < 16 ? 255 : 0;
        for (int c = 0; c < 3; ++c)
          (*pixels)[static_cast<size_t>(y) * src.stride + x * 4 + c] = static_cast<char>(v);
        (*pixels)[static_cast<size_t>(y) * src.stride + x * 4 + 3] = static_cast<char>(255);
      }
    }
    src.bgra = pixels;
    decoder.syntheticPixels = std::make_shared<ui::ImageBuffer>(src);

    ui::services::PosterLoaderImpl loader(http, decoder, bitmaps, storage, credentials, 3);
    const std::string blurUrl =
        "http://192.168.1.10:45346/v/api/v1/sys/img/backdrop.webp?w=1920";
    std::atomic<int> blurredCalls{0};
    std::atomic<int> clearCalls{0};
    // 模糊请求：先按 1920×1080 再 / sampling 3 → 解码尺寸 640×360。
    loader.RequestBlurred(blurUrl, 1920, 1080, 25, 3, [&](std::shared_ptr<ui::IBitmap> bitmap) {
      if (bitmap) ++blurredCalls;
    });
    Check(waitUntil([&]() { return blurredCalls.load() == 1; }, 3000),
          "RequestBlurred：模糊变体回调非空位图");
    Check(decoder.m_lastMaxWidth.load() == 640 && decoder.m_lastMaxHeight.load() == 360,
          "RequestBlurred：下采样 3 倍后按 640×360 解码（1920/3 × 1080/3）",
          std::to_string(decoder.m_lastMaxWidth.load()) + "x" +
              std::to_string(decoder.m_lastMaxHeight.load()));
    // 同 URL 同尺寸的清晰请求不能被模糊缓存命中（键含 radius/sampling）→ 另起一次解码。
    const int decodeBefore = decoder.decodeCalls.load();
    loader.Request(blurUrl, 1920, 1080, [&](std::shared_ptr<ui::IBitmap> bitmap) {
      if (bitmap) ++clearCalls;
    });
    Check(waitUntil([&]() { return clearCalls.load() == 1; }, 3000) &&
              decoder.decodeCalls.load() == decodeBefore + 1,
          "RequestBlurred：清晰请求与模糊请求各自缓存（缓存键含 radius/sampling）");
    Check(decoder.m_lastMaxWidth.load() == 1920 && decoder.m_lastMaxHeight.load() == 1080,
          "Request：清晰请求仍按原尺寸 1920×1080 解码");
    // 再发一次同参数模糊请求：命中模糊缓存，不再解码；再次命中清晰缓存。
    const int dec2 = decoder.decodeCalls.load();
    std::atomic<int> again{0};
    loader.RequestBlurred(blurUrl, 1920, 1080, 25, 3, [&](std::shared_ptr<ui::IBitmap> b) {
      if (b) ++again;
    });
    Check(waitUntil([&]() { return again.load() == 1; }, 3000) &&
              decoder.decodeCalls.load() == dec2,
          "RequestBlurred：同参数二次请求命中缓存（不再解码）");
    // 人物页采样 10：1920/10 × 1080/10 → 192×108，键与 sampling 3 的不同。
    std::atomic<int> personCalls{0};
    loader.RequestBlurred(blurUrl, 1920, 1080, 25, 10, [&](std::shared_ptr<ui::IBitmap> b) {
      if (b) ++personCalls;
    });
    Check(waitUntil([&]() { return personCalls.load() == 1; }, 3000) &&
              decoder.m_lastMaxWidth.load() == 192 && decoder.m_lastMaxHeight.load() == 108,
          "RequestBlurred：sampling 10 → 192×108（人物页背景）",
          std::to_string(decoder.m_lastMaxWidth.load()) + "x" +
              std::to_string(decoder.m_lastMaxHeight.load()));
  }

  // G) IUiServices::Posters() 暴露面（默认空实现，旧实现者不改也能编译）。
  {
    TestServices services(storage);
    const auto stats = services.Posters().GetStats();
    Check(stats.cached == 0 && stats.bytes == 0 && stats.evictions == 0,
          "IUiServices::Posters() 暴露（NullPosterLoader 默认实现）");
  }
}

// ---------------- 4a) 图像模糊（issue #83） ----------------

void TestImageBlur()
{
  Section("ImageBlur（官方 BlurTransformation 的 CPU 近似，issue #83）");
  // 左半 255 / 右半 0 的硬边经过模糊：接缝两侧应被拉向中间值，远端像素保持不变。
  // 宽度取 200（seam 在 100）：radius 25 的三次盒式核支撑约 30px，远端 0 / 199 不被污染。
  ui::ImageBuffer image;
  image.width = 200;
  image.height = 16;
  image.stride = image.width * 4;
  auto pixels = std::make_shared<std::string>(static_cast<size_t>(image.stride) * image.height, '\0');
  for (int y = 0; y < image.height; ++y)
    for (int x = 0; x < image.width; ++x)
    {
      const uint8_t v = x < 100 ? 255 : 0;
      for (int c = 0; c < 3; ++c)
        (*pixels)[static_cast<size_t>(y) * image.stride + x * 4 + c] = static_cast<char>(v);
      (*pixels)[static_cast<size_t>(y) * image.stride + x * 4 + 3] = static_cast<char>(255);
    }
  image.bgra = pixels;
  ui::services::ImageBlur::Blur(image, 25);
  auto at = [&](int x, int y) -> int {
    return static_cast<unsigned char>((*image.bgra)[static_cast<size_t>(y) * image.stride + x * 4]);
  };
  std::printf("  blur: edge=%d farLeft=%d farRight=%d\n", at(100, 8), at(0, 8), at(199, 8));
  Check(at(100, 8) > 20 && at(100, 8) < 235, "ImageBlur：硬边接缝被平滑（像素进入中间值）");
  Check(at(0, 8) == 255 && at(199, 8) == 0, "ImageBlur：远端像素保持（边界 clamp）");
  Check(image.width == 200 && image.height == 16 && image.stride == 200 * 4,
        "ImageBlur：尺寸/stride 不变");
  // 非法输入原样返回、不崩。
  ui::ImageBuffer empty;
  ui::services::ImageBlur::Blur(empty, 25);
  Check(!empty.bgra && empty.width == 0, "ImageBlur：空缓冲安全返回");
  ui::ImageBuffer noop = image;
  ui::services::ImageBlur::Blur(noop, 0);
  Check(noop.width == 200 && noop.bgra == image.bgra, "ImageBlur：radius 0 不处理");
}

// ---------------- 4b) 账号簿带 token（t84） ----------------

void TestAccountBookToken()
{
  Section("IAccountBook::Add(host, user, token)（t84）");
  MemoryStorage storage;
  TestServices services(storage);
  auto session = ui::CreateSession(services);
  auto accounts = ui::CreateAccountBook(services);

  accounts->Add("192.168.1.10:45346", "bob", "tok-bob");
  const std::string raw = storage.values[ui::services::kKeyKnownAccounts];
  CheckEq(raw, "http://192.168.1.10:45346|bob|tok-bob|0", "known_accounts 写入 token");
  const auto users = accounts->List("192.168.1.10:45346");
  Check(users.size() == 1 && users[0] == "bob", "带 token 的账号出现在 List");

  // 切账号：簿记里的 token 写回会话后，ISession 能拿到该账号的登录态。
  session->Set("192.168.1.10:45346", "bob", "tok-bob");
  Check(session->HasToken(), "切账号后 ISession 有 token");
  std::string storedToken;
  storage.GetString(ui::services::kKeyToken, storedToken);
  CheckEq(storedToken, "tok-bob", "切账号后 fn_token 是该账号 token");

  // 旧重载（host+user）仍保留：当前会话匹配时才写入；不匹配则不写坏记录。
  accounts->Add("192.168.1.10:45346", "carol");
  const auto usersAfterOldAdd = accounts->List("192.168.1.10:45346");
  Check(usersAfterOldAdd.size() == 1 && usersAfterOldAdd[0] == "bob",
        "旧 Add(host,user) 不会写无 token 的账号");
}

// ---------------- 4c) 登录收尾：规范用户名 + 账号簿记 ----------------

void TestLoginFinish()
{
  Section("登录收尾（/user/info 规范用户名 + 账号簿记）");
  const std::string host = "192.168.1.10:45346";

  // A) 扫码轮询 Success + user/info 成功 → 会话与簿记都是服务端用户名。
  {
    MemoryStorage storage;
    TestServices services(storage);
    auto session = ui::CreateSession(services);
    ui::services::AuthxCredentials credentials{"key-0123456789", "secret-abcdef"};
    auto api = ui::services::CreateVodApiWithCredentials(services, *session, credentials);
    int userInfoCalls = 0;
    services.http.handler = [&](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/logincode/") != std::string::npos)
        return JsonResponse(0, "{\"status\":\"Success\",\"token\":\"tok-qr\"}");
      if (request.url.find("/v/api/v1/user/info") != std::string::npos)
      {
        ++userInfoCalls;
        return JsonResponse(0, "{\"username\":\"linjj\",\"is_admin\":1}");
      }
      return JsonResponse(0, "null");
    };

    int confirmed = 0;
    api->PollQrLoginAsync(host, "ticket-1", [&](ui::QrLoginStatus status) {
      if (status == ui::QrLoginStatus::Confirmed) ++confirmed;
    });
    Check(confirmed == 1, "扫码 Success 回 Confirmed");
    Check(userInfoCalls == 1, "扫码 Success 后补取一次 user/info");
    Check(session->User() == "linjj", "会话用户名取服务端规范名", session->User());
    std::string storedUser;
    storage.GetString(ui::services::kKeyUser, storedUser);
    CheckEq(storedUser, "linjj", "fn_user 落盘为规范名");
    CheckEq(storage.values[ui::services::kKeyKnownAccounts],
            "http://192.168.1.10:45346|linjj|tok-qr|1", "扫码登录写账号簿记（含 admin）");
  }

  // B) 扫码轮询 Success + user/info 业务错误 → 仍 Confirmed，保留占位名，不写簿记。
  {
    MemoryStorage storage;
    TestServices services(storage);
    auto session = ui::CreateSession(services);
    ui::services::AuthxCredentials credentials{"key-0123456789", "secret-abcdef"};
    auto api = ui::services::CreateVodApiWithCredentials(services, *session, credentials);
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/logincode/") != std::string::npos)
        return JsonResponse(0, "{\"status\":\"Success\",\"token\":\"tok-qr\"}");
      if (request.url.find("/v/api/v1/user/info") != std::string::npos)
        return JsonResponse(-1, "null", "Internal Error");
      return JsonResponse(0, "null");
    };

    int confirmed = 0;
    api->PollQrLoginAsync(host, "ticket-1", [&](ui::QrLoginStatus status) {
      if (status == ui::QrLoginStatus::Confirmed) ++confirmed;
    });
    Check(confirmed == 1, "user/info 失败仍回 Confirmed（降级不阻断）");
    Check(session->User() == "(扫码)", "user/info 失败保留占位名", session->User());
    Check(session->HasToken(), "user/info 失败登录态仍在");
    Check(storage.values.find(ui::services::kKeyKnownAccounts) == storage.values.end(),
          "user/info 失败不写账号簿记（占位名不进库）");
  }

  // C) 兼容入口 LoginByQrAsync 走同一收尾。
  {
    MemoryStorage storage;
    TestServices services(storage);
    auto session = ui::CreateSession(services);
    ui::services::AuthxCredentials credentials{"key-0123456789", "secret-abcdef"};
    auto api = ui::services::CreateVodApiWithCredentials(services, *session, credentials);
    services.http.handler = [](ui::HttpRequest const& request) -> ui::HttpResponse {
      if (request.url.find("/v/api/v1/logincode/") != std::string::npos)
        return JsonResponse(0, "{\"status\":\"Success\",\"token\":\"tok-qr\"}");
      if (request.url.find("/v/api/v1/user/info") != std::string::npos)
        return JsonResponse(0, "{\"username\":\"linjj\",\"is_admin\":0}");
      return JsonResponse(0, "null");
    };

    bool ok = false;
    api->LoginByQrAsync(host, "payload-1", [&](ui::ApiResult result) {
      ok = result.transportOk && result.code == 0;
    });
    Check(ok, "LoginByQrAsync 成功");
    Check(session->User() == "linjj", "LoginByQrAsync 也取服务端规范名", session->User());
    CheckEq(storage.values[ui::services::kKeyKnownAccounts],
            "http://192.168.1.10:45346|linjj|tok-qr|0", "LoginByQrAsync 写账号簿记");
  }

  // D) 退出登录：清 token 与删簿记成对完成（不依赖 UI 回调是否被丢弃）。
  {
    MemoryStorage storage;
    TestServices services(storage);
    auto session = ui::CreateSession(services);
    auto accounts = ui::CreateAccountBook(services);
    ui::services::AuthxCredentials credentials{"key-0123456789", "secret-abcdef"};
    auto api = ui::services::CreateVodApiWithCredentials(services, *session, credentials);
    services.http.handler = [](ui::HttpRequest const&) -> ui::HttpResponse {
      return JsonResponse(0, "null");
    };
    session->Set(host, "alice", "tok-alice");
    accounts->Add(host, "alice", "tok-alice");
    accounts->Add(host, "bob", "tok-bob");

    bool done = false;
    api->LogoutAsync([&](ui::ApiResult) { done = true; });
    Check(done, "LogoutAsync 回包");
    Check(!session->HasToken(), "退出登录清掉 token");
    CheckEq(storage.values[ui::services::kKeyKnownAccounts],
            "http://192.168.1.10:45346|bob|tok-bob|0",
            "退出登录从簿记删除该账号（其它账号保留）");
  }
}

// ---------------- 4d) status/check（issue #61） ----------------

void TestTokenCheck()
{
  Section("status/check 三态 + 显式候选 token + 抑制 authFailed（issue #61）");
  const std::string host = "192.168.1.10:45346";
  MemoryStorage storage;
  TestServices services(storage);
  auto session = ui::CreateSession(services);
  ui::services::AuthxCredentials credentials{"key-0123456789", "secret-abcdef"};
  auto api = ui::services::CreateVodApiWithCredentials(services, *session, credentials);

  std::atomic<int> authFailedCount{0};
  api->SetAuthFailedHandler([&authFailedCount]() { ++authFailedCount; });

  // 记录最近一次 status/check 请求，断言方法/路径/无 body/显式 Authorization。
  ui::HttpRequest lastRequest;
  services.http.handler = [&](ui::HttpRequest const& request) -> ui::HttpResponse {
    lastRequest = request;
    if (request.url.find("/v/api/v1/user/status/check") == std::string::npos)
      return JsonResponse(0, "null");
    const std::string auth = ExtractHeader(request, "Authorization");
    if (auth == "tok-valid") return JsonResponse(0, R"({"status":"Success","valid":true})");
    if (auth == "tok-invalid") return JsonResponse(0, R"({"status":"Invalid","valid":false})");
    if (auth == "tok-missing-valid") return JsonResponse(0, R"({"status":"Success"})");
    if (auth == "tok-expired") return JsonResponse(-2, "null", "Auth Failed");
    // 传输层失败由单独用例构造（handler 改 transportOk=false），默认给 valid。
    return JsonResponse(0, R"({"valid":true})");
  };

  // 1) valid=true → Valid；请求形态正确（POST、路径、空 body、候选 token 作 Authorization）。
  {
    ui::ApiResult out;
    bool done = false;
    api->CheckTokenAsync(host, "tok-valid", [&](ui::ApiResult r) {
      out = r;
      done = true;
    });
    Check(done && out.transportOk && out.code == 0 && out.dataTrue, "valid=true 映射 dataTrue");
    Check(ui::ClassifyTokenCheck(out) == ui::TokenCheck::Valid, "分类 = Valid");
    Check(lastRequest.method == "POST", "status/check 是 POST");
    Check(lastRequest.url.find("/v/api/v1/user/status/check") != std::string::npos,
          "路径 /v/api/v1/user/status/check");
    Check(lastRequest.body.empty(), "status/check 无请求体");
    Check(ExtractHeader(lastRequest, "Authorization") == "tok-valid",
          "Authorization 用显式候选 token（不依赖当前会话）");
  }

  // 2) valid=false / 缺 valid 字段 → Invalid（code=0 但 dataTrue=false）。
  for (const char* token : {"tok-invalid", "tok-missing-valid"})
  {
    ui::ApiResult out;
    api->CheckTokenAsync(host, token, [&](ui::ApiResult r) { out = r; });
    Check(out.code == 0 && !out.dataTrue, "valid!=true（含缺失）→ dataTrue=false", token);
    Check(ui::ClassifyTokenCheck(out) == ui::TokenCheck::Invalid, "分类 = Invalid", token);
  }

  // 3) code=-2 → Invalid；且因 suppressAuthFailed，即使候选 token == 当前会话 token，
  //    也不触发全局 AuthFailedHandler（切别的账号校验不能踢掉当前会话）。
  {
    session->Set(host, "alice", "tok-expired");
    const int before = authFailedCount.load();
    ui::ApiResult out;
    api->CheckTokenAsync(host, "tok-expired", [&](ui::ApiResult r) { out = r; });
    Check(out.authExpired && out.code == -2, "候选 token -2 仍回调 authExpired");
    Check(ui::ClassifyTokenCheck(out) == ui::TokenCheck::Invalid, "-2 分类 = Invalid");
    Check(authFailedCount.load() == before, "status/check 的 -2 不触发全局 authFailed");
  }

  // 4) 传输失败 → Unavailable（保留 token，不清登录态）。
  {
    services.http.handler = [](ui::HttpRequest const&) -> ui::HttpResponse {
      ui::HttpResponse response;
      response.transportOk = false;
      response.status = 0;
      response.error = "connection refused";
      return response;
    };
    const int before = authFailedCount.load();
    ui::ApiResult out;
    api->CheckTokenAsync(host, "tok-valid", [&](ui::ApiResult r) { out = r; });
    Check(!out.transportOk, "传输失败 transportOk=false");
    Check(ui::ClassifyTokenCheck(out) == ui::TokenCheck::Unavailable, "传输失败分类 = Unavailable");
    Check(authFailedCount.load() == before, "传输失败不触发 authFailed");
    Check(session->HasToken() && session->Token() == "tok-expired",
          "Unavailable 不清当前会话 token");
  }

  // 5) HTTP 500（transportOk=true 但 status 非 2xx、code 保持 -1）→ Unavailable，
  //    不当 token 失效（服务端临时错误不该清登录态）。
  {
    services.http.handler = [](ui::HttpRequest const&) -> ui::HttpResponse {
      ui::HttpResponse response;
      response.transportOk = true;
      response.status = 500;
      response.body = "<html>500</html>";
      return response;
    };
    ui::ApiResult out;
    api->CheckTokenAsync(host, "tok-valid", [&](ui::ApiResult r) { out = r; });
    Check(ui::ClassifyTokenCheck(out) == ui::TokenCheck::Unavailable, "HTTP 500 分类 = Unavailable");
  }

  // 5b) 候选 token 为空：直接判 Invalid（不发请求），不能静默退回当前会话 token。
  {
    session->Set(host, "alice", "tok-valid");
    bool requested = false;
    auto const savedHandler = services.http.handler;
    services.http.handler = [&](ui::HttpRequest const&) -> ui::HttpResponse {
      requested = true;
      return JsonResponse(0, R"({"status":"Success","valid":true})");
    };
    ui::ApiResult out;
    api->CheckTokenAsync(host, "", [&](ui::ApiResult r) { out = r; });
    Check(!requested, "空候选 token 不发 status/check 请求");
    Check(ui::ClassifyTokenCheck(out) == ui::TokenCheck::Invalid,
          "空候选 token 直接 Invalid（不回退当前会话 token）");
    services.http.handler = savedHandler;
  }

  // ---- IAccountBook：FirstCredential 取第一条带 token；ClearToken 留卡清 token ----
  {
    MemoryStorage store2;
    TestServices services2(store2);
    auto accounts = ui::CreateAccountBook(services2);
    // Add 是「先删后插到最前」：按 旧→新 顺序 Add，最后插入的 carol 排在最前。
    accounts->Add(host, "bob", "tok-bob");
    accounts->Add(host, "alice", "tok-alice");
    auto first = accounts->FirstCredential(host);
    Check(first.user == "alice" && first.token == "tok-alice",
          "FirstCredential 取最近登录（插最前）的带 token 账号", first.user);

    // 清掉最前账号的 token：卡片仍在 List，但 FirstCredential 落到下一条。
    accounts->ClearToken(host, "alice");
    auto users = accounts->List(host);
    Check(users.size() == 2, "ClearToken 保留账号卡（不删条目）");
    Check(accounts->TokenFor(host, "alice").empty(), "ClearToken 后该账号 token 为空");
    auto next = accounts->FirstCredential(host);
    Check(next.user == "bob" && next.token == "tok-bob",
          "FirstCredential 跳过空 token 取下一条", next.user);

    // 全部无 token 时返回空凭据（调用方回落登录页）。
    accounts->ClearToken(host, "bob");
    Check(accounts->FirstCredential(host).token.empty(), "无带 token 账号 → 空凭据");

    // 账号身份口径统一（issue #68）：簿记去重与门面查询都忽略大小写（SameUser），
    // 避免「屏判为非当前、簿记却按同一账号处理」。
    accounts->Add(host, "Dave", "tok-dave");
    const size_t beforeCase = accounts->List(host).size();
    Check(accounts->TokenFor(host, "dave") == "tok-dave",
          "TokenFor 忽略大小写命中簿记条目（Dave/dave）");
    accounts->Add(host, "dave", "tok-dave2");
    Check(accounts->List(host).size() == beforeCase && accounts->TokenFor(host, "DAVE") == "tok-dave2",
          "Add 忽略大小写去重（dave 覆盖 Dave，不新增条目）");
    session->Set(host, "DAVE", "tok-dave2");
    accounts->Add(host, "dave");  // 旧重载：当前会话与账号仅大小写不同也应写入
    Check(accounts->TokenFor(host, "dave") == "tok-dave2",
          "旧 Add(host,user) 忽略大小写匹配当前会话并写入");
  }
}

// ---------------- 包内静态资源（t94） ----------------

void TestAssetLoader()
{
  Section("包内静态资源 IAssetLoader（t94）");
  FakeBitmapFactory bitmaps;
  std::mutex warnMutex;
  std::vector<std::string> warnings;
  std::atomic<int> reads{0};
  std::atomic<int> decodes{0};

  auto reader = [&](std::string const& name, std::string& bytes, std::string& detail) -> bool {
    ++reads;
    // 自测环境没有 UWP 包：资产已入库在 NasCinema/Assets（2026-12-06 从旧 C# 工程迁入）。
    const std::string candidates[] = {std::string("NasCinema/") + name};
    for (auto const& path : candidates)
    {
      std::ifstream file(path, std::ios::binary);
      if (!file)
        continue;
      bytes.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
      if (bytes.empty())
      {
        detail = "empty file";
        return false;
      }
      return true;
    }
    detail = "hr=0x80070002 (not found)";
    return false;
  };
  auto decoder = [&](std::string const& bytes, ui::ImageBuffer& out, std::string& detail) {
    ++decodes;
    return ui::services::DecodePngToImage(bytes, out, detail);
  };
  auto warn = [&](std::string const& line) {
    std::lock_guard<std::mutex> lock(warnMutex);
    warnings.push_back(line);
  };

  ui::services::AssetLoaderImpl loader(bitmaps, reader, decoder, warn);

  // 1) 原始字节读（字体；构建脚本复制进 NasCinema/Assets/fn/icon.ttf）
  std::string font;
  Check(loader.Read("Assets/fn/icon.ttf", font), "Read icon.ttf");
  Check(font.size() == 233400, "icon.ttf 字节数 233400", std::to_string(font.size()));

  // 2) 真实 PNG 解码 + 尺寸（NasCinema/Assets/fn/logo.png，已入库）
  auto logo = loader.LoadBitmap("Assets/fn/logo.png");
  Check(logo != nullptr && logo->Width() == 1024 && logo->Height() == 170,
        "logo.png 尺寸 1024x170",
        logo ? std::to_string(logo->Width()) + "x" + std::to_string(logo->Height()) : "null");
  Check(bitmaps.uploads.load() == 1 && decodes.load() == 1, "首次加载解码/上传各 1 次",
        "uploads=" + std::to_string(bitmaps.uploads.load()) + " decodes=" +
            std::to_string(decodes.load()));

  // 3) 同一 name 第二次：命中缓存，不重复解码/上传
  auto logoAgain = loader.LoadBitmap("Assets/fn/logo.png");
  Check(logoAgain == logo, "缓存返回同一 bitmap 指针");
  Check(bitmaps.uploads.load() == 1 && decodes.load() == 1,
        "缓存命中不重复解码/上传",
        "uploads=" + std::to_string(bitmaps.uploads.load()) + " decodes=" +
            std::to_string(decodes.load()));

  // 4) 包内已有 PNG（Image 项）
  auto square = loader.LoadBitmap("Assets/Square150x150Logo.png");
  Check(square != nullptr && square->Width() == 150 && square->Height() == 150,
        "Square150x150Logo.png 尺寸 150x150",
        square ? std::to_string(square->Width()) + "x" + std::to_string(square->Height())
               : "null");

  // 5) 不存在：nullptr + 一行 WARN；失败结果也缓存（不重复读盘/刷日志）
  {
    const int readsBefore = reads.load();
    const size_t warnsBefore = warnings.size();
    auto missing = loader.LoadBitmap("Assets/fn/does-not-exist.png");
    const int readsAfterFirst = reads.load();
    const size_t warnsAfterFirst = warnings.size();
    Check(missing == nullptr, "不存在资源返回 nullptr");
    Check(warnings.size() == warnsBefore + 1, "不存在资源写一行 WARN",
          std::to_string(warnings.size() - warnsBefore));
    if (warnings.size() > warnsBefore)
    {
      const std::string& line = warnings.back();
      Check(line.find("WARN asset") != std::string::npos &&
                line.find("does-not-exist.png") != std::string::npos &&
                line.find("hr=") != std::string::npos,
            "WARN 含资源名与 hr", line);
    }
    auto missingAgain = loader.LoadBitmap("Assets/fn/does-not-exist.png");
    Check(missingAgain == nullptr && reads.load() == readsAfterFirst &&
              warnings.size() == warnsAfterFirst && readsAfterFirst == readsBefore + 1,
          "失败结果缓存（不再读盘/刷日志）",
          "reads=" + std::to_string(reads.load() - readsAfterFirst) + " warns=" +
              std::to_string(warnings.size() - warnsAfterFirst));
  }

  // 6) 路径穿越/绝对路径/盘符：拒绝且不触达 reader
  {
    const int readsBefore = reads.load();
    const size_t warnsBefore = warnings.size();
    std::string ignored;
    Check(!loader.Read("Assets/../authx.json", ignored), "拒绝 ..（Read）");
    Check(loader.LoadBitmap("Assets/../authx.json") == nullptr, "拒绝 ..（LoadBitmap）");
    Check(!loader.Read("Assets\\..\\authx.json", ignored), "拒绝反斜杠 ..");
    Check(!loader.Read("/Assets/fn/logo.png", ignored), "拒绝绝对路径");
    Check(!loader.Read("C:/Windows/notepad.exe", ignored), "拒绝盘符");
    Check(reads.load() == readsBefore, "非法路径未触达 reader",
          std::to_string(reads.load() - readsBefore));
    Check(warnings.size() == warnsBefore + 5, "每次拒绝都写一行 WARN",
          std::to_string(warnings.size() - warnsBefore));
    if (warnings.size() > warnsBefore)
      Check(warnings.back().find("拒绝非法路径") != std::string::npos, "WARN 标注非法路径",
            warnings.back());
  }

  // 7) 非法 PNG（字节垃圾）→ nullptr + 解码 WARN
  {
    ui::services::AssetLoaderImpl badLoader(
        bitmaps,
        [](std::string const&, std::string& bytes, std::string&) {
          bytes = "not a png";
          return true;
        },
        decoder,
        [](std::string const&) {});
    Check(badLoader.LoadBitmap("Assets/fn/bad.png") == nullptr, "非法 PNG 返回 nullptr");
  }
}

} // namespace

int main(int argc, char** argv)
{
  std::setvbuf(stdout, nullptr, _IONBF, 0); // 崩溃时也能看到最后一行
  std::printf("NasCinema services selfcheck\n");

  // item/watched、item/favorite 的 data 是 bool；官方 UI 只在 data==true 时更新。
  // 解析层要保留 bool，不能按「只接受对象/数组」丢掉。
  {
    auto yes = ui::services::ParseApiResponse(true, 200, R"({"code":0,"data":true})", "");
    Check(yes.Ok() && yes.Data() && yes.Data()->IsBool() && yes.Data()->AsBool(),
          "ParseApiResponse：保留 data=true");
    auto no = ui::services::ParseApiResponse(true, 200, R"({"code":0,"data":false})", "");
    Check(no.Ok() && no.Data() && no.Data()->IsBool() && !no.Data()->AsBool(),
          "ParseApiResponse：保留 data=false");
  }

  std::string lossyPath = argc > 1 ? argv[1] : "tmp/参考项目/_apktool/res/mipmap-hdpi/ic_launcher.webp";
  std::string losslessPath = "tmp/svc-ref/lossless.webp";

  TestAuthx();
  TestJson();
  TestModels();
  TestStores();
  TestAccountBookToken();
  TestLoginFinish();
  TestTokenCheck();
  TestPosterLoader();
  TestImageBlur();
  TestAssetLoader();
  TestImages(lossyPath, losslessPath);
  TestQr();
  TestMdns();
  TestVodApi();

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}

#endif // FNT_SERVICES_SELFCHECK_MAIN
