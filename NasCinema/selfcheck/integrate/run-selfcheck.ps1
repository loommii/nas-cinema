# 集成自测（t10）：真实解码 → 零拷贝 → 转换链。
# 用 cl 直接编成控制台程序，不依赖 UWP 工程，也不进 NasCinema.exe。
# 用法：NasCinema\selfcheck\integrate\run-selfcheck.cmd [素材路径]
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
    'NasCinema\selfcheck\integrate\IntegrateSelfCheck.cpp',
    'NasCinema\src\kodi\platform\CriticalSection.cpp',
    'NasCinema\src\kodi\platform\DVDMessage.cpp',
    'NasCinema\src\kodi\platform\DVDMessageQueue.cpp',
    'NasCinema\src\kodi\platform\DemuxPacketUtils.cpp',
    'NasCinema\src\kodi\platform\Event.cpp',
    'NasCinema\src\kodi\platform\ServiceBroker.cpp',
    'NasCinema\src\kodi\platform\StringUtils.cpp',
    'NasCinema\src\kodi\platform\SysInfo.cpp',
    'NasCinema\src\kodi\platform\Thread.cpp',
    'NasCinema\src\kodi\input\FileInputStream.cpp',
    'NasCinema\src\kodi\input\MemoryInputStream.cpp',
    'NasCinema\src\kodi\input\HttpInputStream.cpp',
    'NasCinema\src\kodi\input\Authx.cpp',
    'NasCinema\src\kodi\input\Md5.cpp',
    'NasCinema\src\kodi\input\Url.cpp',
    'NasCinema\src\kodi\demux\DVDDemuxFFmpeg.cpp',
    'NasCinema\src\kodi\demux\DVDDemuxFFmpegStreams.cpp',
    'NasCinema\src\kodi\demux\DVDStreamInfo.cpp',
    'NasCinema\src\kodi\demux\DemuxUtils.cpp',
    'NasCinema\src\kodi\demux\HlsPlaylistStrip.cpp',
    'NasCinema\src\kodi\codec\DVDVideoCodecFFmpeg.cpp',
    'NasCinema\src\kodi\codec\DVDVideoCodecFFmpegPicture.cpp',
    'NasCinema\src\kodi\codec\DolbyVisionRpu.cpp',
    'NasCinema\src\kodi\codec\DXVA.cpp',
    'NasCinema\src\kodi\codec\DXVAContext.cpp',
    'NasCinema\src\kodi\codec\DVDFactoryCodec.cpp',
    'NasCinema\src\kodi\codec\DVDAudioCodecFFmpeg.cpp',
    # #142：DVDFactoryCodec 的直通路径引用直通解码器（其依赖 CAEStreamParser + PackerMAT）
    'NasCinema\src\kodi\codec\DVDAudioCodecPassthrough.cpp',
    'NasCinema\src\kodi\audio\AEStreamInfo.cpp',
    'NasCinema\src\kodi\audio\PackerMAT.cpp',
    'NasCinema\src\kodi\audio\BitstreamReader.cpp',
    'NasCinema\src\kodi\buffer\VideoBuffer.cpp',
    'NasCinema\src\kodi\buffer\VideoPicture.cpp',
    'NasCinema\src\kodi\player\ProcessInfo.cpp',
    'NasCinema\src\kodi\audio\AudioFormat.cpp',
    'NasCinema\src\kodi\render\dx\D3DResource.cpp',
    'NasCinema\src\Log.cpp'
  )

  $ff = Join-Path $root 'tmp\ffmpeg-uwp-9.0.2'
  $libs = @(
    "$ff\lib\avformat.lib", "$ff\lib\avcodec.lib", "$ff\lib\swresample.lib",
    "$ff\lib\swscale.lib", "$ff\lib\avutil.lib", "$ff\lib\avfilter.lib"
  ) | Where-Object { Test-Path $_ }

  $exe = Join-Path $out 'IntegrateSelfCheck.exe'
  Write-Host "[1/2] 编译 ..." -ForegroundColor Cyan
  & cl.exe /nologo /std:c++17 /permissive- /utf-8 /EHsc /MD /O2 /W3 /DNOMINMAX `
    /I NasCinema\src /I "$ff\include" `
    /Fo"$out\obj\\" /Fe"$exe" `
    @sources `
    @libs `
    /link /SUBSYSTEM:CONSOLE bcrypt.lib secur32.lib crypt32.lib ws2_32.lib d3d11.lib dxgi.lib d3d12.lib mfplat.lib mfuuid.lib windowsapp.lib RuntimeObject.lib ole32.lib mfreadwrite.lib wmcodecdspuuid.lib
  if ($LASTEXITCODE -ne 0) { Write-Host "编译失败（$LASTEXITCODE）" -ForegroundColor Red; exit $LASTEXITCODE }

  Write-Host "[2/2] 运行 ..." -ForegroundColor Cyan
  $media = if ($args.Count -gt 0) { $args[0] } else { 'tmp\probe-test.mp4' }
  & $exe $media
  # 显式取一次再退出：直接 exit $LASTEXITCODE 在 cmd 包装下会丢掉真实码。
  $code = $LASTEXITCODE
  exit $code
} finally { Pop-Location }
