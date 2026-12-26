@echo off
setlocal

REM build.bat - Build evoxc.exe, the library or the tests
REM
REM Usage:
REM   build.bat                  replaces bin\evoxc.exe with a compiler built from src
REM   build.bat bootstrap        builds build\bootstrap\native\lib.obj, leaves bin\evoxc.exe alone
REM   build.bat tests            bootstrap, then build\tests.exe
REM
REM Every target builds the compiler with bin\evoxc.exe, then with the result of that, and checks
REM that both generate the same code. No C compiler is needed.
REM
REM bin\evoxc.exe is committed, as it is what a fresh checkout builds with. So compiler sources
REM can't use a new language feature until it supports it: add the feature, build, then use it.

set "ROOT=%~dp0"
set "SRC=%ROOT%src"
set "STAGE0=%ROOT%bin\evoxc.exe"
set "LINKER=%ROOT%bin\radlink.exe"
set "OUT=%ROOT%build"
set "BOOT=%OUT%\bootstrap"
set "STAGE1=%BOOT%\stage1\evoxc.exe"
set "STAGE2=%BOOT%\stage2\evoxc.exe"
set "LIB_OBJ=%BOOT%\native\lib.obj"

set "TARGET=%~1"
if not defined TARGET set "TARGET=evoxc"
for %%T in (evoxc bootstrap tests) do if /I "%TARGET%"=="%%T" goto :bootstrap
echo ERROR: Unknown target "%TARGET%". Use no argument, bootstrap or tests.
exit /b 1

:bootstrap
if not exist "%STAGE0%" (echo ERROR: "%STAGE0%" not found. Restore it from git. & exit /b 1)
for %%D in (stage1 stage2 native) do if not exist "%BOOT%\%%D" mkdir "%BOOT%\%%D"
REM evoxc links with the radlink.exe next to it
for %%D in (stage1 stage2) do copy /y "%LINKER%" "%BOOT%\%%D" >nul || exit /b 1

call :stage 1 "%STAGE0%" || exit /b 1
call :stage 2 "%STAGE1%" || exit /b 1

echo === Fixed-point check ===
fc /b "%BOOT%\stage1\evoxc.obj" "%BOOT%\stage2\evoxc.obj" >nul || (echo ERROR: The compiler does not reproduce itself & exit /b 1)

if /I not "%TARGET%"=="evoxc" goto :library
copy /y "%STAGE2%" "%STAGE0%" >nul || exit /b 1
echo Built %STAGE0%
exit /b 0

:library
"%STAGE2%" build --verify-ir --kind obj -o "%LIB_OBJ%" "%SRC%\lib.evox" || (echo ERROR: Library build failed & exit /b 1)
if /I "%TARGET%"=="bootstrap" (echo Bootstrap OK & exit /b 0)

"%STAGE2%" build --import-dir "%SRC%" -o "%OUT%\tests.exe" "%ROOT%tests\main.evox"
exit /b %ERRORLEVEL%

REM stage number compiler: builds the next compiler, which then emits the object file to compare
:stage
echo === Stage %1 ===
%2 build -o "%BOOT%\stage%1\evoxc.exe" "%SRC%\evoxc.evox" || (echo ERROR: Stage %1 build failed & exit /b 1)
"%BOOT%\stage%1\evoxc.exe" build --verify-ir --kind obj -o "%BOOT%\stage%1\evoxc.obj" "%SRC%\evoxc.evox" || (echo ERROR: Stage %1 emit-obj failed & exit /b 1)
exit /b 0
