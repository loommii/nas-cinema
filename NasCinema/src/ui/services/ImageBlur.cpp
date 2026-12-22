// SPDX-License-Identifier: AGPL-3.0-or-later
// 高斯近似模糊实现。见 ImageBlur.h。

#include "ui/services/ImageBlur.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ui::services
{
namespace
{

// 一次盒式模糊（水平或垂直方向）。src/dst 为紧密排列的 BGRA（stride = width*4）。
void BoxPass(std::vector<uint8_t> const& src, std::vector<uint8_t>& dst, int width, int height,
             int radius, bool horizontal)
{
  const int window = radius * 2 + 1;
  const int lines = horizontal ? height : width;
  const int lineLength = horizontal ? width : height;
  const int step = horizontal ? 4 : width * 4;
  const int lineStep = horizontal ? width * 4 : 4;

  for (int line = 0; line < lines; ++line)
  {
    const int base = line * lineStep;
    for (int channel = 0; channel < 4; ++channel)
    {
      auto at = [&](int index) -> int {
        const int pos = base + std::clamp(index, 0, lineLength - 1) * step + channel;
        return src[static_cast<size_t>(pos)];
      };
      int sum = 0;
      for (int i = -radius; i <= radius; ++i) sum += at(i);
      for (int index = 0; index < lineLength; ++index)
      {
        const int out = (sum + window / 2) / window;
        dst[static_cast<size_t>(base + index * step + channel)] =
            static_cast<uint8_t>(std::clamp(out, 0, 255));
        sum += at(index + radius + 1) - at(index - radius);
      }
    }
  }
}

} // namespace

void ImageBlur::Blur(ui::ImageBuffer& image, int radius)
{
  if (radius <= 0 || image.width <= 0 || image.height <= 0 || !image.bgra || image.bgra->empty())
    return;
  const int width = image.width;
  const int height = image.height;
  const int stride = image.stride > 0 ? image.stride : width * 4;
  if (stride < width * 4 ||
      static_cast<size_t>(stride) * static_cast<size_t>(height) > image.bgra->size())
    return;

  // RenderScript 的 radius → sigma 换算，再反解三次盒式模糊的盒子宽度（奇数）。
  const double sigma = 0.4 * static_cast<double>(radius) + 0.6;
  double boxWidth = std::sqrt(4.0 * sigma * sigma + 1.0);
  if (boxWidth < 1.0) boxWidth = 1.0;
  int box = static_cast<int>(std::lround(boxWidth));
  if ((box & 1) == 0) ++box;
  const int boxRadius = (box - 1) / 2;
  if (boxRadius <= 0) return;

  const size_t tight = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
  std::vector<uint8_t> a(tight);
  std::vector<uint8_t> b(tight);
  const auto* pixels = reinterpret_cast<const uint8_t*>(image.bgra->data());
  for (int y = 0; y < height; ++y)
  {
    std::memcpy(a.data() + static_cast<size_t>(y) * width * 4,
                pixels + static_cast<size_t>(y) * stride, static_cast<size_t>(width) * 4);
  }

  // 3 次「水平 + 垂直」盒式模糊 ≈ 高斯核。
  for (int pass = 0; pass < 3; ++pass)
  {
    BoxPass(a, b, width, height, boxRadius, true);
    BoxPass(b, a, width, height, boxRadius, false);
  }

  auto out = std::make_shared<std::string>(tight, '\0');
  std::memcpy(&(*out)[0], a.data(), tight);
  image.bgra = std::move(out);
  image.stride = width * 4;
}

} // namespace ui::services
