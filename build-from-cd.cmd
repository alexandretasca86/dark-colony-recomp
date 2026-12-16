@echo off
rem Prepares Dark Colony from images of the game CD and builds the native executable.
rem Usage: build-from-cd.cmd
rem        build-from-cd.cmd <output folder> <CD image or folder> [<CD image or folder> ...]
rem Without arguments, the images come from the cd_image_goes_here folder and the game is built in
rem the output folder, both next to this script. Images: .iso, .cue (BIN/CUE), .mds/.mdf. Several
rem copies of the CD can be given: each file is taken from a copy that passes verification.
setlocal
set "here=%~dp0"
rem Started without arguments (for example with a double-click): wait for a key at the end, so the
rem result stays on the screen.
set "interactive="
if "%~1"=="" set "interactive=1"
call :main %*
set "result=%errorlevel%"
if defined interactive pause
exit /b %result%

:main
if not "%~1"=="" goto arguments
set "out=%here%output"
set images="%here%cd_image_goes_here"
goto collected
:arguments
if "%~2"=="" (
    echo Usage: build-from-cd.cmd 1>&2
    echo        build-from-cd.cmd ^<output folder^> ^<CD image or folder^> [^<CD image or folder^> ...] 1>&2
    exit /b 2
)
set "out=%~f1"
set "images="
:collect
shift
if "%~1"=="" goto collected
set images=%images% "%~f1"
goto collect
:collected

echo [1/3] Building the tools
call "%here%build-lifter.cmd" || exit /b 1
call "%here%build-prepare.cmd" || exit /b 1

echo [2/3] Preparing the game from the CD image
"%here%build\dc-prepare.exe" "%out%" %images% || (echo Preparation failed. 1>&2 & exit /b 1)

echo [3/3] Translating dc.exe and building the native executable
call "%here%build-native.cmd" "%out%\game\dc.exe" "%out%" || exit /b 1

echo.
echo Ready. Start the game with "%out%\dc-native.exe"
exit /b 0
