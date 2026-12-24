# Kodi 缓存三件套（FileCache/CircularCache/CacheStrategy，issue #99）桌面自测。
# 用法：NasCinema\src\kodi\filesystem\selfcheck\run-selfcheck.cmd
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

  # 输出目录放 tmp/issue99/ 而不是 NasCinema\obj：本机 obj 目录带 Everyone(Deny DC) ACL，
  # 从那里启动的进程 CreateFile 会报 ERROR_ACCESS_DENIED(5)（缓存自检写文件时踩到）。
  $out = Join-Path $root 'tmp\issue99\filesystem-selfcheck'
  New-Item -ItemType Directory -Force -Path $out, (Join-Path $out 'obj'), (Join-Path $root 'tmp\issue99\cache-selfcheck') | Out-Null

  $sources = @(
    'NasCinema\src\kodi\filesystem\selfcheck\CacheSelfCheck.cpp',
    'NasCinema\src\kodi\filesystem\BlockFileCache.cpp',
    'NasCinema\src\kodi\filesystem\CacheStrategy.cpp',
    'NasCinema\src\kodi\filesystem\CircularCache.cpp',
    'NasCinema\src\kodi\filesystem\FileCache.cpp',
    'NasCinema\src\kodi\platform\CriticalSection.cpp',
    'NasCinema\src\kodi\platform\Event.cpp',
    'NasCinema\src\kodi\platform\KodiLog.cpp',
    'NasCinema\src\kodi\platform\Thread.cpp'
  )

  $clArgs = @(
    '/nologo', '/std:c++17', '/permissive-', '/utf-8', '/EHsc', '/MD', '/DNOMINMAX', '/DFNT_CACHE_SELFCHECK_MAIN',
    '/I', 'NasCinema\src', "/Fo:$out\obj\",
    "/Fe:$out\CacheSelfCheck.exe"
  ) + $sources
  & cl.exe @clArgs
  if ($LASTEXITCODE -ne 0) { Write-Host '[失败] 编译' -ForegroundColor Red; exit 1 }

  & "$out\CacheSelfCheck.exe"
  $code = $LASTEXITCODE
  if ($code -ne 0) { Write-Host "[失败] CacheSelfCheck 返回 $code" -ForegroundColor Red; exit $code }
  Write-Host '[通过] filesystem cache selfcheck' -ForegroundColor Green
}
finally { Pop-Location }
