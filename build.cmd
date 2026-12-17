@echo off
rem Build the R6 Vegas 2 mod (x86). Usage: build.cmd [Release|Debug] [outdir]
setlocal enabledelayedexpansion
set "CFG=%~1"
if "%CFG%"=="" set "CFG=Release"
set "OUT=%~2"
if "%OUT%"=="" set "OUT=%~dp0..\work\build"
set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
set "CMAKE=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set "NINJA=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
call "%VCVARS%" x86 >nul
if errorlevel 1 exit /b 1
"%CMAKE%" -S "%~dp0." -B "%OUT%" -G Ninja "-DCMAKE_BUILD_TYPE=%CFG%" "-DCMAKE_MAKE_PROGRAM=%NINJA%" || exit /b 1
"%CMAKE%" --build "%OUT%" || exit /b 1
echo Built into %OUT%
