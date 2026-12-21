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
set FLAGS=/nologo /c /std:c++17 /permissive- /utf-8 /EHsc /MD /W3 /WX- /DNOMINMAX /D_WIN32_WINNT=0x0A00 /DUNICODE /D_UNICODE /FI"%ROOT%\NasCinema\src\ui\selfcheck\screens\DrawTextUndef.h" /I NasCinema\src

echo [screens-selfcheck] compile
cl %FLAGS% /Fo%OUT%\ /Fd%OUT%\screens-selfcheck.pdb ^
  NasCinema\src\ui\selfcheck\screens\ScreensSelfCheck.cpp ^
  NasCinema\src\ui\screens\ScreenUtil.cpp ^
  NasCinema\src\ui\screens\TextEditBox.cpp ^
  NasCinema\src\ui\screens\LoginScreen.cpp ^
  NasCinema\src\ui\screens\StartupScreen.cpp ^
  NasCinema\src\ui\screens\ServerListScreen.cpp ^
  NasCinema\src\ui\screens\ServerAddScreen.cpp ^
  NasCinema\src\ui\screens\HomeScreen.cpp ^
  NasCinema\src\ui\screens\DetailScreen.cpp ^
  NasCinema\src\ui\screens\TvDetailScreen.cpp ^
  NasCinema\src\ui\screens\SeasonDetailScreen.cpp ^
  NasCinema\src\ui\screens\PersonDetailScreen.cpp ^
  NasCinema\src\ui\screens\PlayerScreen.cpp ^
  NasCinema\src\ui\screens\LibraryScreen.cpp ^
  NasCinema\src\ui\screens\EpisodeListScreen.cpp ^
  NasCinema\src\ui\screens\SearchScreen.cpp ^
  NasCinema\src\ui\screens\SettingsScreen.cpp ^
  NasCinema\src\ui\screens\AccountScreen.cpp ^
  NasCinema\src\ui\screens\MoreScreen.cpp ^
  NasCinema\src\ui\screens\AboutScreen.cpp ^
  NasCinema\src\ui\screens\PrivacyScreen.cpp ^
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
  NasCinema\src\ui\backend\d2d\D2DDrawContext.cpp ^
  NasCinema\src\ui\backend\d2d\ComposePass.cpp ^
  NasCinema\src\ui\services\SubtitleCoordinator.cpp ^
  NasCinema\src\ui\services\Json.cpp ^
  NasCinema\src\ui\services\Qr.cpp ^
  NasCinema\src\ui\services\TextUtil.cpp
if errorlevel 1 (
  echo [screens-selfcheck] compile FAILED
  popd & exit /b 1
)

echo [screens-selfcheck] link
link /nologo /OUT:%OUT%\screens-selfcheck.exe ^
  %OUT%\ScreensSelfCheck.obj %OUT%\ScreenUtil.obj %OUT%\TextEditBox.obj ^
  %OUT%\LoginScreen.obj %OUT%\StartupScreen.obj %OUT%\ServerListScreen.obj %OUT%\ServerAddScreen.obj ^
  %OUT%\HomeScreen.obj %OUT%\DetailScreen.obj %OUT%\TvDetailScreen.obj %OUT%\SeasonDetailScreen.obj %OUT%\PersonDetailScreen.obj %OUT%\PlayerScreen.obj ^
  %OUT%\LibraryScreen.obj %OUT%\EpisodeListScreen.obj %OUT%\SearchScreen.obj ^
  %OUT%\SettingsScreen.obj %OUT%\AccountScreen.obj %OUT%\MoreScreen.obj %OUT%\AboutScreen.obj %OUT%\PrivacyScreen.obj ^
  %OUT%\RenderFrame.obj %OUT%\Element.obj %OUT%\Focus.obj %OUT%\Containers.obj ^
  %OUT%\Widgets.obj %OUT%\MessageQueue.obj %OUT%\Animator.obj %OUT%\ScreenRegistry.obj ^
  %OUT%\Navigation.obj %OUT%\InputSource.obj ^
  %OUT%\UiHostImpl.obj %OUT%\D2DDrawContext.obj %OUT%\ComposePass.obj ^
  %OUT%\SubtitleCoordinator.obj ^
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
