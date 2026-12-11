# vitaacc (RG Vita Pro accelerometer and gyroscope)

KMDF driver for `ACPI\RKCP0A18` on the Anbernic RG Vita Pro. It reads
the ICM-42607-P on I2C2 at 0x68 through `rk3xi2c` and exposes separate
HID 3D accelerometer and gyrometer collections for the Windows sensor
class driver, in the Vita Pro's board axes (X and Z inverted),
acceleration in milli-g and angular velocity in hundredths of a degree
per second. The report descriptor follows Microsoft's HID sensor samples
(with a power state), but its selector values are 1-based, which is what
Windows writes: 1.0.0.12 and earlier reported "not available" and 1.0.0.13
(0-based) "unknown", so programs got no readings until 1.0.0.17. Since 1.0.0.12 the sensor is read only while a collection is
being reported (`VitaAccPolling` in Device Parameters).

Needs the `rk3xi2c` ISR fix on this branch: this driver's sequence reads
triggered bugcheck 0x1A/0x5100 with the unfixed controller driver.

```bat
msbuild vitaacc.vcxproj /p:Configuration=Release /p:Platform=ARM64
```

## Display-off gating (`DisplayGate`, off by default)

Modern Standby keeps this device in D0, so it would go on reading the ICM-42607 for anyone listening with
the screen off. With the DWORD `DisplayGate` = 1 in
`HKLM\SYSTEM\CurrentControlSet\Services\vitaacc\Parameters` (read when the
device starts; restart the device or Windows after changing it) the
driver follows `GUID_CONSOLE_DISPLAY_STATE`:

- Display off: the poll stopped, held reads answered with the last
  sample, the chip off (`PWR_MGMT0` = 0).
- Display on: the chip back in low-noise mode, the gyro start-up time,
  then the first poll as after a start.

0 or no value: no registration, the driver works as before. Trace in the
device's `Device Parameters` key (`ACPI\RKCP0A18`): `VitaAccDisplayGate` (0 off by
setting, 1 registered, else the failing NTSTATUS), `VitaAccDisplayOffs` and
`VitaAccDisplayOns` (times gated and restored; equal with the screen on),
`VitaAccDisplayState` (0 off, 1 on). The shared code is
`../../include/VitaDisplayGate.h`.
