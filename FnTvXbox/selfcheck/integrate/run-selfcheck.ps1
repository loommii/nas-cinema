# 集成自测（t10）：真实解码 → 零拷贝 → 转换链。
# 用 cl 直接编成控制台程序，不依赖 UWP 工程，也不进 FnTvXbox.exe。
# 用法：FnTvXbox\selfcheck\integrate\run-selfcheck.cmd [素材路径]
#
# 与 render 自测的差别：那边用手搓的合成帧，这边用 codec 层的真实解码输出，
# 所以能回答 t7 遗留的「P010 真链路」问题。

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
Push-Location $root
try {
  if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vcvars = $null
    foreach ($p in @(
        'C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat',
        "${env:ProgramFiles}\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat")) {
      if (Test-Path $p) { $vcvars = $p; break }
    }
    if (-not $vcvars) { Write-Host '找不到 vcvars64.bat' -ForegroundColor Red; exit 1 }
    $lines = cmd /c "`"$vcvars`" >nul && set"
    foreach ($line in $lines) {
      $i = $line.IndexOf('=')
      if ($i -gt 0) { Set-Item -Path "env:$($line.Substring(0,$i))" -Value $line.Substring($i+1) }
    }
  }

  $out = Join-Path $PSScriptRoot 'out'
  New-Item -ItemType Directory -Force -Path $out, (Join-Path $out 'obj') | Out-Null

  # 只编这条链需要的 TU：输入 → 解封装 → 解码 → 缓冲/契约。
  # 渲染侧的 DXVA-HD 协商在 render 自测里已验，这里验的是「真实解码输出能不能喂进去」。
  $sources = @(
    'FnTvXbox\selfcheck\integrate\IntegrateSelfCheck.cpp',
    'FnTvXbox\src\kodi\platform\CriticalSection.cpp',
    'FnTvXbox\src\kodi\platform\DVDMessage.cpp',
    'FnTvXbox\src\kodi\platform\DVDMessageQueue.cpp',
    'FnTvXbox\src\kodi\platform\DemuxPacketUtils.cpp',
    'FnTvXbox\src\kodi\platform\Event.cpp',
    'FnTvXbox\src\kodi\platform\ServiceBroker.cpp',
    'FnTvXbox\src\kodi\platform\StringUtils.cpp',
    'FnTvXbox\src\kodi\platform\SysInfo.cpp',
    'FnTvXbox\src\kodi\platform\Thread.cpp',
    'FnTvXbox\src\kodi\input\FileInputStream.cpp',
    'FnTvXbox\src\kodi\input\HttpInputStream.cpp',
    'FnTvXbox\src\kodi\input\Authx.cpp',
    'FnTvXbox\src\kodi\input\Md5.cpp',
    'FnTvXbox\src\kodi\input\Url.cpp',
    'FnTvXbox\src\kodi\demux\DVDDemuxFFmpeg.cpp',
    'FnTvXbox\src\kodi\demux\DVDDemuxFFmpegStreams.cpp',
    'FnTvXbox\src\kodi\demux\DVDStreamInfo.cpp',
    'FnTvXbox\src\kodi\demux\DemuxUtils.cpp',
    'FnTvXbox\src\kodi\codec\DVDVideoCodecFFmpeg.cpp',
    'FnTvXbox\src\kodi\codec\DVDVideoCodecFFmpegPicture.cpp',
    'FnTvXbox\src\kodi\codec\DXVA.cpp',
    'FnTvXbox\src\kodi\codec\DXVAContext.cpp',
    'FnTvXbox\src\kodi\codec\DVDFactoryCodec.cpp',
    'FnTvXbox\src\kodi\codec\DVDAudioCodecFFmpeg.cpp',
    'FnTvXbox\src\kodi\buffer\VideoBuffer.cpp',
    'FnTvXbox\src\kodi\buffer\VideoPicture.cpp',
    'FnTvXbox\src\kodi\player\ProcessInfo.cpp',
    'FnTvXbox\src\kodi\audio\AudioFormat.cpp',
    'FnTvXbox\src\kodi\render\dx\D3DResource.cpp',
    'FnTvXbox\src\Log.cpp'
  )

  $ff = Join-Path $root 'tmp\ffmpeg-uwp'
  $libs = @(
    "$ff\lib\libavformat.a", "$ff\lib\libavcodec.a", "$ff\lib\libswresample.a",
    "$ff\lib\libswscale.a", "$ff\lib\libavutil.a", "$ff\lib\libavfilter.a",
    "$ff\lib\libpostproc.a"
  ) | Where-Object { Test-Path $_ }

  $exe = Join-Path $out 'IntegrateSelfCheck.exe'
  Write-Host "[1/2] 编译 ..." -ForegroundColor Cyan
  & cl.exe /nologo /std:c++17 /permissive- /utf-8 /EHsc /MD /O2 /W3 /DNOMINMAX `
    /I FnTvXbox\src /I "$ff\include" `
    /Fo"$out\obj\\" /Fe"$exe" `
    @sources `
    @libs `
    /link /SUBSYSTEM:CONSOLE bcrypt.lib secur32.lib crypt32.lib ws2_32.lib d3d11.lib dxgi.lib mfplat.lib mfuuid.lib windowsapp.lib RuntimeObject.lib ole32.lib mfreadwrite.lib wmcodecdspuuid.lib
  if ($LASTEXITCODE -ne 0) { Write-Host "编译失败（$LASTEXITCODE）" -ForegroundColor Red; exit $LASTEXITCODE }

  Write-Host "[2/2] 运行 ..." -ForegroundColor Cyan
  $media = if ($args.Count -gt 0) { $args[0] } else { 'tmp\probe-test.mp4' }
  & $exe $media
  # 显式取一次再退出：直接 exit $LASTEXITCODE 在 cmd 包装下会丢掉真实码。
  $code = $LASTEXITCODE
  exit $code
} finally { Pop-Location }
