# VitaControl: quick settings panel for the RG Vita Pro

A full-height panel that slides in on the right of the screen over games
and the desktop. It is a plain Win32 program (C, GDI, no runtime to install)
for Windows 11 23H2 ARM64.

**Status, December 11, 2026: version 1.0.38 runs on the Vita.** Not every
row has been tried on hardware.

## Opening it

| How | Needs |
| --- | --- |
| **HOME** key | the SARADC ADC keys (firmware option "ADC keys"). HOME reports Consumer *AC Home*, which Windows sends to the browser; the panel's keyboard hook takes it instead. If the panel is not running, the shell's HOME action (`AppKey\7\ShellExecute`, set by the installer) starts it. |
| **Menu + R1** | vitapad 1.0.0.18 or later |
| Tray icon, or `VitaControl.exe --toggle` | nothing |

A **Help** tab (also "Help and instructions" on the Quick and System tabs)
explains every setting, the shortcuts and the calibration steps, and what to
check when something does not work. Close the panel with **B**, HOME or
Menu + R1 again. Navigate with the D-pad or
left stick, change values with left/right, **A** selects, **L1/R1** switch
pages. Touch works too: tap a tab or a row, tap the left or right half of a
value to step it, tap on a slider to set it. The panel never takes keyboard
focus, so a full-screen game is not minimized; while it is open, vitapad
gives games a released, centred pad.

## What it controls

| Page | Settings | Through |
| --- | --- | --- |
| Quick | battery, brightness, volume and mute, power mode, controller type, sticks as mouse, auto-rotate, on-screen keyboard, show desktop, close the current app, Task Manager | the pages below |
| Controller | Xbox controller / HID gamepad, swap A/B and X/Y, Menu shortcuts, whether Menu (Guide) opens Game Bar, left and right deadzones, stick calibration, stick lights (on/off, colour per stick, brightness, effect, speed) | vitapad's control interface (`drivers/input/vitapad/vitapadctl.h`); Game Bar: `HKCU\Software\Microsoft\GameBar\UseNexusForGameBarEnabled` |
| Display | brightness, auto-rotate, which screens (built-in only, duplicate, extend, external only), resolution and refresh rate of each screen (built-in, HDMI, DisplayPort). Every change asks "Keep these display settings?" and is undone after 15 s without A or a tap, or at once with B or by closing the panel | `ChangeDisplaySettingsEx`, `SetDisplayConfig`; brightness through the power setting and `\\.\LCD` (the Mali driver's standard brightness interface) |
| Performance | Windows power mode; big and little core maximum clock; GPU limit if the firmware offers it | `PowerSetActiveOverlayScheme`; vitacpufreq's `MaxMhzBig`/`MaxMhzLittle` (then restarts that device); the `GpuRail775` firmware variable |
| System | motion sensors (vitaacc) on/off, touchscreen (vitarmi) on/off, sleep, restart, shut down (each asks for a second A) | Configuration Manager (`CM_Disable_DevNode` with `CM_DISABLE_PERSIST`) |
| Tools | Wi-Fi transfer: a PC copies games to the Vita over Wi-Fi (1.0.4, below) | `share.c` |

Limits, as of this build:

- **CPU clock** limits need `vitacpufreq` (`drivers/power/vitacpufreq`) and its firmware.
  Without it the CPU runs at the firmware's fixed clock and the rows are
  greyed out.
  Automatic is 1800 MHz. **Higher CPU speeds** (1.0.14, needs vitacpufreq
  1.0.0.5) asks with a heat warning, then sets the driver's `HighSpeeds` and
  both limits to the top (2016 MHz A53, 2208 MHz A72); off puts limits above
  1800 MHz back to Automatic.
- **Graphics options cut from 29 to 14** (1.0.27): the 15 rows whose value was only ever right one way are gone (the drivers keep those values; the settings still work from the registry or the environment). OpenGL keeps OpenGL renderer and Report another OpenGL version.
- **Fast frames for OpenGL** (1.0.29): the `MALIKM_DXGI_PRESENT` row also applies to OpenGL programs (Mali 7.11.47.2772).
- **OpenGL tiler memory** (1.0.30): new `MALIKM_TILER_HEAP_MB` row (OpenGL, 32 to 512 MB, default 128 from Mali 7.11.47.2773); FurMark 2 lost every frame with the old 32.
- **Direct3D 11 for video players** (1.0.37): `D3D10UMD_FL11` per program (Default / On / Off) from Mali 7.11.47.2815: feature level 11.0 and the hardware video decoder for a player not on the driver's list (VLC, Moonlight, browsers).
- **Direct3D speed rows** (1.0.36): `D3D10UMD_FAST_CLEAR`, `D3D10UMD_EVENT_DEFER`, `D3D10UMD_DISCARD` (on) and `MALIKM_AFBC` (off, experimental) from Mali 7.11.47.2804.
- **OpenGL frames side by side** (1.0.35): `MALIKM_SLOT_OVERLAP` (off) and `MALIKM_TILER_HEAP2_MB` from Mali 7.11.47.2802, in the experimental section; the GPU starts an OpenGL frame while the previous one draws.
- **TV and DisplayPort rows** (1.0.34): three display driver rows from Mali 7.11.47.2799: `UsbcDpHdmi` (TV plugged in after start, next to the built-in screen; passed on a Vita as test driver 2798), `HdmiYuv420` (4K at 60 Hz as YCbCr 4:2:0; not yet offered by Windows) and `DpMaxPixels` (largest DisplayPort mode). The page itself is untested.
- **Geometry shaders** (1.0.33): new `PAN_GS` row (OpenGL and Direct3D, on by default from Mali 7.11.47.2787); off hides the geometry stage again.
- **Drop unused vertex outputs** (1.0.32): the `PANVK_V7_LINK_VARYINGS` row is a safe option, on by default from Mali 7.11.47.2778.
- **Temperatures** (1.0.31): the Performance page shows the six thermal zones live (GPU, memory, chip centre, big and little cores, NPU) from the Thermal Zone Information performance counter, with a Show in Fahrenheit switch (default from the Windows region).
- **Fast frames (no CPU copy)** (1.0.28): the DXVK-only row becomes `MALIKM_DXGI_PRESENT`, on by default in every Vulkan program from Mali 7.11.47.2771; Off per game turns it off there.
- **Fast frames in Direct3D games run by DXVK** (1.0.26): Graphics page option for `MESA_WSI_WIN32_DXVK_DXGI` (Mali 7.11.47.2769).
- **Emulator window size** (1.0.25): a choice under Programs at the end of the Display tab, 60% to
  100%, for the per-user `QT_SCALE_FACTOR` (`HKCU\Environment`), which shrinks the windows of Qt
  programs (DuckStation, ARMSX2, Dolphin) on top of the 175% Windows zoom; 100% deletes the value.
  A change is broadcast as `WM_SETTINGCHANGE` "Environment", so programs started afterwards get it.
  Images set 0.8.
- **USB-C DisplayPort and DisplayPort plugged in later switches removed** (1.0.24): both are
  always on with firmware of 2026-12-08 and Mali 7.11.47.2768; a USB-C screen works
  plugged in before or after start.
- **DisplayPort plugged in later** (1.0.23, removed in 1.0.24, needs Mali 7.11.47.2766 and firmware of 2026-12-08 with
  DisplayPort hot-plug): a switch under Screens and cables for the firmware's `VitaProUsbcDpHotPlug`
  variable, off by default, read at power-on. On, a USB-C DisplayPort screen plugged in, turned
  over or swapped while Windows runs is found without a restart. USB-C DisplayPort must be on too.
 
- **Three screens** (1.0.22, needs Mali 7.11.47.2763): a switch under Screens and cables for the display
  driver's `TripleDisplay` (panel + HDMI + DisplayPort at once), off by default.
- **Screens and cables on the Display tab** (1.0.21): Vsync at the screen's own rate, HDMI 2.0 modes,
  Largest HDMI mode, DisplayPort sound and USB-C DisplayPort moved there from the Graphics tab, with
  their help topic; the sound output is named Digital Output and USB-C DisplayPort is no longer
  marked experimental.
- **Motion sensors switch** (1.0.20, needs vitaacc 1.0.0.19): on and off at once, through the
  driver's `VitaAccMuted` setting, instead of disabling the device, which Windows refuses while
  it runs and which turned the screen to portrait. Off also puts the built-in screen back to
  landscape. The Touchscreen switch still disables its device and says when that waits for a
  restart.
- **DisplayPort sound** (1.0.18, Graphics page, needs Mali 2761 and firmware of 2026-12-08): the
  display driver's `DpAudio`, Normal / Always / Never. Not yet tried on hardware.
- **USB-C DisplayPort** (1.0.17): the firmware keeps its part on since 2026-12-08, so the
  switch is the display driver's `UsbcDp` alone; turning it on still sets the firmware
  variable for older firmware.
- **Headphone boost** (1.0.16, needs es8323 1.0.0.20): the driver holds the
  headphone output at -19.5 dB; the switch asks with a loudness warning, then
  sets `HeadphoneBoost` for the full level. Off needs no confirmation.
- **GPU max speed** (1.0.15, needs vitacpufreq 1.0.0.6) sets the driver's
  `GpuMaxMhz`: 300 to 900 MHz with the voltage each needs, applied at once.
  800 and 900 MHz ask with a heat warning. Automatic leaves the GPU to the
  Mali driver. **Slow the GPU down when idle** is the driver's `GpuScale`
  (vitacpufreq 1.0.0.8 and Mali 7.11.47.2758): the speed follows the load.
- **Brightness** needs the Mali display driver driving the built-in panel
  (not HDMI-first boots, not the basic display adapter).
- **Stick light modes** are the ones the Vita's Android build tested on the
  handheld (losrock `DeviceSettings/res/values/arrays.xml`): 5 solid, 2
  breathing, 3 rainbow fade, 4 rainbow spin; speed 0 fast (about 3 s), 1
  medium (5 s), 2 slow (12 s). The colour presets are that app's too. The
  frame itself matches losrock's `spi-mcu-joypad` kernel driver byte for
  byte (`kernel-6.1.172/drivers/input/joystick/spi-mcu-joypad`), whose own
  default mode 1 is not one of the tested modes.

## Menu shortcuts (vitapad 1.0.0.18)

Menu became a modifier. A button pressed while Menu is held does not reach
games (until it is released), and these do something:

| Chord | Does |
| --- | --- |
| Menu + R1 | open or close the panel |
| Menu + L1 | on-screen keyboard |
| Menu + X | show the desktop |
| Menu + Y | sticks as mouse on/off |
| Menu + Select + Start, 2 s | switch HID/Xbox (as before) |

Menu on its own reaches games as a 100 ms tap when it is released (the
Xbox button in Xbox mode), so Game Bar still opens with it unless "Menu
opens Game Bar" is off. Turn "Menu shortcuts" off to make Menu a plain
button again.

**Sticks as mouse**: left stick moves the pointer, right stick scrolls,
A or R2 left-click, B or L2 right-click, D-pad arrow keys, Start Enter,
Select Escape, X the on-screen keyboard. Games get no pad input meanwhile.

## Calibration

"Calibrate sticks" has two steps: let go of both sticks (the driver averages
32 frames and saves `VitaPadCenter`), then turn both sticks around their
edge (it records each axis' extremes and saves `VitaPadRange`). The range is
refused if any axis travelled less than 4000 raw units either side. Full
deflection is reached 3 % inside the recorded range. "Reset calibration"
removes both, and the deadzones, and learns the centre again.

## Install

From the kit, in an elevated PowerShell:

```powershell
Set-ExecutionPolicy -Scope Process Bypass
.\Install-VitaControl.ps1 -Driver   # vitapad 1.0.0.18 and the panel
.\Install-VitaControl.ps1 -Status
.\Install-VitaControl.ps1 -Remove   # HOME opens the browser again
```

The logon task "VitaControl" runs `C:\Program Files\VitaControl\VitaControl.exe
--background` with highest privileges, so there is no UAC prompt. Started by
hand without elevation, the program starts that task instead.

## Build

```sh
VITA_WIN_TOOLCHAIN=/path/to/toolchain tools/vitacontrol/build.sh   # -> out/vitacontrol
```

`build.sh` uses clang-cl/lld-link 22 with the MSVC 14.44 static CRT and SDK
10.0.26100 from `$VITA_WIN_TOOLCHAIN`, and builds ARM64 (the
Vita) and x64. The x64 build renders previews under Wine:

```sh
wine out/vitacontrol/VitaControl-x64.exe --render 1 controller.bmp
```

Pages are 0 Quick, 1 Controller, 2 Display, 3 Performance, 4 System, 5 Help,
6 the calibration screen, 7 the display keep/undo prompt, 8 to 10 the
keyboard's layers; `--render` uses sample controller data. The Graphics page
(1.0.3) kept those numbers and added 11 all games, 12 one game, 13 all games
with the experimental options open, 14 the list of games, 15 a confirm box,
16 Add by name, 17 and 20 the Graphics help topics, 18 the end of the list
after a drag, 19 one game with a number row selected, 21 the Reset all
confirm box. Wi-Fi transfer on the Tools tab (1.0.4) added 22 off, 23 on with the password
hidden, 24 shown, 25 sharing the SD card with Folder selected, 26 and 27 its
help topics, 28 the New password box, 29 the card taken out, 30 switching on
(all with sample data). 1.0.5 added 31 all games with a Display driver row
selected and 32 its help topic. A size can follow the file name,
in pixels at 100% scale (default `440 900`): `--render 12 one-game.bmp 440 540`.

### Keyboard on text-field tap

The System page has a **Keyboard on text-field tap** switch, enabled by
default. A tap on a writable text field can open VitaControl's keyboard. It
closes when that field loses focus. Use Hide to suppress automatic reopening
until another control receives focus. Double HOME and the manual keyboard
controls remain available with the switch off. The switch is stored per user
as `HKCU\Software\VitaControl\KeyboardAutoOnTouch`.

### Graphics page (1.0.3)

The **Graphics** tab edits the options the Vulkan, OpenGL and Direct3D
drivers read from the registry when a program starts (they used to be
environment variables only). It changes them for all games or for one game.
The driver side is described in `PROFILES.md` of the Mesa work
(`build-agent-profiles/`).

| Key (64-bit view) | Contents |
| --- | --- |
| `HKLM\SOFTWARE\VitaMali\Graphics` | `Enabled` (REG_DWORD; absent or 1 = on, 0 = the drivers ignore the store and stop recording programs) |
| `HKLM\SOFTWARE\VitaMali\Graphics\Global` | one REG_SZ per option, named after the variable; absent = driver default |
| `HKLM\SOFTWARE\VitaMali\Graphics\Apps\<exe>` | the same for one program (lower-case file name); absent = follow Global, empty data = driver default |
| `HKCU\Software\VitaMali\Seen\<exe>` | written by the drivers (`Path`, `LastRun`, `Api`, `Bits`, `Runs`); the page reads it for the list of games and deletes an entry with **Forget this game** |

Changes apply the next time a program starts. A variable the program was
started with (a shortcut, a script) wins over both keys. The drivers would
also pass stored `DXVK_*` variables on, but only some take effect, so the
page does not offer them.

#### The option list

The page shows every option of the drivers' list, under **Safe options** or
**Experimental options** by its `risk`. By group (each row's own help is at
the bottom of the page while the row is selected):

- **Drawing (Vulkan)**: `PANVK_V7_LINK_VARYINGS`, `PANVK_SUBMIT_MERGE` and
  `PANVK_VARYING_REUSE` are experimental speed or memory savers;
  `PANVK_VARYING_COMPACT`, `PANVK_DIRECT_INDEXED` and `PANVK_V7_BATCH_MINMAX`
  are on by default and switched off only to track down a drawing error.
- **Memory**: `PANVK_VARYING_KEEP_MB` and `PANVK_POLY_HEAP_MB` are sizes in
  megabytes, `PANVK_VARYING_IDLE_MS` the time after which kept vertex output memory
  is given back (Mali 7.11.47.2818); the sizes are in
  megabytes; `MALIKM_ONDEMAND` (Automatic: on in 32-bit programs, off in
  64-bit ones) and `MALIKM_SLAB` are how 32-bit programs fit GPU memory into
  their address space.
- **Showing frames (Vulkan)**: `MESA_WSI_WIN32_DIRECT_DIB`,
  `MESA_WSI_WIN32_PACING` (also a 30 or 45 frames-a-second cap) and
  `MESA_WSI_WIN32_ASYNC_PRESENT`; `MESA_SHADER_CACHE_DISABLE` for
  troubleshooting.
  `MESA_WSI_WIN32_ASYNC_PRESENT` (1.0.8) defaults to On (`1`): from Mali
  7.11.47.2744 the Vulkan driver gives each CPU swap chain a present thread
  when the variable is unset, so the game does not wait for the copy to the
  window (device, 640x480 FIFO: picture 8/8 both ways, render-thread GPU
  wait 5 us a frame instead of 584 us). The row, now "Present frames on a
  separate thread" in the safe section, is the per-game fallback: Off
  stores `0` (never a deletion, since absent now means on). With an older
  driver an unset value still means off, so the row reads On while the
  driver presents on the game's thread.
- **OpenGL**: `PAN_GL3`, `disable_blend_func_extended`,
  `allow_glsl_extension_directive_midshader`, `GALLIUM_DRIVER` and
  `MESA_GL_VERSION_OVERRIDE`. `GALLIUM_DRIVER` does not change Direct3D:
  from Mali 7.11.47.2739 (patch 0094) the Direct3D driver ignores a stored
  `GALLIUM_DRIVER` and keeps the Mali.
  `disable_blend_func_extended` (1.0.7) defaults to Off (`false`): from Mali
  7.11.47.2743 the OpenGL driver shows `GL_ARB_blend_func_extended` and gives
  OpenGL 3.3 (the Bifrost dual-source fix, 210/210 on the device). The row,
  now "Hide dual-source blending (OpenGL 3.2)" in the safe section, is the
  per-game fallback: On stores `true` and hides it again (3.2). With an older
  driver an unset value still means hidden, so the row reads Off while the
  driver hides it.
- **Direct3D (1.0.6)**: `D3D10UMD_COPYBATCH` (Automatic / On / Off), whether
  Direct3D 10 and 11 texture copies join the frame being drawn; Automatic
  follows the display driver's `UmdCopyBatch` (on). Read by the Direct3D
  driver at OpenAdapter from Mali 7.11.47.2739 (patch 0094). Values for All
  games also reach DWM and LogonUI.

- **Display driver (1.0.5)**, a section of its own, shown for All games only:
  the Mali display driver's (maliwddm) `VsyncTimer` (on/off, default 1),
  `HdmiScrambling` (on/off, default 1) and `HdmiMaxPixels` (3840x2160 =
  8294400, the default; 2560x1600 = 4096000; 1920x1080 = 2073600). These are
  not variables: each is a REG_DWORD in
  `HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0\Device Parameters`,
  read when the adapter starts (so after a restart), for every program; the
  default deletes the value. Per-game graphics settings and Reset all leave
  them alone. They come from `graphics_options.display.json` (source: the
  unified driver tree's `docs/SETTINGS.md`, `drivers/maliwddm`), entries with
  `"drivers": ["display"]`, bool or choice, decimal DWORD values only. The
  test-only `PanelPort`, `PanelLayerSel` and `DpClockTolPpm` stay off the
  page.

**Rule: whenever a driver switch is created or changed, add it to the
drivers' `options.json` (a display driver setting: to
`graphics_options.display.json`), run `gen_options.py` on it, and bring the "Graphics
options" help topics in `main.c` and the list above up to date, in the same
piece of work.**

```sh
./gen_options.py <Mesa build>/options.json
```

- `graphics_options.json` is a copy of the drivers' `options.json` (the
  script refreshes it from the path given), so there is one format.
- `graphics_options.overrides.json` holds what the panel words differently,
  by option name: `label`, `help`, choice labels, and the -/+ `step` of a
  number. A newer drivers' list never loses them.
- `graphics_options.h` is generated from the two; `main.c` names no option.
- The script stops with an error (exit code 1) if an option has no `label`
  or no `help`, if an override names an option or a choice that is gone, or
  if an option's label is not named in the help topics of `main.c`.
  `build.sh` runs `gen_options.py --check` first and stops if the header is
  out of date.
- A choice whose two values are `true`/`false` or `1`/`0` is shown as a
  switch that writes those texts (Mesa's driconf options only take the
  words). A bool with `default_32bit` different from `default` is shown as
  Automatic / On / Off, where Automatic deletes the value.

#### Code

- `graphics_store.c/.h`: every registry read and write of the page
  (1.0.5: `GfxDevice*` for the display driver's DWORDs). The
  root keys are a parameter; `storetest.exe` (x64, built by `build.sh`) checks
  the functions on a scratch key under Wine:
  `wine out/vitacontrol/storetest.exe`.
- `VitaControl-x64.exe --gfxtest log.txt` steps every row through all its
  states on a scratch key and logs the registry after each step.
- **Add by name** types into the panel with the on-screen keyboard:
  `KeyboardSetSink` in `keyboard.c` hands the keys to the panel instead of
  sending them to the focused window while the entry is open.
- The panel's lists can be dragged with a finger or the mouse (1.0.3): touch
  is taken from `WM_POINTER*`, as the keyboard does, a tap acts when the
  finger lifts, and a thin bar at the right edge shows the position when a
  list is longer than the screen.

### Wi-Fi transfer (1.0.4)

The **Tools** tab (between System and Help; the owner's choice) starts with a
**Wi-Fi transfer** section that lets a PC copy files (mostly games) to the
Vita over Wi-Fi: Windows cannot be a USB mass storage device, so it is an SMB
share, switched on and off here. With eight tabs the row is wider than the
panel; as before it slides so the tabs on both sides of the current one show,
and `--sharetest` checks that on every tab at 440 and 384 pixels, so every tab
can be reached by tapping along the row (L1/R1 go round all eight).

**Share over Wi-Fi** on does, in this order (`ShareOn` in `share.c`):

1. The folder: `C:\Games` (made if missing), or the root of a removable drive.
2. The local account `VitaShare`: made with `NetUserAdd` if missing, else
   given the saved password and switched on (`NetUserSetInfo`); a 16-character
   password of letters and digits without `0 O 1 l I` from `BCryptGenRandom`;
   password never expires, user cannot change it; in the Users group, found
   by its SID `S-1-5-32-545` (`NetLocalGroupAddMembers`); hidden from the
   sign-in screen (`HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon\SpecialAccounts\UserList`,
   DWORD `VitaShare` = 0).
3. Modify for `VitaShare` on the folder, inherited by its contents
   (`SetEntriesInAcl`, `SetNamedSecurityInfo`); skipped on a drive without
   permissions (exFAT, FAT: no `FS_PERSISTENT_ACLS`).
4. The Server service (`LanmanServer`): Automatic and running.
5. The share `Games` (`NetShareAdd` level 502, `STYPE_DISKTREE`), share
   permissions `VitaShare` and Administrators full control, not Everyone.
6. VitaControl's own inbound firewall rule, through the firewall's COM
   interface (`INetFwPolicy2`, `INetFwRule`): "VitaControl file sharing (SMB,
   private network)", TCP local port 445, allow, Private profile only, remote
   address LocalSubnet, no program (SMB is served by the kernel), group
   "VitaControl". A copy of that name is replaced; the rule is read back and
   every property checked. Windows' own File and Printer Sharing rules are not
   touched: several of them are one rule for Private and Public networks.
7. A connected Wi-Fi network that is Public is made Private
   (`INetwork::SetCategory`), and the page says so; Domain networks are left.
   If the network is still Public afterwards, one orange line says so.

If a step fails, what was done is undone and the page shows the reason in
orange. **Off** deletes the share and the firewall rule and switches the
account off (not deleted, so a PC that kept the password gets in again later).
The folder and its files, the password and the network category stay. With
only port 445 open, a PC finds the Vita by name through mDNS or LLMNR, not
NetBIOS; the address with numbers always works.

While on, the page shows: `On a PC: File Explorer > address bar >
\\NAME\Games`; the addresses `\\NAME\Games` and `\\<IPv4>\Games` of each
adapter that is up (not loopback or tunnels); the user name (a Windows PC may
need `NAME\VitaShare`); the password, hidden until **Show**; **New password**
(asks first; a PC then needs the new one); **Folder**; the network's name and
category. **Folder** steps through `C:\Games (21 GB free)` and the root of each
removable drive with media, e.g. `D:\ (SD card, 59 GB free)` (fixed drives on an
SD, MMC or USB bus count too, in case the second card is reported as fixed;
never the Windows drive). Picked while on, the share moves there after a
1.2-second pause (so stepping past a choice does nothing). A card or drive
coming or going (`WM_DEVICECHANGE`) refreshes the list; if the shared card is
taken out, sharing is switched off and the page says so; it is not switched on
again by itself.

| Key (64-bit view) | Contents |
| --- | --- |
| `HKLM\SOFTWARE\VitaControl\Share` | Administrators and SYSTEM only |
| `Folder` | REG_SZ, the folder chosen; absent = `C:\Games` |
| `Password` | REG_BINARY, the password with `CryptProtectData` (`CRYPTPROTECT_LOCAL_MACHINE`); never plain text |
| `MadePrivate` | REG_SZ, the network VitaControl set to Private |

Code: every change to Windows is in `share.c/.h`; each function returns FALSE
with a sentence for the page. The page runs them on a thread of their own
(`ShareThread` in `main.c`), which posts `WM_APP_SHARE` when done, so the
panel never waits; meanwhile the row says "Working...". `sharetest.exe` (x64,
Wine) checks the password, its DPAPI round trip, the folder choices, the state
rules, the error texts and the permissions on a scratch key, changing nothing
else; `VitaControl-x64.exe --sharetest log.txt` steps the section through its
states with made-up results and checks the rows.
