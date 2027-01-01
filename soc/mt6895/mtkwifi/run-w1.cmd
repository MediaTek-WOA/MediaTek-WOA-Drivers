@echo off
setlocal
rem Run the MtkWifi W1 probe and collect the result + C:\mtkwifi.log tail.
set "OUT=C:\mtkwifi\w1-result.txt"
if not exist C:\mtkwifi mkdir C:\mtkwifi
if not exist C:\mtkwifi\mtkwifi.exe (
  echo mtkwifi.exe not found. Run install-w1.cmd first. > "%OUT%"
  type "%OUT%"
  exit /b 1
)

echo === service status === > "%OUT%"
sc query mtkwifi >> "%OUT%" 2>&1
echo === W1 RUN === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe run >> "%OUT%" 2>&1
echo W1_RC=%ERRORLEVEL% >> "%OUT%"
echo === mtkwifi.log tail === >> "%OUT%"
if exist C:\mtkwifi.log (
  powershell -NoProfile -Command "Get-Content C:\mtkwifi.log -Tail 120" >> "%OUT%" 2>&1
) else (
  echo (C:\mtkwifi.log not found) >> "%OUT%"
)
type "%OUT%"
