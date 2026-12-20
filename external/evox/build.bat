@echo off
setlocal enabledelayedexpansion

REM build.bat - Build standalone evoxc.exe / tests.exe from the self-hosted C99 bootstrap
REM
REM Usage:
REM   build.bat [release|debug] [clang]
REM   build.bat tests [clang]
REM   build.bat bootstrap

set SCRIPT_DIR=%~dp0
set SRC_DIR=%SCRIPT_DIR%..\..\src
set EXT_DIR=%SCRIPT_DIR%.
set OUT_DIR=%SCRIPT_DIR%build
set BOOTSTRAP_C=%SCRIPT_DIR%bootstrap\evox_bootstrap.c
set TARGET=evoxc
set COMPILER=cl
set USE_CLANG=0
set VSDEV_CMD=

if /I "%~1"=="bootstrap" (
    call "%SCRIPT_DIR%bootstrap\run.bat"
    exit /b !errorlevel!
)

if /I "%~1"=="tests" set TARGET=tests
if /I "%~2"=="tests" set TARGET=tests

if /I "%~1"=="clang" set COMPILER=clang-cl
if /I "%~1"=="clang-cl" set COMPILER=clang-cl
if /I "%~1"=="/clang" set COMPILER=clang-cl
if /I "%~2"=="clang" set COMPILER=clang-cl
if /I "%~2"=="clang-cl" set COMPILER=clang-cl
if /I "%~2"=="/clang" set COMPILER=clang-cl

if /I "%COMPILER%"=="clang-cl" set USE_CLANG=1

set CONFIG=release
if /I "%~1"=="debug" set CONFIG=debug
if /I "%~2"=="debug" set CONFIG=debug
if /I "%~3"=="debug" set CONFIG=debug
if /I "%~1"=="release" set CONFIG=release
if /I "%~2"=="release" set CONFIG=release
if /I "%~3"=="release" set CONFIG=release

if not exist "%BOOTSTRAP_C%" (
    echo ERROR: Bootstrap C source not found at "%BOOTSTRAP_C%"
    exit /b 1
)

if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"

if "%USE_CLANG%"=="0" (
    where cl.exe >nul 2>&1
    if errorlevel 1 (
        for /f "usebackq delims=" %%I in (`where vswhere.exe 2^>nul`) do (
            for /f "usebackq delims=" %%J in (`"%%I" -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do set "VSDEV_CMD=%%J\Common7\Tools\VsDevCmd.bat"
        )
        if not defined VSDEV_CMD if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat" set "VSDEV_CMD=%ProgramFiles%\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat"
        if not defined VSDEV_CMD if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Professional\Common7\Tools\VsDevCmd.bat" set "VSDEV_CMD=%ProgramFiles%\Microsoft Visual Studio\2022\Professional\Common7\Tools\VsDevCmd.bat"
        if not defined VSDEV_CMD if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\Common7\Tools\VsDevCmd.bat" set "VSDEV_CMD=%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\Common7\Tools\VsDevCmd.bat"
        if not defined VSDEV_CMD if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Insiders\Common7\Tools\VsDevCmd.bat" set "VSDEV_CMD=%ProgramFiles%\Microsoft Visual Studio\2022\Insiders\Common7\Tools\VsDevCmd.bat"
        if not defined VSDEV_CMD if exist "%ProgramFiles%\Microsoft Visual Studio\18\Insiders\Common7\Tools\VsDevCmd.bat" set "VSDEV_CMD=%ProgramFiles%\Microsoft Visual Studio\18\Insiders\Common7\Tools\VsDevCmd.bat"
        if defined VSDEV_CMD (
            call "!VSDEV_CMD!" -no_logo -arch=x64 -host_arch=x64
            if errorlevel 1 exit /b !errorlevel!
        )
    )
    cl.exe 2>&1 | findstr /C:"for x64" >nul 2>&1
    if errorlevel 1 (
        echo Warning: cl.exe is not targeting x64.
    )
) else (
    where clang-cl >nul 2>&1
    if errorlevel 1 (
        echo Error: clang-cl is not available in PATH.
        exit /b 1
    )
)

set COMMON_FLAGS=/nologo /EHsc /Zi /I"%SRC_DIR%" /I"%EXT_DIR%"
set CFLAGS=%COMMON_FLAGS% /TC /D_CRT_NONSTDC_NO_DEPRECATE /D_CRT_SECURE_NO_WARNINGS /DSTATIC_PLUGINS
set CXXFLAGS=%COMMON_FLAGS% /std:c++20 /D_CRT_NONSTDC_NO_DEPRECATE /D_CRT_SECURE_NO_WARNINGS /DSTATIC_PLUGINS
if /I "%TARGET%"=="tests" (
    set CFLAGS=%CFLAGS% /O2 /MD /DEX_TESTS /DEX_SELF_HOSTED
    set CXXFLAGS=%CXXFLAGS% /Od /MD /DEX_TESTS /DEX_SELF_HOSTED
) else (
    if /I "%CONFIG%"=="release" (
        set CFLAGS=%CFLAGS% /O2 /Gy /Gw /MD /DNDEBUG
    ) else (
        set CFLAGS=%CFLAGS% /Od /MDd
    )
)

if /I "%TARGET%"=="tests" (
    set LDFLAGS=/nologo /DEBUG /INCREMENTAL:NO /OUT:"%OUT_DIR%\tests.exe"
) else (
    set LDFLAGS=/nologo /DEBUG /INCREMENTAL:NO /OUT:"%OUT_DIR%\evoxc.exe"
)

pushd "%OUT_DIR%"

if /I "%TARGET%"=="tests" (
    %COMPILER% %CFLAGS% /w /c "%BOOTSTRAP_C%" /Fo"%OUT_DIR%\evox_bootstrap.obj"
    if errorlevel 1 goto :fail
    %COMPILER% %CXXFLAGS% /c "%SCRIPT_DIR%tests\main.cpp" /Fo"%OUT_DIR%\main.obj"
    if errorlevel 1 goto :fail
    link.exe %LDFLAGS% "%OUT_DIR%\main.obj" "%OUT_DIR%\evox_bootstrap.obj"
    if errorlevel 1 goto :fail
) else (
    %COMPILER% %CFLAGS% /c "%SCRIPT_DIR%tools\evoxc.c" /Fo"%OUT_DIR%\evoxc.obj"
    if errorlevel 1 goto :fail
    %COMPILER% %CFLAGS% /DEX_AOT_MAIN /c "%SCRIPT_DIR%tools\aot_main.c" /Fo"%OUT_DIR%\aot_main.obj"
    if errorlevel 1 goto :fail
    %COMPILER% %CFLAGS% /w /c "%BOOTSTRAP_C%" /Fo"%OUT_DIR%\evox_bootstrap.obj"
    if errorlevel 1 goto :fail
    link.exe %LDFLAGS% "%OUT_DIR%\evoxc.obj" "%OUT_DIR%\evox_bootstrap.obj"
    if errorlevel 1 goto :fail
    lib.exe /NOLOGO /OUT:"%OUT_DIR%\evox_rt.lib" "%OUT_DIR%\aot_main.obj" "%OUT_DIR%\evox_bootstrap.obj"
    if errorlevel 1 goto :fail
)

del /q /f "%OUT_DIR%\*.obj" >nul 2>&1
popd
exit /b 0

:fail
set RESULT=%errorlevel%
del /q /f "%OUT_DIR%\*.obj" >nul 2>&1
popd
exit /b %RESULT%
