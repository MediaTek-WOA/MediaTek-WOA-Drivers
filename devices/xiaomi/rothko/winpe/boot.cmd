@echo off
setlocal EnableExtensions DisableDelayedExpansion
set "D=%SystemRoot%\System32\RothkoDrv"
set "OUT=X:\RothkoDiag"
set "HW=HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\ROTH0001"
if not exist "%OUT%" md "%OUT%"
rem PECMD, winpeshl and startnet may all reach here. One loader per RAM boot.
md "%OUT%\started" 2>nul || exit /b 0
start "" "%D%\RothkoDiag.exe"
call :load >"%OUT%\install.log" 2>&1
exit /b 0

:load
echo Rothko GT9916 SPI6 / ACPI\ROTH0001  %DATE% %TIME%
echo Environment logical processors: %NUMBER_OF_PROCESSORS%
reg query "HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor" >"%OUT%\processors.txt" 2>&1
for /l %%I in (1,1,12) do (
  reg query "%HW%" >nul 2>&1 && goto present
  ping -n 2 127.0.0.1 >nul 2>&1
)
echo Touch ACPI node is missing. Check the matching UEFI image.
:present
reg query "%HW%"
"%SystemRoot%\System32\drvload.exe" "%D%\rothkotouch.inf"
set "RC=%ERRORLEVEL%"
echo drvload rc=%RC%
if not "%RC%"=="0" (
  "%SystemRoot%\System32\pnputil.exe" /add-driver "%D%\rothkotouch.inf" /install
  call echo pnputil rc=%%ERRORLEVEL%%
)
for %%I in (1 2 3) do (
  ping -n 4 127.0.0.1 >nul 2>&1
  sc query RothkoTouch
  reg query "%HW%" /s
)
pnputil /enum-devices /instanceid "ACPI\ROTH0001\0" /drivers >"%OUT%\touch.txt" 2>&1
pnputil /enum-devices /class HIDClass >"%OUT%\hid.txt" 2>&1
pnputil /enum-devices /problem >"%OUT%\problems.txt" 2>&1
if exist "%SystemRoot%\INF\setupapi.dev.log" copy /y "%SystemRoot%\INF\setupapi.dev.log" "%OUT%\setupapi.dev.log" >nul
echo End %DATE% %TIME%
exit /b 0
