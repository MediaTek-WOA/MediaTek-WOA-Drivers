@echo off
setlocal
rem Run W3 control-init + dual-band scan and collect AP result + log tail.
rem Rev5: default profile 0 (nofem) with 52M clock strap + RC_OSC fix. If it
rem does not PASS, run the diagnostic matrix separating pinmux and COM_FEM:
rem 4=pinmux-only+zero-fem, 5=no-pinmux+id-only, 6=no-pinmux+full mapping,
rem 1..3=real FEM profiles, 7=pinmux+id-only. Any PASS stops the script.
rem Use "mtkwifi.exe scan N" (N=0..7) to force one profile.
set "OUT=C:\mtkwifi\w3-scan-result.txt"
if not exist C:\mtkwifi mkdir C:\mtkwifi
if not exist C:\mtkwifi\mtkwifi.exe (
  echo mtkwifi.exe not found. Run install-w3.cmd first. > "%OUT%"
  type "%OUT%"
  exit /b 1
)

echo === service status === > "%OUT%"
sc query mtkwifi >> "%OUT%" 2>&1
echo === firmware dir === >> "%OUT%"
dir "%SystemRoot%\System32\drivers\mtkwifi" >> "%OUT%" 2>&1
echo === W3 SCAN profile=0 (nofem; clock 52M + RC_OSC fix) === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe scan 0 >> "%OUT%" 2>&1
set "RC=%ERRORLEVEL%"
echo W3_RC_PROFILE0=%RC% >> "%OUT%"
if "%RC%"=="0" goto done
echo === W3 SCAN profile=4 (pinmux-only + zero COM_FEM) === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe scan 4 >> "%OUT%" 2>&1
set "RC=%ERRORLEVEL%"
echo W3_RC_PROFILE4=%RC% >> "%OUT%"
if "%RC%"=="0" goto done
echo === W3 SCAN profile=5 (no-pinmux + COM_FEM id-only) === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe scan 5 >> "%OUT%" 2>&1
set "RC=%ERRORLEVEL%"
echo W3_RC_PROFILE5=%RC% >> "%OUT%"
if "%RC%"=="0" goto done
echo === W3 SCAN profile=6 (no-pinmux + full COM_FEM mapping) === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe scan 6 >> "%OUT%" 2>&1
set "RC=%ERRORLEVEL%"
echo W3_RC_PROFILE6=%RC% >> "%OUT%"
if "%RC%"=="0" goto done
echo === W3 SCAN profile=1 (wlan7207h+wlan7207c full + pinmux) === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe scan 1 >> "%OUT%" 2>&1
set "RC=%ERRORLEVEL%"
echo W3_RC_PROFILE1=%RC% >> "%OUT%"
if "%RC%"=="0" goto done
echo === W3 SCAN profile=2 (wlan7207h+wlan7205c full + pinmux) === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe scan 2 >> "%OUT%" 2>&1
set "RC=%ERRORLEVEL%"
echo W3_RC_PROFILE2=%RC% >> "%OUT%"
if "%RC%"=="0" goto done
echo === W3 SCAN profile=3 (qm42195+qm45197 full + pinmux) === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe scan 3 >> "%OUT%" 2>&1
set "RC=%ERRORLEVEL%"
echo W3_RC_PROFILE3=%RC% >> "%OUT%"
if "%RC%"=="0" goto done
echo === W3 SCAN profile=7 (pinmux + COM_FEM id-only) === >> "%OUT%"
C:\mtkwifi\mtkwifi.exe scan 7 >> "%OUT%" 2>&1
set "RC=%ERRORLEVEL%"
echo W3_RC_PROFILE7=%RC% >> "%OUT%"
if "%RC%"=="0" goto done
:done
echo W3_RC=%RC% >> "%OUT%"
echo === mtkwifi.log tail === >> "%OUT%"
if exist C:\mtkwifi.log (
  powershell -NoProfile -Command "Get-Content C:\mtkwifi.log -Tail 6000" >> "%OUT%" 2>&1
) else (
  echo (C:\mtkwifi.log not found) >> "%OUT%"
)
type "%OUT%"
