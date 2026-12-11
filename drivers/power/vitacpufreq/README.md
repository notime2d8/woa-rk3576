# vitacpufreq (RG Vita Pro CPU frequency scaling)

KMDF driver for `ACPI\RKCP0CF1`, which only the RG Vita Pro DVFS
firmware publishes (`CpuFreq.asl` in the firmware tree). A load-based
governor sets each cluster's rate through SCMI (SMC into TF-A, `smc.asm`)
and its rail voltage (RK806 BUCK1/BUCK3 over I2C1), raising the rail before
a rate goes up and lowering it after a rate goes down; every rail write is
read back. Five faults in a row stop the governor at the 1200 MHz safe
point, and on D0 exit both clusters return to 1200 MHz. The top point is
1800 MHz unless `HighSpeeds` is set to 1; then `MaxMhzLittle` / `MaxMhzBig` may
ask for 2016 MHz (A53) and 2016 or 2208 MHz (A72), which run hotter (the 85 C
and 95 C caps still apply). Tunables (REG_DWORD, under
`Services\vitacpufreq\Parameters`) are listed in `vitacpufreq.inf`.

The GPU is left alone unless `GpuMaxMhz` is set (300 to 900): then the driver
sets the GPU clock (SCMI clock 456) and its rail (RK806 BUCK5) to the highest of
Android's points at or below it (300 to 700 MHz at 712.5 mV, 800 at 750 mV,
900 at 812.5 mV). From 82 C it comes down one point every 2 s, to 700 MHz at the lowest and 600
from 85 C (so the speeds above the usual one give way before the CPU's 85 C cap) and goes back up one every 10 s below 80 C; above
95 C it is 300 MHz. On D0 exit the rail goes back as found and the clock to the
nearest of the firmware's rates (700 MHz for the Mali driver's 702). The start log always shows the GPU's clock and rail.
With `GpuScale` (default 1) the speed follows the GPU's load between `GpuMinMhz`
(300) and `GpuMaxMhz`: every 200 ms the driver asks the Mali driver for its busy
time through the callback object `\Callback\VitaGpuBusy`; 50 % busy or more goes
straight to the top, over 40 % steps up to the point that would keep it under 40 %,
and a second of samples that would fit a lower point goes down to it. Without an answer the GPU stays at `GpuMaxMhz`.

`tests/test_policy.c` checks the policy, voltage math and SCMI framing on
a PC.

There is no MSBuild project yet. The build used ARM64 `cl`, `armasm64`
and `link` from the WDK, KMDF 1.33:

```
cl /c /kernel /Zl /O2 /GS /guard:cf /GR- /W4 /std:c11 /D_ARM64_ /D_KERNEL_MODE ^
   /D_WIN32_WINNT=0x0A00 /DNTDDI_VERSION=0x0a00000c /DKMDF_VERSION_MAJOR=1 ^
   /DKMDF_VERSION_MINOR=33 /DSPB_VERSION_MAJOR=1 /DSPB_VERSION_MINOR=0 policy.c driver.c
armasm64 smc.asm -o smc.obj
link /machine:arm64 /driver /subsystem:native,10.00 /entry:FxDriverEntry /nodefaultlib ^
   /guard:cf /release /out:vitacpufreq.sys policy.obj driver.obj smc.obj ^
   wdfdriverentry.lib wdfldr.lib bufferoverflowfastfailk.lib ntoskrnl.lib hal.lib ^
   libcntpr.lib ntstrsafe.lib
```

Experimental: needs the DVFS firmware, and can hang the device.
