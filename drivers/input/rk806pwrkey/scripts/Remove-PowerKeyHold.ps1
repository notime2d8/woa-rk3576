# Roll back rk806pwrkey 1.0.0.15: remove it and the VitaPowerKeyHold service;
# the power key goes back to 1.0.0.13 if that is in the store (no hold, taps
# as before). To go back to 1.0.0.14 instead, run its Install-PowerKeyHold.cmd
# from the rk806pwrkey-1.0.0.14 folder afterwards.
#   powershell -ExecutionPolicy Bypass -File Remove-PowerKeyHold.ps1   (as administrator)
$svc = Get-Service VitaPowerKeyHold -ErrorAction SilentlyContinue
if ($svc) {
    if ($svc.Status -ne 'Stopped') {
        Stop-Service VitaPowerKeyHold -Force
        $svc.WaitForStatus('Stopped', '00:00:15')
    }
    sc.exe delete VitaPowerKeyHold
}
$oem = $null
foreach ($block in ((pnputil /enum-drivers) -join "`n") -split "`n\s*`n") {
    if ($block -match 'Original Name:\s+rk806pwrkey\.inf' -and $block -match 'Driver Version:\s+\S+\s+1\.0\.0\.15') {
        $oem = [regex]::Match($block, 'Published Name:\s+(oem\d+\.inf)').Groups[1].Value
    }
}
if ($oem) {
    pnputil /delete-driver $oem /uninstall
    pnputil /scan-devices
} else {
    Write-Host 'rk806pwrkey 1.0.0.15 is not in the driver store.'
}
pnputil /enum-devices /instanceid "ACPI\RKCP806B\0" /drivers
Write-Host 'Restart from Start to finish. If the power key shows no driver, install 1.0.0.13 or 1.0.0.14 again:'
Write-Host '  pnputil /add-driver <its folder>\rk806pwrkey.inf /install'
