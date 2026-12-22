@echo off
REM SPDX-License-Identifier: AGPL-3.0-or-later
REM Regenerate all offline shader bytecode headers. Run after editing a .hlsl
REM or upgrading fxc. The .cso files are NOT committed; the *ShaderBytes.h ARE.
REM Requires the Windows SDK fxc.exe (this machine: 10.0.26100.0).
REM Keep this file ASCII-only: cmd reads it as the system codepage.
setlocal
cd /d "%~dp0"
call "%~dp0build-output.cmd"
if errorlevel 1 ( echo [FAIL] output shader & exit /b 1 )
call "%~dp0build-selfcheck.cmd"
if errorlevel 1 ( echo [FAIL] selfcheck shader & exit /b 1 )
call "%~dp0build.cmd"
if errorlevel 1 ( echo [FAIL] subtitle shader & exit /b 1 )
python gen-bytes.py
if errorlevel 1 ( echo [FAIL] gen-bytes & exit /b 1 )
echo === done: *ShaderBytes.h updated ===
endlocal
