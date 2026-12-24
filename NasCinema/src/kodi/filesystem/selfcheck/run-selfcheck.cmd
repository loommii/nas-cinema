@echo off
rem filesystem cache selfcheck (issue #99): cl console TU, not packaged
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run-selfcheck.ps1" %*
exit /b %ERRORLEVEL%
