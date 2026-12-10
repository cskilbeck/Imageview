@echo off
rem ----------------------------------------------------------------------
rem Build ImageView with CMake + Ninja using the MSVC x64 toolchain.
rem Works from any shell: sets up the VS environment itself if needed.
rem
rem   build                 Debug build
rem   build release         Release build
rem   build dist            Release without the test automation, for distribution
rem   build all             Debug, Release and Dist
rem   build debug clean     clean rebuild
rem
rem Output: build\x64-Debug\imageview.exe, build\x64-Release\imageview.exe,
rem         build\x64-Dist\imageview.exe
rem ----------------------------------------------------------------------
setlocal enabledelayedexpansion

set CONFIGS=
set CLEAN=
for %%A in (%*) do (
    if /i "%%A"=="debug" (
        set CONFIGS=!CONFIGS! Debug
    ) else if /i "%%A"=="release" (
        set CONFIGS=!CONFIGS! Release
    ) else if /i "%%A"=="dist" (
        set CONFIGS=!CONFIGS! Dist
    ) else if /i "%%A"=="all" (
        set CONFIGS=Debug Release Dist
    ) else if /i "%%A"=="clean" (
        set CLEAN=--clean-first
    ) else (
        echo Unknown build argument: %%A
        exit /b 1
    )
)
if not defined CONFIGS set CONFIGS=Debug

set NEED_VCVARS=0
if not defined VCINSTALLDIR set NEED_VCVARS=1
if /i not "%VSCMD_ARG_TGT_ARCH%"=="x64" set NEED_VCVARS=1

if "!NEED_VCVARS!"=="1" (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    if not exist "!VSWHERE!" (
        echo vswhere.exe not found - is Visual Studio 2022 installed?
        exit /b 1
    )
    for /f "usebackq tokens=*" %%i in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
    if not defined VSINSTALL (
        echo No Visual Studio installation with the C++ x64 toolset found
        exit /b 1
    )
    call "!VSINSTALL!\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
    if errorlevel 1 (
        echo vcvars64.bat failed
        exit /b 1
    )
)

cd /d "%~dp0"

for %%C in (%CONFIGS%) do (
    echo === %%C ===
    cmake --preset x64-%%C >nul || exit /b 1
    cmake --build --preset x64-%%C %CLEAN% || exit /b 1
)
exit /b 0
