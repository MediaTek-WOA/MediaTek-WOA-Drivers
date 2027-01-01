@echo off
setlocal EnableDelayedExpansion
rem Phase 4A validation: Device Manager status, Vulkan/PanVK regression,
rem brightness interface diagnostics, and C:\mtkmali.log tail.
set "D=C:\mali\panvk"
set "O=C:\mali\phase4a-test"
if not exist "%O%" mkdir "%O%"
set "VK_DRIVER_FILES=%D%\panvk_icd.arm64.json"
set "VK_ICD_FILENAMES=%D%\panvk_icd.arm64.json"

echo === device node === > "%O%\results.txt"
powershell -NoProfile -Command "Get-PnpDevice -InstanceId 'ACPI\ARMG0610\0' | Format-List FriendlyName,Status,Class,ClassGuid,Problem" >> "%O%\results.txt" 2>&1
powershell -NoProfile -Command "Get-PnpDeviceProperty -InstanceId 'ACPI\ARMG0610\0' -KeyName DEVPKEY_Device_DriverVersion,DEVPKEY_Device_DriverProvider | Format-List" >> "%O%\results.txt" 2>&1

if exist "%D%\mtkmali_test.exe" (
  "%D%\mtkmali_test.exe" > "%O%\mtkmali_test.log" 2>&1
  echo mtkmali_test_rc=!ERRORLEVEL! >> "%O%\results.txt"
)
if exist "%D%\vulkaninfo.exe" (
  "%D%\vulkaninfo.exe" --summary > "%O%\vulkaninfo_summary.log" 2>&1
  echo vulkaninfo_summary_rc=!ERRORLEVEL! >> "%O%\results.txt"
)
if exist "%D%\vkcube.exe" (
  "%D%\vkcube.exe" --c 30 --width 500 --height 500 --suppress_popups > "%O%\vkcube.log" 2>&1
  echo vkcube_rc=!ERRORLEVEL! >> "%O%\results.txt"
)

echo === brightness WMI (diagnostic) === >> "%O%\results.txt"
powershell -NoProfile -Command "try { Get-CimInstance -Namespace root/WMI -ClassName WmiMonitorBrightness | Select-Object InstanceName,CurrentBrightness,Level | Format-List } catch { Write-Output $_.Exception.Message }" >> "%O%\results.txt" 2>&1
powershell -NoProfile -Command "try { Get-CimInstance -Namespace root/WMI -ClassName WmiMonitorBrightnessMethods | Select-Object InstanceName | Format-List } catch { Write-Output $_.Exception.Message }" >> "%O%\results.txt" 2>&1

echo === C:\mtkmali.log WDDM lines === >> "%O%\results.txt"
if exist C:\mtkmali.log (
  powershell -NoProfile -Command "Select-String -Path C:\mtkmali.log -Pattern 'WDDM','brightness','CommitVidPn','PresentDisplayOnly' | Select-Object -Last 60 | ForEach-Object { $_.Line }" >> "%O%\results.txt" 2>&1
) else (
  echo (C:\mtkmali.log not found) >> "%O%\results.txt"
)

echo === enable/export DXGKrnl diagnostics (Rev8) === >> "%O%\results.txt"
wevtutil sl "Microsoft-Windows-DxgKrnl/Diagnostic" /e:true /q:true >> "%O%\results.txt" 2>&1
powershell -NoProfile -Command "try { Get-WinEvent -ListLog *DXGKrnl* -ErrorAction Stop | Select-Object LogName,IsEnabled,LogType,RecordCount | Format-Table -AutoSize | Out-String -Width 240 } catch { $_.Exception.Message }" >> "%O%\results.txt" 2>&1
powershell -NoProfile -Command "try { Get-WinEvent -LogName 'Microsoft-Windows-DxgKrnl/Diagnostic' -Oldest -MaxEvents 300 -ErrorAction Stop | Sort-Object TimeCreated | Format-List TimeCreated,Id,LevelDisplayName,ProviderName,Message | Out-String -Width 320 | Out-File -FilePath '%O%\dxgkrnl_diagnostic.txt' -Encoding utf8 } catch { $_.Exception.Message | Out-File -FilePath '%O%\dxgkrnl_diagnostic.txt' -Encoding utf8 }" >> "%O%\results.txt" 2>&1
powershell -NoProfile -Command "try { Get-WinEvent -LogName 'Microsoft-Windows-DxgKrnl-Admin' -MaxEvents 300 -ErrorAction Stop | Sort-Object TimeCreated | Format-List TimeCreated,Id,LevelDisplayName,ProviderName,Message | Out-String -Width 320 | Out-File -FilePath '%O%\dxgkrnl_admin.txt' -Encoding utf8 } catch { $_.Exception.Message | Out-File -FilePath '%O%\dxgkrnl_admin.txt' -Encoding utf8 }" >> "%O%\results.txt" 2>&1
powershell -NoProfile -Command "try { Get-WinEvent -LogName 'Microsoft-Windows-DxgKrnl-Operational' -MaxEvents 300 -ErrorAction Stop | Sort-Object TimeCreated | Format-List TimeCreated,Id,LevelDisplayName,ProviderName,Message | Out-String -Width 320 | Out-File -FilePath '%O%\dxgkrnl_operational.txt' -Encoding utf8 } catch { $_.Exception.Message | Out-File -FilePath '%O%\dxgkrnl_operational.txt' -Encoding utf8 }" >> "%O%\results.txt" 2>&1
powershell -NoProfile -Command "try { Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=(Get-Date).AddMinutes(-30)} -MaxEvents 500 -ErrorAction Stop | Where-Object { $_.Id -eq 43 -or $_.ProviderName -match 'Display|Dxg|dxg' } | Format-List TimeCreated,Id,LevelDisplayName,ProviderName,Message | Out-String -Width 320 | Out-File -FilePath '%O%\system_display.txt' -Encoding utf8 } catch { $_.Exception.Message | Out-File -FilePath '%O%\system_display.txt' -Encoding utf8 }" >> "%O%\results.txt" 2>&1
powershell -NoProfile -Command "try { Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=(Get-Date).AddMinutes(-30)} -MaxEvents 500 -ErrorAction Stop | Where-Object { $_.ProviderName -match 'Dwm|Desktop Window|Winlogon' -or $_.Id -in 1001,4101,9009 } | Format-List TimeCreated,Id,LevelDisplayName,ProviderName,Message | Out-String -Width 320 | Out-File -FilePath '%O%\dwm_events.txt' -Encoding utf8 } catch { $_.Exception.Message | Out-File -FilePath '%O%\dwm_events.txt' -Encoding utf8 }" >> "%O%\results.txt" 2>&1
powershell -NoProfile -Command "try { Get-WinEvent -FilterHashtable @{LogName='Application'; StartTime=(Get-Date).AddMinutes(-30)} -MaxEvents 500 -ErrorAction Stop | Where-Object { $_.ProviderName -match 'Application Error|Windows Error Reporting' } | Format-List TimeCreated,Id,LevelDisplayName,ProviderName,Message | Out-String -Width 320 | Out-File -FilePath '%O%\dwm_events.txt' -Encoding utf8 -Append } catch { $_.Exception.Message | Out-File -FilePath '%O%\dwm_events.txt' -Encoding utf8 -Append }" >> "%O%\results.txt" 2>&1
echo === DXGKrnl diagnostic tail === >> "%O%\results.txt"
if exist "%O%\dxgkrnl_diagnostic.txt" powershell -NoProfile -Command "Get-Content '%O%\dxgkrnl_diagnostic.txt' -Tail 80" >> "%O%\results.txt" 2>&1
echo === DXGKrnl exported files === >> "%O%\results.txt"
dir "%O%\dxgkrnl_*.txt" >> "%O%\results.txt" 2>&1
dir "%O%\system_display.txt" >> "%O%\results.txt" 2>&1
dir "%O%\dwm_events.txt" >> "%O%\results.txt" 2>&1
type "%O%\results.txt"
