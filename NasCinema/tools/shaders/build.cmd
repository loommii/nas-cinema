@echo off
REM SPDX-License-Identifier: AGPL-3.0-or-later
cd /d "%~dp0"
"C:\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe" /nologo /T vs_5_0 /E VSMain /O3 /Fo subtitle_vs.cso subtitle.hlsl
if errorlevel 1 ( echo [FAIL] vs & exit /b 1 )
"C:\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe" /nologo /T ps_5_0 /E PSMain /O3 /Fo subtitle_ps.cso subtitle.hlsl
if errorlevel 1 ( echo [FAIL] ps & exit /b 1 )
"C:\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe" /nologo /T ps_5_0 /E PSMainImage /O3 /Fo subtitle_image_ps.cso subtitle_image.hlsl
if errorlevel 1 ( echo [FAIL] image ps & exit /b 1 )
echo [OK] subtitle shaders
