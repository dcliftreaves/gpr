@echo off
setlocal
if "%~1"=="" (
  echo Drag and drop a CinePi CinemaDNG folder onto this script to pack it into a single AN03 .gvid file.
  pause
  exit /b 1
)
set "SCRIPT_DIR=%~dp0"
set "IN_DIR=%~1"
set "OUT_GVID=%~dpn1_an03.gvid"
echo Ingesting CinemaDNG folder "%IN_DIR%" -^> "%OUT_GVID%" (AN03) ...
python "%SCRIPT_DIR%gpr_cam.py" ingest "%IN_DIR%" --output "%OUT_GVID%" --codec an03
if errorlevel 1 (
  echo.
  echo Ingest failed. Make sure Python 3, numpy, tifffile, and the GPR binaries are installed.
  pause
  exit /b 1
)
echo.
echo Done! Single-file crash-proof RAW clip created: "%OUT_GVID%"
pause
