# 渲染层桌面自测（t6）。用 cl 直接编成控制台程序，不依赖 UWP 工程，也不进 NasCinema.exe。
# 产出：NasCinema\selfcheck\render\out\RenderSelfCheck.exe 与同目录 *.png（出图证据）
# 用法：NasCinema\selfcheck\render\run-selfcheck.cmd  （或 powershell -File 本文件）

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
Push-Location $root
try {
  # cl.exe 不在 PATH 上：先导入 VS 的开发者环境（只需一次，写进本进程环境变量）
  if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vcvars = $null
    foreach ($p in @(
        'C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat',
        "${env:ProgramFiles}\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        "${env:ProgramFiles}\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat",
        "${env:ProgramFiles}\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat")) {
      if (Test-Path $p) { $vcvars = $p; break }
    }
    if (-not $vcvars) { Write-Host '找不到 vcvars64.bat，先把 VS 2022 的开发者环境装好。' -ForegroundColor Red; exit 1 }

    $lines = cmd /c "`"$vcvars`" >nul && set"
    foreach ($line in $lines) {
      $i = $line.IndexOf('=')
      if ($i -gt 0) {
        $name = $line.Substring(0, $i)
        $value = $line.Substring($i + 1)
        Set-Item -Path "env:$name" -Value $value
      }
    }
  }

  $out = Join-Path $PSScriptRoot 'out'
  New-Item -ItemType Directory -Force -Path $out, (Join-Path $out 'obj') | Out-Null

  $sources = @(
    'NasCinema\selfcheck\render\RenderSelfCheck.cpp',
    'NasCinema\src\kodi\render\BaseRenderer.cpp',
    'NasCinema\src\kodi\render\DisplaySettings.cpp',
    'NasCinema\src\kodi\render\Geometry.cpp',
    'NasCinema\src\kodi\render\Resolution.cpp',
    'NasCinema\src\kodi\render\RenderFactory.cpp',
    'NasCinema\src\kodi\render\RenderManager.cpp',
    # 字幕合成（M3）：RenderManager 的 gui 分支引用 CSubtitleRenderer，
    # 不编这一份会 LNK2019（Configure/Render/HasOverlay/AddOverlay/SetVideoRect 全缺）。
    'NasCinema\src\kodi\render\overlay\SubtitleRenderer.cpp',
    # SubtitleRenderer 依赖：overlay 容器 + libass 封装（M2/M3 新增）
    'NasCinema\src\kodi\player\overlay\DVDOverlayContainer.cpp',
    'NasCinema\src\kodi\player\subtitles\DVDSubtitlesLibass.cpp',
    'NasCinema\src\kodi\player\subtitles\SubtitlesAdapter.cpp',
    'NasCinema\src\kodi\buffer\VideoBuffer.cpp',
    'NasCinema\src\kodi\buffer\VideoPicture.cpp',
    'NasCinema\src\kodi\render\dx\D3DResource.cpp',
    'NasCinema\src\kodi\render\dx\DXVAEnumeratorHD.cpp',
    'NasCinema\src\kodi\render\dx\DXVAHD.cpp',
    'NasCinema\src\kodi\render\dx\OutputShader.cpp',
    'NasCinema\src\kodi\render\dx\RendererBase.cpp',
    # #143：RendererBase 的 Dolby Vision 路径引用 CDolbyVisionEffect（MF 渲染 effect MFT）
    'NasCinema\src\kodi\render\dx\DolbyVisionEffect.cpp',
    'NasCinema\src\kodi\render\dx\RendererDXVA.cpp',
    'NasCinema\src\kodi\render\dx\RendererSoftware.cpp',
    'NasCinema\src\kodi\render\dx\ToneMappers.cpp',
    'NasCinema\src\kodi\platform\CriticalSection.cpp',
    'NasCinema\src\kodi\platform\Event.cpp',
    'NasCinema\src\kodi\platform\Thread.cpp',
    'NasCinema\src\kodi\platform\KodiLog.cpp',
    'NasCinema\src\kodi\platform\StringUtils.cpp',
    'NasCinema\src\kodi\platform\ServiceBroker.cpp',
    'NasCinema\src\kodi\platform\DVDMessage.cpp',
    'NasCinema\src\kodi\platform\DVDMessageQueue.cpp',
    'NasCinema\src\kodi\platform\DemuxPacketUtils.cpp'
  )

  $clArgs = @(
    '/nologo', '/std:c++17', '/permissive-', '/utf-8', '/EHsc', '/MD', '/O2', '/W3',
    '/DNOMINMAX', '/D_WIN32_WINNT=0x0A00', '/DUNICODE', '/D_UNICODE',
    '/I', 'NasCinema\src', '/I', 'NasCinema\selfcheck\render', '/I', 'tmp\ffmpeg-uwp-9.0.2\include', '/I', 'tmp\libass-uwp\include',
    "/Fo:$out\obj\", "/Fe:$out\RenderSelfCheck.exe"
  ) + $sources + @('/link', 'd3d11.lib', 'dxgi.lib', 'windowscodecs.lib',
                   'ole32.lib', 'uuid.lib', 'dwrite.lib', 'bcrypt.lib',
                   'tmp\libass-uwp\lib\libass.a', 'tmp\libass-uwp\lib\libharfbuzz.a',
                   'tmp\libass-uwp\lib\freetype.lib', 'tmp\libass-uwp\lib\libfribidi.a',
                   # RendererSoftware.cpp 用 libswscale 做 YUV→RGB；只链 swscale + avutil。
                   'tmp\ffmpeg-uwp-9.0.2\lib\swscale.lib', 'tmp\ffmpeg-uwp-9.0.2\lib\avutil.lib', 'd3d12.lib',
                   # #143：DolbyVisionEffect 用 MF（MFTEnumEx / MFCreateDXGIDeviceManager / MFCreateSample 等）
                   # 与 WinRT 激活/错误 API（DisplayInformation；windowsapp.lib 提供 WINRT_IMPL_*）
                   'mfplat.lib', 'mfuuid.lib', 'windowsapp.lib')

  & cl.exe @clArgs
  if ($LASTEXITCODE -ne 0) { Write-Host '编译失败。' -ForegroundColor Red; exit 1 }

  Write-Host "`n===== 运行自测 ====="
  & (Join-Path $out 'RenderSelfCheck.exe')
  exit $LASTEXITCODE
}
finally {
  Pop-Location
}