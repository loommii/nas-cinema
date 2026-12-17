// SPDX-License-Identifier: AGPL-3.0-or-later
//
// 选轨能力闸门的纯函数断言（桌面 cl 直编，不进 UWP 包）。
//
// 跑法见同目录 run-selfcheck.cmd。
#include "ui/screens/SubtitleGate.h"

#include <cstdio>

namespace
{
int g_failures = 0;

void Check(bool ok, char const* what)
{
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}
} // namespace

int main()
{
  using ui::IsSupportedTextSubtitleFormat;

  std::printf("=== SubtitleGate 自测 ===\n");

  // 解析器真实支持的格式放行（含 WebVTT）。
  for (char const* f : {"srt", "ass", "ssa", "sub", "mpl2", "vplayer", "smi", "sami", "vtt"})
  {
    std::printf("  case %s\n", f);
    Check(IsSupportedTextSubtitleFormat(f), "白名单格式放行");
  }
  // 大小写不敏感。
  Check(IsSupportedTextSubtitleFormat("SRT"), "大写扩展名放行");
  Check(IsSupportedTextSubtitleFormat("VTT"), "大写 VTT 放行");
  // 不支持的格式拒绝。
  Check(!IsSupportedTextSubtitleFormat("sup"), "sup（图像）拒绝");
  Check(!IsSupportedTextSubtitleFormat("idx"), "idx 拒绝");
  Check(!IsSupportedTextSubtitleFormat("bin"), "bin 拒绝");
  // 空格式按内容嗅探，不拦。
  Check(IsSupportedTextSubtitleFormat(""), "空 format 不拦");

  std::printf("=== %s（%d 个失败）===\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
  return g_failures == 0 ? 0 : 1;
}
