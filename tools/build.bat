@echo off
setlocal EnableExtensions DisableDelayedExpansion
if /I "%VSCMD_ARG_TGT_ARCH%"=="x64" goto build
set "LOTUS_VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%LOTUS_VSWHERE%" (
  echo Visual Studio 2022 C++ Build Tools are required. 1>&2
  exit /b 1
)
set "LOTUS_VS_FILE=%TEMP%\lotus_vs_root_%RANDOM%.txt"
"%LOTUS_VSWHERE%" -latest -version "[17.0,18.0)" -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > "%LOTUS_VS_FILE%"
if errorlevel 1 (
  del /q "%LOTUS_VS_FILE%" 2>nul
  echo Cannot find the Visual Studio 2022 x64 C++ toolchain. 1>&2
  exit /b 1
)
set "LOTUS_VS_ROOT="
set /p LOTUS_VS_ROOT=<"%LOTUS_VS_FILE%"
del /q "%LOTUS_VS_FILE%" 2>nul
if not defined LOTUS_VS_ROOT (
  echo Cannot find the Visual Studio 2022 x64 C++ toolchain. 1>&2
  exit /b 1
)
set "LOTUS_SAVED_VCPKG=%VCPKG_ROOT%"
call "%LOTUS_VS_ROOT%\VC\Auxiliary\Build\vcvarsall.bat" x64 10.0.26100.0 -vcvars_ver=14.44
if errorlevel 1 exit /b %errorlevel%
if defined LOTUS_SAVED_VCPKG set "VCPKG_ROOT=%LOTUS_SAVED_VCPKG%"
:build
powershell.exe -NoLogo -NoProfile -File "%~dp0build.ps1" %*
exit /b %errorlevel%
