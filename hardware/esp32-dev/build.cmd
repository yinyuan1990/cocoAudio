@echo off
rem Compile only (no board needed)
cd /d "%~dp0"
call acli.cmd compile -b "esp32:esp32:esp32:PSRAM=disabled,PartitionScheme=huge_app,UploadSpeed=921600" --build-path build\xinsheng_device --output-dir build\out sketchbook\xinsheng_device
