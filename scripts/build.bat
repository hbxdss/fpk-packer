@echo off
chcp 65001 >nul
setlocal

rem FpkPacker build script: Qt 6.7.2 msvc2019_64 + VS2022 BuildTools + Ninja
set "QT_DIR=C:\Qt\6.7.2\msvc2019_64"
set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
set "NINJA_DIR=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"
set "PROJ=%~dp0.."
set "BUILD=%PROJ%\build"

if not exist "%QT_DIR%\lib\cmake\Qt6" (
    echo [ERROR] Qt6 not found at %QT_DIR%
    exit /b 1
)
if not exist "%VCVARS%" (
    echo [ERROR] vcvars64.bat not found
    exit /b 1
)

call "%VCVARS%" >nul
set "PATH=%NINJA_DIR%;%QT_DIR%\bin;%PATH%"

cmake -S "%PROJ%" -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="%QT_DIR%"
if errorlevel 1 exit /b 1

cmake --build "%BUILD%"
if errorlevel 1 exit /b 1

echo BUILD_OK "%BUILD%\FpkPacker.exe"
endlocal