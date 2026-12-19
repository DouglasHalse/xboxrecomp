@echo off
rem Builds and runs the on-screen pad's D-pad / union check. See README.md.
setlocal

where cl >nul 2>&1
if errorlevel 1 call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1

set WORK=%TEMP%\touch_pad_dpad_test
set EXE=%WORK%\touch_pad_dpad.exe
if not exist "%WORK%" mkdir "%WORK%"

cl /nologo /W4 /O2 /D_CRT_SECURE_NO_WARNINGS /Fe"%EXE%" "%~dp0test_main.c" || exit /b 1
"%EXE%"
exit /b %ERRORLEVEL%
