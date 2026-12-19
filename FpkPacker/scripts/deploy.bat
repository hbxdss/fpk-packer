@echo off
chcp 65001 >nul
setlocal

rem Deploy FpkPacker.exe with Qt runtime DLLs into dist\
set "QT_DIR=C:\Qt\6.7.2\msvc2019_64"
set "PROJ=%~dp0.."
set "BUILD=%PROJ%\build"
set "DIST=%PROJ%\dist"

if not exist "%BUILD%\FpkPacker.exe" (
    echo [ERROR] build\FpkPacker.exe not found, run scripts\build.bat first
    exit /b 1
)

if not exist "%DIST%" mkdir "%DIST%"
copy /y "%BUILD%\FpkPacker.exe" "%DIST%\FpkPacker.exe" >nul

set "PATH=%QT_DIR%\bin;%PATH%"
"%QT_DIR%\bin\windeployqt.exe" --release --no-translations --compiler-runtime "%DIST%\FpkPacker.exe"
if errorlevel 1 exit /b 1

echo DEPLOY_OK "%DIST%\FpkPacker.exe"
endlocal