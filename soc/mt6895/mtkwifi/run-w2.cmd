@echo off
setlocal
rem Run the W2 firmware/EMI/WFDMA/N9/NVRAM probe and collect result + log tail.
set "OUT=C:\mtkwifi\w2-result.txt"
if not exist C:\mtkwifi mkdir C:\mtkwifi
if not exist C:\mtkwifi\mtkwifi.exe (
  echo mtkwifi.exe not found. Run install-w2.cmd first. > "%OUT%"
  type "%OUT%"
  exit /b 1
)

echo === service status === > "%OUT%"
sc query mtkwifi >> "%OUT%" 2>&1
echo === firmware dir === >> "%OUT%"
dir "%SystemRoot%\System32\drivers\mtkwifi" >> "%OUT%" 2>&1
echo === W2 RUN === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe w2 >> "%OUT%" 2>&1
echo W2_RC=%ERRORLEVEL% >> "%OUT%"
echo === mtkwifi.log tail === >> "%OUT%"
if exist C:\mtkwifi.log (
  powershell -NoProfile -Command "Get-Content C:\mtkwifi.log -Tail 240" >> "%OUT%" 2>&1
) else (
  echo (C:\mtkwifi.log not found) >> "%OUT%"
)
type "%OUT%"
