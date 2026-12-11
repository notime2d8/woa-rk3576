# vitabatt (RG Vita Pro battery)

KMDF battery miniclass driver for `ACPI\RKCP0A19` on the Anbernic RG Vita
Pro. The CW2217 fuel gauge and the SGM41542 charger sit on I2C6, which
the Vita Pro firmware keeps private; the firmware publishes their state
through the read-only runtime variable `VitaProBatteryStatus`
(`../../include/VitaBatteryTelemetry.h`). The driver samples it every two
seconds in D0 and reports state of charge, voltage, power and charging
state to the Windows battery class. Since 0.2.1.0 capacity is in mWh,
rate in mW, and the battery WMI classes (`BatteryStatus`,
`BatteryTemperature`, `BatteryCycleCount`, ...) appear in `root\wmi`.

Since 0.2.2.0 the driver also drives the three status LEDs on GPIO3
(A4 amber, A5 green, A6 red) from the same 2 s sample: amber while
charging, red on battery at or below 15 %, green otherwise, and green
again when it leaves D0. It writes the pins with masked writes and only if
the firmware left all three as outputs. `StatusLeds` = 0 under the
service's `Parameters` key turns this off (needed if the firmware's Board
LEDs option gives the pins to `rkled`); `StatusLedLowPercent` (1..50) moves
the red threshold. `StatusLedStage` (0 off, 1 driving, 2 map failed, 3 a
pin is an input) and `StatusLedState` (1 amber, 2 green, 3 red) appear
under the device's `Device Parameters`.

`Get-VitaBattery.ps1 -Watch` reads the firmware variable directly, before
the driver is installed.

Build from an EWDK / WDK prompt:

```bat
msbuild vitabatt.vcxproj /p:Configuration=Release /p:Platform=ARM64
```

Needs the RG Vita Pro firmware with the battery runtime service.

## Display-off gating (`DisplayGate`, off by default)

Modern Standby keeps this device in D0, so it would go on reading the battery variable every 2 s with
the screen off. With the DWORD `DisplayGate` = 1 in
`HKLM\SYSTEM\CurrentControlSet\Services\vitabatt\Parameters` (read when the
device starts; restart the device or Windows after changing it) the
driver follows `GUID_CONSOLE_DISPLAY_STATE`:

- Display off: the poll every 30 s instead of 2 s. Battery class and
  the status LEDs follow up to 30 s late (a charger plugged in while
  asleep turns the LED amber within 30 s).
- Display on: a read at once, then every 2 s.

0 or no value: no registration, the driver works as before. Trace in the
device's `Device Parameters` key (`ACPI\RKCP0A19`): `VitaBattDisplayGate` (0 off by
setting, 1 registered, else the failing NTSTATUS), `VitaBattDisplayOffs` and
`VitaBattDisplayOns` (times gated and restored; equal with the screen on),
`VitaBattDisplayState` (0 off, 1 on). The shared code is
`../../include/VitaDisplayGate.h`.
