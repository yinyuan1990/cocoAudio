@echo off
rem Compile + upload.  Usage: upload.cmd          (auto-detect COM port)
rem                            upload.cmd COM5     (specify port)
cd /d "%~dp0"
set PORT=%1
if "%PORT%"=="" (
  for /f "tokens=1" %%p in ('acli.cmd board list ^| findstr /i "COM"') do set PORT=%%p
)
if "%PORT%"=="" (
  echo [ERROR] No COM port found. Close monitor.cmd first, use a DATA cable, check the driver.
  pause
  exit /b 1
)
echo Using port %PORT%
call acli.cmd compile -b "esp32:esp32:esp32:PSRAM=disabled,PartitionScheme=huge_app,UploadSpeed=921600" --build-path build\xinsheng_device --output-dir build\out sketchbook\xinsheng_device --upload -p %PORT%
if errorlevel 1 (
  echo.
  echo [ERROR] Upload failed. If stuck at "Connecting....", hold BOOT, press RST, release RST, release BOOT, then retry.
)
pause
