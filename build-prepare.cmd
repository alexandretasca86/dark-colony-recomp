@echo off
rem Builds dc-prepare.exe, which prepares the game from images of the CD, with the Visual Studio x64 tools.
setlocal
set "here=%~dp0"
set "vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%I in (`"%vswhere%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vsroot=%%I"
if not defined vsroot (echo Visual Studio C++ not found. 1>&2 & exit /b 1)
call "%vsroot%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul || exit /b 1
if not exist "%here%build" mkdir "%here%build"
cl.exe /nologo /MT /O2 /W4 /EHsc /std:c++17 /utf-8 "%here%prepare\dc-prepare.cpp" /Fo"%here%build\\" /Fe"%here%build\dc-prepare.exe" || exit /b 1
