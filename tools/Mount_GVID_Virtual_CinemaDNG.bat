@echo off
setlocal enabledelayedexpansion
REM ============================================================================
REM  GPR CinemaDNG Zero-Copy Virtual Drive for Windows (DaVinci Resolve Ready)
REM  Drag-and-drop any .gvid clip OR folder of .gvid takes onto this .bat file!
REM ============================================================================

if "%~1"=="" (
    echo Usage: Drag and drop a .gvid file or a folder of .gvid takes onto this script.
    echo        Or run: Mount_GVID_Virtual_CinemaDNG.bat C:\path\to\clip.gvid [Z:]
    pause
    exit /b 1
)

set "INPUT=%~1"
set "DRIVE=%~2"
if "%DRIVE%"=="" set "DRIVE=Z:"

set "SCRIPT_DIR=%~dp0"
set "PYTHON_BIN=python"
where python >nul 2>nul || set "PYTHON_BIN=py -3"

echo ============================================================================
echo  Mounting Virtual CinemaDNG Drive (%DRIVE%) for:
echo    "%INPUT%"
echo  Zero disk extraction - drag %DRIVE%\ directly into DaVinci Resolve!
echo  Press Ctrl+C in this window when finished to unmount cleanly.
echo ============================================================================
echo.

REM Launch Explorer on the mounted drive once ready (after 2s delay)
start "" cmd /c "timeout /t 2 /nobreak >nul && explorer %DRIVE%\"

%PYTHON_BIN% "%SCRIPT_DIR%gpr_cam.py" mount "%INPUT%" %DRIVE% --backend auto
if errorlevel 1 (
    echo.
    echo [!] Mount exited with an error.
    echo     If WebClient is not running, start it once from an Admin Command Prompt:
    echo         net start webclient
    echo     Or install WinFsp (https://winfsp.dev) + "pip install winfspy" for a native local drive.
    pause
)
endlocal
