@echo off
setlocal EnableExtensions
rem ============================================================================
rem  ext4win-winfsp.cmd - mount partisi ext4 CachyOS sebagai drive read-only
rem  memakai WinFsp + broker. Tidak membutuhkan Administrator.
rem
rem  Pemakaian:
rem    ext4win-winfsp.cmd              -> drive Z:
rem    ext4win-winfsp.cmd E:           -> drive E:
rem
rem  Tutup jendela ini (atau Ctrl+C) untuk melepas drive.
rem ============================================================================

set "PROJECT=%~dp0.."
set "PYTHON=%LOCALAPPDATA%\Programs\Python\Python311\python.exe"
set "DRIVE=%~1"
if "%DRIVE%"=="" set "DRIVE=Z:"

if not exist "%PYTHON%" (
    echo [ext4win] Python 3.11 tidak ditemukan di:
    echo            %PYTHON%
    echo [ext4win] Pasang Python 3.11 user-scope, atau sesuaikan PYTHON
    echo            di dalam script ini.
    pause
    exit /b 1
)

cd /d "%PROJECT%" || (
    echo [ext4win] Tidak bisa masuk ke folder proyek: %PROJECT%
    pause
    exit /b 1
)

echo [ext4win] Gunakan Ctrl+C untuk melepas drive %DRIVE%.
echo.
"%PYTHON%" -m ext4ref winfsp part:0:4 %DRIVE% --broker
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" (
    echo.
    echo [ext4win] Mount berhenti dengan kode %RC%.
    echo [ext4win] Periksa service broker:
    echo            sc query ext4win-broker
    pause
)
exit /b %RC%
