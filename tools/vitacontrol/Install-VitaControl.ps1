# SPDX-License-Identifier: GPL-2.0-only
<#
.SYNOPSIS
  Installs the VitaControl panel on the RG Vita Pro (run elevated).

.DESCRIPTION
  - Copies VitaControl.exe to C:\Program Files\VitaControl.
  - Registers the logon task "VitaControl" (highest privileges, so the panel
    can talk to vitapad, toggle devices and change power settings without a
    UAC prompt) and starts it.
  - Points the HOME key's shell action (AppKey 7, Browser Home) at
    "VitaControl.exe --toggle", so HOME opens the panel even while the panel
    is not running. The running panel also catches HOME itself.
  With -Driver, first installs the vitapad package from .\vitapad (needed for
  the controller settings, stick lights and the Menu + R1 shortcut).

.EXAMPLE
  .\Install-VitaControl.ps1 -Driver
  .\Install-VitaControl.ps1 -Status
  .\Install-VitaControl.ps1 -Remove
#>
param([switch]$Driver, [switch]$Status, [switch]$Remove)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$dir = Join-Path $env:ProgramFiles 'VitaControl'
$exe = Join-Path $dir 'VitaControl.exe'
$task = 'VitaControl'
$appKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Explorer\AppKey\7'

function Show-Status {
    Write-Host '--- VitaControl'
    Write-Host ("Installed:   {0}" -f (Test-Path $exe))
    $t = Get-ScheduledTask -TaskName $task -ErrorAction SilentlyContinue
    Write-Host ("Logon task:  {0}" -f ($(if ($t) { $t.State } else { 'missing' })))
    $p = Get-Process VitaControl -ErrorAction SilentlyContinue
    Write-Host ("Running:     {0}" -f ($(if ($p) { "pid $($p.Id -join ',')" } else { 'no' })))
    $k = Get-ItemProperty $appKey -ErrorAction SilentlyContinue
    Write-Host ("HOME key:    {0}" -f ($(if ($k.ShellExecute) { $k.ShellExecute } else { 'default (browser)' })))
    Write-Host '--- vitapad'
    $dev = Get-PnpDevice -InstanceId 'ACPI\RKCP0A17\*' -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $dev) { Write-Host 'Gamepad device not found'; return }
    $ver = (Get-PnpDeviceProperty -InstanceId $dev.InstanceId -KeyName DEVPKEY_Device_DriverVersion -ErrorAction SilentlyContinue).Data
    Write-Host ("Driver:      {0} ({1})" -f $ver, $dev.Status)
    $params = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($dev.InstanceId)\Device Parameters"
    $v = Get-ItemProperty $params -ErrorAction SilentlyContinue
    foreach ($name in 'VitaPadControlInterface', 'VitaPadMode', 'VitaPadModeActive', 'VitaPadFlags',
                      'VitaPadDeadzone', 'VitaPadSpiRead', 'VitaPadSpiTransfer') {
        $value = $v.$name
        if ($null -ne $value) { Write-Host ("  {0,-24} 0x{1:X8}" -f $name, [uint32]$value) }
    }
    foreach ($name in 'VitaPadLeds', 'VitaPadCenter', 'VitaPadRange') {
        $value = $v.$name
        if ($null -ne $value) { Write-Host ("  {0,-24} {1}" -f $name, (($value | ForEach-Object { $_.ToString('X2') }) -join ' ')) }
    }
    Write-Host '--- Bugchecks in the last day'
    Get-WinEvent -FilterHashtable @{LogName = 'System'; Id = 1001; StartTime = (Get-Date).AddDays(-1)} -ErrorAction SilentlyContinue |
        Select-Object -First 5 | ForEach-Object { Write-Host ("  {0} {1}" -f $_.TimeCreated, ($_.Message -split "`n")[0]) }
}

if ($Status) { Show-Status; return }

if ($Remove) {
    Get-Process VitaControl -ErrorAction SilentlyContinue | Stop-Process -Force
    Unregister-ScheduledTask -TaskName $task -Confirm:$false -ErrorAction SilentlyContinue
    if (Test-Path $appKey) { Remove-ItemProperty $appKey -Name ShellExecute -ErrorAction SilentlyContinue }
    Remove-Item $dir -Recurse -Force -ErrorAction SilentlyContinue
    Write-Host 'VitaControl removed. HOME opens the browser again. vitapad is left installed.'
    return
}

if ($Driver) {
    $inf = Join-Path $here 'vitapad\vitapad.inf'
    if (-not (Test-Path $inf)) { throw "No driver package at $inf" }
    Write-Host 'Installing vitapad...'
    pnputil /add-driver $inf /install
    if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 3010) { throw "pnputil failed ($LASTEXITCODE)" }
}

Get-Process VitaControl -ErrorAction SilentlyContinue | Stop-Process -Force
New-Item -ItemType Directory -Force -Path $dir | Out-Null
Copy-Item (Join-Path $here 'VitaControl.exe') $exe -Force

$action = New-ScheduledTaskAction -Execute $exe -Argument '--background'
$trigger = New-ScheduledTaskTrigger -AtLogOn
$principal = New-ScheduledTaskPrincipal -UserId ([Security.Principal.WindowsIdentity]::GetCurrent().Name) `
    -LogonType Interactive -RunLevel Highest
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
    -ExecutionTimeLimit ([TimeSpan]::Zero) -MultipleInstances IgnoreNew -Priority 4
Register-ScheduledTask -TaskName $task -Action $action -Trigger $trigger -Principal $principal `
    -Settings $settings -Force | Out-Null

# The HOME key's shell fallback. Created with reg.exe semantics: only the one
# value is added, nothing else under the key is touched.
if (-not (Test-Path $appKey)) { New-Item -Path $appKey -Force | Out-Null }
Set-ItemProperty -Path $appKey -Name ShellExecute -Value "`"$exe`" --toggle"

Start-ScheduledTask -TaskName $task
Start-Sleep -Seconds 2
Show-Status
Write-Host ''
Write-Host 'Press HOME, or Menu + R1 on the gamepad, to open the panel.'
if ($Driver) { Write-Host 'If the driver line above does not say 1.0.0.18, restart Windows once.' }
