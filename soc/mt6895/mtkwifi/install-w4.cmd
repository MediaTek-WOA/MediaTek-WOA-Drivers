@echo off
setlocal
rem MT6895 / MT6637 Wi-Fi W4 driver + firmware install (run elevated, signed sys).
rem Copies mtkwifi.sys + CLI, copies runtime firmware/WIFI assets from fw\ into
rem %SystemRoot%\System32\drivers\mtkwifi, registers demand-start service.
set "SRC=%~dp0"
set "SVC=mtkwifi"
set "DRV=%SystemRoot%\System32\drivers\mtkwifi.sys"
set "CLI_DIR=C:\mtkwifi"
set "CLI=%CLI_DIR%\mtkwifi.exe"
set "FW_DIR=%SystemRoot%\System32\drivers\mtkwifi"
set "LOG=C:\mtkwifi_w4_install.log"
echo === MT6895 Wi-Fi W4 install === > "%LOG%"
if not exist "%SRC%mtkwifi.sys" (
  echo missing "%SRC%mtkwifi.sys" >> "%LOG%"
  type "%LOG%"
  exit /b 1
)
if not exist "%SRC%mtkwifi.exe" (
  echo missing "%SRC%mtkwifi.exe" >> "%LOG%"
  type "%LOG%"
  exit /b 1
)
if not exist "%SRC%fw\soc7_0_ram_wmmcu_1b_t_1_hdr.bin" (
  echo missing fw\soc7_0_ram_wmmcu_1b_t_1_hdr.bin >> "%LOG%"
  type "%LOG%"
  exit /b 1
)
if not exist "%SRC%fw\WIFI_RAM_CODE_soc7_0_1b_t_1.bin" (
  echo missing fw\WIFI_RAM_CODE_soc7_0_1b_t_1.bin >> "%LOG%"
  type "%LOG%"
  exit /b 1
)
if not exist "%SRC%fw\WIFI" (
  echo missing fw\WIFI >> "%LOG%"
  type "%LOG%"
  exit /b 1
)
sc query "%SVC%" >nul 2>&1
if not errorlevel 1 (
  sc stop "%SVC%" >> "%LOG%" 2>&1
  timeout /t 1 /nobreak >nul
)
if exist "%DRV%.old" del /f /q "%DRV%.old" >nul 2>&1
if exist "%DRV%" (
  ren "%DRV%" "mtkwifi.old" >> "%LOG%" 2>&1
  if errorlevel 1 del /f /q "%DRV%" >> "%LOG%" 2>&1
)
copy /y "%SRC%mtkwifi.sys" "%DRV%" >> "%LOG%" 2>&1
if errorlevel 1 (
  echo failed to copy mtkwifi.sys >> "%LOG%"
  type "%LOG%"
  exit /b 1
)
if not exist "%CLI_DIR%" mkdir "%CLI_DIR%" >> "%LOG%" 2>&1
if not exist "%FW_DIR%" mkdir "%FW_DIR%" >> "%LOG%" 2>&1
copy /y "%SRC%mtkwifi.exe" "%CLI%" >> "%LOG%" 2>&1
if errorlevel 1 (
  echo failed to copy mtkwifi.exe >> "%LOG%"
  type "%LOG%"
  exit /b 1
)
copy /y "%SRC%fw\*" "%FW_DIR%\" >> "%LOG%" 2>&1
if errorlevel 1 (
  echo failed to copy firmware files to "%FW_DIR%" >> "%LOG%"
  type "%LOG%"
  exit /b 1
)
sc query "%SVC%" >nul 2>&1
if errorlevel 1 (
  sc create "%SVC%" type= kernel start= demand binPath= "%DRV%" >> "%LOG%" 2>&1
) else (
  sc config "%SVC%" type= kernel start= demand binPath= "%DRV%" >> "%LOG%" 2>&1
)
sc start "%SVC%" >> "%LOG%" 2>&1
echo === service status === >> "%LOG%"
sc query "%SVC%" >> "%LOG%" 2>&1
echo === file info === >> "%LOG%"
dir "%DRV%" "%CLI%" "%FW_DIR%" >> "%LOG%" 2>&1
echo Ready. Run: run-w4.cmd "SSID" "passphrase" ["BSSID"] [channel] >> "%LOG%"
type "%LOG%"
