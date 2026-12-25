@echo off
chcp 65001 >nul
setlocal

rem Build and run the offscreen logic self-test (uses a stub fnpack.exe, never real FPK packing)
set "QT_DIR=C:\Qt\6.7.2\msvc2019_64"
set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
set "NINJA_DIR=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"
set "PROJ=%~dp0.."
set "BUILD=%PROJ%\build-tests"

call "%VCVARS%" >nul
set "PATH=%NINJA_DIR%;%QT_DIR%\bin;%PATH%"

cmake -S "%PROJ%\tests" -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="%QT_DIR%"
if errorlevel 1 exit /b 1
cmake --build "%BUILD%"
if errorlevel 1 exit /b 1

"%QT_DIR%\bin\windeployqt.exe" --release --no-translations "%BUILD%\FpkPackerTests.exe" >nul
rem offscreen platform plugin is not copied by windeployqt, add it for headless self-test
copy /y "%QT_DIR%\plugins\platforms\qoffscreen.dll" "%BUILD%\platforms\qoffscreen.dll" >nul
"%BUILD%\FpkPackerTests.exe" -platform offscreen
endlocal