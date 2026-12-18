@echo off
setlocal
cd /d "%~dp0"

if "%~1"=="" (
    echo Usage: "Import Game.bat" "C:\Path\To\OutRun 2 SP SDX"
    exit /b 1
)

python tools\import_game.py --source "%~1"
if errorlevel 1 exit /b %errorlevel%

python tools\audit_elf.py
exit /b %errorlevel%
