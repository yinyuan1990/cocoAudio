@echo off
rem Flash the PRE-BUILT firmware in build\out (no compile).  Usage: flash.cmd  or  flash.cmd COM5
cd /d "%~dp0"
set PORT=%1
if "%PORT%"=="" (
  for /f "tokens=1" %%p in ('acli.cmd board list ^| findstr /i "COM"') do set PORT=%%p
)
if "%PORT%"=="" (
  echo [ERROR] No COM port found. Close monitor.cmd first, check the USB data cable and driver.
  pause
  exit /b 1
)
if not exist build\out\xinsheng_device.ino.bin (
  echo [ERROR] build\out\xinsheng_device.ino.bin not found. Extract the update zip into this folder first.
  pause
  exit /b 1
)
echo Using port %PORT%  -  flashing pre-built firmware (about 30-60s) ...
echo If it stays at "Connecting....." : hold BOOT, press RST, release RST, release BOOT.
call acli.cmd upload sketchbook\xinsheng_device --input-dir build\out -b "esp32:esp32:esp32:PSRAM=disabled,PartitionScheme=huge_app,UploadSpeed=921600" -p %PORT% -v
if errorlevel 1 (
  echo.
  echo [ERROR] Flash failed. If stuck at "Connecting....", hold BOOT, press RST, release RST, release BOOT, then retry.
) else (
  echo.
  echo [OK] Flash done. Board is restarting. Run monitor.cmd to see the log.
)
pause
