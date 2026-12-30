@echo off
setlocal
rem Run Phase 2B regression + Phase 3A Vulkan validation on Windows ARM64.
set "D=C:\mali\panvk"
set "O=C:\mali\panvk-test"
if not exist "%O%" mkdir "%O%"
set "VK_DRIVER_FILES=%D%\panvk_icd.arm64.json"
set "VK_ICD_FILENAMES=%D%\panvk_icd.arm64.json"

"%D%\mtkmali_test.exe" > "%O%\mtkmali_test.log" 2>&1
echo mtkmali_test_rc=%ERRORLEVEL% > "%O%\results.txt"
"%D%\vulkaninfo.exe" --summary > "%O%\vulkaninfo_summary.log" 2>&1
echo vulkaninfo_summary_rc=%ERRORLEVEL% >> "%O%\results.txt"
"%D%\vulkaninfo.exe" > "%O%\vulkaninfo_full.log" 2>&1
echo vulkaninfo_full_rc=%ERRORLEVEL% >> "%O%\results.txt"
"%D%\vkcube.exe" --c 30 --width 500 --height 500 --suppress_popups > "%O%\vkcube.log" 2>&1
echo vkcube_rc=%ERRORLEVEL% >> "%O%\results.txt"

echo === results ===
type "%O%\results.txt"
echo === mtkmali_test.log ===
if exist "%O%\mtkmali_test.log" type "%O%\mtkmali_test.log"
echo === vulkaninfo summary ===
if exist "%O%\vulkaninfo_summary.log" type "%O%\vulkaninfo_summary.log"
echo === vkcube.log ===
if exist "%O%\vkcube.log" type "%O%\vkcube.log"
echo === C:\mtkmali.log tail ===
if exist C:\mtkmali.log powershell -NoProfile -Command "Get-Content C:\mtkmali.log -Tail 40"
