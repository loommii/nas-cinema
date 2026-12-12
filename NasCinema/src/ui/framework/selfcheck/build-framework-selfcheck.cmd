@echo off
rem SPDX-License-Identifier: AGPL-3.0-or-later
rem UI framework offline self-check: cl -> console exe -> PNGs + timing.
rem Output: NasCinema\selfcheck\render\out\framework-selfcheck\ (gitignored).
rem Usage: NasCinema\src\ui\framework\selfcheck\build-framework-selfcheck.cmd
setlocal

set ROOT=%~dp0..\..\..\..\..
pushd "%ROOT%"

if not exist "NasCinema\src\ui\framework\selfcheck\FrameworkSelfCheck.cpp" (
  echo [framework-selfcheck] missing FrameworkSelfCheck.cpp
  popd & exit /b 1
)

where cl.exe >nul 2>nul
if not errorlevel 1 goto :havecl
if exist "C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
  call "C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
  goto :havecl
)
if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
  call "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
  goto :havecl
)
echo [framework-selfcheck] cl.exe not in PATH: call vcvars64.bat first
popd & exit /b 1
:havecl

set OUT=NasCinema\selfcheck\render\out\framework-selfcheck
if not exist "%OUT%" mkdir "%OUT%"
set FLAGS=/nologo /c /std:c++17 /permissive- /utf-8 /EHsc /MD /W3 /WX- /DFNTV_FRAMEWORK_SELFCHECK /D_WIN32_WINNT=0x0A00 /DUNICODE /D_UNICODE /I NasCinema\src

echo [framework-selfcheck] compile
cl %FLAGS% /Fo%OUT%\ /Fd%OUT%\framework-selfcheck.pdb ^
  NasCinema\src\ui\framework\selfcheck\FrameworkSelfCheck.cpp ^
  NasCinema\src\ui\framework\RenderFrame.cpp ^
  NasCinema\src\ui\framework\Element.cpp ^
  NasCinema\src\ui\framework\Focus.cpp ^
  NasCinema\src\ui\framework\Containers.cpp ^
  NasCinema\src\ui\framework\Widgets.cpp ^
  NasCinema\src\ui\framework\MessageQueue.cpp ^
  NasCinema\src\ui\framework\Animator.cpp ^
  NasCinema\src\ui\framework\ScreenRegistry.cpp ^
  NasCinema\src\ui\framework\Navigation.cpp ^
  NasCinema\src\ui\framework\InputSource.cpp ^
  NasCinema\src\ui\host\UiHostImpl.cpp ^
  NasCinema\src\ui\framework\selfcheck\NullPlaybackBridge.cpp ^
  NasCinema\src\ui\backend\d2d\D2DDrawContext.cpp ^
  NasCinema\src\ui\backend\d2d\ComposePass.cpp
if errorlevel 1 (
  echo [framework-selfcheck] compile FAILED
  popd & exit /b 1
)

echo [framework-selfcheck] link
link /nologo /OUT:%OUT%\framework-selfcheck.exe ^
  %OUT%\FrameworkSelfCheck.obj %OUT%\RenderFrame.obj %OUT%\Element.obj %OUT%\Focus.obj ^
  %OUT%\Containers.obj %OUT%\Widgets.obj %OUT%\MessageQueue.obj %OUT%\Animator.obj ^
  %OUT%\ScreenRegistry.obj %OUT%\Navigation.obj %OUT%\InputSource.obj ^
  %OUT%\UiHostImpl.obj %OUT%\NullPlaybackBridge.obj %OUT%\D2DDrawContext.obj %OUT%\ComposePass.obj ^
  d3d11.lib d2d1.lib dwrite.lib dxgi.lib d3dcompiler.lib windowscodecs.lib ole32.lib uuid.lib
if errorlevel 1 (
  echo [framework-selfcheck] link FAILED
  popd & exit /b 1
)

echo [framework-selfcheck] run
%OUT%\framework-selfcheck.exe
set RC=%ERRORLEVEL%
echo [framework-selfcheck] exit=%RC%
popd
exit /b %RC%
