/* vitaddrprobe: one-shot read of the RK3576 DDR monitor (DFI) to measure the
 * DDR controller clock. Loads as a legacy kernel service, writes values under
 * its service key's Parameters, then unloads. Touches the monitor only when
 * CRU_GATE_CON21 shows its pclk running; writes only the monitor's own control
 * registers (nothing else on Windows uses the monitor). */
#include <ntddk.h>
#include <ntstrsafe.h>

#define PMU1_GRF     0x26026000ull
#define CRU          0x27200000ull
#define CRU_GATE21   (0x800 + 21 * 4)
#define DFI_CH0      0x2A000000ull
#define DFI_CH_STRIDE 0x10000ull

static UNICODE_STRING ParamsPath;
static WCHAR ParamsBuf[512];

static void Put(PCWSTR name, ULONG value)
{
    RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, ParamsPath.Buffer, name, REG_DWORD, &value, sizeof(value));
}

static volatile ULONG *Map(ULONGLONG pa, SIZE_T len)
{
    PHYSICAL_ADDRESS p;
    p.QuadPart = (LONGLONG)pa;
    return (volatile ULONG *)MmMapIoSpaceEx(p, len, PAGE_READWRITE | PAGE_NOCACHE);
}

static void Unload(PDRIVER_OBJECT d) { UNREFERENCED_PARAMETER(d); }

static void Measure(volatile ULONG *mon, ULONG ch, ULONG lp5, ULONG bank)
{
    WCHAR n[32];
    ULONG ver = mon[0];
    ULONG ctrl0 = 0x4, ctrl1 = ver < 0x40 ? 0x4 : 0x8, cnt = ver < 0x40 ? 0x28 : 0x30, acc = ver < 0x40 ? 0x2c : 0x34;
    RtlStringCbPrintfW(n, sizeof n, L"Ch%uVersion", ch); Put(n, ver);
    mon[ctrl0 / 4] = 0xffff0000;                       /* clear control */
    if (lp5) {
        if (ver < 0x40) mon[ctrl0 / 4] = (0x10001u << 6) | ((0x30000u | (bank & 3)) << 7);
        else            mon[ctrl1 / 4] = 0x10001u | ((0x30000u | (bank & 3)) << 1);
    } else {
        mon[ctrl0 / 4] = 0x10001u << 4;                 /* LPDDR4 */
    }
    LARGE_INTEGER f, t0, t1, delay;
    delay.QuadPart = -200 * 10000;                      /* 200 ms */
    t0 = KeQueryPerformanceCounter(&f);
    mon[ctrl0 / 4] = 0x10001u << 1;                     /* software enable */
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
    mon[ctrl0 / 4] = 0x10000u << 1;                     /* software disable */
    t1 = KeQueryPerformanceCounter(NULL);
    ULONG count = mon[cnt / 4], access = mon[acc / 4];
    ULONG us = (ULONG)((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart);
    RtlStringCbPrintfW(n, sizeof n, L"Ch%uCount", ch); Put(n, count);
    RtlStringCbPrintfW(n, sizeof n, L"Ch%uAccess", ch); Put(n, access);
    RtlStringCbPrintfW(n, sizeof n, L"Ch%uMicroseconds", ch); Put(n, us);
    RtlStringCbPrintfW(n, sizeof n, L"Ch%ukHz", ch); Put(n, us ? (ULONG)((ULONGLONG)count * 1000 / us) : 0);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING reg)
{
    driver->DriverUnload = Unload;
    RtlInitEmptyUnicodeString(&ParamsPath, ParamsBuf, sizeof ParamsBuf);
    RtlAppendUnicodeStringToString(&ParamsPath, reg);
    RtlAppendUnicodeToString(&ParamsPath, L"\\Parameters");
    RtlCreateRegistryKey(RTL_REGISTRY_ABSOLUTE, ParamsPath.Buffer);
    Put(L"Stage", 1);

    volatile ULONG *grf = Map(PMU1_GRF, 0x1000);
    if (!grf) { Put(L"Stage", 0xE1); return STATUS_SUCCESS; }
    ULONG os[8];
    for (int i = 0; i < 8; i++) {
        WCHAR n[16];
        os[i] = grf[(0x200 + i * 4) / 4];
        RtlStringCbPrintfW(n, sizeof n, L"OsReg%d", i); Put(n, os[i]);
    }
    MmUnmapIoSpace((PVOID)grf, 0x1000);
    ULONG type = ((os[3] >> 28) & 0xf) >= 3 ? (((os[2] >> 13) & 7) | (((os[3] >> 12) & 3) << 3)) : ((os[2] >> 13) & 7);
    ULONG chmask = ((os[2] >> 28) & 3) | (((os[4] >> 28) & 3) << 2);
    Put(L"DramType", type);         /* 9 = LPDDR5 */
    Put(L"ChannelMask", chmask);
    Put(L"Lp5Ckr", os[6] & 1);
    Put(L"Lp5BankMode", (os[6] >> 1) & 3);
    Put(L"Stage", 2);

    volatile ULONG *cru = Map(CRU, 0x1000);
    if (!cru) { Put(L"Stage", 0xE2); return STATUS_SUCCESS; }
    ULONG gate = cru[CRU_GATE21 / 4];
    MmUnmapIoSpace((PVOID)cru, 0x1000);
    Put(L"CruGate21", gate);
    Put(L"Stage", 3);

    static const ULONG gatebit[2] = {1, 14};
    for (ULONG ch = 0; ch < 2; ch++) {
        WCHAR n[24];
        if (!(chmask & (1u << ch))) continue;
        if ((gate & 1) || (gate & (1u << gatebit[ch]))) {     /* gated: never touch */
            RtlStringCbPrintfW(n, sizeof n, L"Ch%uGated", ch); Put(n, 1);
            continue;
        }
        volatile ULONG *mon = Map(DFI_CH0 + ch * DFI_CH_STRIDE, 0x1000);
        if (!mon) continue;
        Measure(mon, ch, type == 9, (os[6] >> 1) & 3);
        MmUnmapIoSpace((PVOID)mon, 0x1000);
    }
    Put(L"Stage", 4);
    return STATUS_SUCCESS;
}
