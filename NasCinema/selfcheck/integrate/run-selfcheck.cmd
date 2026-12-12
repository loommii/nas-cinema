@echo off
rem 集成自测（t10）：真实解码 → 零拷贝 → 转换链
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run-selfcheck.ps1" %*
