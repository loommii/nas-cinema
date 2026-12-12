// SPDX-License-Identifier: AGPL-3.0-or-later
// PNG 解码实现（Windows.Graphics.Imaging / WIC）。见 PngDecode.h。

#include "ui/services/PngDecode.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>

#include <cstdio>
#include <exception>
#include <memory>
#include <utility>
#include <vector>

namespace ui::services
{
namespace
{

using winrt::Windows::Graphics::Imaging::BitmapAlphaMode;
using winrt::Windows::Graphics::Imaging::BitmapDecoder;
using winrt::Windows::Graphics::Imaging::BitmapPixelFormat;
using winrt::Windows::Storage::Streams::Buffer;
using winrt::Windows::Storage::Streams::DataReader;
using winrt::Windows::Storage::Streams::DataWriter;
using winrt::Windows::Storage::Streams::InMemoryRandomAccessStream;

std::string HresultText(winrt::hresult_error const& error)
{
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "hr=0x%08X ", static_cast<unsigned>(error.code()));
  return std::string(buffer) + winrt::to_string(error.message());
}

} // namespace

bool DecodePngToImage(std::string const& bytes, ui::ImageBuffer& out, std::string& detail)
{
  out = ui::ImageBuffer{};
  if (bytes.empty())
  {
    detail = "empty file";
    return false;
  }

  // UWP UI 线程已是 STA；桌面自测需要自己初始化。重复初始化返回 RPC_E_CHANGED_MODE，忽略。
  try
  {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
  }
  catch (...)
  {
  }

  try
  {
    InMemoryRandomAccessStream stream;
    DataWriter writer(stream.GetOutputStreamAt(0));
    writer.WriteBytes(winrt::array_view<uint8_t const>(
        reinterpret_cast<uint8_t const*>(bytes.data()),
        reinterpret_cast<uint8_t const*>(bytes.data()) + bytes.size()));
    writer.StoreAsync().get();
    writer.FlushAsync().get();
    writer.DetachStream();
    stream.Seek(0);

    BitmapDecoder decoder = BitmapDecoder::CreateAsync(stream).get();
    auto frame = decoder.GetFrameAsync(0).get();
    auto software = frame.GetSoftwareBitmapAsync(BitmapPixelFormat::Bgra8,
                                                 BitmapAlphaMode::Straight)
                        .get();
    const uint32_t width = static_cast<uint32_t>(software.PixelWidth());
    const uint32_t height = static_cast<uint32_t>(software.PixelHeight());
    if (width == 0 || height == 0 || width > 8192 || height > 8192)
    {
      detail = "bad dimensions " + std::to_string(width) + "x" + std::to_string(height);
      return false;
    }

    const size_t byteCount = static_cast<size_t>(width) * height * 4;
    Buffer buffer(static_cast<uint32_t>(byteCount));
    software.CopyToBuffer(buffer);
    buffer.Length(static_cast<uint32_t>(byteCount));

    std::vector<uint8_t> pixels(byteCount);
    DataReader reader = DataReader::FromBuffer(buffer);
    reader.ReadBytes(winrt::array_view<uint8_t>(pixels.data(), pixels.data() + pixels.size()));

    out.width = static_cast<int>(width);
    out.height = static_cast<int>(height);
    out.stride = static_cast<int>(width * 4);
    out.bgra = std::make_shared<const std::string>(
        reinterpret_cast<char const*>(pixels.data()), pixels.size());
    return true;
  }
  catch (winrt::hresult_error const& error)
  {
    detail = HresultText(error);
    return false;
  }
  catch (std::exception const& error)
  {
    detail = error.what();
    return false;
  }
  catch (...)
  {
    detail = "unknown exception";
    return false;
  }
}

} // namespace ui::services
