@echo off
setlocal EnableExtensions EnableDelayedExpansion
set "D=%SystemRoot%\System32\RothkoDrv"
set "U=%SystemRoot%\System32\RothkoUfs"
set "OUT=X:\RothkoDiag"
set "KDIR=X:\RothkoDrv"
set "LOG=%OUT%\install.log"
set "PN=%SystemRoot%\System32\pnputil.exe"
set "HW_T=HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\ROTH0001"
set "HW_U=HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\MTKU0001"

if not exist "%OUT%" md "%OUT%"
if not exist "%KDIR%" md "%KDIR%"
rem PECMD, winpeshl and startnet may all reach here. One loader per RAM boot.
md "%OUT%\started" 2>nul || exit /b 0
start "RothkoDiag" /max "%SystemRoot%\System32\cmd.exe" /k "%D%\diag.cmd"

> "%LOG%" echo ==== Rothko WinPE boot.cmd start %DATE% %TIME% ====
>> "%LOG%" echo SystemRoot=%SystemRoot%  NUMBER_OF_PROCESSORS=%NUMBER_OF_PROCESSORS%
>> "%LOG%" echo Media or ramdisk X: ready; UFS klog directory=%KDIR%
reg query "HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor" >"%OUT%\processors.txt" 2>&1
bcdedit /enum {current} >"%OUT%\bcd.txt" 2>&1

rem ---- 1. trust the yunluo ARM64 test certificate in both stores (RAM hive) ----
call "%D%\import-cert.cmd" "%LOG%"
reg query "HKLM\SOFTWARE\Microsoft\SystemCertificates\Root\Certificates\EDE59505DE3DD779ED049E2A07F3261AE9A771F8" >nul 2>&1
if errorlevel 1 echo [cert] Root entry MISSING >> "%LOG%"
reg query "HKLM\SOFTWARE\Microsoft\SystemCertificates\TrustedPublisher\Certificates\EDE59505DE3DD779ED049E2A07F3261AE9A771F8" >nul 2>&1
if errorlevel 1 echo [cert] TrustedPublisher entry MISSING >> "%LOG%"
echo [cert] Root + TrustedPublisher import finished >> "%LOG%"

rem ---- 2. wait up to ~30s for both ACPI device nodes ----
set /a i=0
:waitdev
set "READY=1"
reg query "%HW_T%" >nul 2>&1 || set "READY=0"
reg query "%HW_U%" >nul 2>&1 || set "READY=0"
if "%READY%"=="1" goto present
set /a i+=1
echo [!i!] waiting ACPI ROTH0001/MTKU0001 >> "%LOG%"
if !i! GEQ 30 goto present
ping -n 2 127.0.0.1 >nul 2>&1
goto waitdev

:present
echo --- ACPI nodes --- >> "%LOG%"
reg query "%HW_T%" >> "%LOG%" 2>&1
reg query "%HW_U%" >> "%LOG%" 2>&1

rem ---- 3. install both signed driver packages through Windows PnP ----
echo --- touch pnputil add-driver /install --- >> "%LOG%"
"%PN%" /add-driver "%D%\rothkotouch.inf" /install >> "%LOG%" 2>&1
set "T_RC=!ERRORLEVEL!"
echo [touch-add] rc=!T_RC! >> "%LOG%"
if not "!T_RC!"=="0" (
  "%SystemRoot%\System32\drvload.exe" "%D%\rothkotouch.inf" >> "%LOG%" 2>&1
  echo [touch-drvload] rc=!ERRORLEVEL! >> "%LOG%"
)

echo --- ufs pnputil add-driver /install --- >> "%LOG%"
"%PN%" /add-driver "%U%\mtkufs.inf" /install >> "%LOG%" 2>&1
set "U_RC=!ERRORLEVEL!"
echo [ufs-add] rc=!U_RC! >> "%LOG%"
if not "!U_RC!"=="0" (
  "%SystemRoot%\System32\drvload.exe" "%U%\mtkufs.inf" >> "%LOG%" 2>&1
  echo [ufs-drvload] rc=!ERRORLEVEL! >> "%LOG%"
)

"%PN%" /scan-devices >> "%LOG%" 2>&1
echo [scan] rc=!ERRORLEVEL! >> "%LOG%"

rem ---- 4. poll services/PnP for ~10s and capture detailed evidence ----
for /L %%I in (1,1,5) do (
  ping -n 3 127.0.0.1 >nul 2>&1
  echo --- poll %%I --- >> "%LOG%"
  sc query RothkoTouch >> "%LOG%" 2>&1
  sc query mtkufs >> "%LOG%" 2>&1
  "%PN%" /enum-devices /instanceid "ACPI\ROTH0001\0" /drivers >> "%LOG%" 2>&1
  "%PN%" /enum-devices /instanceid "ACPI\MTKU0001\0" /drivers >> "%LOG%" 2>&1
)

>"%OUT%\touch.txt" echo === touch device ===
"%PN%" /enum-devices /instanceid "ACPI\ROTH0001\0" /drivers >>"%OUT%\touch.txt" 2>&1
>"%OUT%\ufs.txt" echo === ufs device ===
"%PN%" /enum-devices /instanceid "ACPI\MTKU0001\0" /drivers >>"%OUT%\ufs.txt" 2>&1
"%PN%" /enum-devices /problem >"%OUT%\problems.txt" 2>&1
"%PN%" /enum-devices /class HIDClass >"%OUT%\hid.txt" 2>&1
"%PN%" /enum-devices /class SCSIAdapter >"%OUT%\scsi.txt" 2>&1
"%PN%" /enum-drivers >"%OUT%\drivers.txt" 2>&1
>"%OUT%\services.txt" echo === services ===
sc qc RothkoTouch >>"%OUT%\services.txt" 2>&1
sc query RothkoTouch >>"%OUT%\services.txt" 2>&1
sc qc mtkufs >>"%OUT%\services.txt" 2>&1
sc query mtkufs >>"%OUT%\services.txt" 2>&1
reg query "%HW_T%" /s >"%OUT%\touch_reg.txt" 2>&1
reg query "%HW_U%" /s >"%OUT%\ufs_reg.txt" 2>&1
reg query "HKLM\SYSTEM\CurrentControlSet\Services\RothkoTouch" /s >"%OUT%\touch_svc_reg.txt" 2>&1
reg query "HKLM\SYSTEM\CurrentControlSet\Services\mtkufs" /s >"%OUT%\ufs_svc_reg.txt" 2>&1
if exist "%SystemRoot%\INF\setupapi.dev.log" copy /y "%SystemRoot%\INF\setupapi.dev.log" "%OUT%\setupapi.dev.log" >nul 2>&1
if exist "%KDIR%\ufs-klog.txt" copy /y "%KDIR%\ufs-klog.txt" "%OUT%\ufs-klog.txt" >nul 2>&1
if exist "%KDIR%\ufs-klog.txt" type "%KDIR%\ufs-klog.txt" >> "%LOG%" 2>&1

rem Persist diagnostics to the boot media when its sources\boot.wim volume is visible.
set "MEDIA="
for %%V in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if exist "%%V:\sources\boot.wim" set "MEDIA=%%V:\"
if defined MEDIA (
  if not exist "!MEDIA!RothkoDiag" md "!MEDIA!RothkoDiag" >nul 2>&1
  copy /y "%OUT%\*.*" "!MEDIA!RothkoDiag\" >nul 2>&1
)
echo ==== Rothko WinPE boot.cmd end %DATE% %TIME% ==== >> "%LOG%"
exit /b 0
