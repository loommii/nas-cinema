@echo off
rem SPDX-License-Identifier: AGPL-3.0-or-later
rem UI backend offline self-check: cl -> console exes -> PNGs.
rem Output: NasCinema\selfcheck\render\out\ui-selfcheck\ (gitignored).
setlocal

set ROOT=%~dp0..\..\..\..
pushd "%ROOT%" || exit /b 1

where cl.exe >nul 2>nul
if not errorlevel 1 goto have_cl
echo [ui-selfcheck] cl.exe not in PATH, trying vcvars64.bat ...
if not exist "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" goto try_sdk
call "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
goto have_cl
:try_sdk
if not exist "C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" goto try_x86
call "C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
goto have_cl
:try_x86
if not exist "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" goto no_vcvars
call "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
goto have_cl
:no_vcvars
echo [ui-selfcheck] vcvars64.bat not found; run from a VS2022 x64 developer prompt.
popd & exit /b 1

:have_cl
where cl.exe >nul 2>nul
if errorlevel 1 ( echo [ui-selfcheck] still no cl.exe & popd & exit /b 1 )

set OUT=NasCinema\selfcheck\render\out\ui-selfcheck
if not exist "%OUT%" mkdir "%OUT%"
set FLAGS=/nologo /c /std:c++17 /permissive- /utf-8 /EHsc /MD /W3 /WX- /D_WIN32_WINNT=0x0A00 /DUNICODE /D_UNICODE /I NasCinema\src
set LIBS=d3d11.lib d2d1.lib dwrite.lib dxgi.lib d3dcompiler.lib windowscodecs.lib ole32.lib uuid.lib

echo [ui-selfcheck] compile backend
cl %FLAGS% /Fo%OUT%\ /Fd%OUT%\ui-selfcheck.pdb NasCinema\src\ui\backend\d2d\ComposePass.cpp NasCinema\src\ui\backend\d2d\D2DDrawContext.cpp
if errorlevel 1 ( echo [ui-selfcheck] backend compile FAILED & popd & exit /b 1 )

echo [ui-selfcheck] build+run UiCompositeProof (10bit composite delta)
cl %FLAGS% /Fo%OUT%\ NasCinema\src\ui\selfcheck\UiCompositeProof.cpp
if errorlevel 1 ( echo [ui-selfcheck] composite compile FAILED & popd & exit /b 1 )
link /nologo /OUT:%OUT%\ui-composite.exe %OUT%\UiCompositeProof.obj %OUT%\ComposePass.obj %LIBS%
if errorlevel 1 ( echo [ui-selfcheck] composite link FAILED & popd & exit /b 1 )
%OUT%\ui-composite.exe
set RC1=%ERRORLEVEL%

echo [ui-selfcheck] build+run UiSceneSelfCheck (7 primitive PNGs + frame time)
cl %FLAGS% /Fo%OUT%\ NasCinema\src\ui\selfcheck\UiSceneSelfCheck.cpp
if errorlevel 1 ( echo [ui-selfcheck] scene compile FAILED & popd & exit /b 1 )
link /nologo /OUT:%OUT%\ui-scene.exe %OUT%\UiSceneSelfCheck.obj %OUT%\ComposePass.obj %OUT%\D2DDrawContext.obj %LIBS%
if errorlevel 1 ( echo [ui-selfcheck] scene link FAILED & popd & exit /b 1 )
%OUT%\ui-scene.exe
set RC2=%ERRORLEVEL%

echo [ui-selfcheck] composite exit=%RC1% scene exit=%RC2%
popd
if not "%RC1%"=="0" exit /b %RC1%
exit /b %RC2%
