@echo off
setlocal
rem Installed below Data\SKSE\Plugins\CommunityShaders\Native\<bundle>.
rem A mod manager may instead supply the game directory as argument one.
set "game=%~dp0..\..\..\..\..\.."
if not "%~1"=="" set "game=%~f1"
if not exist "%game%\skse64_loader.exe" (
    echo Supply the game directory containing skse64_loader.exe as argument one.
    exit /b 2
)
if exist "%game%\Data\SKSE\Plugins\SkyrimDX12Observer.dll" (
    echo Disable the standalone SkyrimDX12Observer.dll before using Open Shaders Native.
    exit /b 3
)
set "OPENSHADERS_NATIVE=1"
if /i "%~2"=="fg" set "OPENSHADERS_NATIVE_FG=1"
if /i "%~2"=="nofg" set "OPENSHADERS_NATIVE_FG=0"
start "Maximum Edge" /D "%game%" "%game%\skse64_loader.exe"
exit /b %errorlevel%
