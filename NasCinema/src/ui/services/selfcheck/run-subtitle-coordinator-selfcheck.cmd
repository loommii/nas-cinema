@echo off
rem SubtitleCoordinator pure-state selfcheck: console only, not in the UWP package.
setlocal
set "ROOT=%~dp0..\..\..\..\.."
pushd "%ROOT%"

where cl.exe >nul 2>nul
if not errorlevel 1 goto :havecl
if exist "C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
  call "C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
  goto :havecl
)
echo [subtitle-coordinator-selfcheck] cl.exe not in PATH: call vcvars64.bat first
popd & exit /b 1
:havecl

set "OBJ=NasCinema\obj\subtitle-coordinator-selfcheck"
if not exist "%OBJ%" mkdir "%OBJ%"
cl /nologo /std:c++17 /permissive- /utf-8 /EHsc /W4 /WX /I "NasCinema\src" ^
   /Fo"%OBJ%\\" NasCinema\src\ui\services\SubtitleCoordinator.cpp ^
   NasCinema\src\ui\services\selfcheck\SubtitleCoordinatorSelfCheck.cpp ^
   /Fe"%OBJ%\SubtitleCoordinatorSelfCheck.exe"
if errorlevel 1 ( echo [FAIL] build & popd & exit /b 1 )
"%OBJ%\SubtitleCoordinatorSelfCheck.exe"
set RC=%ERRORLEVEL%
popd
exit /b %RC%
