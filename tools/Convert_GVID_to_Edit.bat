@echo off
setlocal
if "%~1"=="" (
  echo Drag and drop a .gvid file onto this script to render a ready-to-edit 10-bit Filmic ProRes 422 HQ .mov.
  pause
  exit /b 1
)
set "SCRIPT_DIR=%~dp0"
set "IN_CLIP=%~1"
set "OUT_MOV=%~dpn1_filmic.mov"
echo Rendering "%IN_CLIP%" -^> "%OUT_MOV%" ...
python "%SCRIPT_DIR%gpr_cam.py" render "%IN_CLIP%" --output "%OUT_MOV%"
if errorlevel 1 (
  echo.
  echo Render failed. Make sure Python 3, FFmpeg, and the GPR binaries are installed.
  pause
  exit /b 1
)
echo.
echo Done! Ready for DaVinci Resolve / Kdenlive / Premiere: "%OUT_MOV%"
pause
