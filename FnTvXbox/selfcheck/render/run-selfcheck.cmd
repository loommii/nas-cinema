@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run-selfcheck.ps1"
exit /b %ERRORLEVEL%