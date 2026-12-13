@echo off
setlocal
cd /d "%~dp0" || exit /b 1
tasklist /FI "IMAGENAME eq studio-brightness-plusplus.exe" /FO CSV /NH | findstr /I /L /C:"studio-brightness-plusplus.exe" >nul
if not errorlevel 1 (
    echo Studio Brightness++ is running. Use Quit in the tray and run this file again.
    pause
    exit /b 1
)
echo Building Studio Brightness++ with Adaptive Tone...
call build.bat
if errorlevel 1 (
    echo Build failed. Keep the first compiler error for troubleshooting.
    pause
    exit /b 1
)
echo Opening Studio Brightness++ in the notification area.
start "" "%~dp0bin\studio-brightness-plusplus.exe"
