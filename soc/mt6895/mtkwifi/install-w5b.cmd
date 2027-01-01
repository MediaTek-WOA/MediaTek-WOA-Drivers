@echo off
setlocal EnableDelayedExpansion
rem MT6895 / MT6637 Wi-Fi W5B-1 driver + WDI miniport + firmware install.
rem Run elevated with a signed mtkwifi.sys. Installs the root-enumerated
rem NDIS WDI native Wi-Fi miniport (INF display name:
rem MediaTek MT6637 Connsys Wireless LAN Adapter), copies runtime firmware
rem assets to %SystemRoot%\System32\drivers\mtkwifi, and keeps the
rem demand-start kernel service mtkwifi with control device \\.\MtkWifi0.
set "SRC=%~dp0"
set "SVC=mtkwifi"
set "DRV=%SystemRoot%\System32\drivers\mtkwifi.sys"
set "CLI_DIR=C:\mtkwifi"
set "CLI=%CLI_DIR%\mtkwifi.exe"
set "FW_DIR=%SystemRoot%\System32\drivers\mtkwifi"
set "INF=%SRC%mtkwifi.inf"
set "DEVCON=%SRC%devcon.exe"
set "LOG=C:\mtkwifi_w5b_install.log"
echo === MT6895 Wi-Fi W5B-1 install === > "%LOG%"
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
if not exist "%SRC%mtkwifi.inf" (
  echo missing "%SRC%mtkwifi.inf" >> "%LOG%"
  type "%LOG%"
  exit /b 1
)
if not exist "%SRC%mtkwifi.cat" (
  echo missing "%SRC%mtkwifi.cat" >> "%LOG%"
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
if not exist C:\mtkwifi mkdir "%CLI_DIR%" >> "%LOG%" 2>&1
if not exist "%FW_DIR%" mkdir "%FW_DIR%" >> "%LOG%" 2>&1
sc query "%SVC%" >nul 2>&1
if not errorlevel 1 (
  sc stop "%SVC%" >> "%LOG%" 2>&1
  timeout /t 2 /nobreak >nul
)
if not exist "%DEVCON%" if exist "%SystemRoot%\System32\devcon.exe" set "DEVCON=%SystemRoot%\System32\devcon.exe"
if exist "%DEVCON%" (
  "%DEVCON%" remove "root\MTK6637_WLAN" >> "%LOG%" 2>&1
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
echo === register demand-start kernel service === >> "%LOG%"
sc query "%SVC%" >nul 2>&1
if errorlevel 1 (
  sc create "%SVC%" type= kernel start= demand binPath= "%DRV%" >> "%LOG%" 2>&1
) else (
  sc config "%SVC%" type= kernel start= demand binPath= "%DRV%" >> "%LOG%" 2>&1
)
echo sc_register_rc=!ERRORLEVEL! >> "%LOG%"
echo === add driver package (pnputil) === >> "%LOG%"
pnputil /add-driver "%INF%" /install >> "%LOG%" 2>&1
echo pnputil_add_driver_rc=!ERRORLEVEL! >> "%LOG%"
echo === create root-enumerated WDI WLAN device (devcon) === >> "%LOG%"
if exist "%DEVCON%" (
  "%DEVCON%" install "%INF%" "root\MTK6637_WLAN" >> "%LOG%" 2>&1
  echo devcon_install_rc=!ERRORLEVEL! >> "%LOG%"
) else (
  echo devcon.exe not found; pnputil-only install cannot create root device >> "%LOG%"
)
echo === ensure service is running === >> "%LOG%"
timeout /t 2 /nobreak >nul
sc query "%SVC%" | findstr /C:"RUNNING" >nul 2>&1
if errorlevel 1 (
  sc start "%SVC%" >> "%LOG%" 2>&1
  echo sc_start_rc=!ERRORLEVEL! >> "%LOG%"
) else (
  echo service already running >> "%LOG%"
)
timeout /t 5 /nobreak >nul
echo === service status === >> "%LOG%"
sc query "%SVC%" >> "%LOG%" 2>&1
sc qc "%SVC%" >> "%LOG%" 2>&1
echo === device status === >> "%LOG%"
powershell -NoProfile -Command "Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'ROOT\MTK6637_WLAN*' } | Format-List FriendlyName,Status,Class,InstanceId,Problem,ProblemStatus | Out-String -Width 200" >> "%LOG%" 2>&1
powershell -NoProfile -Command "$d = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'ROOT\MTK6637_WLAN*' } | Select-Object -First 1; if ($d) { Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_DriverVersion,DEVPKEY_Device_DriverProvider,DEVPKEY_Device_DriverInfPath,DEVPKEY_Device_Service,DEVPKEY_Device_Class,DEVPKEY_Device_ClassGuid -ErrorAction SilentlyContinue | Format-List -Property KeyName,Data | Out-String -Width 200 } else { 'ROOT\\MTK6637_WLAN device not found' }" >> "%LOG%" 2>&1
echo === wlansvc / interfaces === >> "%LOG%"
sc query wlansvc >> "%LOG%" 2>&1
netsh wlan show interfaces >> "%LOG%" 2>&1
echo === file info === >> "%LOG%"
dir "%DRV%" "%CLI%" "%FW_DIR%" >> "%LOG%" 2>&1
echo Ready. Run: run-w5b.cmd >> "%LOG%"
type "%LOG%"
