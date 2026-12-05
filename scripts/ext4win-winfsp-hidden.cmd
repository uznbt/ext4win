@echo off
setlocal EnableExtensions
rem ============================================================================
rem  ext4win-winfsp-hidden.cmd - versi tanpa jendela untuk auto-start.
rem  Dijalankan oleh ext4win-winfsp-startup.vbs. Log ada di
rem  %TEMP%\ext4win-winfsp.log
rem ============================================================================

set "PROJECT=%~dp0.."
set "PYTHON=%LOCALAPPDATA%\Programs\Python\Python311\pythonw.exe"
set "LOG=%TEMP%\ext4win-winfsp.log"

if not exist "%PYTHON%" exit /b 1
cd /d "%PROJECT%" || exit /b 1

rem Broker adalah service Automatic, tetapi saat login bisa belum siap.
rem Coba beberapa kali dengan jeda singkat.
for /l %%I in (1,1,10) do (
    "%PYTHON%" -u -m ext4ref winfsp part:0:4 Z: --broker --no-open >> "%LOG%" 2>&1
    if not errorlevel 1 exit /b 0
    >nul timeout /t 3 /nobreak
)
exit /b 1
