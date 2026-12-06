@echo off
rem ============================================================================
rem  build-driver.cmd - Build ext4drv.sys tanpa integrasi MSBuild WDK.
rem  Memakai cl.exe/link.exe dari VS 2022 Build Tools + header/lib WDK 26100.
rem ============================================================================
setlocal EnableExtensions

set "VSROOT=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
set "WDKROOT=C:\Program Files (x86)\Windows Kits\10"
set "WDKVER=10.0.26100.0"

if not exist "%VSROOT%\Common7\Tools\VsDevCmd.bat" (
    echo [ERROR] VsDevCmd.bat tidak ditemukan di "%VSROOT%".
    exit /b 1
)
if not exist "%WDKROOT%\Include\%WDKVER%\km\ntddk.h" (
    echo [ERROR] Header WDK km tidak ditemukan.
    exit /b 1
)

call "%VSROOT%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul
if errorlevel 1 (
    echo [ERROR] Gagal menyiapkan environment Visual Studio.
    exit /b 1
)

set "INCLUDE=%WDKROOT%\Include\%WDKVER%\km;%WDKROOT%\Include\%WDKVER%\shared;%WDKROOT%\Include\%WDKVER%\ucrt;%INCLUDE%"
set "LIB=%WDKROOT%\Lib\%WDKVER%\km\x64;%WDKROOT%\Lib\%WDKVER%\ucrt\x64;%LIB%"

set "ROOT=%~dp0"
set "OUT=%ROOT%build"
if not exist "%OUT%" mkdir "%OUT%"

set "CFLAGS=/nologo /c /kernel /GS- /Zl /W4 /O2 /Oy- /D_AMD64_ /DAMD64 /D_WIN64 /DNTDDK /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00"
set "INCS=/I"%ROOT%src" /I"%ROOT%..\ext4core\include""

echo [1/3] Compiling driver.c ...
cl %CFLAGS% %INCS% /Fo"%OUT%\driver.obj" "%ROOT%src\driver.c"
if errorlevel 1 goto :fail

echo [2/4] Compiling ext4_core.c ...
cl %CFLAGS% %INCS% /Fo"%OUT%\ext4_core.obj" "%ROOT%..\ext4core\src\ext4_core.c"
if errorlevel 1 goto :fail

echo [3/4] Compiling ext4_write.c ...
cl %CFLAGS% %INCS% /Fo"%OUT%\ext4_write.obj" "%ROOT%..\ext4core\src\ext4_write.c"
if errorlevel 1 goto :fail

echo [4/4] Compiling ext4_crc32c.c ...
cl %CFLAGS% %INCS% /Fo"%OUT%\ext4_crc32c.obj" "%ROOT%..\ext4core\src\ext4_crc32c.c"
if errorlevel 1 goto :fail

echo [LINK] Linking ext4drv.sys ...
link /nologo /DRIVER /SUBSYSTEM:NATIVE /MACHINE:X64 /ENTRY:DriverEntry /NODEFAULTLIB /OUT:"%OUT%\ext4drv.sys" "%OUT%\driver.obj" "%OUT%\ext4_core.obj" "%OUT%\ext4_write.obj" "%OUT%\ext4_crc32c.obj" ntoskrnl.lib BufferOverflowK.lib hal.lib wdmsec.lib
if errorlevel 1 goto :fail

echo.
echo [OK] Hasil: "%OUT%\ext4drv.sys"
exit /b 0

:fail
echo.
echo [GAGAL] Build berhenti. Lihat pesan di atas.
exit /b 1
