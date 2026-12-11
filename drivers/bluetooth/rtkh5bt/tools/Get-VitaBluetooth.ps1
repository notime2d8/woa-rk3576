<#
.SYNOPSIS
  Reads what the rtkh5bt driver recorded about the RG Vita Pro's Bluetooth
  radio (RTL8852BS on UART6, H5) and the state of the Windows Bluetooth
  devices above it. Read-only. Windows PowerShell 5.1, elevated.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\Get-VitaBluetooth.ps1
  powershell -ExecutionPolicy Bypass -File .\Get-VitaBluetooth.ps1 -Out C:\vita-bt.txt
#>
param([string]$Out = "")

$lines = New-Object System.Collections.Generic.List[string]
function Say([string]$s) { $lines.Add($s); Write-Output $s }
function Hex([object]$v, [int]$w = 8) {
    if ($null -eq $v) { return "(absent)" }
    return ("0x{0:X$w}" -f [uint32]([int64]$v -band 0xFFFFFFFF))
}

Say "RG Vita Pro Bluetooth (rtkh5bt) report, $(Get-Date -Format s)"
Say ("Windows {0}" -f [Environment]::OSVersion.Version)
Say ""

Say "== PnP devices"
$ids = @("ACPI\RKCP8852*", "RTKH5BT\UART_H5*")
foreach ($id in $ids) {
    $d = Get-PnpDevice -InstanceId $id -ErrorAction SilentlyContinue
    if (-not $d) { Say "  $id : not present"; continue }
    foreach ($x in $d) {
        $code = (Get-PnpDeviceProperty -InstanceId $x.InstanceId -KeyName DEVPKEY_Device_ProblemCode -ErrorAction SilentlyContinue).Data
        $drv = (Get-PnpDeviceProperty -InstanceId $x.InstanceId -KeyName DEVPKEY_Device_DriverInfPath -ErrorAction SilentlyContinue).Data
        Say ("  {0} : {1}, problem {2}, driver {3} ({4})" -f $x.InstanceId, $x.Status, $code, $drv, $x.FriendlyName)
    }
}
$radios = Get-PnpDevice -Class Bluetooth -ErrorAction SilentlyContinue
if ($radios) {
    foreach ($r in $radios) { Say ("  Bluetooth class: {0} : {1} ({2})" -f $r.InstanceId, $r.Status, $r.FriendlyName) }
} else {
    Say "  Bluetooth class: no devices"
}
$svc = Get-Service bthserv -ErrorAction SilentlyContinue
if ($svc) { Say ("  bthserv: {0}" -f $svc.Status) }
Say ""

$key = $null
$dev = Get-PnpDevice -InstanceId "ACPI\RKCP8852*" -ErrorAction SilentlyContinue | Select-Object -First 1
if ($dev) {
    $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($dev.InstanceId)\Device Parameters"
}
if (-not $key -or -not (Test-Path $key)) {
    Say "No Device Parameters key: the firmware has no \_SB.BTH0 (RKCP8852) or the driver never started."
    if ($Out) { $lines | Set-Content -Encoding UTF8 $Out }
    return
}
$p = Get-ItemProperty $key

Say "== Bring-up"
Say ("  LastStep        {0}  (previous: {1})" -f $p.LastStep, $p.PrevStep)
Say ("  BringUpStatus   {0}   (0 = Bluetooth child created)" -f (Hex $p.BringUpStatus))
Say ("  ChildCreated    {0}" -f $p.ChildCreated)
Say ("  H5SyncMs        {0}   (0xFFFFFFFF = no H5 link: power, pins, clock, parity)" -f $p.H5SyncMs)
Say ("  H5PeerConfig    {0}   H5Window {1}" -f (Hex $p.H5PeerConfig 2), $p.H5Window)
Say ("  BootResult      {0}   (0 patched, 1 ROM firmware only, 2 failed)" -f $p.BootResult)
Say ("  BootReason      {0}   {1}" -f $p.BootReason, $p.BootReasonText)
Say ("  BootAttempts    {0}   failed opcode {1}, error {2}" -f $p.BootAttempts, (Hex $p.BootFailedOpcode 4), $p.BootCommandError)
Say ""
Say "== Radio"
Say ("  ChipName        {0}" -f $p.ChipName)
$rv = [uint32]$p.RomVersion
Say ("  HCI version     {0}   LMP version {1}   manufacturer {2} (93 = Realtek)" -f (Hex $p.HciVersion 2), (Hex $p.LmpVersion 2), $p.Manufacturer)
Say ("  ROM HCI rev     {0}   LMP subversion {1}   (RTL8852BS: 0x000B / 0x8852)" -f (Hex ($rv -shr 16) 4), (Hex ($rv -band 0xFFFF) 4))
Say ("  ChipSubver      {0}   RtlRomVersion {1}   KeyId {2}" -f (Hex $p.ChipSubver 4), (Hex $p.RtlRomVersion 2), (Hex $p.KeyId 2))
Say ("  Patch           project {0}, chip id {1}, {2} bytes, epatch {3}" -f $p.ProjectId, $p.PatchChipId, $p.PatchLength, (Hex $p.EpatchVersion))
$fr = [uint32]$p.Fragments
Say ("  Download        {0} bytes, {1} of {2} fragments; files {3} + {4} bytes" -f $p.DownloadBytes, ($fr -shr 16), ($fr -band 0xFFFF), $p.FirmwareFileBytes, $p.ConfigFileBytes)
$pv = [uint32]$p.PatchedVersion
Say ("  PatchedVersion  {0}   FirmwareLoaded {1}" -f (Hex $pv), $p.FirmwareLoaded)
Say ("  Baud            {0}   config {1}, flow control {2}, lost speed reply {3}" -f $p.Baud, (Hex $p.ConfigBaud), $p.FlowControl, $p.BaudReplyLost)
if ($p.BdAddrFromChip) {
    $a = $p.BdAddrFromChip
    Say ("  BD_ADDR         {0:X2}:{1:X2}:{2:X2}:{3:X2}:{4:X2}:{5:X2}" -f $a[5], $a[4], $a[3], $a[2], $a[1], $a[0])
}
Say ""
Say "== Link counters"
foreach ($n in "UartBaud","UartRxBytes","UartLineErrors","UartParityErrors","UartRxOverflow","UartIsrCount","UartIsrUnclaimed","UartThrottles","UartBusyTimeouts",
               "H5State","H5RxFrames","H5RxDelivered","H5RxBadHeader","H5RxBadCrc","H5RxBadEscape","H5RxShort","H5RxTooLong","H5RxOutOfOrder","H5RxNotActive",
               "H5TxFrames","H5TxReliable","H5TxAcks","H5TxEmitFailed","H5Retransmits","H5InvalidAcks","H5PeerResets","H5PeerResetsAfterReady",
               "HciEventsDropped","HciAclDropped") {
    Say ("  {0,-24} {1}" -f $n, $p.$n)
}
Say ""
Say "== BthMini (BthX DDI)"
foreach ($n in "GetVersion","SetVersion","QueryCaps","WriteHci","ReadHci","Other") {
    Say ("  {0,-11} count {1,-8} status {2}  done {3}" -f $n, $p."BthX${n}Count", (Hex $p."BthX${n}Status"), $p."BthX${n}Done")
}
Say ("  LastCommand {0}   LastEvent {1}   OtherIoctl {2}" -f (Hex $p.BthXLastCommand 4), (Hex $p.BthXLastEvent), (Hex $p.BthXOtherIoctl))

if ($Out) { $lines | Set-Content -Encoding UTF8 $Out; Write-Output "Saved to $Out" }
