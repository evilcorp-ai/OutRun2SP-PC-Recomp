@echo off
setlocal
cd /d "%~dp0"

if not exist "build\win64-msvc-release\outrun2sp.exe" (
    echo outrun2sp.exe not found. Building now...
    call "Build PC Port.bat"
    if errorlevel 1 exit /b %errorlevel%
)

build\win64-msvc-release\outrun2sp.exe %*
exit /b %errorlevel%
