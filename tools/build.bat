@echo off
rem The client requires Linux filesystem APIs.
wsl.exe --cd "%~dp0." --exec sh ./build.sh %*
exit /b %errorlevel%
