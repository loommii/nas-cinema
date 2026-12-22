@echo off
REM SPDX-License-Identifier: AGPL-3.0-or-later
cd /d "%~dp0"
"C:\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe" /nologo /T vs_5_0 /E VSMain /O3 /Fo output_vs.cso output.hlsl
if errorlevel 1 ( echo [FAIL] vs & exit /b 1 )
"C:\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe" /nologo /T ps_5_0 /E PSMain /O3 /Fo output_ps.cso output.hlsl
if errorlevel 1 ( echo [FAIL] ps & exit /b 1 )
dir /b output_*.cso
