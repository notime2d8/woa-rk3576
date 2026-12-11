# RG Vita Pro gamepad (`vitapad`)

KMDF driver for `ACPI\RKCP0A17`: buttons over GPIO, sticks from the MCU
over SPI, published to Windows through VHF. Since 1.0.0.15 it has two
modes:

| Mode | Windows sees | Read by |
| --- | --- | --- |
| 0 | the HID gamepad: 13 buttons, hat, X/Y and Rx/Ry | joy.cpl, DirectInput, SDL, Steam |
| 1 | an Xbox controller (Windows' own XInput filter on it) | XInput games, and the above |

The mode comes from two values in the device's `Device Parameters` key:
`VitaPadMode`, the mode chosen on this device, and otherwise
`VitaPadDefaultMode`, the package's default, which the INF rewrites on
every install. With neither, HID.

Switch by holding **Menu + Select + Start for two seconds** (the driver
swaps the virtual device at once and saves `VitaPadMode`), or set
`VitaPadMode` and restart the device (`Set-VitaPadMode.cmd xbox|hid` in
the test kit; `default` removes the choice). The chord counts only after
all three buttons have been released once, so holding it across a start
or a switch does nothing.

**Default.** The Xbox controller, since 1.0.0.20 (the user's decision of December 8, 2026, after it
worked in ARMSX2; rumble and the image's DuckStation defaults need it): `vitapad.inf` writes
`VitaPadDefaultMode` 1. A mode chosen on the device still wins.

Xbox mode mapping, by case label: A B X Y, L1/R1 = LB/RB, L2/R2 = LT/RT
(0 or full: they are digital), Select = Back (View), Start = Start (Menu),
L3/R3 = stick clicks, D-pad, Menu = Xbox (Guide). Menu is not reported as
Guide while Select and Start are both held, so the chord does not open
Game Bar.

**Status, December 3, 2026: XInput mode runs on the Vita** (vitapad
1.0.0.18).

## How the Xbox mode works

The VHF device is created with `VHF_CONFIG.HardwareIDs` =
`HID\VID_045E&PID_02FF&IG_00`, vendor/product 045E:02FF, and the report
descriptor of the HID device Windows' GIP driver makes for a wired Xbox
One pad. Windows' in-box `xinputhid.inf`, section `[GIP_Hid]`, matches
that ID on the HID collection and installs `xinputhid.sys` as its upper
filter (with a null function driver, as for any HID game controller).
xinputhid exposes the XUSB interface that every XInput DLL opens, reads
the collection's input reports and turns `XInputSetState` into output
reports. Nothing else is installed: no bus driver, no ViGEm, no second
driver package.

Why this route, and why it holds on Windows 11 23H2 ARM64:

- **In the image.** `install-home-en.wim` (22631.7714 ARM64) has
  `xinputhid.inf` and `xinputhid.sys` (10.0.22621.7711, ARM64) in
  `System32\drivers` and the driver store. `[GIP_Hid]` lists
  `HID\VID_045E&PID_02FF&IG_00` ("XINPUT compatible HID device"), plus
  02D1, 02DD, 02E3, 02EA, 0B00, 0B0A and 0B13; it sets UpperFilters
  `xinputhid` and `DevicePropertyFlags` 0xE.
- **xusb22 is not an option.** `xusb22.inf` is in the image too, but it
  binds only USB devices (`USB\Vid_045E&Pid_028E`, `USB\MS_COMP_XUSB10`)
  and talks to them through URBs: it would need a virtual USB bus.
- **VHF can name the device.** `HardwareIDs` is a documented
  `VHF_CONFIG` field. The WDK 10.0.26100 `vhfkm.lib` copies it (config
  offsets 0x88/0x90) into its 0x48-byte request, and this image's
  `vhf.sys` (10.0.22621.2506) uses the first entry as the child's device
  ID and adds every entry as a hardware ID **after**
  `HID_DEVICE_SYSTEM_VHF`. So `hidvhf.inf` still matches the VHF device
  first (hardware ID 0 against xinputhid's 1), and only the collection
  that the HID class names after it gets xinputhid. Checked by
  disassembly, not on hardware.
- **xinputhid reads by usage.** Its imports are HIDPARSE's
  `HidP_GetUsages`, `HidP_GetUsageValue`, `HidP_SetUsageValueArray` and
  friends. The descriptor here is byte for byte the one DsHidMini's
  XInputHID mode presents (262 bytes, no report IDs, one collection:
  X/Y/Rx/Ry 0..65535, Z/Rz 10-bit triggers, buttons 1-10, hat 1-8 with 0
  centred, PID-page rumble output, System Main Menu, Battery Strength).
  DsHidMini ships that mode for x64 and ARM64 through the same
  `[GIP_Hid]` match; it needs a closed-source lower filter (`nssmkig`) to
  rename its device because a UMDF HID minidriver cannot. libvirtualgamepad
  reaches the same filter from VHF with `HardwareIDs`.
- **ARM64 and x64 games.** Everything on the Windows side is in-box ARM64
  code. XInput DLLs (1.4 and 9.1.0 ship with Windows, 1.3 comes with the
  DirectX redistributable) only open the XUSB interface and send it
  IOCTLs, so an x64 game under emulation reaches the same kernel driver.

Microsoft documents VHF (`VHF_CONFIG`, `EvtVhfAsyncOperationWriteReport`
for output reports, `VhfAsyncOperationComplete`), the `IG_` convention for
XInput devices and the XInput versions. It does not document xinputhid or
which layouts it accepts; that rests on the in-box INF, the driver's
imports and the two projects above.

Sources:
[VHF_CONFIG](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/vhf/ns-vhf-_vhf_config),
[VHF](https://learn.microsoft.com/en-us/windows-hardware/drivers/hid/virtual-hid-framework--vhf-),
[XInput and DirectInput](https://learn.microsoft.com/en-us/windows/win32/xinput/xinput-and-directinput),
[XInput versions](https://learn.microsoft.com/en-us/windows/win32/xinput/xinput-versions),
[DsHidMini XINPUTHID.md](https://github.com/nefarius/DsHidMini/blob/master/docs/XINPUTHID.md),
[libvirtualgamepad](https://github.com/Nonary/libvirtualgamepad),
[HIDMaestro internals](https://github.com/hifihedgehog/HIDMaestro/blob/master/docs/INTERNALS.md).

### Switching at run time

The chord runs in the poll timer (passive level, holding the driver's
lock). It submits a released, centred report, calls `VhfDelete` without
waiting, flips `Ctx->Mode` and saves `VitaPadMode`. Each later poll
creates the new device once VHF's `EvtVhfCleanup` reports the old one gone
(or after 5 s): two VHF children with the same device ID never exist at
once. If the Xbox device cannot be created three times, the driver falls
back to the HID gamepad and saves that. At device add, an Xbox device that
fails to create falls back to HID for that start (`VitaPadXboxCreate`
holds the status).

### Rumble (1.0.0.17)

In Xbox mode the driver registers `EvtVhfAsyncOperationWriteReport` and
`EvtVhfAsyncOperationGetInputReport`. A write is always completed with
success, sets the motor, and is recorded at most once a second as
`VitaPadRumbleReport` (raw bytes), `VitaPadRumbleBytes`,
`VitaPadRumbleWrites`, `VitaPadRumbleMotors` (strong << 8 | weak, 0-100
each) and `VitaPadRumbleDuty`.

The motor is the vendor DTS's `pwm-vibrator`: PWM2 channel 7 on GPIO2_D7
(`pwm2_ch7_m2`, function 13), 50 us period, normal polarity.

- **Firmware.** `ConfigureRumble` in `RockchipPlatformLib.c` starts the
  channel with `Rk3576PwmStart (2, 7, 50000, 0, FALSE)` (continuous mode,
  1200 cycles of 24 MHz, duty 0) and only then muxes the pin to the PWM. If
  the channel does not start, the pin stays a low GPIO output.
- **ACPI.** `Gamepad.asl` gives `PAD0` the channel's 4 KiB register block,
  `Memory32Fixed (ReadWrite, 0x2ADE7000, 0x1000)`, after its SPI and GPIO
  resources. Drivers before 1.0.0.17 ignore it.
- **Driver.** At prepare-hardware it maps the block and keeps it only if
  VERSION says PWM v4 channel 7 and ENABLE shows the channel running
  (`VitaPadRumblePwm` records the outcome). It never touches the clock,
  the mux or the mode: a write only sets DUTY and commits it with
  CTRL_UPDATE_EN, under the report spin lock, so it works at the
  DISPATCH_LEVEL VHF calls in at.
- **Mapping.** One motor, so the strongest of the four magnitudes in the
  8-byte output report sets the strength (`VitaPadRumblePercent` in
  `gamepad.c`). That makes the byte order xinputhid uses irrelevant: XInput
  has no trigger motors, so those bytes are 0. Any request above 0 gets at
  least `VitaPadRumbleFloor` percent (default 20) because a small motor does
  not turn at a low duty. The enable bits are recorded but not used.
- **Stopping.** The motor is turned off and rumble ignored when the device
  leaves D0, at release, and from a chord switch until the new virtual
  device exists (a late write from the old device cannot restart it).

## Control interface (1.0.0.18)

For the VitaControl panel (`../ControlPanel`). The driver registers the
device interface in `vitapadctl.h` (SYSTEM and Administrators only, set by
the INF) with five IOCTLs: get state, set the stick lights, set config
(mode, deadzones, flags), calibrate, and wait for an event. Not run on the
Vita.

- **Stick lights.** The MCU takes them in the same 64-byte SPI request as
  the poll: mode, on/off, level and speed at 0x07-0x0A, 8 RGB slots per
  stick from 0x0B, a sequence byte at 0x3C and a CRC-16/XMODEM of
  0x07-0x3C at 0x3D (big-endian). This is how ROCKNIX's and the
  Vita Android build's (losrock) `spi-mcu-joypad` kernel driver builds it.
  Modes and speeds are the ones the Android settings tested on the
  handheld: 5 solid, 2 breathing, 3 rainbow fade, 4 rainbow spin; speed 0-2
  (fast to slow). The driver refuses other values. A request with every LED field 0, which is
  what earlier versions sent, is exactly the old poll. The lights stay off
  until the panel turns them on; they go off when the device leaves D0.
- **Menu shortcuts** (`padctl.c`, `VitaPadMenuStep`): Menu + R1 panel,
  + L1 keyboard, + X desktop, + Y mouse, delivered as events to waiting
  `IOCTL_VITAPAD_WAIT_EVENT` requests. A button pressed while Menu is held
  is kept from games until released; Menu alone reaches games as a 100 ms
  tap on release. `VITAPAD_FLAG_MENU_PASSTHROUGH` turns this off.
- **Swap A/B and X/Y** applies to what games get; the state the panel reads
  stays physical.
- **Suppress**: while the panel is open, games get a released, centred pad.
  It lapses 1 s after the panel's last state read, so a panel that dies
  does not leave games without input.
- **Calibration**: a centre step (32 frames, saved as `VitaPadCenter`
  without the start-time agreement check) and a range step (per-axis
  extremes, saved as `VitaPadRange` with the centre). Saved deadzones are
  per stick (`VitaPadDeadzone`, left in the low word). A mode change from
  the panel goes through `PadSwitchMode`, so the motor stops as with the
  chord.

`tests/padctl_test.c` checks the LED frame and CRC, the Menu logic, the
swap, and scaling with a saved range and deadzone.

## Diagnostics

Under `HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP0A17\<instance>\Device Parameters`:

| Value | Meaning |
| --- | --- |
| `VitaPadMode` | the mode chosen on this device (0 HID, 1 Xbox): the chord, the kit's script, or the driver after the Xbox device failed 3 times; wins over the default |
| `VitaPadDefaultMode` | the package's default mode, written by the INF on every install |
| `VitaPadModeActive` | the mode of the virtual device created last |
| `VitaPadModeSwitches` | chord switches so far |
| `VitaPadVhfCreate`, `VitaPadVhfStart` | NTSTATUS of the last `VhfCreate` / `VhfStart` |
| `VitaPadXboxCreate` | NTSTATUS when an Xbox device failed at start and HID was used instead |
| `VitaPadRumble*` | see above |
| `VitaPadRumblePwm` | the motor's PWM at the last start: 0 no ACPI resource (older firmware), 1 ready, 2 mapping failed, 3 not PWM v4 channel 7, 4 the firmware did not start it |
| `VitaPadRumblePwmVersion`, `VitaPadRumblePeriod` | the channel's VERSION and PERIOD registers (period 1200 = 50 us) |
| `VitaPadRumbleDuty` | the duty last written, out of `VitaPadRumblePeriod` |
| `VitaPadRumbleFloor` | optional, set by hand: least duty in percent for a request above 0 (default 20); read at start and at each mode switch |
| `VitaPadSpi*`, `VitaPadGpio*`, `VitaPadCenter*` | as before (see `../README.md`) |
| `VitaPadControlInterface` | NTSTATUS of registering the panel's interface (1.0.0.18) |
| `VitaPadLeds`, `VitaPadFlags`, `VitaPadDeadzone`, `VitaPadRange` | settings saved by the panel (1.0.0.18) |

`Show-VitaPadStatus.cmd` in the kit prints these, the devices under the
gamepad with their INF and upper filters, and recent bugchecks.

## Build and test

From the repository root:

```sh
msbuild drivers/input/vitapad/vitapad.vcxproj /p:Configuration=Release /p:Platform=ARM64   # EWDK prompt
drivers/input/vitapad/XInputTest/build.sh          # VitaXInputTest, ARM64 and x64 (Linux, clang)
G=drivers/input/vitapad
cc -std=c11 -Wall -Wextra -I$G $G/tests/gamepad_test.c $G/gamepad.c -o /tmp/gamepad_test && /tmp/gamepad_test
cc -std=c11 -Wall -Wextra -I$G $G/tests/padctl_test.c $G/padctl.c $G/gamepad.c -o /tmp/padctl_test && /tmp/padctl_test
```

The RG Vita Pro packages were built with MSVC under Wine and test-signed.

`tests/gamepad_test.c` checks the Xbox report, the chord timing and the
rumble parser, and that HID mode still sends the 1.0.0.14 bytes (the HID
report was also compared with 1.0.0.14 for all 2^17 button combinations
when the code was split). `XInputTest/VitaXInputTest.c` is the XInput
reader used by the kit: no C runtime, built with clang and lld-link; it was
run under Wine against a simulated XInput pad only.

## Not done

- Runs on the Vita since November 30, 2026 (1.0.0.18): buttons, sticks,
  XInput and rumble work (rumble needs the firmware with the motor GPIO).
- The VitaControl test sheet has not been run in full.
- Face buttons follow the labels. If the Vita's labels sit in Nintendo
  positions, a positional option (A where the Xbox A is) would be a small
  addition.
- HOME and PLAY come from the SARADC driver, not this one, so they cannot
  be the Guide button here.

## Display-off gating (`DisplayGate`, off by default)

Modern Standby keeps this device in D0, so it would go on reading the buttons and sticks every 10 ms with
the screen off. With the DWORD `DisplayGate` = 1 in
`HKLM\SYSTEM\CurrentControlSet\Services\vitapad\Parameters` (read when the
device starts; restart the device or Windows after changing it) the
driver follows `GUID_CONSOLE_DISPLAY_STATE`:

- Display off: every control released and the sticks centred, the
  motor stopped, the 10 ms GPIO/SPI poll stopped. The stick LEDs are left
  as they are.
- Display on: a fresh SPI frame, nothing held over (as at a start), then
  the poll.

0 or no value: no registration, the driver works as before. Trace in the
device's `Device Parameters` key (`ACPI\RKCP0A17`): `VitaPadDisplayGate` (0 off by
setting, 1 registered, else the failing NTSTATUS), `VitaPadDisplayOffs` and
`VitaPadDisplayOns` (times gated and restored; equal with the screen on),
`VitaPadDisplayState` (0 off, 1 on). The shared code is
`../../include/VitaDisplayGate.h`.
