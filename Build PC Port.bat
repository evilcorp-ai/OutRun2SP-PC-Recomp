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
set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
    )
)
if not defined VCVARS (
    for %%p in (
        "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
    ) do (
        if not defined VCVARS if exist %%p set "VCVARS=%%~p"
    )
)
if not defined VCVARS (
    echo Error: Visual Studio 2022 C++ x64 build tools ^(vcvars64.bat^) not found.
    exit /b 1
)
call "%VCVARS%"
if errorlevel 1 exit /b %errorlevel%

if exist "%APPDATA%\Python\Python314\Scripts" set "PATH=%APPDATA%\Python\Python314\Scripts;%PATH%"
if exist "C:\Program Files\CMake\bin" set "PATH=C:\Program Files\CMake\bin;%PATH%"

echo [4/4] Building outrun2sp.exe and test_recomp_runtime.exe...
cmake --preset win64-msvc-release
if errorlevel 1 exit /b %errorlevel%

cmake --build --preset win64-msvc-release
exit /b %errorlevel%
