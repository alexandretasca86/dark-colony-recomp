@echo off
rem Generates and builds the translated dc.exe for x64.
rem Usage: build-native.cmd <installed dc.exe> <new or existing output folder> [--runtime-only]
rem --runtime-only rebuilds only the runtime and relinks, reusing the generated code.
setlocal
set "here=%~dp0"
if "%~2"=="" (echo Usage: build-native.cmd ^<dc.exe^> ^<output folder^> 1>&2 & exit /b 2)
set "input=%~f1"
set "out=%~f2"
set "vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%I in (`"%vswhere%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vsroot=%%I"
if not defined vsroot (echo Visual Studio C++ not found. 1>&2 & exit /b 1)
call "%vsroot%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul || exit /b 1
set "flags=/nologo /MT /O2 /EHsc /std:c++17 /utf-8 /bigobj /MP /W3 /I"%here%runtime" /I"%out%\gen" %DC_NATIVE_FLAGS%"
if /i "%~3"=="--runtime-only" goto runtime
if not exist "%here%build\lift-program.exe" call "%here%build-lifter.cmd" || exit /b 1
if not exist "%out%\gen" mkdir "%out%\gen"
if not exist "%out%\obj" mkdir "%out%\obj"
del /q "%out%\gen\lifted-*.cpp" 2>nul
"%here%build\lift-program.exe" "%input%" "%out%\gen" "%here%extra-roots.txt" || exit /b 1
cl.exe %flags% /c "%out%\gen\*.cpp" /Fo"%out%\obj\\" || exit /b 1
:runtime
cl.exe %flags% /c "%here%runtime\*.cpp" /Fo"%out%\obj\\" || exit /b 1
link.exe /nologo /OUT:"%out%\dc-native.exe" /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup "%out%\obj\*.obj" user32.lib gdi32.lib winmm.lib bcrypt.lib ole32.lib shell32.lib comctl32.lib || exit /b 1
echo Built: %out%\dc-native.exe
