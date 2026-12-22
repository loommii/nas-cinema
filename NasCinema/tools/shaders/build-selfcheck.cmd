@echo off
REM SPDX-License-Identifier: AGPL-3.0-or-later
cd /d "%~dp0"
"C:\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe" /nologo /T vs_5_0 /E VSMain /O3 /Fo selfcheck_vs.cso selfcheck.hlsl
"C:\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe" /nologo /T ps_5_0 /E PSMain /O3 /Fo selfcheck_ps.cso selfcheck.hlsl
dir /b selfcheck_*.cso
