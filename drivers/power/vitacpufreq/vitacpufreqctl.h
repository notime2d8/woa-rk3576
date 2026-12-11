// What vitacpufreq tells a program that asks (1.0.0.11): the VitaControl
// Performance page. Open the device interface and send IOCTL_VITACPUFREQ_STATUS
// with a struct vitacpufreq_status as the output buffer.
#pragma once

// {6B1F4A0E-93C2-4D57-8E1B-2A7C5D90F3E4}
DEFINE_GUID(GUID_DEVINTERFACE_VITACPUFREQ, 0x6b1f4a0e, 0x93c2, 0x4d57, 0x8e, 0x1b, 0x2a, 0x7c, 0x5d, 0x90, 0xf3, 0xe4);

#define IOCTL_VITACPUFREQ_STATUS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

#define VITACPUFREQ_UNKNOWN 0xFFFFFFFFu

struct vitacpufreq_status {
    unsigned int size;            // sizeof(struct vitacpufreq_status)
    unsigned int running;         // 0: the governor is stopped
    unsigned int cpu_mhz[2];      // little (A53), big (A72): now
    unsigned int cpu_load[2];     // percent, mean of the last second
    unsigned int cpu_rail_mv[2];
    int temp_c;                   // hottest SoC sensor; -273 unknown
    unsigned int gpu_mhz;         // 0: the GPU is left to the graphics driver (GpuMaxMhz not set)
    unsigned int gpu_cap_mhz;     // the most it may go now (GpuMaxMhz, less when hot)
    unsigned int gpu_rail_mv;
    unsigned int gpu_busy;        // percent, mean of the last second; VITACPUFREQ_UNKNOWN: no answer from the Mali driver
};
