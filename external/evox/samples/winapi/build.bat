@echo off
setlocal
set "SAMPLE_DIR=%~dp0"
set "EVOXC=%SAMPLE_DIR%..\..\bin\evoxc.exe"
if not exist "%EVOXC%" (
	echo Build evoxc first: external\evox\build.bat
	exit /b 1
)
if not exist "%SAMPLE_DIR%build" mkdir "%SAMPLE_DIR%build"
"%EVOXC%" build --subsystem windows -o "%SAMPLE_DIR%build\winapi_sample.exe" "%SAMPLE_DIR%winapi.evox" || exit /b 1
echo Built %SAMPLE_DIR%build\winapi_sample.exe
