# Status: RG Vita Pro Bluetooth (rtkh5bt 0.1.0.1)

Nothing here has run on the handheld. Every result below comes from
this Linux host.

## Verified on Linux

| What | How | Result |
| --- | --- | --- |
| Radio identity | Vendor DTS, the Vita Pro 6.1.172 kernel config and DTS, Linux btrtl's UART table, the firmware's project ID | RTL8852BS, the 8852B UART core of the RTL8852BE-VS module. H5 on UART6 M1. BT_REG_ON is GPIO2 PB6, BT_WAKE GPIO2 PB5, HOST_WAKE GPIO2 PC1 (vendor DTS; mainline swaps PB5 and PB6). |
| Firmware match | `rtlfw.c` and an independent Python parser (`tests/h5ref.py`) | Project ID 20 (8852B), two patches (ROM version 0 and 1), config UART entry 0x04928002 = 1500000 baud with flow control. Byte-identical to the vendor kernel's built-in copy and to Armbian `rtl_bt/rtl8852bs_*.bin` at pinned commits. Not in linux-firmware. |
| H5 framing and CRC | `tests/test_rtkh5bt.c` against `tests/captures/` streams from the independent Python encoder | The CRC-16/MCRF4XX check value matches. All 8 reference frames encode byte for byte, including the well-known SYNC `c0 00 2f 00 d0 01 7e c0` and escapes in the header and payload. A 226-byte controller stream decodes to exactly the 5 expected packets under 200 random chunkings. It contains junk, a doubled delimiter, a duplicate, a bad CRC and a bad header. |
| H5 reliability | Same | The window of 4 is enforced. ACKs cull exactly the acknowledged packets. An out-of-window ACK is ignored. A retransmission keeps its sequence numbers. A pure ACK is owed after a reliable frame. A peer reset is detected. Sleep and wake-up messages work. Oversize frames are dropped. |
| Bring-up sequence | Driver's H5 + `rtkboot.c` against a simulated RTL8852BS (another `H5_LINK` acting as controller, over a wire that garbles bytes sent at the wrong baud) | A clean boot downloads exactly the expected 46430 bytes (ROM 1) or 15950 bytes (ROM 0): 185 fragments with correct index wrap. Both sides end at 1500000 baud with flow control, then HCI_Reset and BD_ADDR. All 30 seeds succeed with 3% frame loss both ways, without CRC, as on Linux. Two of those recover from a lost 0xFC17 reply, a case Linux fails. All 30 seeds succeed with 1e-4 byte corruption and loss both ways, with CRC. Missing patch, missing config, a key ID, an unknown chip, a refused fragment and a ROM version without a patch each end in the documented state. 25231 checks, 0 failures, under ASan and UBSan. |
| Kernel build | MSVC 14.44 ARM64 under Wine, WDK 10.0.26100, KMDF 1.31 | 8 files compile with `/W4 /WX` (only the WDK headers' C5103/C4324 off) and link with `/guard:cf`. The PE is ARM64 with CFG. |
| Imports | `llvm-readobj` against the 22631.5909 ARM64 `ntoskrnl.exe`, `hal.dll` and `WdfLdr.sys` from `install-pro.wim` | 25 of 25 imports exported. |
| BthMini binding | `bth.inf` from the same image | `%BthMini.DeviceDesc% = BthMini, MS_BTHX_BTHMINI` is present on 22631 ARM64. |
| Package | Inf2Cat `/os:10_NI_ARM64` signability, Python catalog writer, osslsigncode | Inf2Cat reports no errors and no warnings. The catalog covers the INF, the SYS and both firmware files. Catalog, SYS and SYS-in-catalog verify against the test signer. |
| ACPI and firmware patch | `git apply` to copies of the current files; `iasl` on `Bluetooth.asl` with disassembly; clang `-fsyntax-only` on the patched `RockchipPlatformLib.c` with the EDK2 headers | Applies cleanly. The ASL compiles with 0 errors and 0 warnings, and the disassembly shows Memory32Fixed 0x2AD90000/0x100, interrupt 114 (0x72), and GpioIo pins 14 (PB6) and 13 (PB5) on `\_SB.GPI2`. The C passes the syntax check. A full `scripts/build.sh vitapro` of a private copy of the tree with the patch applied built `BL33_AP_UEFI.Fv` in 3 min 37 s. The built DSDT, disassembled, contains `\_SB.BTH0` / `RKCP8852`. Its only ASL warnings are pre-existing ones (PCI0, PCI1, CRUS). No SD image was packaged or flashed. |
| PowerShell report | PowerShell 7 parser | `Get-VitaBluetooth.ps1` parses with no errors. It was not run against a real registry. |

## Needs the handheld

1. **T0/T1 identification.** Read Local Version should give HCI revision
   0x000B, LMP subversion 0x8852, manufacturer 93. No hardware log of
   this exists yet.
2. **H5 link establishment at 115200 8E1** with the real controller.
   Watch for: the UART clock and pinmux from the patched firmware, the
   BT_REG_ON/BT_WAKE timing, and whether the controller sends CRCs.
3. **The 0xFC17 speed switch** to 1500000 and the DesignWare UART's
   automatic RTS/CTS on these pins.
4. **The download**: ROM version, the patch chosen, 185 fragments, and
   the patched version afterwards.
5. **BthMini start** on 22631 with these capabilities (taken from
   bcm4345bt, which was tested on 22621).
6. **Discovery, pairing, file transfer (OBEX via fsquirt), A2DP audio,
   HID/LE, the radio switch, reboot persistence.**
7. **Stability** under load, given the open 0x1A bugcheck.
8. **BD_ADDR**: whether the module answers with a real address. The
   driver records `BdAddrFromChip` and does not write one.

## Known gaps and risks

- **No voice.** BthMini insists on SCO by HCI bypass, so calls and
  headset microphones will not work.
- **No low power.** The radio stays awake while Windows runs, and
  HOST_WAKE is not used. Every 50 ms a timer runs while the device is
  started.
- **A controller reset after bring-up** (`H5PeerResetsAfterReady` > 0)
  re-establishes the H5 link but not the patch. Bluetooth then needs a
  restart (disable and enable `ACPI\RKCP8852\0`, or reboot).
- **Microsoft HCI extension.** btrtl sets the MSFT vendor opcode 0xFCF0
  for this chip. Windows learns it from a registry value on the radio's
  devnode, which `bth.inf` owns, so it is not set. Windows works without
  it; advertisement monitoring offload is lost.
- **Firmware licence.** The patent grant in Realtek's licence covers
  OSI-licensed operating systems only. Fine for private testing; check
  before distributing.
- **HID collision risk.** `RKCP8852` is a new ID in the board's `RKCP`
  namespace. No other Vita Pro table uses it today.
- **Mainline DTS wiring.** The repository's
  `devicetree/mainline/rk3576-anbernic-rg-vita-pro.dts` assigns PB5 and
  PB6 the other way round from the vendor tree. That is harmless for
  this driver but worth checking for Linux.
