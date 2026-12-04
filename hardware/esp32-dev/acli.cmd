@echo off
rem Portable arduino-cli entry. All data lives in this folder; works from any location; never writes to C:
set "ARDUINO_DIRECTORIES_DATA=%~dp0data"
set "ARDUINO_DIRECTORIES_DOWNLOADS=%~dp0downloads"
set "ARDUINO_DIRECTORIES_USER=%~dp0sketchbook"
set "ARDUINO_BOARD_MANAGER_ADDITIONAL_URLS=https://espressif.github.io/arduino-esp32/package_esp32_index_cn.json"
set "ARDUINO_LIBRARY_ENABLE_UNSAFE_INSTALL=true"
"%~dp0arduino-cli\arduino-cli.exe" --config-dir "%~dp0." --no-color %*
