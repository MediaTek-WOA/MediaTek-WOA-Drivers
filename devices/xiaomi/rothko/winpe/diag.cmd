@echo off
setlocal EnableExtensions EnableDelayedExpansion
title RothkoDiag CLI - Touch / UFS / CPU
set "OUT=X:\RothkoDiag"
set "KDIR=X:\RothkoDrv"
set "STAT=%OUT%\status.txt"
if not exist "%OUT%" md "%OUT%" >nul 2>&1
if not exist "%KDIR%" md "%KDIR%" >nul 2>&1
set "MEDIA="
for %%V in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if exist "%%V:\sources\boot.wim" set "MEDIA=%%V:\"
set /a SAMPLE=0

:loop
set /a SAMPLE+=1
call :snapshot > "%STAT%" 2>&1
type "%STAT%"
if defined MEDIA (
  if not exist "!MEDIA!RothkoDiag" md "!MEDIA!RothkoDiag" >nul 2>&1
  copy /y "%STAT%" "!MEDIA!RothkoDiag\status.txt" >nul 2>&1
  if exist "%OUT%\install.log" copy /y "%OUT%\install.log" "!MEDIA!RothkoDiag\install.log" >nul 2>&1
)
ping -n 5 127.0.0.1 >nul 2>&1
goto loop

:snapshot
echo ================================================================================
echo ROTHKO CLI DIAG  sample=!SAMPLE!  %DATE% %TIME%  (poll every 4s)
echo ================================================================================
echo [CPU] NUMBER_OF_PROCESSORS=%NUMBER_OF_PROCESSORS%
reg query "HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\0" /v ProcessorNameString 2>nul | findstr /i ProcessorNameString
echo.
echo [TOUCH] ACPI\ROTH0001
pnputil /enum-devices /instanceid "ACPI\ROTH0001\0" /drivers 2>&1
sc query RothkoTouch 2>&1
echo --- Touch Device Parameters (driver diagnostics) ---
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\ROTH0001\0\Device Parameters" 2>&1
echo.
echo [UFS] ACPI\MTKU0001
pnputil /enum-devices /instanceid "ACPI\MTKU0001\0" /drivers 2>&1
sc query mtkufs 2>&1
echo --- UFS klog tail ---
if exist "%KDIR%\ufs-klog.txt" call :tail "%KDIR%\ufs-klog.txt" 8
if not exist "%KDIR%\ufs-klog.txt" echo (no UFS klog: driver did not reach FindAdapter or X:\RothkoDrv missing)
echo.
echo [ALL PROBLEM DEVICES]
pnputil /enum-devices /problem 2>&1
echo.
echo [INSTALL LOG TAIL]
if exist "%OUT%\install.log" call :tail "%OUT%\install.log" 18
echo [FILES] X:\RothkoDiag\status.txt install.log setupapi.dev.log touch_reg.txt ufs_reg.txt services.txt drivers.txt
exit /b 0

:tail
set "F=%~1"
set "N=%~2"
set "CNT=0"
if exist "%F%" for /f "usebackq delims=" %%L in ("%F%") do set /a CNT+=1
if !CNT! EQU 0 exit /b 0
set /a START=CNT-N+1
if !START! LSS 1 set "START=1"
set "LN=0"
for /f "usebackq delims=" %%L in ("%F%") do (
  set /a LN+=1
  if !LN! GEQ !START! echo(%%L
)
exit /b 0
