# vitarmi (RG Vita Pro touchscreen)

KMDF driver for `ACPI\RKCP0A12` on the Anbernic RG Vita Pro. It reads
Synaptics RMI4 F12 reports at address 0x70 on I2C0 through `rk3xi2c` and
publishes a Windows touchscreen through VHF. F01 and F12 are found from
the page description tables. The driver uses the touch interrupt when
the firmware's `_CRS` provides it and falls back to polling in D0 if it
stays silent. If the controller does not answer at start (still in
reset, late supply) the driver keeps retrying discovery once a second
instead of failing its start.

Diagnostics are in the device's `Device Parameters`: `VitaTouchStage`,
`VitaTouchStatus`, `VitaTouchBusStatus`, `VitaTouchRegister`,
`VitaTouchDiscoveryAttempts`, `VitaTouchInterrupt`,
`VitaTouchInterrupts`.

The HID reporting code adapts the VHF implementation of this
repository's GT9271 driver (GPL-2.0-only).

```bat
msbuild vitarmi.vcxproj /p:Configuration=Release /p:Platform=ARM64
```

## Display-off gating (`DisplayGate`, off by default)

Modern Standby keeps this device in D0, so it would go on reading the touch controller (10 ms, or a 40/500 ms watchdog with the attention interrupt) with
the screen off. With the DWORD `DisplayGate` = 1 in
`HKLM\SYSTEM\CurrentControlSet\Services\vitarmi\Parameters` (read when the
device starts; restart the device or Windows after changing it) the
driver follows `GUID_CONSOLE_DISPLAY_STATE`:

- Display off: every finger lifted, the poll timer stopped. A touch on
  the dark screen only drains the frame in the interrupt handler (it
  releases the attention line) and reports nothing.
- Display on: after 100 ms the controller is looked for again (it shares
  the panel supply), then polling and the interrupt as after a start.

0 or no value: no registration, the driver works as before. Trace in the
device's `Device Parameters` key (`ACPI\RKCP0A12`): `VitaTouchDisplayGate` (0 off by
setting, 1 registered, else the failing NTSTATUS), `VitaTouchDisplayOffs` and
`VitaTouchDisplayOns` (times gated and restored; equal with the screen on),
`VitaTouchDisplayState` (0 off, 1 on), `VitaTouchGatedInterrupts` (frames drained while dark). The shared code is
`../../include/VitaDisplayGate.h`.
