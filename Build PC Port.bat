@echo off
setlocal
cd /d "%~dp0"

if not exist "private\assets\Jennifer\Jennifer" (
    echo Error: private\assets\Jennifer\Jennifer not found. Run "Import Game.bat" first.
    exit /b 1
)

echo [1/4] Generating recompiled C sources...
python tools\recomp\codegen.py --verify
if errorlevel 1 exit /b %errorlevel%

echo [2/4] Transpiling VP2.0 / ARBfp1.0 shaders to GLSL 330...
python tools\shaders\transpiler.py --verify
if errorlevel 1 exit /b %errorlevel%

echo [3/4] Configuring Win64 MSVC environment...
set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
    set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
)
call "%VCVARS%"
if errorlevel 1 exit /b %errorlevel%

set "PATH=%APPDATA%\Python\Python314\Scripts;%PATH%"

echo [4/4] Building outrun2sp.exe and test_recomp_runtime.exe...
cmake --preset win64-msvc-release
if errorlevel 1 exit /b %errorlevel%

cmake --build --preset win64-msvc-release
exit /b %errorlevel%
