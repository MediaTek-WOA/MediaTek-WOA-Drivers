@echo off
setlocal
rem Install/update mtkmali.sys + Mesa PanVK ICD + Vulkan tools on Windows ARM64.
rem Run from an elevated prompt.  Pass "reboot" to reboot after staging files.
set "SRC=%~dp0"
set "DEST=C:\mali\panvk"
set "DRV=%SystemRoot%\System32\drivers\mtkmali.sys"
set "LOG=C:\mali\panvk_install.log"
if not exist C:\mali mkdir C:\mali
if not exist "%DEST%" mkdir "%DEST%"
echo === MT6895 Mali-G610 PanVK install === > "%LOG%"

if exist "%SRC%mtkmali.sys" (
  if exist "%SystemRoot%\System32\drivers\mtkmali.old" del /f /q "%SystemRoot%\System32\drivers\mtkmali.old" >nul 2>&1
  if exist "%DRV%" ren "%DRV%" mtkmali.old >> "%LOG%" 2>&1
  copy /y "%SRC%mtkmali.sys" "%DRV%" >> "%LOG%" 2>&1
)
if exist "%SRC%mali_csffw.bin" copy /y "%SRC%mali_csffw.bin" "%SystemRoot%\System32\drivers\mali_csffw.bin" >> "%LOG%" 2>&1
if exist "%SRC%mtkmali_test.exe" copy /y "%SRC%mtkmali_test.exe" "%DEST%\mtkmali_test.exe" >> "%LOG%" 2>&1
copy /y "%SRC%vulkan_panfrost.dll" "%DEST%\vulkan_panfrost.dll" >> "%LOG%" 2>&1
copy /y "%SRC%panvk_icd.arm64.json" "%DEST%\panvk_icd.arm64.json" >> "%LOG%" 2>&1
copy /y "%SRC%vulkan-1.dll" "%DEST%\vulkan-1.dll" >> "%LOG%" 2>&1
copy /y "%SRC%vulkaninfo.exe" "%DEST%\vulkaninfo.exe" >> "%LOG%" 2>&1
copy /y "%SRC%vkcube.exe" "%DEST%\vkcube.exe" >> "%LOG%" 2>&1
if exist "%SRC%vkcubepp.exe" copy /y "%SRC%vkcubepp.exe" "%DEST%\vkcubepp.exe" >> "%LOG%" 2>&1
if exist "%SRC%run-panvk-tests.cmd" copy /y "%SRC%run-panvk-tests.cmd" "%DEST%\run-panvk-tests.cmd" >> "%LOG%" 2>&1

reg add "HKLM\SOFTWARE\Khronos\Vulkan\Drivers" /v "%DEST%\panvk_icd.arm64.json" /t REG_DWORD /d 0 /f >> "%LOG%" 2>&1
if exist C:\mtkmali.log del /f /q C:\mtkmali.log >nul 2>&1
if /i "%~1"=="reboot" (
  echo Staged; rebooting in 2s >> "%LOG%"
  shutdown /r /t 2
  exit /b 0
)
pnputil /restart-device "ACPI\ARMG0610\0" >> "%LOG%" 2>&1
echo Done. Reboot if mtkmali.sys could not be replaced while loaded. >> "%LOG%"
type "%LOG%"
