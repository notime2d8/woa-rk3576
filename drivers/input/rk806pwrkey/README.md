# rk806pwrkey: the RK806 power key as the Windows power button

KMDF driver for `ACPI\RKCP806B` (`\_SB.I2C1.PWRK`), which edk2-rk3576
publishes only with the setup option **Power button (RK806)** on
(`Silicon/Rockchip/RK3576/AcpiTables/PwrKey.asl`). Not run on hardware yet;
see the test plan below.

On the CM5-IO (SW4) and the ROCK 4D (SW1) the power button goes to the
PMIC's `PWRON` pin, not to the SoC. The TaishanPi 3M has no key on `PWRON`
(its buttons are RECOVERY and RESET), so the firmware does not offer this
device there; its Recovery key is the power button instead, through
[rk3xsaradc](../../adc/rk3xsaradc). The PMIC (RK806, I2C1 address 0x23)
reports a press and a release as `PWRON_FALL` and `PWRON_RISE` in `INT_STS0`
(0x77, bits 0 and 1) and holds its `INT` line, GPIO0_A6, low until the status
is written back (mainline Linux `rk808.h`, `rk8xx-core.c`,
`rk805-pwrkey.c`). The driver:

- at start sets the PMIC interrupt active low (`GPIO_INT_CONFIG` bit 1 = 0),
  masks everything but the two key events (`INT_MSK0` = 0xFC,
  `INT_MSK1` = 0xFF) and clears what is pending (the firmware does the same at
  ExitBootServices);
- on each interrupt (GpioClx through rk3xgpio, a passive-level ISR) reads
  `INT_STS0`/`INT_STS1` over SPB (rk3xi2c) and writes back what was set, which
  releases the line;
- reports a press as HID Generic Desktop / System Control / **System Power
  Down** through vhf.sys, its lower filter. Windows treats that usage as the
  power button: what a press does is set in Control Panel, Power Options,
  "Choose what the power buttons do" (or `powercfg /setacvalueindex scheme_current
  sub_buttons pbuttonaction 3` for shut down).

Since 1.0.0.12 a short press is reported when the key comes up again, and a
key still down after `LongPressMs` (Device Parameters, default 2000, 0 = off
and the press is reported when the key goes down, as before) is reported once
as **System Sleep**, the Windows sleep button. With that button's action set
to shut down (`powercfg /setacvalueindex scheme_current sub_buttons
sbuttonaction 3`, and `/setdcvalueindex`) a 2 s hold is a clean shutdown.
`DisplayOffTap` chooses what a short press sends while the display is off
(0 System Power Down, 1 System Wake Up, 2 `PoSetSystemState`). The driver
writes its counters to Device Parameters (`ShortPresses`, `LongPresses`,
`LastHoldMs`, `PwronKeyReg` and others).

**1.0.0.14, hold to shut down.** Windows ignores the sleep button while it
has no sleep state (`powercfg /a` on the Vita Pro lists none), so the 1.0.0.12
route did nothing. A confirmed hold now completes `IOCTL_PK_WAIT_HOLD`, which
the **VitaPowerKeyHold** service (`vitapwrhold.exe`, installed and started by
this INF, LocalSystem, auto start) keeps pending on the device interface
`{55f31a9c-be93-4c72-a650-ccbcb9102299}` (`pwrkeyhold.h`; SYSTEM and
Administrators only). The service then calls `InitiateShutdownW` (power off,
"Other (Planned)", comment "Power key held"), so the "Shutting down" screen and
a User32 1074 event follow; it works at the lock screen and signed out. It
waits on the I/O and on Plug and Play notifications, no polling, and closes
its handle on a query-remove so driver updates are not blocked. With the
service not running a hold is still System Sleep. A hold needs the key read
down twice with no key edge pending and `PWRON_KEY` reading back its start
value; a down edge inside a press (its release was lost) starts the press
over, so a short press can never inherit an earlier press's time. The
decisions are in `gesture.h`; `tests/test_gesture.c` runs them on a PC.
New counters: `HoldsToService`, `HoldsToSleepButton`, `HoldChecksFailed`.
Remove: stop and `sc delete VitaPowerKeyHold`, then `pnputil /delete-driver
oemNN.inf /uninstall`.

**1.0.0.15, the key's level decides.** On the Vita Pro 1.0.0.14 ended every
press, even a 5 s hold, as a tap about 0.1 s in (December 2, device
log): `INT_STS0` showed `PWRON_RISE` while the
key was still down, and 1.0.0.14 took that edge on its word. The firmware's
charge screen, which polls the same PMIC every 20 ms, saw one `PWRON_FALL`
and `SYS_STS` bit 7 low for a whole hold, so the key and the PMIC's level are
sound. Now every key interrupt also reads `SYS_STS` (the key's level) and
`PWRON_KEY` (bus check, must read 0x16); a release edge with the key reading
down is a glitch (`GlitchRises`) and is ignored, and the down edge that pairs
with it does not start the press over if the key was read down at least every
75 ms in between. While a press is younger than `LongPressMs` the timer reads
the level every 30 ms: two "up" reads end the press as a tap
(`LevelReleases`), one restarts the hold clock (`ClockRestarts`). The ISR
acknowledges only `PWRON_FALL`/`PWRON_RISE` (as Linux regmap-irq and the
charge screen do; 1.0.0.14 wrote back every bit it read, `PWRON`, `PWRON_LP`
and `INT_STS1` included). Diagnostics: a ring of the last 32 events in
Device Parameters (`EventLog`, 24-byte `PK_EVENT` records, `EventCount`; the
previous driver start's in `EventLogPrevious`), decoded by
`Dump-PowerKeyLog.ps1`. Tap safety unchanged: a hold still needs the check at
`LongPressMs` (key down twice, no edge pending, `PWRON_KEY` sane); anything
unreadable is a tap. Host tests: tables, the device's edge pattern
(`tests/test_gesture.c`, and `tests/test_pk14_pattern.c` showing 1.0.0.14
turning it into ~0.1 s taps), and a simulation with glitch edges, lost edges,
failed reads, a zero-reading bus and Windows timer jitter.

Holding the button on still powers the board off in the PMIC itself
(`PWRON_KEY` bits 5:4: 00 6 s, 01 8 s, 10 10 s, 11 12 s; bit 6: 0 off, 1
restart). The Vita Pro reads 0x16: 8 s, power off. The driver has no part in
that.

Why a driver and not an ACPI-only button (a GED that notifies a PNP0C0C
device): acknowledging the interrupt needs I2C, which AML can only do through
a GenericSerialBus operation region that nothing on these boards has used,
and a level interrupt nobody acknowledges keeps the line low. See
`PwrKey.asl`.

If the PMIC does not answer at start, the device fails with code 10 rather
than leave an interrupt line that nobody can clear. If it stops answering
later, the ISR backs off 100 ms per interrupt instead of spinning a CPU.

## Install

Needs rk3xi2c and rk3xgpio. With the CI's test-signed package (the WinPE
workflow signs it): `pnputil /add-driver rk806pwrkey.inf` (stage only), then
restart.

## Test plan (board)

1. Firmware: setup, ACPI page, **Power button (RK806)** on, ACPI mode. The
   serial log says "power button on: GPIO0_A6 GPIO in, pull-up, level 1" and
   "installing the PwrKey SSDT".
2. Windows: Device Manager shows "Rockchip RK806 power key" with a
   "HID-compliant system controller" under it.
3. Power Options: set the power button to **Shut down**; a short press shuts
   Windows down (and the board powers off, Rk806I2cPowerOffDxe). Set it to
   **Do nothing**: a press does nothing and nothing else breaks.
4. A short tap and a 2 s press both work; a long press (about 6 s) still cuts
   the power at once, as before.
5. Debug output (DbgView or KD): "power key pressed (n)" per press, no
   repeated "cannot read or clear INT_STS0".
