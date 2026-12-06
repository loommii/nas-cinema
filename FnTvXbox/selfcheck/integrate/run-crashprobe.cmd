@echo off
rem 崩溃复现（t11）：走 NAS 4K HDR10，逐步打点定位进程死在哪一步
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run-crashprobe.ps1" %*
