@echo off
rem clear MSYS env vars so IDF does not bail out in git-bash spawned cmd
set MSYSTEM=
set MSYSTEM_CARCH=
set MSYSTEM_CHOST=
set MSYSTEM_PREFIX=
rem this project targets esp32s3, override global IDF_TARGET=esp32
set IDF_TARGET=esp32s3
call D:\soft\Espressif\frameworks\esp-idf-v5.5.3\export.bat
cd /d F:\project\ESP32\esp32-project-development\esp32_xiaozhi_v0.2\esp32_board
idf.py build
echo BUILD_EXIT=%ERRORLEVEL%
