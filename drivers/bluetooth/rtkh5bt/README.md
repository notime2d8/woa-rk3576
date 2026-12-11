# RG Vita Pro Bluetooth for Windows: RTL8852BS over UART6 (H5)

This is a test-signed Windows 11 ARM64 driver, `rtkh5bt.sys`, for the
Bluetooth half of the Anbernic RG Vita Pro's RTL8852BE-VS module. The
Bluetooth core is a Realtek RTL8852BS on RK3576 UART6, using the
Three-wire UART (H5) protocol. The driver runs the UART, speaks H5,
downloads Realtek's patch and config, and hands the HCI link to Windows'
in-box Bluetooth stack (BthMini).

**Not yet run on the handheld.** Everything here was built and tested on
Linux. [STATUS.md](STATUS.md) lists what was verified there and what only
the handheld can show.

## The radio

| Evidence | What it says |
| --- | --- |
| Vendor (Android) device tree `rk3576-anbernic-rg-vita-pro.dts` | `wireless-bluetooth`: `bt_port = "/dev/ttyS6"`, `BT,reset_gpio` GPIO2 PB6, `BT,wake_gpio` GPIO2 PB5, `BT,wake_host_irq` GPIO2 PC1; `&uart6` with the uart6m1 pins and CTS. Wi-Fi is the `ap6275p` placeholder, really the PCIe RTL8852BE. |
| The handheld's Android 6.1.172 kernel source | `CONFIG_EXTRA_FIRMWARE` builds in `rtl8852bs_fw` and `rtl8852bs_config`. `CONFIG_BT_HCIUART_3WIRE` and `CONFIG_BT_HCIUART_RTL` are on. The device tree calls the radio "Bluetooth half of the RTL8852BE-VS module: Realtek H5 (3-wire UART) via the kernel's hci_h5 + btrtl". |
| Mainline `rk3576-anbernic-rg-vita-pro.dts` | `compatible = "realtek,rtl8822cs-bt"` is the generic Realtek H5 binding that `hci_h5` matches. It names PB5 as enable and PB6 as device-wake, swapped relative to the vendor tree. The driver drives both lines together, so either reading works. |
| The firmware itself | It is a v1 epatch with project ID 20, which Linux `btrtl` maps to the 8852B. It holds patches for ROM version 0 and ROM version 1. |
| Linux `btrtl.c` | `IC_INFO(RTL_ROM_LMP_8852A, 0xb, 0xb, HCI_UART)` is "8852B with UART interface". It loads `rtl_bt/rtl8852bs_fw.bin` and `rtl8852bs_config.bin`, and the config is mandatory. |

The Read Local Version answer the driver therefore expects at power-on:
HCI version 0x0B, HCI revision 0x000B, LMP subversion 0x8852,
manufacturer 93 (Realtek). It has not been seen on hardware yet: no log
of `VitaBluetoothProbe.efi` was ever captured (there is none in
`out/VitaPro/` or the card backups). The driver records the values in the
registry, and test T1 reads them.

The firmware is not in linux-firmware. The copy used here is from
Armbian's firmware repository, pinned by commit. It is byte-identical to
the one the Vita Pro's own Linux kernel builds in. Source, hashes and
licence are in [firmware/PROVENANCE.md](firmware/PROVENANCE.md).

## How it works

```
ACPI\RKCP8852  (\_SB.BTH0)   rtkh5bt.sys  this driver, class System
  RTKH5BT\UART_H5            BthMini.sys  in-box bth.inf, compatible ID MS_BTHX_BTHMINI
    BTHENUM\...              the Windows Bluetooth stack and profiles
```

- **Transport choice.** Windows ships no H5 transport. Its UART model,
  the SerialHCIBus sample over a SerCx2 controller, carries H4. The
  RK3576's DesignWare UART also has no tested SerCx2 driver (woa-rk3576
  `rk3xuart` is CI-only and refuses flow control). So the driver is
  self-contained, built like woa-rk3576's `bcm4345bt`. That driver is
  board-tested with pairing and file transfer on the same RK3576 UART6 IP
  of the TaishanPi 3M. It runs the UART and gives BthMini a BthX child.
  Its UART, GPIO, child PDO and BthX code are reused here. The H4 framing
  and Broadcom bring-up are replaced.
- **H5** ([h5.c](h5.c)) is ported from Linux
  `hci_h5.c`. It does SLIP framing, the header checksum, the CRC
  (checked on receive), reliable packets with a window of 4, ACKs and
  250 ms retransmission, SYNC/CONFIG link establishment, peer-reset
  detection and sleep/wake messages. It deliberately differs from Linux
  in one place: a CONFIG received while already active gets no extra
  CONFIG back, which matches Realtek's own `rtk_hciattach`.
- **Bring-up** ([rtkboot.c](rtkboot.c),
  [rtlfw.c](rtlfw.c)) follows Linux `h5_btrtl_open`,
  `h5_btrtl_setup` and `btrtl`:
  1. Set 115200 8E1 without flow control. Drop BT_REG_ON and BT_WAKE for
     100 ms, then raise them and wait 500 ms.
  2. Establish the H5 link.
  3. Read 0xFC61 chip subversion, Read Local Version, 0xFC6D ROM version
     and the 0xFC61 key ID.
  4. Pick the patch for the ROM version and append the config.
  5. Send 0xFC17 with the config's baud word (1500000) and switch the host
     UART to that speed with RTS/CTS on.
  6. Download the patch and config in 252-byte 0xFC20 fragments.
  7. Read Local Version again (now the patch version), then HCI_Reset and
     Read BD_ADDR.

  If the reply to 0xFC17 is lost, the driver tries the new speed anyway
  (Linux would fail here). If the controller stops answering mid-way, it
  power-cycles and comes up on the ROM firmware at 115200.
- **What BthMini is told** is copied from bcm4345bt, which established it
  on the 22621 ARM64 BthMini: ACL 1021 bytes, SCO by HCI bypass with one
  channel, no idle. BthMini refuses to start with anything else. HCI
  bypass sends voice over the module's PCM pins, and no Windows audio
  driver serves them, so **calls and a headset microphone cannot work**.
  A2DP playback, HID, LE and file transfer use ACL.
- **No sleep.** BT_WAKE stays high while Windows runs. HOST_WAKE (GPIO2
  PC1) is not used.

## Files

| File | What |
| --- | --- |
| `rtkh5bt.inf`, `*.c`, `*.h` | The driver (GPL-2.0, [LICENSE](LICENSE)) |
| `firmware/PROVENANCE.md` | Where the Realtek patch and config come from, with hashes |
| `firmware/fetch.sh` | Downloads them at the pinned commits and checks the hashes |
| `tests/` | Host tests (H5, firmware parsing, bring-up against a simulated controller) |
| `tools/Get-VitaBluetooth.ps1` | Read-only report of what the driver recorded |
| `STATUS.md` | What was verified and how |

The Realtek firmware files are not in this repository (their licence
covers OSI-licensed systems only); `firmware/fetch.sh` puts them in
`firmware/` for the build and the tests.

The driver binds `ACPI\RKCP8852`, the `\_SB.BTH0` device of the RG Vita
Pro firmware ([notime2d8/edk2-rk3576](https://github.com/notime2d8/edk2-rk3576/tree/rg-vita-pro),
`Platform/Anbernic/VitaPro/AcpiTables/Bluetooth.asl`): UART6's registers
and interrupt, and BT_REG_ON/BT_WAKE on `\_SB.GPI2`. The firmware also
sets the UART6 M1 pinmux and the 24 MHz UART clock.

## Install

Prerequisites on the handheld:

1. **Firmware with `\_SB.BTH0`**: the RG Vita Pro firmware above. Before
   installing the driver, check that the device exists in an elevated PowerShell:

   ```powershell
   Get-PnpDevice -InstanceId 'ACPI\RKCP8852*'
   ```

   It should show as an unknown device with problem code 28 (no driver).
2. **rk3xgpio** (`ACPI\RKCP3002`), the GPIO driver the gamepad and other
   Vita Pro drivers already use. Without it the driver cannot switch the
   radio on.
3. **Test signing** on, and the test certificate trusted in Root and
   TrustedPublisher. Both are already true if other Vita Pro test
   packages are installed. Otherwise:

   ```bat
   bcdedit /set testsigning on
   certutil -addstore Root RG-Vita-Pro-test-signer.cer
   certutil -addstore TrustedPublisher RG-Vita-Pro-test-signer.cer
   ```

### Online, on the running handheld (pnputil)

From an elevated prompt in the unpacked `rtkh5bt` folder:

```bat
pnputil /add-driver rtkh5bt.inf
shutdown /r /t 0
```

Stage the package without `/install`, then restart, as bcm4345bt
advises: stopping its driver on a running system once ended in
DPC_WATCHDOG_VIOLATION. On the first boot, Windows installs rtkh5bt on
`ACPI\RKCP8852`, then BthMini on its child.

### Offline, from WinPE (DISM)

With the Windows partition at `W:\` and the package at `X:\rtkh5bt`, as
the card's other `Vita*.cmd` scripts do:

```bat
dism /English /Image:W:\ /Add-Driver /Driver:X:\rtkh5bt\rtkh5bt.inf /ForceUnsigned /LogPath:X:\VitaBluetooth-DISM.log
```

`/ForceUnsigned` only lets DISM inject a package that is not
WHQL-signed. The image still needs test signing on and the certificate
trusted, as in prerequisite 3, for the driver to load.

### Firmware placement

The INF copies the patch and config to
`C:\Windows\System32\drivers\rtl_bt\rtl8852bs_fw.bin` and
`rtl8852bs_config.bin`. The driver reads them from the NT paths in the
`FirmwarePath` and `ConfigPath` registry values, which the INF sets. To try
other files, change those values under the device key below and restart.
The driver checks the files before sending anything: the project ID must
be 8852B, there must be a patch for the controller's ROM version, and the
config must have a UART entry. If any check fails it stays on the ROM
firmware.

## Test procedure and pass criteria

Run the report after each test and keep the output:

```powershell
powershell -ExecutionPolicy Bypass -File .\Get-VitaBluetooth.ps1 -Out C:\vita-bt-T1.txt
```

The values live under
`HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP8852\0\Device Parameters`.
The driver also logs each step with `DbgPrintEx` (component IHVDRIVER,
prefix `rtkh5bt:`).

| # | Test | Pass |
| --- | --- | --- |
| T0 | (Optional, before Windows) Run `VitaBluetoothProbe.efi` from the UEFI shell. | It prints HCI revision 0x000B, LMP subversion 0x8852, manufacturer 0x005D. This identifies the radio before anything else is involved. |
| T1 | The radio enumerates: boot with the driver installed, then run the report. | `ACPI\RKCP8852\0` and `RTKH5BT\UART_H5\0` are OK. `H5SyncMs` is under 3000. `ChipName` is `rtl8852bs`. ROM HCI rev/LMP subversion are `0x000B`/`0x8852`. `BootResult` is 0, `FirmwareLoaded` is 1, `Baud` is 1500000, `FlowControl` is 1. `PatchedVersion` differs from the ROM value. A Bluetooth radio appears under the Bluetooth class, and **Settings > Bluetooth & devices** shows the Bluetooth switch. |
| T2 | Radio health: leave the device idle for 5 minutes, then run the report again. | `UartParityErrors`, `H5RxBadHeader`, `H5RxBadCrc` and `H5PeerResetsAfterReady` stay 0 or nearly so. `H5Retransmits` grows slowly or not at all. `BthXReadHciCount` and `BthXWriteHciCount` grow. |
| T3 | Discovery: in Settings, **Add device > Bluetooth** with a phone set discoverable. | The phone shows up within 30 s. The phone also sees the Vita Pro under its Windows device name. |
| T4 | Pairing: pair with the phone, confirming the PIN on both. | Pairing completes and the phone shows as Paired/Connected. Reboot the handheld: it is still paired and reconnects. |
| T5 | File transfer: run `fsquirt`, choose **Send files**, and send a ~5 MB file to the phone; then **Receive files** for one from the phone. | Both transfers complete. The checksums match on both sides. |
| T6 | Audio: pair Bluetooth headphones or a speaker (A2DP) and play music for 10 minutes. | Clean audio with no dropouts longer than a moment. The report afterwards shows no `HciAclDropped` growth and few retransmits. Calls and the headset microphone are expected to fail (SCO, see above). |
| T7 | Input or LE: pair a Bluetooth controller, mouse or keyboard. | It works in Windows (joy.cpl or the cursor). |
| T8 | Radio switch: turn Bluetooth off and on in Settings three times. | The radio comes back each time, and paired devices reconnect. |
| T9 | Stability: run T6 alongside the usual load test that triggers the 0x1A bugcheck. | No new bugcheck naming `rtkh5bt.sys`. If one occurs, keep `C:\Windows\MEMORY.DMP` or the minidump. |

**Reading a failure.** Look at the earliest value that is wrong:

- No `Device Parameters` key: the firmware has no BTH0, or the driver
  never loaded (check test signing).
- `LastStep` "PrepareHardware: GPIO open failed": rk3xgpio is missing.
- `H5SyncMs` = 0xFFFFFFFF: no H5 answer at 115200 8E1. With
  `UartRxBytes` 0, nothing came back at all: check power, BT_REG_ON, the
  pinmux and clock (is it the RG Vita Pro firmware?), and run T0. With bytes
  but `UartParityErrors` high, the line format is wrong.
- `BootResult` 1: the radio runs on ROM firmware; `BootReasonText` says
  why. A missing file means the INF did not copy it. "patch file does
  not fit this controller" with `FwError` -7 means the ROM version has
  no patch in this file.
- `BootResult` 2 and `BootFailedOpcode` 0xFC20: the download broke. Check
  whether `Baud` reached 1500000 and whether `UartLineErrors` grew; then
  try `H5TxCrc` = 1, below.
- Everything up to `ChildCreated` 1 is fine but no radio appears in
  Settings: look at the `BthX*` counters. BthMini rejecting the
  capabilities shows as code 10 on `RTKH5BT\UART_H5`.

Diagnostic settings (REG_DWORD in the same key; restart after changing):
`SkipFirmware` = 1 stays on the ROM firmware at 115200. `H5TxCrc` = 1
adds CRCs to our frames when the controller asks for them. `H5Window` =
1..4 sets the H5 window size.

## Rollback

- **Driver.** Run `pnputil /enum-drivers`, find the published name of
  `rtkh5bt.inf` (`oemNN.inf`), then:

  ```bat
  pnputil /delete-driver oemNN.inf /uninstall /force
  ```

  Restart afterwards. Offline, use
  `dism /Image:W:\ /Get-Drivers | findstr /i rtkh5bt`, then
  `dism /Image:W:\ /Remove-Driver /Driver:oemNN.inf`.
- **Firmware files.** Delete `C:\Windows\System32\drivers\rtl_bt\` if it
  is left behind.
- **ACPI.** Firmware without `BTH0` has no `ACPI\RKCP8852`, so the
  driver never loads. To stop Bluetooth without uninstalling, disable the
  device: `pnputil /disable-device "ACPI\RKCP8852\0"`.
- If Windows no longer boots after installing, boot WinPE and remove the
  driver with DISM as above. Alternatively, use firmware without
  `BTH0`: with no `ACPI\RKCP8852` device, the driver does not load.

## Build and test from source

```bash
firmware/fetch.sh
tests/run_tests.sh
```

`tests/run_tests.sh` runs the host tests (clang with ASan/UBSan, no
hardware); [tests/](tests/) has the details. The driver builds with
MSVC ARM64 and WDK 10.0.26100: KMDF 1.31, the eight `.c` files with
`/kernel /W4 /WX /guard:cf`, linked as a KMDF driver. Inf2Cat
(`/os:10_NI_ARM64`) and a test signature finish the package, as for the
other drivers in this repository.

## Sources and references

- woa-rk3576 `drivers/bluetooth/bcm4345bt` (GPL-2.0-only), the base of
  `uart.c`, `btgpio.c`, `pdo.c`, `driver.c` and the BthX half of
  `hci.c`: <https://github.com/gahingwoo/woa-rk3576>. Its
  `drivers/serial/rk3xuart` (SerCx2, CI-only) was weighed and not used.
- Linux `drivers/bluetooth/hci_h5.c`, `btrtl.c` and `hci_serdev.c`
  (GPL-2.0-or-later, Linux 7.4-rc):
  the H5 link layer, the Realtek bring-up and the firmware formats.
- rtw89-win (<https://github.com/Meari-Prototype/rtw89-win>): its
  Bluetooth driver binds the USB radio `USB\VID_13D3&PID_3572`. The
  Realtek download here follows btrtl, which uses the same 0xFC20
  protocol.
- Microsoft's Bluetooth extensible transport (`bthxddi.h`, WDK
  10.0.26100) and the 22631.5909 ARM64 `bth.inf` and `BthMini.SYS`
  from the Vita Pro's `install-pro.wim`.
- Realtek `rtk_hciattach` behaviour for answering CONFIG (cited in
  `h5.c`).

## Licence

The driver is GPL-2.0-only ([LICENSE](LICENSE)), as its base bcm4345bt
is. The Linux code it ports is GPL-2.0-or-later. The firmware is
Realtek's, under [firmware/LICENCE.rtlwifi_firmware.txt](firmware/LICENCE.rtlwifi_firmware.txt)
(see PROVENANCE.md for the patent-grant caveat).
