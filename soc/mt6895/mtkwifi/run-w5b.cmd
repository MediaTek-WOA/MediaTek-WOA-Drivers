@echo off
setlocal EnableDelayedExpansion
rem MT6895 / MT6637 Wi-Fi W5B-1 native Wi-Fi icon + dual-band scan test.
rem Collects device, wlansvc/netsh, core W3 cache and log evidence.
set "OUT=C:\mtkwifi\w5b-result.txt"
if not exist C:\mtkwifi mkdir C:\mtkwifi
if not exist C:\mtkwifi\mtkwifi.exe (
  echo mtkwifi.exe not found. Run install-w5b.cmd first. > "%OUT%"
  type "%OUT%"
  exit /b 1
)
echo === service status === > "%OUT%"
sc query mtkwifi >> "%OUT%" 2>&1
echo === net devices === >> "%OUT%"
powershell -NoProfile -Command "Get-PnpDevice -Class Net -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'ROOT\MTK6637_WLAN*' } | Format-List FriendlyName,Status,Class,InstanceId,Problem,ProblemStatus | Out-String -Width 200" >> "%OUT%" 2>&1
echo === WLAN service === >> "%OUT%"
sc query wlansvc >> "%OUT%" 2>&1
echo === firmware dir === >> "%OUT%"
dir "%SystemRoot%\System32\drivers\mtkwifi" >> "%OUT%" 2>&1
echo === wait for native scan === >> "%OUT%"
timeout /t 15 /nobreak >nul
echo === netsh wlan show interfaces === >> "%OUT%"
netsh wlan show interfaces >> "%OUT%" 2>&1
echo === netsh wlan show drivers === >> "%OUT%"
netsh wlan show drivers >> "%OUT%" 2>&1
echo === netsh wlan show networks mode=bssid === >> "%OUT%"
netsh wlan show networks mode=bssid >> "%OUT%" 2>&1
echo === core W3 last scan result (no HW access) === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe w3status >> "%OUT%" 2>&1
echo === mtkwifi.log tail === >> "%OUT%"
if exist C:\mtkwifi.log (
  powershell -NoProfile -Command "Get-Content C:\mtkwifi.log -Tail 12000" >> "%OUT%" 2>&1
) else (
  echo (C:\mtkwifi.log not found) >> "%OUT%"
)
type "%OUT%"
exit /b 0
