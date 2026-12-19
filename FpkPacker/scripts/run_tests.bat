@echo off
chcp 65001 >nul
setlocal
set "PROJ=%~dp0.."
set "BUILD=%PROJ%\build-tests"
set "PATH=C:\Qt\6.7.2\msvc2019_64\bin;%PATH%"
"%BUILD%\FpkPackerTests.exe" -platform offscreen > "%BUILD%\test_out.txt" 2>&1
echo TEST_EXIT=%errorlevel%
type "%BUILD%\test_out.txt"
endlocal