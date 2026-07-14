@echo off
setlocal enabledelayedexpansion

echo [1/4] Switching to project directory...
cd /d "%~dp0"

echo [2/4] Installing dependencies...
py -m pip install --upgrade pip
if errorlevel 1 goto :error
py -m pip install -r requirements.txt
if errorlevel 1 goto :error

echo [3/4] Building EXE with PyInstaller...
if exist build rmdir /s /q build
if exist dist rmdir /s /q dist
if exist xmodem_download_tool.spec del /f /q xmodem_download_tool.spec
if exist xmodem_download_tool_dir.spec del /f /q xmodem_download_tool_dir.spec

py -m PyInstaller --noconfirm --clean --windowed --onefile --icon assets\app_second.ico --add-data "assets\app_second.ico;assets" --add-data "assets\app_fixed.ico;assets" --add-data "assets\app.ico;assets" --name xmodem_download_tool --version-file version_info.txt code\xmodem_download_tool.py
if errorlevel 1 goto :error

echo [4/4] Build completed.
echo Output: dist\xmodem_download_tool.exe
goto :end

:error
echo Build failed. Please check the error log above.
exit /b 1

:end
endlocal

