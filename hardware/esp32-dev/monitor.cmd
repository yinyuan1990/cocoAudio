@echo off
rem Serial monitor (Ctrl+C to exit).  Usage: monitor.cmd  or  monitor.cmd COM5
cd /d "%~dp0"
chcp 65001 >nul
set PORT=%1
if "%PORT%"=="" (
  for /f "tokens=1" %%p in ('acli.cmd board list ^| findstr /i "COM"') do set PORT=%%p
)
if "%PORT%"=="" (
  echo [ERROR] No COM port found.
  pause
  exit /b 1
)
echo Port %PORT%  baud 115200  (Ctrl+C to exit)
call acli.cmd monitor -p %PORT% -c baudrate=115200
