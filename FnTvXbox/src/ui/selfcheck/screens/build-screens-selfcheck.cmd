@echo off
rem SPDX-License-Identifier: AGPL-3.0-or-later
rem Screen-layer offline self-check: real framework + real D2D backend + fake services.
rem Output: tmp\ui-selfcheck\screens\ (gitignored).
setlocal

set ROOT=%~dp0..\..\..\..\..
pushd "%ROOT%"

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
echo [screens-selfcheck] cl.exe not in PATH: call vcvars64.bat first
popd & exit /b 1
:havecl

set OUT=tmp\ui-selfcheck\screens
if not exist "%OUT%" mkdir "%OUT%"
set FLAGS=/nologo /c /std:c++17 /permissive- /utf-8 /EHsc /MD /W3 /WX- /DNOMINMAX /D_WIN32_WINNT=0x0A00 /DUNICODE /D_UNICODE /FI"%ROOT%\FnTvXbox\src\ui\selfcheck\screens\DrawTextUndef.h" /I FnTvXbox\src

echo [screens-selfcheck] compile
cl %FLAGS% /Fo%OUT%\ /Fd%OUT%\screens-selfcheck.pdb ^
  FnTvXbox\src\ui\selfcheck\screens\ScreensSelfCheck.cpp ^
  FnTvXbox\src\ui\screens\ScreenUtil.cpp ^
  FnTvXbox\src\ui\screens\TextEditBox.cpp ^
  FnTvXbox\src\ui\screens\LoginScreen.cpp ^
  FnTvXbox\src\ui\screens\ServerListScreen.cpp ^
  FnTvXbox\src\ui\screens\ServerAddScreen.cpp ^
  FnTvXbox\src\ui\screens\HomeScreen.cpp ^
  FnTvXbox\src\ui\screens\DetailScreen.cpp ^
  FnTvXbox\src\ui\screens\TvDetailScreen.cpp ^
  FnTvXbox\src\ui\screens\SeasonDetailScreen.cpp ^
  FnTvXbox\src\ui\screens\PersonDetailScreen.cpp ^
  FnTvXbox\src\ui\screens\PlayerScreen.cpp ^
  FnTvXbox\src\ui\screens\LibraryScreen.cpp ^
  FnTvXbox\src\ui\screens\EpisodeListScreen.cpp ^
  FnTvXbox\src\ui\screens\SearchScreen.cpp ^
  FnTvXbox\src\ui\screens\SettingsScreen.cpp ^
  FnTvXbox\src\ui\screens\AccountScreen.cpp ^
  FnTvXbox\src\ui\screens\MoreScreen.cpp ^
  FnTvXbox\src\ui\screens\AboutScreen.cpp ^
  FnTvXbox\src\ui\framework\RenderFrame.cpp ^
  FnTvXbox\src\ui\framework\Element.cpp ^
  FnTvXbox\src\ui\framework\Focus.cpp ^
  FnTvXbox\src\ui\framework\Containers.cpp ^
  FnTvXbox\src\ui\framework\Widgets.cpp ^
  FnTvXbox\src\ui\framework\MessageQueue.cpp ^
  FnTvXbox\src\ui\framework\Animator.cpp ^
  FnTvXbox\src\ui\framework\ScreenRegistry.cpp ^
  FnTvXbox\src\ui\framework\Navigation.cpp ^
  FnTvXbox\src\ui\framework\InputSource.cpp ^
  FnTvXbox\src\ui\host\UiHostImpl.cpp ^
  FnTvXbox\src\ui\backend\d2d\D2DDrawContext.cpp ^
  FnTvXbox\src\ui\backend\d2d\ComposePass.cpp ^
  FnTvXbox\src\ui\services\Json.cpp ^
  FnTvXbox\src\ui\services\Qr.cpp ^
  FnTvXbox\src\ui\services\TextUtil.cpp
if errorlevel 1 (
  echo [screens-selfcheck] compile FAILED
  popd & exit /b 1
)

echo [screens-selfcheck] link
link /nologo /OUT:%OUT%\screens-selfcheck.exe ^
  %OUT%\ScreensSelfCheck.obj %OUT%\ScreenUtil.obj %OUT%\TextEditBox.obj ^
  %OUT%\LoginScreen.obj %OUT%\ServerListScreen.obj %OUT%\ServerAddScreen.obj ^
  %OUT%\HomeScreen.obj %OUT%\DetailScreen.obj %OUT%\TvDetailScreen.obj %OUT%\SeasonDetailScreen.obj %OUT%\PersonDetailScreen.obj %OUT%\PlayerScreen.obj ^
  %OUT%\LibraryScreen.obj %OUT%\EpisodeListScreen.obj %OUT%\SearchScreen.obj ^
  %OUT%\SettingsScreen.obj %OUT%\AccountScreen.obj %OUT%\MoreScreen.obj %OUT%\AboutScreen.obj ^
  %OUT%\RenderFrame.obj %OUT%\Element.obj %OUT%\Focus.obj %OUT%\Containers.obj ^
  %OUT%\Widgets.obj %OUT%\MessageQueue.obj %OUT%\Animator.obj %OUT%\ScreenRegistry.obj ^
  %OUT%\Navigation.obj %OUT%\InputSource.obj ^
  %OUT%\UiHostImpl.obj %OUT%\D2DDrawContext.obj %OUT%\ComposePass.obj ^
  %OUT%\Json.obj %OUT%\Qr.obj %OUT%\TextUtil.obj ^
  d3d11.lib d2d1.lib dwrite.lib dxgi.lib d3dcompiler.lib windowscodecs.lib ole32.lib uuid.lib
if errorlevel 1 (
  echo [screens-selfcheck] link FAILED
  popd & exit /b 1
)

echo [screens-selfcheck] run
%OUT%\screens-selfcheck.exe
set RC=%ERRORLEVEL%
echo [screens-selfcheck] exit=%RC%
popd
exit /b %RC%
