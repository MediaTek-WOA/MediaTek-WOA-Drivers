@echo off
setlocal EnableDelayedExpansion
rem Phase 4A install/update script for yuechu (ACPI\ARMG0610).
rem Run elevated. Default: copy sys/firmware/PanVK assets and restart the
rem existing ACPI\ARMG0610 device node (keeps the current device class).
rem Pass "displayinf" to install mtkmali-display.inf (Class=Display,
rem LoadOrderGroup=Video), remove/re-scan the device to re-enroll it under
rem the Display class, and restart enumeration (recommended).
rem Pass "reboot" to reboot after staging the files.
set "SRC=%~dp0"
set "DEST=C:\mali\panvk"
set "DRV=%SystemRoot%\System32\drivers\mtkmali.sys"
set "FW=%SystemRoot%\System32\drivers\mali_csffw.bin"
set "LOG=C:\mali\phase4a_install.log"
if not exist C:\mali mkdir C:\mali
if not exist "%DEST%" mkdir "%DEST%"
echo === MT6895 Mali-G610 Phase 4A WDDM install === > "%LOG%"
echo === enable DXGKrnl diagnostic channel (Rev8) === >> "%LOG%"
wevtutil sl "Microsoft-Windows-DxgKrnl/Diagnostic" /e:true /q:true >> "%LOG%" 2>&1
wevtutil gl "Microsoft-Windows-DxgKrnl/Diagnostic" >> "%LOG%" 2>&1
powershell -NoProfile -Command "try { Get-WinEvent -ListLog *DXGKrnl* -ErrorAction Stop | Select-Object LogName,IsEnabled,LogType,RecordCount | Format-Table -AutoSize | Out-String -Width 200 } catch { $_.Exception.Message }" >> "%LOG%" 2>&1

if exist "%SRC%mtkmali.sys" (
  if exist "%SystemRoot%\System32\drivers\mtkmali.old" del /f /q "%SystemRoot%\System32\drivers\mtkmali.old" >nul 2>&1
  if exist "%DRV%" ren "%DRV%" mtkmali.old >> "%LOG%" 2>&1
  copy /y "%SRC%mtkmali.sys" "%DRV%" >> "%LOG%" 2>&1
)
if exist "%SRC%mali_csffw.bin" copy /y "%SRC%mali_csffw.bin" "%FW%" >> "%LOG%" 2>&1
if exist "%SRC%mtkmali_test.exe" copy /y "%SRC%mtkmali_test.exe" "%DEST%\mtkmali_test.exe" >> "%LOG%" 2>&1
if exist "%SRC%vulkan_panfrost.dll" copy /y "%SRC%vulkan_panfrost.dll" "%DEST%\vulkan_panfrost.dll" >> "%LOG%" 2>&1
if exist "%SRC%panvk_icd.arm64.json" copy /y "%SRC%panvk_icd.arm64.json" "%DEST%\panvk_icd.arm64.json" >> "%LOG%" 2>&1
if exist "%SRC%vulkan-1.dll" copy /y "%SRC%vulkan-1.dll" "%DEST%\vulkan-1.dll" >> "%LOG%" 2>&1
if exist "%SRC%vulkaninfo.exe" copy /y "%SRC%vulkaninfo.exe" "%DEST%\vulkaninfo.exe" >> "%LOG%" 2>&1
if exist "%SRC%vkcube.exe" copy /y "%SRC%vkcube.exe" "%DEST%\vkcube.exe" >> "%LOG%" 2>&1
if exist "%SRC%vkcubepp.exe" copy /y "%SRC%vkcubepp.exe" "%DEST%\vkcubepp.exe" >> "%LOG%" 2>&1
if exist "%SRC%run-phase4a-tests.cmd" copy /y "%SRC%run-phase4a-tests.cmd" "%DEST%\run-phase4a-tests.cmd" >> "%LOG%" 2>&1
reg add "HKLM\SOFTWARE\Khronos\Vulkan\Drivers" /v "%DEST%\panvk_icd.arm64.json" /t REG_DWORD /d 0 /f >> "%LOG%" 2>&1
if exist C:\mtkmali.log del /f /q C:\mtkmali.log >nul 2>&1

set "SKIP_RESTART="
if /i "%~1"=="displayinf" (
  if exist "%SRC%mtkmali-display.inf" (
    echo === installing Display-class INF === >> "%LOG%"
    pnputil /add-driver "%SRC%mtkmali-display.inf" /install >> "%LOG%" 2>&1
    echo pnputil_add_driver_rc=!ERRORLEVEL! >> "%LOG%"
    echo === removing existing ACPI\ARMG0610\0 device === >> "%LOG%"
    pnputil /remove-device "ACPI\ARMG0610\0" >> "%LOG%" 2>&1
    echo pnputil_remove_device_rc=!ERRORLEVEL! >> "%LOG%"
    timeout /t 2 /nobreak >nul
    echo === re-enumerating ACPI\ARMG0610\0 under Display class === >> "%LOG%"
    pnputil /scan-devices >> "%LOG%" 2>&1
    echo pnputil_scan_devices_rc=!ERRORLEVEL! >> "%LOG%"
    timeout /t 3 /nobreak >nul
    echo === display class devices after re-enumeration === >> "%LOG%"
    powershell -NoProfile -Command "Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Format-List FriendlyName,Status,Class,ClassGuid,InstanceId,Problem,ProblemStatus | Out-String -Width 240" >> "%LOG%" 2>&1
    echo === ACPI\ARMG0610\0 device properties after Display INF install === >> "%LOG%"
    powershell -NoProfile -Command "Get-PnpDevice -InstanceId 'ACPI\ARMG0610\0' -ErrorAction SilentlyContinue | Format-List FriendlyName,Status,Class,ClassGuid,InstanceId,Problem,ProblemStatus | Out-String -Width 240" >> "%LOG%" 2>&1
    powershell -NoProfile -Command "Get-PnpDeviceProperty -InstanceId 'ACPI\ARMG0610\0' -KeyName DEVPKEY_Device_DriverVersion,DEVPKEY_Device_DriverProvider,DEVPKEY_Device_DriverInfPath,DEVPKEY_Device_Service,DEVPKEY_Device_Class,DEVPKEY_Device_ClassGuid,DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue | Format-List -Property KeyName,Data | Out-String -Width 240" >> "%LOG%" 2>&1
    echo === pnputil enum-devices /drivers === >> "%LOG%"
    pnputil /enum-devices /instanceid "ACPI\ARMG0610\0" /drivers >> "%LOG%" 2>&1
    echo pnputil_enum_devices_rc=!ERRORLEVEL! >> "%LOG%"
    echo === service config === >> "%LOG%"
    sc qc mtkmali >> "%LOG%" 2>&1
    echo === display driver store entries (mtkmali) === >> "%LOG%"
    powershell -NoProfile -Command "pnputil /enum-drivers | Select-String -Pattern 'mtkmali','Display' -Context 2,4 | Out-String -Width 240" >> "%LOG%" 2>&1
    set "SKIP_RESTART=1"
  ) else (
    echo mtkmali-display.inf not found in %SRC% >> "%LOG%"
  )
)

if /i "%~1"=="reboot" (
  echo Staged; rebooting in 2s >> "%LOG%"
  shutdown /r /t 2
  exit /b 0
)
if /i "%~2"=="reboot" (
  echo Staged; rebooting in 2s >> "%LOG%"
  shutdown /r /t 2
  exit /b 0
)
if not defined SKIP_RESTART pnputil /restart-device "ACPI\ARMG0610\0" >> "%LOG%" 2>&1
echo Done. Reboot if mtkmali.sys could not be replaced while loaded. >> "%LOG%"
type "%LOG%"
