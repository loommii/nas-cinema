@echo off
rem SubtitleGate selfcheck: compile with cl, console app only, not in the UWP package.
rem Output: tmp\subtitle-gate-selfcheck\ (gitignored).
setlocal
set "ROOT=%~dp0..\..\..\..\.."
pushd "%ROOT%"

where cl.exe >nul 2>nul
if not errorlevel 1 goto :havecl
if exist "C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
  call "C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
  goto :havecl
)
echo [subtitle-gate-selfcheck] cl.exe not in PATH: call vcvars64.bat first
popd & exit /b 1
:havecl

set "OBJ=tmp\subtitle-gate-selfcheck"
if not exist "%OBJ%" mkdir "%OBJ%"
cl /nologo /std:c++17 /permissive- /utf-8 /EHsc /I "NasCinema\src" ^
   /Fo"%OBJ%\\" NasCinema\src\ui\screens\selfcheck\SubtitleGateSelfCheck.cpp ^
   /Fe"%OBJ%\SubtitleGateSelfCheck.exe"
if errorlevel 1 ( echo [FAIL] build & popd & exit /b 1 )
"%OBJ%\SubtitleGateSelfCheck.exe"
set RC=%ERRORLEVEL%
popd
exit /b %RC%
