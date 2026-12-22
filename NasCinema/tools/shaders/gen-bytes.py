# -*- coding: utf-8 -*-
# SPDX-License-Identifier: AGPL-3.0-or-later
"""把 .cso 字节码转成 C 头（*ShaderBytes.h）。由 rebuild-all.cmd 调用。

为什么单独成脚本：字节码是二进制，手工粘贴易错；换 fxc 版本或改 .hlsl 后必须重跑，
产物（.cso）不入库，只有生成的 .h 入库（它们是编译进 exe 的最终形态）。
"""
import os

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))

TARGETS = [
    # (cso 文件名, C 数组名, 输出头路径, 头部说明)
    ('subtitle_vs.cso', 'kSubtitleVS',
     r'NasCinema\src\kodi\render\overlay\SubtitleShaderBytes.h', None),
    ('subtitle_ps.cso', 'kSubtitlePS',
     r'NasCinema\src\kodi\render\overlay\SubtitleShaderBytes.h', None),
    ('subtitle_image_ps.cso', 'kSubtitleImagePS',
     r'NasCinema\src\kodi\render\overlay\SubtitleShaderBytes.h', None),
    ('output_vs.cso', 'kOutputShaderVS',
     r'NasCinema\src\kodi\render\dx\OutputShaderBytes.h', None),
    ('output_ps.cso', 'kOutputShaderPS',
     r'NasCinema\src\kodi\render\dx\OutputShaderBytes.h', None),
    ('selfcheck_vs.cso', 'kSelfcheckVS',
     r'NasCinema\selfcheck\render\SelfCheckShaderBytes.h', None),
    ('selfcheck_ps.cso', 'kSelfcheckPS',
     r'NasCinema\selfcheck\render\SelfCheckShaderBytes.h', None),
]

HEADERS = {
    r'NasCinema\src\kodi\render\overlay\SubtitleShaderBytes.h': '''// SPDX-License-Identifier: AGPL-3.0-or-later
//
// 字幕合成的 shader 字节码（离线 fxc 预编译，**不要运行时 D3DCompile**）。
// 源码 NasCinema/tools/shaders/subtitle.hlsl。重新生成：跑
//   NasCinema\\tools\\shaders\\rebuild-all.cmd
// （它调 fxc 编出 .cso，再由 gen-bytes.py 转成本文件；.cso 不入库。）
// 依据 AGENTS.md 平台事实 2：UWP 无 d3dcompiler_47，禁止运行时编译。
#pragma once
''',
    r'NasCinema\src\kodi\render\dx\OutputShaderBytes.h': '''// SPDX-License-Identifier: AGPL-3.0-or-later
//
// 输出 shader 的字节码（离线 fxc 预编译，**禁止运行时 D3DCompile**）。
// 源码 NasCinema/tools/shaders/output.hlsl（从 OutputShader.cpp 的 kShaderSource 原样提取）。
// 重新生成：跑 NasCinema\\tools\\shaders\\rebuild-all.cmd。
//
// 为什么必须离线：AGENTS.md 平台事实 2。exe 若导入 D3DCOMPILER_47.dll，UWP 沙箱可能加载失败，
// 而 COutputShader::Create 失败 → FinalOutput 什么都不画 → 整屏黑。离线字节码无此依赖。
// 判据：dumpbin /imports <exe> 不许出现 D3DCOMPILER_47.dll / D3DCompile。
#pragma once
''',
    r'NasCinema\selfcheck\render\SelfCheckShaderBytes.h': '''// SPDX-License-Identifier: AGPL-3.0-or-later
// 渲染自测的离屏合成 shader（离线 fxc 字节码，避免自测 exe 导入 d3dcompiler_47）。
// 源码 NasCinema/tools/shaders/selfcheck.hlsl。重新生成：NasCinema\\tools\\shaders\\rebuild-all.cmd。
#pragma once
''',
}


def c_array(path, name):
    data = open(path, 'rb').read()
    out = ['static const unsigned char %s[] = {' % name]
    for i in range(0, len(data), 12):
        out.append('  ' + ', '.join('0x%02x' % b for b in data[i:i + 12]) + ',')
    out.append('};')
    out.append('static const unsigned int %s_size = %d;' % (name, len(data)))
    return '\n'.join(out)


def main():
    by_header = {}
    for cso, name, header, _ in TARGETS:
        by_header.setdefault(header, []).append((cso, name))
    for header, items in by_header.items():
        parts = [HEADERS[header], '']
        for cso, name in items:
            parts.append(c_array(os.path.join(HERE, cso), name))
            parts.append('')
        full = os.path.join(ROOT, header)
        with open(full, 'w', encoding='utf-8', newline='\n') as f:
            f.write('\n'.join(parts))
        print('wrote', header)


if __name__ == '__main__':
    main()
