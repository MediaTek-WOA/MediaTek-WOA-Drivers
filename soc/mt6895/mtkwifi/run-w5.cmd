@echo off
setlocal EnableDelayedExpansion
rem MT6895 / MT6637 Wi-Fi W5 persistent connect + NDIS link test.
rem Usage: run-w5.cmd "SSID" "passphrase|64hexPMK|-" ["BSSID"] [channel]
set "OUT=C:\mtkwifi\w5-result.txt"
if not exist C:\mtkwifi mkdir C:\mtkwifi
if "%~1"=="" goto usage
if "%~2"=="" goto usage
if not exist C:\mtkwifi\mtkwifi.exe (
  echo mtkwifi.exe not found. Run install-w5.cmd first. > "%OUT%"
  type "%OUT%"
  exit /b 1
)
echo === service status === > "%OUT%"
sc query mtkwifi >> "%OUT%" 2>&1
echo === net device === >> "%OUT%"
powershell -NoProfile -Command "Get-PnpDevice -Class Net -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'ROOT\MTK6637_WLAN*' } | Format-List FriendlyName,Status,InstanceId,Problem | Out-String -Width 200" >> "%OUT%" 2>&1
echo === firmware dir === >> "%OUT%"
dir "%SystemRoot%\System32\drivers\mtkwifi" >> "%OUT%" 2>&1
echo === W5 connect SSID="%~1" === >> "%OUT%"
if "%~3"=="" goto run_noopt
if "%~4"=="" goto run_bssid
C:\mtkwifi\mtkwifi.exe w5 "%~1" "%~2" "%~3" %~4 >> "%OUT%" 2>&1
goto run_done
:run_bssid
C:\mtkwifi\mtkwifi.exe w5 "%~1" "%~2" "%~3" >> "%OUT%" 2>&1
goto run_done
:run_noopt
C:\mtkwifi\mtkwifi.exe w5 "%~1" "%~2" >> "%OUT%" 2>&1
:run_done
set "RC=!ERRORLEVEL!"
echo W5_RC=%RC% >> "%OUT%"
if not "%RC%"=="0" goto skip_net
echo === wait DHCP / ipconfig === >> "%OUT%"
timeout /t 10 /nobreak >nul
ipconfig /all >> "%OUT%" 2>&1
echo === W5 status after DHCP wait === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe w5status >> "%OUT%" 2>&1
:skip_net
echo === mtkwifi.log tail === >> "%OUT%"
if exist C:\mtkwifi.log (
  powershell -NoProfile -Command "Get-Content C:\mtkwifi.log -Tail 12000" >> "%OUT%" 2>&1
) else (
  echo (C:\mtkwifi.log not found) >> "%OUT%"
)
type "%OUT%"
exit /b %RC%
:usage
echo Usage: run-w5.cmd "SSID" "passphrase-or-64hexPMK-or--for-open" ["BSSID"] [channel]
exit /b 3
