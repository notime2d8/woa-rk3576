# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([switch]$Watch)

if (-not ('VitaBatteryFirmware' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;

public static class VitaBatteryFirmware
{
    [StructLayout(LayoutKind.Sequential, Pack = 4)]
    private struct TokenPrivileges
    {
        public uint Count;
        public long Luid;
        public uint Attributes;
    }

    [DllImport("kernel32.dll")]
    private static extern IntPtr GetCurrentProcess();

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr handle);

    [DllImport("advapi32.dll", SetLastError = true)]
    private static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);

    [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool LookupPrivilegeValue(string system, string name, out long luid);

    [DllImport("advapi32.dll", SetLastError = true)]
    private static extern bool AdjustTokenPrivileges(IntPtr token, bool disableAll,
        ref TokenPrivileges state, uint bufferSize, out TokenPrivileges previous, out uint resultSize);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern uint GetFirmwareEnvironmentVariable(string name, string guid,
        [Out] byte[] data, uint size);

    public static byte[] Read()
    {
        const uint TokenQueryAndAdjustPrivileges = 0x28;
        const uint PrivilegeEnabled = 2;
        IntPtr token;
        if (!OpenProcessToken(GetCurrentProcess(), TokenQueryAndAdjustPrivileges, out token))
            throw new Win32Exception(Marshal.GetLastWin32Error());

        try
        {
            TokenPrivileges request = new TokenPrivileges();
            request.Count = 1;
            request.Attributes = PrivilegeEnabled;
            if (!LookupPrivilegeValue(null, "SeSystemEnvironmentPrivilege", out request.Luid))
                throw new Win32Exception(Marshal.GetLastWin32Error());

            uint size = (uint)Marshal.SizeOf(typeof(TokenPrivileges));
            TokenPrivileges previous;
            uint ignored;
            bool changed = AdjustTokenPrivileges(token, false, ref request, size, out previous, out ignored);
            int error = Marshal.GetLastWin32Error();
            if (!changed || error != 0)
                throw new Win32Exception(error);

            try
            {
                byte[] data = new byte[16];
                uint length = GetFirmwareEnvironmentVariable("VitaProBatteryStatus",
                    "{59622194-b778-4bd0-99ba-df60ec7878be}", data, (uint)data.Length);
                if (length == 0)
                    throw new Win32Exception(Marshal.GetLastWin32Error());
                if (length != data.Length || BitConverter.ToUInt32(data, 0) != 1)
                    throw new InvalidOperationException("Unexpected Vita Pro battery telemetry format.");
                return data;
            }
            finally
            {
                AdjustTokenPrivileges(token, false, ref previous, size, out request, out ignored);
            }
        }
        finally
        {
            CloseHandle(token);
        }
    }
}
'@
}

do {
    $data = [VitaBatteryFirmware]::Read()
    $flags = [BitConverter]::ToUInt32($data, 12)
    $source = 'Battery'
    $state = 'Discharging'
    if ($flags -band 1) {
        $source = 'External power'
        $state = 'Idle'
        if ($flags -band 2) { $state = 'Charging' }
        if ($flags -band 4) { $state = 'Charge complete' }
    }
    [pscustomobject]@{
        Time = Get-Date
        Percent = [BitConverter]::ToUInt32($data, 4) / 100
        Millivolts = [BitConverter]::ToUInt32($data, 8)
        Source = $source
        State = $state
    }
    if ($Watch) { Start-Sleep -Seconds 2 }
} while ($Watch)
