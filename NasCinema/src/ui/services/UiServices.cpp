// SPDX-License-Identifier: AGPL-3.0-or-later
// IUiServices 的 UWP 装配：HTTP / JSON / 存储 / 图片解码 / QR / mDNS / 纹理工厂引用。
// 与 IUiServices.h。

#include "ui/services/UwpFactories.h"

#include "ui/services/AssetLoader.h"
#include "ui/services/Authx.h"
#include "ui/services/ImageDecoderUwp.h"
#include "ui/services/Json.h"
#include "ui/services/LocalStateStorage.h"
#include "ui/services/PosterLoader.h"
#include "ui/services/Qr.h"
#include "ui/services/VodApi.h"

#include <winrt/Windows.ApplicationModel.h>

#include <cstdio>
#include <memory>
#include <string>
#include <utility>

namespace ui::services
{
namespace
{

class JsonReaderAdapter final : public ui::IJsonReader
{
public:
  std::shared_ptr<ui::IJsonValue> Parse(std::string_view text) override
  {
    return m_reader.Parse(text);
  }

private:
  JsonReader m_reader;
};

class QrEncoderAdapter final : public ui::IQrEncoder
{
public:
  ui::QrMatrix Encode(std::string_view text) override { return QrEncoder::Encode(text); }
};

class UiServicesImpl final : public ui::IUiServices
{
public:
  explicit UiServicesImpl(ui::IBitmapFactory& bitmaps)
      : m_bitmaps(bitmaps),
        m_http(CreateHttpClientUwp()),
        m_storage(CreateLocalStateStorage()),
        m_images(CreateImageDecoderUwp()),
        m_discovery(CreateServerDiscoveryUwp()),
        m_assets(ui::CreateAssetLoader(m_bitmaps)),
        m_appVersion(ReadPackageVersion())
  {
    // 海报门面：HTTP 取字节 + 解码 + 纹理上传 + LRU（t84）。口令只读一次；
    // 缺失时门面仍存在，请求会失败（屏幕显示占位），不阻塞启动。
    std::string error;
    m_posters = std::make_unique<PosterLoaderImpl>(*m_http, *m_images, m_bitmaps, *m_storage,
                                                   LoadAuthxCredentialsFromPackage(&error));
  }

  ui::IHttpClient& Http() override { return *m_http; }
  ui::IJsonReader& Json() override { return m_json; }
  ui::IStorage& Storage() override { return *m_storage; }
  ui::IImageDecoder& Images() override { return *m_images; }
  ui::IQrEncoder& Qr() override { return m_qr; }
  ui::IServerDiscovery& Discovery() override { return *m_discovery; }
  ui::IBitmapFactory& Bitmaps() override { return m_bitmaps; }
  ui::IPosterLoader& Posters() override { return *m_posters; }
  ui::IAssetLoader& Assets() override { return *m_assets; }
  std::string AppVersion() override { return m_appVersion; }

private:
  // 读不到 Package 时（桌面自测、非打包环境）返回空串，由屏幕决定怎么显示缺失。
  static std::string ReadPackageVersion()
  {
    try
    {
      const auto v = winrt::Windows::ApplicationModel::Package::Current().Id().Version();
      char buf[32]{};
      std::snprintf(buf, sizeof buf, "%u.%u.%u.%u", v.Major, v.Minor, v.Build, v.Revision);
      return buf;
    }
    catch (...)
    {
      // 桌面自测/非打包环境拿不到 Package：返回空串，屏幕按缺失处理。
      return {};
    }
  }

  ui::IBitmapFactory& m_bitmaps;
  std::unique_ptr<ui::IHttpClient> m_http;
  std::unique_ptr<ui::IStorage> m_storage;
  std::unique_ptr<ui::IImageDecoder> m_images;
  std::unique_ptr<ui::IServerDiscovery> m_discovery;
  std::unique_ptr<ui::IPosterLoader> m_posters;
  std::unique_ptr<ui::IAssetLoader> m_assets;
  std::string m_appVersion;
  JsonReaderAdapter m_json;
  QrEncoderAdapter m_qr;
};

} // namespace
} // namespace ui::services

namespace ui
{

std::unique_ptr<IUiServices> CreateUiServices(IBitmapFactory& bitmaps)
{
  return std::make_unique<services::UiServicesImpl>(bitmaps);
}

std::unique_ptr<IVodApi> CreateVodApi(IUiServices& services, ISession& session)
{
  // 口令在首次用到时加载（文件不存在也不崩；请求会带明确的「缺少 Authx 口令」错误）。
  std::string error;
  services::AuthxCredentials credentials =
      services::LoadAuthxCredentialsFromPackage(&error);
  return services::CreateVodApiWithCredentials(services, session, std::move(credentials));
}

} // namespace ui
