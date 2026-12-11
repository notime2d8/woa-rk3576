# vitaddrprobe

One-shot kernel driver that measures the RK3576 DDR clock from the DDR
monitor (DFI) and reports the loader's DRAM record (PMU1 GRF OS_REG2-7).
It touches the monitor only when CRU_GATE_CON21 shows its clocks running.

Build (WDK under Wine): `cl /kernel /Zl /O2 /GS- ddrprobe.c`, link
`/driver /subsystem:native /entry:DriverEntry ntoskrnl.lib hal.lib
ntstrsafe.lib`, sign with the test certificate. Run with test signing on:

    sc.exe create vitaddrprobe type= kernel start= demand binPath= C:\path\vitaddrprobe.sys
    sc.exe start vitaddrprobe
    reg query HKLM\SYSTEM\CurrentControlSet\Services\vitaddrprobe\Parameters
    sc.exe stop vitaddrprobe & sc.exe delete vitaddrprobe

`Ch<n>kHz` is the DFI clock. The DDR clock is twice that for LPDDR4/4X
(DramType 7/8) and equal for LPDDR5 (9). RG Vita Pro, 2026-12-09:
LPDDR4X, both channels 1056.0 MHz DFI = 2112 MHz DDR (LPDDR4X-4224).
