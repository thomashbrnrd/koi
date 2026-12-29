@echo off
rem play.cmd <title id> [engine folder]: a game installed in Koi, without the app, silent, with the saves of this folder
set G=%LOCALAPPDATA%\Koi\games\%1
set E=%~2
if "%E%"=="" set E=%LOCALAPPDATA%\Programs\Koi\engine\build\engine
rmdir /s /q "%~dp0ctl" 2>nul
mkdir "%~dp0ctl"
set NX_GAME_PACK=%G%\pack
set NX_SAVE_DIR=%~dp0saves\%1
set NX_LANGUAGE=en-US
set NX_CTL_DIR=%~dp0ctl
set NX_AUDIO_GAIN=0
cd /d "%G%\run"
"%E%\koi_engine.exe" "%G%\files" > "%~dp0play.log" 2>&1
echo exit %errorlevel% >> "%~dp0play.log"
