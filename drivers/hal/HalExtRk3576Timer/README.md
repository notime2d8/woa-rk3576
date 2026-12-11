# HalExtRk3576Timer: an always-on timer for CPU idle states

A HAL extension that registers channel 0 of the RK3576's non-secure bus
timer block (BUSTIMER0, `0x2ACC0000`, GIC SPI 45 = GSI 77, 24 MHz from
xin24m) with Windows as a `TIMER_ALWAYS_ON` timer.

## Why

The per-core Arm generic timer stops while a core is powered down through
PSCI `CPU_SUSPEND`. Before such an idle state the HAL hands the next tick
to an always-on timer. With none registered, Windows 11 22631 stops with
`HAL_INITIALIZATION_FAILED` (0x5C, parameters 0x113, 0x21, clock timer, 0)
the first time a core enters a context-losing `_LPI` state, which is what
the firmware's "CPU Idle States: Core power-down" option offers. Linux
uses the same timer for this idle state.

## How it loads

`HalExtRk3576Timer.inf` installs on a placeholder ACPI device,
`ACPI\RKCP0A40`, and writes
`HKLM\SYSTEM\CurrentControlSet\Control\OSExtensionDatabase\VEN_RKCP&DEV_0A40`
`HALExtension`. Winload reads it and loads the DLL for the CSRT resource
group `VEN_RKCP&DEV_0A40`.

## Status

The firmware side is on the edk2-rk3576 `rg-vita-pro` branch: every
firmware has the `RKCP0A40` device, so the package installs, and the CSRT
that names the timer is added only when setup's "CPU Idle States" is set
to "Core power-down". That option is off by default (WFI only), so the
extension stays unloaded until it is turned on. Core power-down with this
extension has not yet been run on the handheld.

Build: a HAL extension DLL (`/dll`, entry from `HalExtRk3576Timer.def`,
linked against `halextlib`), signed with an HAL extension EKU, as the WDK
builds one.
