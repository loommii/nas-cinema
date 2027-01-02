# 服务层桌面自测（t67）：cl 直编控制台程序，不进 UWP 包。
# 用法：NasCinema\src\ui\services\selfcheck\build-services-selfcheck.cmd [webp样本路径]
#
# 依赖：tmp\ffmpeg-uwp-9.0.2\{include,lib}（avcodec.lib 里必须有 ff_webp_decoder）；
# 素材：tmp\参考项目\_apktool\res\mipmap-hdpi\ic_launcher.webp（480x480 有损）与
#       tmp\svc-ref\lossless.webp（ffmpeg 生成，缺失则该段 SKIP）。
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..\..\..')).Path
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

  $ff = Join-Path $root 'tmp\ffmpeg-uwp-9.0.2'
  if (-not (Test-Path (Join-Path $ff 'lib\avcodec.lib'))) {
    Write-Host "缺少 $ff\lib\avcodec.lib（先跑播放器构建脚本准备 ffmpeg）" -ForegroundColor Red
    exit 1
  }

  $out = Join-Path $root 'NasCinema\obj\services-selfcheck'
  New-Item -ItemType Directory -Force -Path $out, (Join-Path $out 'obj') | Out-Null

  $sources = @(
    'NasCinema\src\ui\services\selfcheck\ServicesSelfCheck.cpp',
    'NasCinema\src\Log.cpp',
    'NasCinema\src\kodi\platform\KodiLog.cpp',
    'NasCinema\src\ui\services\AssetLoader.cpp',
    'NasCinema\src\ui\services\PngDecode.cpp',
    'NasCinema\src\ui\services\TextUtil.cpp',
    'NasCinema\src\ui\services\Authx.cpp',
    'NasCinema\src\ui\services\Json.cpp',
    'NasCinema\src\ui\services\ModelMapper.cpp',
    'NasCinema\src\ui\services\Stores.cpp',
    'NasCinema\src\ui\services\ApiCore.cpp',
    'NasCinema\src\ui\services\Mdns.cpp',
    'NasCinema\src\ui\services\Qr.cpp',
    'NasCinema\src\ui\services\WebpDecoder.cpp',
    'NasCinema\src\ui\services\ImageBlur.cpp',
    'NasCinema\src\ui\services\PosterLoader.cpp',
    'NasCinema\src\ui\services\SessionFacade.cpp',
    'NasCinema\src\ui\services\VodApi.cpp'
  )

  $libs = @(
    "$ff\lib\avcodec.lib", "$ff\lib\swresample.lib", "$ff\lib\swscale.lib",
    "$ff\lib\avutil.lib"
  )

  $exe = Join-Path $out 'ServicesSelfCheck.exe'
  Write-Host '[1/2] 编译 ...' -ForegroundColor Cyan
  & cl.exe /nologo /std:c++17 /permissive- /utf-8 /EHsc /MD /O2 /W3 /DNOMINMAX `
    /DFNT_SERVICES_SELFCHECK_MAIN /D_WIN32_WINNT=0x0A00 `
    /I NasCinema\src /I "$ff\include" /I "C:\Windows Kits\10\Include\10.0.26100.0\cppwinrt" `
    /Fo"$out\obj\\" /Fe"$exe" `
    @sources `
    @libs `
    /link /SUBSYSTEM:CONSOLE bcrypt.lib secur32.lib crypt32.lib ws2_32.lib d3d11.lib dxgi.lib `
    d3d12.lib mfplat.lib mfuuid.lib ole32.lib strmiids.lib mfreadwrite.lib wmcodecdspuuid.lib `
    windowsapp.lib RuntimeObject.lib
  if ($LASTEXITCODE -ne 0) { Write-Host "编译失败（$LASTEXITCODE）" -ForegroundColor Red; exit $LASTEXITCODE }

  Write-Host '[2/2] 运行 ...' -ForegroundColor Cyan
  & $exe @args
  $code = $LASTEXITCODE
  exit $code
} finally { Pop-Location }
