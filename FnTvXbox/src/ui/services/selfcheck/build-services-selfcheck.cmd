@echo off
rem services selfcheck (t67): cl console TU, not packaged
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build-services-selfcheck.ps1" %*
exit /b %ERRORLEVEL%
