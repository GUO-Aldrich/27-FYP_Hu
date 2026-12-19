@echo off
chcp 65001 >nul
cd /d "%~dp0"
title STM32 Health Web Debug Server

where python >nul 2>nul
if %errorlevel%==0 (
    python server.py
    goto end
)

where py >nul 2>nul
if %errorlevel%==0 (
    py server.py
    goto end
)

echo [ERROR] Python was not found. Please install Python 3 and enable "Add python.exe to PATH".

:end
echo.
echo Server stopped. Press any key to close this window.
pause >nul
