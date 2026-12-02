@echo off
setlocal EnableExtensions DisableDelayedExpansion
if /I "%VSCMD_ARG_TGT_ARCH%"=="x64" goto build
set "LOTUS_VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%LOTUS_VSWHERE%" (
  echo Visual Studio 2022 C++ Build Tools are required. 1>&2
  exit /b 1
)
for /f "usebackq tokens=*" %%i in (`""%LOTUS_VSWHERE%" -latest -version "[17.0,18.0)" -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath"`) do set "LOTUS_VS_ROOT=%%i"
if not defined LOTUS_VS_ROOT (
  echo Cannot find the Visual Studio 2022 x64 C++ toolchain. 1>&2
  exit /b 1
)
call "%LOTUS_VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 10.0.26100.0 -vcvars_ver=14.44
if errorlevel 1 exit /b %errorlevel%
:build
powershell.exe -NoLogo -NoProfile -File "%~dp0build.ps1" %*
exit /b %errorlevel%
