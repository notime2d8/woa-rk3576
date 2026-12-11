# vitausbc (RG Vita Pro USB-C port)

WDM driver for `ACPI\RKCP0A1A` on the Anbernic RG Vita Pro. The Vita
Pro firmware owns I2C6, where the USB-C port controller, the USB Power
Delivery sink and the charger sit, and services the port at runtime
(`../../include/VitaUsbPort.h` describes the interface). This driver polls
the firmware as fast as the port's state needs (faster while a device or
DisplayPort adapter is being brought up, slower with a charger or nothing
attached), so hot-plug, the PD contract and DisplayPort Alt Mode keep
working while Windows runs.

`service.c` is the older user-mode `VitaUsbCPower` service, which polls
the same firmware interface; with the driver installed it is no longer
required (kept as a fallback).

Build from an EWDK / WDK prompt:

```bat
msbuild vitausbc.vcxproj /p:Configuration=Release /p:Platform=ARM64
```

Needs the RG Vita Pro firmware with the USB-C runtime service.
