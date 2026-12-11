# RTL8852BS Bluetooth firmware: where it comes from

| File | Bytes | SHA-256 |
| --- | --- | --- |
| `rtl8852bs_fw.bin` | 62532 | `295488bd7d494e656d4c7941ddd45abde60363f31f90015f411e6cfa409dec74` |
| `rtl8852bs_config.bin` | 33 | `efa8915db59c5bc30aaa23e1f264656bbf425fcaf091db0954c27752a1d8f7a0` |
| `LICENCE.rtlwifi_firmware.txt` | 2115 | `a61351665b4f264f6c631364f85b907d8f8f41f8b369533ef4021765f9f3b62e` |

## Source

- **linux-firmware does not have these files.** Its `WHENCE` (fetched
  2026-11-28) lists `rtl8852au`, `rtl8852bu`, `rtl8852btu` and
  `rtl8852cu`, which are all USB parts. It has no `rtl8852bs`. The file
  names Linux `btrtl.c` asks for are `rtl_bt/rtl8852bs_fw.bin` and
  `rtl_bt/rtl8852bs_config.bin`. Its 8852B UART row is
  `IC_INFO(RTL_ROM_LMP_8852A, 0xb, 0xb, HCI_UART)`, with `config_needed`
  set.
- **The copy used here is from Armbian's firmware repository.** The patch
  is `armbian/firmware` `rtl_bt/rtl8852bs_fw.bin` at commit
  `46c7dd05853051a0ad6b6703fbbf788791acc8c2` ("BananaPi BPI-F3: Bluetooth
  firmware", 2024-12-29). The config is `rtl_bt/rtl8852bs_config.bin` at
  commit `7f2e18ecac75d50acb843395ad07a0f2b9a12a50` (2024-06-26). Both
  were downloaded at those commits, and their hashes match the table
  above.
- **The Vita Pro's own Linux kernel uses the same files.** They are
  byte-identical to `firmware/rtl8852bs_fw` and `firmware/rtl8852bs_config`
  of the Vita Pro's Android 6.1.172 kernel tree. That tree builds
  them in with `CONFIG_EXTRA_FIRMWARE`. Its device tree describes the
  radio as "Bluetooth half of the RTL8852BE-VS module: Realtek H5 (3-wire
  UART) via the kernel's hci_h5 + btrtl (firmware rtl8852bs_fw/_config)".

## What is in them (checked by tests/)

- The patch is a "Realtech" (v1) epatch with firmware version
  `0xdec834cf` and project ID 20, which btrtl maps to the 8852B. It holds
  two patches: chip ID 1 (ROM version 0), 15917 bytes at offset 48, and
  chip ID 2 (ROM version 1), 46397 bytes at offset 16064. Including the
  config, the download is 15950 or 46430 bytes.
- The config has magic `0x8723AB55` and three entries. The UART entry, at
  offset `0x000C`, holds baud word `0x04928002` (1500000 baud) and flow
  control bit 2 of byte 12, which is set. Two more entries sit at
  `0x008D` and `0x008F`.

## Licence

linux-firmware ships every `rtl_bt/*` file under
`LICENSES/LICENCE.rtlwifi_firmware.txt`, copied here unchanged from
linux-firmware `main` (`66a9a755`). Armbian gives no separate licence for
these two files. They are Realtek's, so this package redistributes them
under that licence, unmodified, with the licence text alongside.

That licence allows unmodified binary redistribution and forbids reverse
engineering. Its patent grant covers only use with an operating system
under an OSI-approved open-source licence, which Windows is not. Check
this before shipping the package beyond private testing.
