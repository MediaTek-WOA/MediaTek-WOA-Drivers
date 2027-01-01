@echo off
setlocal
rem MT6895 / MT6637 Wi-Fi W4 station + WPA2-PSK 4-way + TX0/RX probe.
rem Usage: run-w4.cmd "SSID" "passphrase|64hexPMK|-" ["BSSID"] [channel]
set "OUT=C:\mtkwifi\w4-result.txt"
if not exist C:\mtkwifi mkdir C:\mtkwifi
if "%~1"=="" goto usage
if "%~2"=="" goto usage
if not exist C:\mtkwifi\mtkwifi.exe (
  echo mtkwifi.exe not found. Run install-w4.cmd first. > "%OUT%"
  type "%OUT%"
  exit /b 1
)
echo === service status === > "%OUT%"
sc query mtkwifi >> "%OUT%" 2>&1
echo === firmware dir === >> "%OUT%"
dir "%SystemRoot%\System32\drivers\mtkwifi" >> "%OUT%" 2>&1
echo === W4 connect SSID="%~1" === >> "%OUT%"
if "%~3"=="" goto run_noopt
if "%~4"=="" goto run_bssid
C:\mtkwifi\mtkwifi.exe w4 "%~1" "%~2" "%~3" %~4 >> "%OUT%" 2>&1
goto run_done
:run_bssid
C:\mtkwifi\mtkwifi.exe w4 "%~1" "%~2" "%~3" >> "%OUT%" 2>&1
goto run_done
:run_noopt
C:\mtkwifi\mtkwifi.exe w4 "%~1" "%~2" >> "%OUT%" 2>&1
:run_done
set "RC=%ERRORLEVEL%"
echo W4_RC=%RC% >> "%OUT%"
echo === mtkwifi.log tail === >> "%OUT%"
if exist C:\mtkwifi.log (
  powershell -NoProfile -Command "Get-Content C:\mtkwifi.log -Tail 8000" >> "%OUT%" 2>&1
) else (
  echo (C:\mtkwifi.log not found) >> "%OUT%"
)
type "%OUT%"
exit /b %RC%
:usage
echo Usage: run-w4.cmd "SSID" "passphrase-or-64hexPMK-or--for-open" ["BSSID"] [channel]
exit /b 3
