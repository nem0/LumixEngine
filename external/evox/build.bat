@echo off
setlocal enabledelayedexpansion

REM build.bat - Build evoxc.exe standalone Evox runner using cl.exe or clang-cl
REM
REM Usage:
REM   build.bat
REM   build.bat tests
REM   build.bat clang
REM   build.bat tests clang

set SCRIPT_DIR=%~dp0
set SRC_DIR=%SCRIPT_DIR%..\..\src
set EXT_DIR=%SCRIPT_DIR%.
set OUT_DIR=%SCRIPT_DIR%build
set TARGET=evoxc
set COMPILER=cl
set USE_CLANG=0
set VSDEV_CMD=

if /I "%~1"=="tests" set TARGET=tests
if /I "%~2"=="tests" set TARGET=tests

if /I "%~1"=="clang" set COMPILER=clang-cl
if /I "%~1"=="clang-cl" set COMPILER=clang-cl
if /I "%~1"=="/clang" set COMPILER=clang-cl
if /I "%~2"=="clang" set COMPILER=clang-cl
if /I "%~2"=="clang-cl" set COMPILER=clang-cl
if /I "%~2"=="/clang" set COMPILER=clang-cl

if /I "%COMPILER%"=="clang-cl" set USE_CLANG=1

set CONFIG=debug
if /I "%~1"=="release" set CONFIG=release
if /I "%~2"=="release" set CONFIG=release
if /I "%~3"=="release" set CONFIG=release

if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"

if "%USE_CLANG%"=="0" (
    where cl.exe >nul 2>&1
    if errorlevel 1 (
        for /f "usebackq delims=" %%I in (`where vswhere.exe 2^>nul`) do (
            for /f "usebackq delims=" %%J in (`"%%I" -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do set "VSDEV_CMD=%%J\Common7\Tools\VsDevCmd.bat"
        )
        if not defined VSDEV_CMD if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat" set "VSDEV_CMD=%ProgramFiles%\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat"
        if not defined VSDEV_CMD if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Professional\Common7\Tools\VsDevCmd.bat" set "VSDEV_CMD=%ProgramFiles%\Microsoft Visual Studio\2022\Professional\Common7\Tools\VsDevCmd.bat"
        if not defined VSDEV_CMD if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Insiders\Common7\Tools\VsDevCmd.bat" set "VSDEV_CMD=%ProgramFiles%\Microsoft Visual Studio\2022\Insiders\Common7\Tools\VsDevCmd.bat"
        if defined VSDEV_CMD (
            call "!VSDEV_CMD!" -no_logo -arch=x64 -host_arch=x64
            if errorlevel 1 exit /b !errorlevel!
        )
    )
    REM Verify x64 cl.exe is available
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
set CFLAGS=%COMMON_FLAGS% /TC /D_CRT_NONSTDC_NO_DEPRECATE /DSTATIC_PLUGINS
set CXXFLAGS=%COMMON_FLAGS% /std:c++20 /D_CRT_NONSTDC_NO_DEPRECATE /DSTATIC_PLUGINS
if /I "%TARGET%"=="tests" (
    set CFLAGS=%CFLAGS% /Od /MDd /DEX_TESTS
    set CXXFLAGS=%CXXFLAGS% /Od /MDd /DEX_TESTS
) else (
    if /I "%CONFIG%"=="release" (
        set CFLAGS=%CFLAGS% /O2 /Gy /Gw /MD /DNDEBUG
        set CXXFLAGS=%CXXFLAGS% /O2 /Gy /Gw /MD /DNDEBUG
    ) else (
        set CFLAGS=%CFLAGS% /Od /MDd
        set CXXFLAGS=%CXXFLAGS% /Od /MDd
    )
)

if /I "%TARGET%"=="tests" (
    set LDFLAGS=/nologo /DEBUG /INCREMENTAL:NO /OUT:"%OUT_DIR%\tests.exe"
) else (
    set LDFLAGS=/nologo /DEBUG /INCREMENTAL:NO /OUT:"%OUT_DIR%\evoxc.exe"
)

REM Clean up stale objects from previous runs.
del /q /f "%SCRIPT_DIR%*.obj" >nul 2>&1
del /q /f "%SCRIPT_DIR%..\*.obj" >nul 2>&1

if /I "%TARGET%"=="tests" (
	%COMPILER% %CXXFLAGS% /c "%SCRIPT_DIR%tests/main.cpp" "%SCRIPT_DIR%parser.cpp" "%SCRIPT_DIR%formatter.cpp" "%SCRIPT_DIR%types.cpp" "%SCRIPT_DIR%compiler.cpp" "%SCRIPT_DIR%ir.cpp" "%SCRIPT_DIR%ssa_verify.cpp" "%SCRIPT_DIR%ssa_lower.cpp" "%SCRIPT_DIR%ssa_opt.cpp" "%SCRIPT_DIR%ssa_emit_bc.cpp" "%SCRIPT_DIR%capi.cpp" "%SCRIPT_DIR%platform.cpp"
	if errorlevel 1 exit /b !errorlevel!
	%COMPILER% %CFLAGS% /c "%SCRIPT_DIR%runtime.c" "%SCRIPT_DIR%debugger.c" "%SCRIPT_DIR%jit_x64.c" "%SCRIPT_DIR%aot_coff.c"
	if errorlevel 1 exit /b !errorlevel!
	%COMPILER% "main.obj" "parser.obj" "formatter.obj" "types.obj" "compiler.obj" "ir.obj" "ssa_verify.obj" "ssa_lower.obj" "ssa_opt.obj" "ssa_emit_bc.obj" "runtime.obj" "debugger.obj" "jit_x64.obj" "aot_coff.obj" "capi.obj" "platform.obj" /link %LDFLAGS%
) else (
	%COMPILER% %CFLAGS% /c "%SCRIPT_DIR%evoxc.c"
	if errorlevel 1 exit /b !errorlevel!
	%COMPILER% %CFLAGS% /DEX_AOT_MAIN /c "%SCRIPT_DIR%aot_main.c"
	if errorlevel 1 exit /b !errorlevel!
	%COMPILER% %CXXFLAGS% /c "%SCRIPT_DIR%parser.cpp" "%SCRIPT_DIR%formatter.cpp" "%SCRIPT_DIR%types.cpp" "%SCRIPT_DIR%compiler.cpp" "%SCRIPT_DIR%ir.cpp" "%SCRIPT_DIR%ssa_verify.cpp" "%SCRIPT_DIR%ssa_lower.cpp" "%SCRIPT_DIR%ssa_opt.cpp" "%SCRIPT_DIR%ssa_emit_bc.cpp" "%SCRIPT_DIR%capi.cpp" "%SCRIPT_DIR%platform.cpp"
	if errorlevel 1 exit /b !errorlevel!
	%COMPILER% %CFLAGS% /c "%SCRIPT_DIR%runtime.c" "%SCRIPT_DIR%debugger.c" "%SCRIPT_DIR%jit_x64.c" "%SCRIPT_DIR%aot_coff.c"
	if errorlevel 1 exit /b !errorlevel!
	%COMPILER% "evoxc.obj" "parser.obj" "formatter.obj" "types.obj" "compiler.obj" "ir.obj" "ssa_verify.obj" "ssa_lower.obj" "ssa_opt.obj" "ssa_emit_bc.obj" "runtime.obj" "debugger.obj" "jit_x64.obj" "aot_coff.obj" "capi.obj" "platform.obj" /link %LDFLAGS%
	if errorlevel 1 exit /b !errorlevel!
	lib /NOLOGO /OUT:"%OUT_DIR%\evox_rt.lib" "aot_main.obj" "runtime.obj" "debugger.obj" "jit_x64.obj" "aot_coff.obj" "capi.obj" "platform.obj" "parser.obj" "formatter.obj" "types.obj" "compiler.obj" "ir.obj" "ssa_verify.obj" "ssa_lower.obj" "ssa_opt.obj" "ssa_emit_bc.obj"
)

set RESULT=%errorlevel%

REM Clean up intermediate files created by cl/cland-cl.
del /q /f "%SCRIPT_DIR%*.obj" >nul 2>&1
del /q /f "%SCRIPT_DIR%..\*.obj" >nul 2>&1
del /q /f "%SCRIPT_DIR%vc*.pdb" >nul 2>&1
del /q /f "%SCRIPT_DIR%..\vc*.pdb" >nul 2>&1

exit /b %RESULT%
