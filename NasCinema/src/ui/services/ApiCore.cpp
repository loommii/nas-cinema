// SPDX-License-Identifier: AGPL-3.0-or-later
// API 请求构建与响应分类实现。见 ApiCore.h。

#include "ui/services/ApiCore.h"

#include "ui/services/Json.h"
#include "ui/services/TextUtil.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <mutex>

namespace ui::services
{
namespace
{

bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix)
{
  if (text.size() < prefix.size())
    return false;
  for (size_t i = 0; i < prefix.size(); ++i)
  {
    if (std::tolower(static_cast<unsigned char>(text[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i])))
      return false;
  }
  return true;
}

std::string Trim(std::string_view text)
{
  size_t begin = 0;
  size_t end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])))
    ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
    --end;
  return std::string(text.substr(begin, end - begin));
}

int ParseVersionSegment(std::string_view text)
{
  const std::string trimmed = Trim(text);
  if (trimmed.empty())
    return 0;
  int value = 0;
  const auto result =
      std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
  if (result.ec != std::errc() || result.ptr != trimmed.data() + trimmed.size())
    return 0;
  return value;
}

std::vector<std::string_view> SplitDots(std::string_view text)
{
  std::vector<std::string_view> parts;
  size_t start = 0;
  while (start <= text.size())
  {
    const size_t dot = text.find('.', start);
    parts.push_back(text.substr(
        start, dot == std::string_view::npos ? std::string_view::npos : dot - start));
    if (dot == std::string_view::npos)
      break;
    start = dot + 1;
  }
  return parts;
}

} // namespace

std::string ApiResult::ToString() const
{
  if (!transportOk)
    return "网络错误：" + error;
  return "code=" + std::to_string(code) + " msg=" + msg;
}

ApiResult ParseApiResponse(bool transportOk, int status, std::string body,
                           std::string transportError)
{
  ApiResult result;
  result.transportOk = transportOk;
  result.status = status;
  result.error = std::move(transportError);
  result.raw = std::move(body);

  if (!transportOk)
    return result;

  if (status < 200 || status >= 300)
  {
    if (result.error.empty())
      result.error = "HTTP " + std::to_string(status);
    return result;
  }

  JsonReader reader;
  auto root = reader.Parse(result.raw);
  if (!root || !root->IsObject())
  {
    result.error = "响应不是合法 JSON";
    return result;
  }

  result.code = static_cast<int>(root->Find("code") ? root->Find("code")->AsNumber() : -1);
  if (auto const* msg = root->Find("msg"))
    result.msg = msg->AsString();
  else if (auto const* message = root->Find("message"))
    result.msg = message->AsString();

  ui::IJsonValue const* data = root->Find("data");
  if (data && !data->IsNull())
  {
    // 对象/数组对应 C# 的 Data/DataArray；bool 是 item/watched、item/favorite
    // 这类写操作的确认值，官方只在 data==true 时才更新 UI。
    if (!(data->IsObject() || data->IsArray() || data->IsBool()))
      data = nullptr;
  }
  else
  {
    data = nullptr;
  }
  result.SetRoot(std::move(root), data);
  return result;
}

std::string NormalizeHost(std::string_view input)
{
  std::string text = Trim(input);
  if (text.empty())
    return std::string();
  if (!StartsWithIgnoreCase(text, "http://") && !StartsWithIgnoreCase(text, "https://"))
    text = "http://" + text;
  while (!text.empty() && text.back() == '/')
    text.pop_back();
  const size_t slashV = text.find("/v");
  if (slashV != std::string::npos && slashV > 0)
    text.resize(slashV);
  return text;
}

int CompareVersion(std::string_view a, std::string_view b)
{
  const auto partsA = SplitDots(a);
  const auto partsB = SplitDots(b);
  const size_t count = std::max(partsA.size(), partsB.size());
  for (size_t i = 0; i < count; ++i)
  {
    const int x = i < partsA.size() ? ParseVersionSegment(partsA[i]) : 0;
    const int y = i < partsB.size() ? ParseVersionSegment(partsB[i]) : 0;
    if (x != y)
      return x < y ? -1 : 1;
  }
  return 0;
}

BuiltRequest BuildApiRequest(ApiSession const& session, std::string_view method,
                             std::string_view pathAndQuery, std::string_view jsonBody)
{
  BuiltRequest out;
  if (session.host.empty())
  {
    out.error = "服务器地址为空";
    return out;
  }
  if (!session.authx.Valid())
  {
    // 与 C# 一致：口令缺失是打包错误，不应静默降级成 invalid sign。
    out.error = "缺少 Authx 口令（Assets/authx.json）";
    return out;
  }

  std::string path{pathAndQuery};
  if (path.empty() || path.front() != '/')
    path.insert(path.begin(), '/');

  HttpRequestSpec spec;
  spec.method = std::string(method);
  spec.url = session.host + path;
  spec.body.assign(jsonBody.data(), jsonBody.size());
  spec.timeoutMs = 15000;

  spec.headers.emplace_back("Authx", session.authx.Header(path, spec.body));
  if (spec.headers.back().second.empty())
  {
    out.error = "Authx 签名失败（口令为空）";
    return out;
  }
  spec.headers.emplace_back("Cookie", "mode=relay");
  if (!session.token.empty())
    spec.headers.emplace_back("Authorization", session.token);
  if (!spec.body.empty())
    spec.headers.emplace_back("Content-Type", "application/json; charset=utf-8");

  out.ok = true;
  out.spec = std::move(spec);
  return out;
}

std::string BuildImageUrl(std::string_view host, std::string_view posterPath, int width)
{
  if (posterPath.empty() || host.empty())
    return std::string();
  std::string url{host};
  url += "/v/api/v1/sys/img";
  url += posterPath;
  url += "?w=";
  url += std::to_string(width);
  return url;
}

BuiltRequest BuildImageRequest(ApiSession const& session, std::string_view posterPath, int width)
{
  static constexpr std::string_view kPrefix = "/v/api/v1/sys/img";
  if (posterPath.empty())
  {
    BuiltRequest out;
    out.error = "海报路径为空";
    return out;
  }
  std::string path{kPrefix};
  path += posterPath;
  path += "?w=";
  path += std::to_string(width);
  // 海报只需 GET 头；签名规则与普通 GET 相同（`.claude/rules/architecture.md` 请求链路①要求图片也各签一次）。
  return BuildApiRequest(session, "GET", path, std::string_view());
}

bool AuthFailureGate::Handle(ApiResult const& result, std::string_view requestToken,
                             std::string_view currentSessionToken, bool suppressAuthFailed)
{
  if (!result.IsAuthFailure() || suppressAuthFailed || requestToken.empty())
    return false;
  // 页面可能还握着旧 token：它过期时会话早换成新 token 了，此时登出等于踢掉刚登录的用户。
  if (requestToken != currentSessionToken)
    return false;

  std::function<void()> handler;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_handled)
      return false;
    m_handled = true;
    handler = m_handler;
  }
  if (handler)
  {
    try
    {
      handler();
    }
    catch (...)
    {
    }
  }
  return true;
}

} // namespace ui::services
