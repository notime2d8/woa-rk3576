# Install rk806pwrkey 1.0.0.15 (and its VitaPowerKeyHold service), then take
# 1.0.0.14 out of the driver store. 1.0.0.13, if it is in the store, stays as
# the fallback. Run as administrator from this folder:
#   powershell -ExecutionPolicy Bypass -File Install-PowerKeyHold.ps1
$ErrorActionPreference = 'Continue'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$id = 'ACPI\RKCP806B\0'
$params = "HKLM:\SYSTEM\CurrentControlSet\Enum\$id\Device Parameters"

function Get-PkPackages {
    $list = @()
    foreach ($block in ((pnputil /enum-drivers) -join "`n") -split "`n\s*`n") {
        if ($block -match 'Original Name:\s+rk806pwrkey\.inf') {
            $list += [pscustomobject]@{
                Oem     = [regex]::Match($block, 'Published Name:\s+(oem\d+\.inf)').Groups[1].Value
                Version = [regex]::Match($block, 'Driver Version:\s+\S+\s+(\S+)').Groups[1].Value
            }
        }
    }
    $list
}

Write-Host '--- before'
Get-PkPackages | Format-Table -AutoSize

Write-Host '--- adding 1.0.0.15'
pnputil /add-driver "$here\rk806pwrkey.inf" /install

# The INF points the service at the new vitapwrhold.exe; the running one is the old file.
$svc = Get-Service VitaPowerKeyHold -ErrorAction SilentlyContinue
if ($svc) {
    Write-Host '--- restarting VitaPowerKeyHold'
    Restart-Service VitaPowerKeyHold -Force
    (Get-Service VitaPowerKeyHold).WaitForStatus('Running', '00:00:15')
}

Write-Host '--- removing 1.0.0.14 from the driver store'
foreach ($p in Get-PkPackages) {
    if ($p.Version -eq '1.0.0.14') {
        pnputil /delete-driver $p.Oem
    }
}

Write-Host '--- after'
Get-PkPackages | Format-Table -AutoSize
pnputil /enum-devices /instanceid $id /drivers
sc.exe query VitaPowerKeyHold
$v = Get-ItemProperty $params -ErrorAction SilentlyContinue
if ($v -and $v.DriverRevision -eq 15) {
    Write-Host "1.0.0.15 is running (EventCount $($v.EventCount), IntConfigReg 0x$('{0:X2}' -f $v.IntConfigReg), IntMsk0Reg 0x$('{0:X2}' -f $v.IntMsk0Reg), SysStsAtStart 0x$('{0:X2}' -f $v.SysStsAtStart), PwronKeyReg 0x$('{0:X2}' -f $v.PwronKeyReg))."
} else {
    Write-Host 'DriverRevision is not 15 yet: the old driver is still loaded. Restart from Start, then run this again to check.'
}
