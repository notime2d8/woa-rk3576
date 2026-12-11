# Windows 11 on the Anbernic RG Vita Pro

Windows 11 23H2 ARM64 drivers and tools for the Anbernic RG Vita Pro
(RK3576) handheld. This is the `rg-vita-pro` branch of a fork of
[gahingwoo/woa-rockchip](https://github.com/gahingwoo/woa-rockchip), whose
`main` (other RK3576 boards, the WinPE installer) it follows.

A working Vita Pro needs four parts:

| Part | Where |
| --- | --- |
| UEFI firmware: ACPI tables, battery, charger, USB-C/PD and DisplayPort Alt Mode, CPU/GPU rails | [notime2d8/edk2-rk3576](https://github.com/notime2d8/edk2-rk3576/tree/rg-vita-pro), branch `rg-vita-pro` |
| Mali-G52 display and graphics driver (panel, HDMI, DisplayPort, Vulkan, OpenGL, Direct3D) | [notime2d8/wddm-mali-g52](https://github.com/notime2d8/wddm-mali-g52/tree/rg-vita-pro), branch `rg-vita-pro` |
| Wi-Fi driver (RTL8852BE): 23H2, 802.11ax, WPA3 | [notime2d8/rtw89-win](https://github.com/notime2d8/rtw89-win/tree/rg-vita-pro), branch `rg-vita-pro` |
| Everything else: input, sound, storage, power, sensors, VitaControl | this branch |

## What works

Status words: **tested** means seen working on an RG Vita Pro; **untested**
means built but not yet confirmed on one.

**Controls**
- Gamepad (`vitapad`): D-pad, both sticks and 13 buttons as labelled on the
  case, as an Xbox (XInput) controller by default; rumble; stick LEDs, dead
  zone and stick calibration. Tested.
- HOME opens VitaControl (also Menu + R1); PLAY is Play/Pause
  (`rk3xsaradc`). Tested.
- Power key (`rk806pwrkey`): a tap blanks the screen and sleeps, a 2 s hold
  shuts Windows down cleanly. Tested.
- Touchscreen (`vitarmi`, Synaptics RMI4): taps and drags on the built-in
  panel. Tested; not on boots that start on HDMI.

**Screen and graphics** (display driver in wddm-mali-g52)
- Built-in panel at 60 Hz with brightness control; auto-rotate from the
  motion sensors (`vitaacc`). Tested.
- HDMI up to 4K at 60 Hz (YCbCr 4:2:0) and USB-C DisplayPort Alt Mode,
  plugged in before or after start. Tested.
- Vulkan, OpenGL and Direct3D through Mesa on the Mali-G52; PS2, PSX and DS
  emulators and Unigine Heaven run.
- Hardware video decoding (`vdpu383`): 4K HEVC including 10-bit in VLC.
  Tested.

**Sound**
- Speakers through the AW87391 amplifiers, headphones with jack switching,
  volume (`es8323`, `csaudiork3x`). Tested.
- HDMI and DisplayPort sound: built, not confirmed yet. Headset microphone
  ALC: untested.

**Storage**
- Both microSD slots at UHS-I SDR104 (1.8 V switched through the RK806
  PMIC); Windows boots from the first card, the second slot hot-swaps
  (`dwcmshc`). Tested. A request watchdog and error log are in for rare
  freezes of the second slot, still under test.

**Power**
- Battery level, charge and discharge power, cycle count and temperature in
  Windows' battery icon and WMI (`vitabatt`); status LEDs follow the
  battery (amber charging, red low, green). Tested.
- USB-C: USB devices hot-plugged, charging with a PD contract (`vitausbc`,
  the port itself is run by the firmware). Tested.
- CPU at 1800 MHz with frequency and voltage scaling; 2016/2208 MHz as an
  opt-in. GPU from 300 to 900 MHz, following the load (`vitacpufreq`).
  In use.

**Sensors**
- Accelerometer and gyroscope (`vitaacc`, ICM-42607-P) for programs and
  auto-rotate; can be muted from VitaControl. Tested.

**Wi-Fi**
- RTL8852BE through rtw89-win 0.0.11.8 (WiFiCx; 802.11ax on 5 GHz,
  WPA3-SAE on by default), with a start-up recovery service
  (`vitawifiretry`). Tested; 802.11ax not yet confirmed.

**VitaControl** (`tools/vitacontrol`)
- A side panel opened by HOME: brightness, volume, headphone boost, CPU and
  GPU limits, live temperatures (°C or °F), stick LEDs and calibration,
  motion sensors, screens and cables (HDMI modes, DisplayPort, three
  screens, TV plugged in later), emulator window size, game sharing over
  Wi-Fi, and the Mali driver's graphics switches globally or per game, each
  with help. 1.0.35 is in daily use.

## Drivers and tools

| Component | Path | Version | Status |
| --- | --- | --- | --- |
| rk3xi2c: release fix + ISR mapping fix | `drivers/i2c/rk3xi2c` | 1.0.0.15 | Tested (fixes bugcheck 0x1A/0x5100) |
| pl330dma, rk3xi2sbus: release fix, DisplayPort sound | `drivers/dma/pl330dma`, `drivers/audio/rk3xi2sbus` | 1.0.0.15 | Tested; DisplayPort sound not heard yet |
| rk3xspi: full duplex | `drivers/spi/rk3xspi` | 1.0.0.13 | Tested |
| rk3xsaradc: HOME/PLAY keys | `drivers/adc/rk3xsaradc` | 1.0.0.12 | Tested |
| rk3xgpio: GpioInt debounce | `drivers/gpio/rk3xgpio` | 1.0.0.2 | In use (TF2 card detect) |
| es8323: speakers, headphones, amplifiers, mic ALC | `drivers/audio/codecs/es8323` | 1.0.0.20 | Speakers and headphones tested; mic ALC untested |
| csaudiork3x: HDMI presence, "Speakers", DisplayPort sound | `drivers/audio/csaudiork3x` | 1.0.1.5 | Speakers tested; HDMI presence and DisplayPort untested |
| dwcmshc: UHS-I SDR104, request watchdog | `drivers/sd/dwcmshc` | 9.99.0.11 | SDR104 tested (both slots, TF2 hot swap); rare TF2 freezes under test |
| rk806pwrkey + VitaPowerKeyHold | `drivers/input/rk806pwrkey` | 1.0.0.15 | Tested |
| vitapad: gamepad, rumble | `drivers/input/vitapad` | 1.0.0.20 | Tested |
| vitarmi: touchscreen | `drivers/input/vitarmi` | 1.0.0.16 | Tested (not on HDMI-first boots) |
| vitaacc: accelerometer, gyroscope | `drivers/sensors/vitaacc` | 1.0.0.20 | Tested (auto-rotate) |
| vitabatt: battery, status LEDs | `drivers/power/vitabatt` | 0.2.3.0 | Tested |
| vitausbc: USB-C port | `drivers/usb/vitausbc` | 0.3.3.0 | Tested |
| vitacpufreq: CPU and GPU DVFS | `drivers/power/vitacpufreq` | 1.0.0.12 | In use (needs the DVFS firmware) |
| vdpu383: video decoder | `drivers/video/vdpu383` | 1.0.0.4 | In use (VLC 4K) |
| rtkh5bt: Bluetooth (RTL8852BS over UART6, H5) | `drivers/bluetooth/rtkh5bt` | 0.1.0.1 | In the image; see its STATUS.md |
| HalExtRk3576Timer: always-on timer for CPU idle states | `drivers/hal/HalExtRk3576Timer` | 1.0.0.1 | Loads only with setup's CPU Idle States set to Core power-down (off by default); untested |
| VitaWiFiRetry service | `tools/vitawifiretry` | Dec 3, 2026 | Tested (normal path) |
| VitaControl panel | `tools/vitacontrol` | 1.0.38 | In daily use |
| vitaddrprobe (DDR clock) | `tools/ddrprobe` | - | Used once to measure the DDR clock |

The ACPI IDs are `RKCP0A12` (touch), `RKCP0A17` (gamepad), `RKCP0A18`
(motion), `RKCP0A19` (battery), `RKCP0A1A` (USB-C) and `RKCP0CF1` (CPU
DVFS).

## Install

Everything here is test-signed. Enable test signing (`bcdedit /set
testsigning on`), trust your own test certificate, sign each `.sys` and
the Inf2Cat catalog with it, then `pnputil /add-driver <inf> /install`.
Install one boot-critical driver (`dwcmshc`, `rk3xi2c`) at a time, from
WinPE or with a backup of the card, and never with a script that recreates
`Services\dwcmshc\Parameters` (that empties `SdCmdFlags` and gives 0x7B).

Each driver's README has its build and settings; `docs/` has upstream's
notes on building, installing and the other RK3576 boards.

## Wi-Fi and Bluetooth

- Wi-Fi (RTL8852BE, PCIe) uses `rtw89win` 0.0.11.8 from
  [notime2d8/rtw89-win](https://github.com/notime2d8/rtw89-win/tree/rg-vita-pro),
  branch `rg-vita-pro`: a fork of
  [Meari-Prototype/rtw89-win](https://github.com/Meari-Prototype/rtw89-win)
  with Windows 11 23H2 support, a start/stop fix for the DMA heap,
  802.11ax for the station, WPA3-SAE and protected management frames on
  by default, and an opt-in crash-loop guard. Build and settings are in
  that repository.
- The Wi-Fi firmware `rtw8852b_fw-2.bin` comes from
  [linux-firmware](https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git)
  (`rtw89/`, licence `LICENCE.rtlwifi_firmware.txt`).
- The Bluetooth half (Realtek H5 over UART) needs `rtl8852bs_fw.bin` and
  `rtl8852bs_config.bin`, which are not in linux-firmware; the Armbian
  firmware repository carries them. Their licence covers OSI-licensed
  systems only, so they are not redistributed here:
  `drivers/bluetooth/rtkh5bt/firmware/fetch.sh` downloads them at pinned
  commits. The driver is `drivers/bluetooth/rtkh5bt`.


## Credits

- Ga Hing Woo ([gahingwoo](https://github.com/gahingwoo)): woa-rk3576,
  edk2-rk3576 and wddm-mali-g52, which all of this builds on.
- CoolStar and [worproject/Rockchip-Windows-Drivers](https://github.com/worproject/Rockchip-Windows-Drivers):
  `rk3xi2c`, `pl330dma`, `rk3xi2sbus`, `es8323`, `csaudiork3x` and the
  other bus drivers these changes modify.
- Meari-Prototype: rtw89-win. The Linux kernel's rtw89, rmi4, ES8323 and
  Rockchip drivers, and the Vita Pro's Android kernel, were the hardware
  references.


## Licences

Changes to existing drivers keep that driver's licence (see
`THIRD_PARTY.md`). The new drivers carry SPDX headers: `vitapad`,
`vitarmi`, `vitaacc` and `vitacontrol` are GPL-2.0-only (`vitarmi`
adapts the GT9271 driver's VHF code); `vitabatt`, `vitausbc`,
`vitacpufreq`, the three shared headers in `drivers/include` and
`vitawifiretry` are BSD-2-Clause-Patent, as in the firmware they pair
with.
