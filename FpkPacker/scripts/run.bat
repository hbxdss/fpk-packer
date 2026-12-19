@echo off
chcp 65001 >nul
setlocal
set "PROJ=%~dp0.."
if exist "%PROJ%\dist\FpkPacker.exe" (
    start "" "%PROJ%\dist\FpkPacker.exe" %*
) else if exist "%PROJ%\build\FpkPacker.exe" (
    start "" "%PROJ%\build\FpkPacker.exe" %*
) else (
    echo [ERROR] FpkPacker.exe not found, run scripts\build.bat first
    exit /b 1
)
endlocal