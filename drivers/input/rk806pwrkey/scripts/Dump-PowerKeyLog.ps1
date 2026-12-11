# Print rk806pwrkey 1.0.0.15's counters and its ring of the last 32 PMIC
# events (Device Parameters "EventLog"), oldest first. No administrator needed.
#   powershell -ExecutionPolicy Bypass -File Dump-PowerKeyLog.ps1 [-Csv out.csv]
param([string]$Csv, [switch]$Previous)
$params = 'HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP806B\0\Device Parameters'
$v = Get-ItemProperty $params
'DriverRevision {0}  Presses {1}  Short {2}  Long {3}  HoldsToService {4}  LastHoldMs {5}' -f `
    $v.DriverRevision, $v.Presses, $v.ShortPresses, $v.LongPresses, $v.HoldsToService, $v.LastHoldMs
'Interrupts {0}  GlitchRises {1}  GlitchFalls {2}  LevelReleases {3}  ClockRestarts {4}  LostReleases {5}' -f `
    $v.Interrupts, $v.GlitchRises, $v.GlitchFalls, $v.LevelReleases, $v.ClockRestarts, $v.LostReleases
'Polls {0}  PollFailures {1}  HoldChecksFailed {2}  OtherAcks {3}  I2cErrors {4}  SubmitErrors {5}' -f `
    $v.Polls, $v.PollFailures, $v.HoldChecksFailed, $v.OtherAcks, $v.I2cErrors, $v.SubmitErrors
'PwronKeyReg 0x{0:X2}  IntConfigReg 0x{1:X2}  IntMsk0Reg 0x{2:X2}  SysStsAtStart 0x{3:X2}  EventCount {4}' -f `
    $v.PwronKeyReg, $v.IntConfigReg, $v.IntMsk0Reg, $v.SysStsAtStart, $v.EventCount
$b = [byte[]]$v.EventLog
$n = [int]$v.EventCount
if ($Previous) {
    'Previous driver start: EventCount {0}  LongPresses {1}  ShortPresses {2}  HoldsToService {3}' -f `
        $v.EventCountPrevious, $v.LongPressesPrevious, $v.ShortPressesPrevious, $v.HoldsToServicePrevious
    $b = [byte[]]$v.EventLogPrevious
    $n = [int]$v.EventCountPrevious
}
if (-not $b -or $b.Length -lt 768) { 'No EventLog (driver older than 1.0.0.15?)'; return }
$src = @{1='ISR'; 2='ISR-other'; 3='poll'; 4='check'; 5='setup'; 6='ISR-fail'}
$st = @('IDLE','DOWN','LONG','UNSURE')
$lv = @('?','up','DOWN')
$op = @{1='BEGIN';2='TAP';3='LOST';4='TIMER';5='STOP';6='HOLD';7='REC';8='CHKFAIL';9='GLITCH-RISE';
        10='GLITCH-FALL';11='UP-READ';12='CLOCK-RESTART';13='LEVEL-RELEASE';14='POLL-FAIL'}
$first = [Math]::Max(0, $n - 32)
$rows = for ($k = $first; $k -lt $n; $k++) {
    $o = ($k % 32) * 24
    $source = [int]$b[$o + 8]
    $count = [Math]::Min([int]$b[$o + 18], 5)
    $ops = ''
    if ($source -eq 5) {
        $ops = 'STS0-after 0x{0:X2} STS1-after 0x{1:X2}' -f $b[$o + 19], $b[$o + 20]
    } elseif ($count -gt 0) {
        $ops = (0..($count - 1) | ForEach-Object { $op[[int]$b[$o + 19 + $_]] }) -join ' '
    }
    [pscustomobject]@{
        Seq    = [BitConverter]::ToUInt16($b, $o + 4)
        TimeMs = [BitConverter]::ToUInt32($b, $o)
        HeldMs = [BitConverter]::ToUInt16($b, $o + 6)
        Src    = $src[$source]
        STS0   = '{0:X2}' -f $b[$o + 9]
        STS1   = '{0:X2}' -f $b[$o + 10]
        SYS    = '{0:X2}' -f $b[$o + 11]
        KEY    = '{0:X2}' -f $b[$o + 12]
        Aux    = '{0:X2}' -f $b[$o + 13]
        State  = '{0}>{1}' -f $st[[int]$b[$o + 14] -band 3], $st[[int]$b[$o + 15] -band 3]
        Level  = $lv[[Math]::Min([int]$b[$o + 16], 2)]
        Reads  = '{0:X2}' -f $b[$o + 17]
        Ops    = $ops
    }
}
$rows | Format-Table -AutoSize | Out-String -Width 220
if ($Csv) { $rows | Export-Csv -NoTypeInformation $Csv; "Saved $Csv" }
