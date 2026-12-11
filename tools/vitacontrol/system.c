// SPDX-License-Identifier: GPL-2.0-only
//
// Windows settings the panel changes. Everything here uses Windows' own
// interfaces; nothing is Vita-specific except the hardware IDs and the
// vitacpufreq settings.
#include "vitacontrol.h"
#include <cfgmgr32.h>
#include <setupapi.h>
#include <initguid.h>
#include <winioctl.h>
#include "../../drivers/power/vitacpufreq/vitacpufreqctl.h"
#include <powrprof.h>
#include <shellapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <pdh.h>
#include <pdhmsg.h>

// ---- Helpers --------------------------------------------------------------

BOOL EnablePrivilege(const wchar_t *name)
{
    HANDLE token;
    TOKEN_PRIVILEGES tp = {0};
    BOOL ok = FALSE;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        if (LookupPrivilegeValueW(NULL, name, &tp.Privileges[0].Luid)) {
            ok = AdjustTokenPrivileges(token, FALSE, &tp, 0, NULL, NULL) &&
                 GetLastError() == ERROR_SUCCESS;
        }
        CloseHandle(token);
    }
    return ok;
}

static BOOL RegGetDword(HKEY root, const wchar_t *path, const wchar_t *name, DWORD *value)
{
    DWORD size = sizeof(*value);
    return RegGetValueW(root, path, name, RRF_RT_REG_DWORD, NULL, value, &size) == ERROR_SUCCESS;
}

static BOOL RegSetDword(HKEY root, const wchar_t *path, const wchar_t *name, DWORD value)
{
    HKEY key;
    LONG status = RegCreateKeyExW(root, path, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL);
    if (status == ERROR_SUCCESS) {
        status = RegSetValueExW(key, name, 0, REG_DWORD, (const BYTE *)&value, sizeof(value));
        RegCloseKey(key);
    }
    return status == ERROR_SUCCESS;
}

static BOOL RegDelete(HKEY root, const wchar_t *path, const wchar_t *name)
{
    LONG status = RegDeleteKeyValueW(root, path, name);
    return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
}

// ---- Displays ---------------------------------------------------------------

static void DisplayName(const wchar_t *gdiName, wchar_t *name, int length, int index)
{
    UINT32 paths = 0, modes = 0;
    wsprintfW(name, L"Display %d", index + 1);
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths, &modes) != ERROR_SUCCESS) {
        return;
    }
    DISPLAYCONFIG_PATH_INFO *path = HeapAlloc(GetProcessHeap(), 0, paths * sizeof(*path));
    DISPLAYCONFIG_MODE_INFO *mode = HeapAlloc(GetProcessHeap(), 0, modes * sizeof(*mode));
    if (path != NULL && mode != NULL &&
        QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths, path, &modes, mode, NULL) == ERROR_SUCCESS) {
        for (UINT32 i = 0; i < paths; ++i) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {0};
            source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            source.header.size = sizeof(source);
            source.header.adapterId = path[i].sourceInfo.adapterId;
            source.header.id = path[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
                lstrcmpiW(source.viewGdiDeviceName, gdiName) != 0) {
                continue;
            }
            switch (path[i].targetInfo.outputTechnology) {
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI:
                lstrcpynW(name, L"HDMI", length);
                break;
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL:
            case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_USB_TUNNEL:
                lstrcpynW(name, L"DisplayPort (USB-C)", length);
                break;
            default:
                // The Mali driver reports the DSI panel as internal or other.
                lstrcpynW(name, L"Built-in screen", length);
                break;
            }
            break;
        }
    }
    HeapFree(GetProcessHeap(), 0, path);
    HeapFree(GetProcessHeap(), 0, mode);
}

int DisplayList(DisplayInfo *out, int max)
{
    int count = 0;
    DISPLAY_DEVICEW device = {.cb = sizeof(device)};
    for (DWORD d = 0; count < max && EnumDisplayDevicesW(NULL, d, &device, 0); ++d, device.cb = sizeof(device)) {
        if (!(device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
            continue;
        }
        DisplayInfo *info = &out[count];
        DEVMODEW dm = {.dmSize = sizeof(dm)};
        ZeroMemory(info, sizeof(*info));
        lstrcpynW(info->device, device.DeviceName, ARRAYSIZE(info->device));
        info->primary = (device.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
        if (!EnumDisplaySettingsExW(device.DeviceName, ENUM_CURRENT_SETTINGS, &dm, 0)) {
            continue;
        }
        info->width = dm.dmPelsWidth;
        info->height = dm.dmPelsHeight;
        info->hz = dm.dmDisplayFrequency;
        BOOL rotated = dm.dmDisplayOrientation == DMDO_90 || dm.dmDisplayOrientation == DMDO_270;
        DisplayName(device.DeviceName, info->name, ARRAYSIZE(info->name), count);

        for (DWORD m = 0; EnumDisplaySettingsExW(device.DeviceName, m, &dm, 0); ++m, dm.dmSize = sizeof(dm)) {
            if (dm.dmBitsPerPel != 32 || dm.dmPelsWidth < 640) {
                continue;
            }
            int w = dm.dmPelsWidth, h = dm.dmPelsHeight, hz = dm.dmDisplayFrequency;
            // Modes are listed unrotated; show them the way the screen is turned.
            if (rotated && (w > h) != (info->width > info->height)) {
                int t = w; w = h; h = t;
            }
            BOOL seen = FALSE;
            for (int k = 0; k < info->modeCount; ++k) {
                if (info->modes[k].width == w && info->modes[k].height == h && info->modes[k].hz == hz) {
                    seen = TRUE;
                }
            }
            if (!seen && info->modeCount < (int)ARRAYSIZE(info->modes)) {
                info->modes[info->modeCount].width = w;
                info->modes[info->modeCount].height = h;
                info->modes[info->modeCount].hz = hz;
                ++info->modeCount;
            }
        }
        // Largest first, then the fastest refresh.
        for (int a = 1; a < info->modeCount; ++a) {
            for (int b = a; b > 0; --b) {
                long long x = (long long)info->modes[b].width * info->modes[b].height * 1000 + info->modes[b].hz;
                long long y = (long long)info->modes[b - 1].width * info->modes[b - 1].height * 1000 + info->modes[b - 1].hz;
                if (x <= y) {
                    break;
                }
                int tw = info->modes[b].width, th = info->modes[b].height, thz = info->modes[b].hz;
                info->modes[b] = info->modes[b - 1];
                info->modes[b - 1].width = tw;
                info->modes[b - 1].height = th;
                info->modes[b - 1].hz = thz;
            }
        }
        ++count;
    }
    return count;
}

BOOL DisplaySetMode(const wchar_t *device, int width, int height, int hz)
{
    DEVMODEW dm = {.dmSize = sizeof(dm)};
    if (!EnumDisplaySettingsExW(device, ENUM_CURRENT_SETTINGS, &dm, 0)) {
        return FALSE;
    }
    dm.dmPelsWidth = width;
    dm.dmPelsHeight = height;
    dm.dmDisplayFrequency = hz;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYORIENTATION;
    LONG result = ChangeDisplaySettingsExW(device, &dm, NULL, CDS_TEST, NULL);
    if (result == DISP_CHANGE_SUCCESSFUL) {
        result = ChangeDisplaySettingsExW(device, &dm, NULL, CDS_UPDATEREGISTRY | CDS_GLOBAL, NULL);
    }
    return result == DISP_CHANGE_SUCCESSFUL;
}

// The built-in panel is a portrait panel mounted a quarter turn round: DMDO_90
// is upright on the Vita. Windows puts it back to DMDO_DEFAULT (portrait) when
// the motion sensors go away, and leaves it wherever it was when they come
// back while the Vita lies flat.
BOOL DisplaySetLandscape(void)
{
    DISPLAY_DEVICEW device = {.cb = sizeof(device)};
    for (DWORD d = 0; EnumDisplayDevicesW(NULL, d, &device, 0); ++d, device.cb = sizeof(device)) {
        DEVMODEW dm = {.dmSize = sizeof(dm)};
        if (!(device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ||
            !EnumDisplaySettingsExW(device.DeviceName, ENUM_CURRENT_SETTINGS, &dm, 0)) {
            continue;
        }
        if (!((dm.dmPelsWidth == 1080 && dm.dmPelsHeight == 1920) ||
              (dm.dmPelsWidth == 1920 && dm.dmPelsHeight == 1080))) {
            continue; // not the panel at its own resolution
        }
        if (dm.dmDisplayOrientation == DMDO_90) {
            return TRUE;
        }
        dm.dmPelsWidth = 1920;
        dm.dmPelsHeight = 1080;
        dm.dmDisplayOrientation = DMDO_90;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYORIENTATION;
        LONG result = ChangeDisplaySettingsExW(device.DeviceName, &dm, NULL, CDS_TEST, NULL);
        if (result == DISP_CHANGE_SUCCESSFUL) {
            result = ChangeDisplaySettingsExW(device.DeviceName, &dm, NULL, CDS_UPDATEREGISTRY | CDS_GLOBAL, NULL);
        }
        return result == DISP_CHANGE_SUCCESSFUL;
    }
    return FALSE;
}

BOOL DisplaySetProjection(int topology)
{
    static const UINT32 flags[] = {SDC_TOPOLOGY_INTERNAL, SDC_TOPOLOGY_CLONE, SDC_TOPOLOGY_EXTEND,
                                   SDC_TOPOLOGY_EXTERNAL};
    if (topology < 0 || topology > 3) {
        return FALSE;
    }
    return SetDisplayConfig(0, NULL, 0, NULL, SDC_APPLY | flags[topology]) == ERROR_SUCCESS;
}

int DisplayGetProjection(void)
{
    UINT32 paths = 0, modes = 0;
    DISPLAYCONFIG_TOPOLOGY_ID id = 0;
    int result = -1;
    if (GetDisplayConfigBufferSizes(QDC_DATABASE_CURRENT, &paths, &modes) != ERROR_SUCCESS) {
        return -1;
    }
    DISPLAYCONFIG_PATH_INFO *path = HeapAlloc(GetProcessHeap(), 0, (paths + 1) * sizeof(*path));
    DISPLAYCONFIG_MODE_INFO *mode = HeapAlloc(GetProcessHeap(), 0, (modes + 1) * sizeof(*mode));
    if (path != NULL && mode != NULL &&
        QueryDisplayConfig(QDC_DATABASE_CURRENT, &paths, path, &modes, mode, &id) == ERROR_SUCCESS) {
        result = id == DISPLAYCONFIG_TOPOLOGY_INTERNAL ? 0 : id == DISPLAYCONFIG_TOPOLOGY_CLONE ? 1
               : id == DISPLAYCONFIG_TOPOLOGY_EXTEND ? 2 : id == DISPLAYCONFIG_TOPOLOGY_EXTERNAL ? 3 : -1;
    }
    HeapFree(GetProcessHeap(), 0, path);
    HeapFree(GetProcessHeap(), 0, mode);
    return result;
}

// ---- Brightness -------------------------------------------------------------
// The Mali driver implements Windows' brightness interface for the built-in
// panel, so the power setting (what the Settings slider writes) is the level
// and \\.\LCD answers only when that interface is there.

#define VC_IOCTL_VIDEO_QUERY_SUPPORTED_BRIGHTNESS CTL_CODE(FILE_DEVICE_VIDEO, 0x125, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define VC_IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS CTL_CODE(FILE_DEVICE_VIDEO, 0x126, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define VC_IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS CTL_CODE(FILE_DEVICE_VIDEO, 0x127, METHOD_BUFFERED, FILE_ANY_ACCESS)

static const GUID SubVideo = {0x7516b95f, 0xf776, 0x4464, {0x8c, 0x53, 0x06, 0x16, 0x7f, 0x40, 0xcc, 0x99}};
static const GUID VideoBrightness = {0xaded5e82, 0xb909, 0x4619, {0x99, 0x49, 0xf5, 0xd7, 0x1d, 0xac, 0x0b, 0xcb}};

static HANDLE OpenLcd(void)
{
    return CreateFileW(L"\\\\.\\LCD", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL, OPEN_EXISTING, 0, NULL);
}

BOOL BrightnessAvailable(void)
{
    BYTE levels[256];
    DWORD got = 0;
    HANDLE lcd = OpenLcd();
    if (lcd == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    BOOL ok = DeviceIoControl(lcd, VC_IOCTL_VIDEO_QUERY_SUPPORTED_BRIGHTNESS, NULL, 0, levels,
                              sizeof(levels), &got, NULL) && got > 0;
    CloseHandle(lcd);
    return ok;
}

static BOOL OnBattery(void)
{
    SYSTEM_POWER_STATUS power;
    return GetSystemPowerStatus(&power) && power.ACLineStatus == 0;
}

int BrightnessGet(void)
{
    BYTE current[3] = {0};
    DWORD got = 0;
    HANDLE lcd = OpenLcd();
    if (lcd != INVALID_HANDLE_VALUE) {
        BOOL ok = DeviceIoControl(lcd, VC_IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS, NULL, 0, current,
                                  sizeof(current), &got, NULL);
        CloseHandle(lcd);
        if (ok && got >= 3) {
            return OnBattery() ? current[2] : current[1];
        }
    }
    GUID *scheme = NULL;
    DWORD value = 0;
    if (PowerGetActiveScheme(NULL, &scheme) == ERROR_SUCCESS) {
        if (OnBattery()) {
            PowerReadDCValueIndex(NULL, scheme, &SubVideo, &VideoBrightness, &value);
        } else {
            PowerReadACValueIndex(NULL, scheme, &SubVideo, &VideoBrightness, &value);
        }
        LocalFree(scheme);
        return (int)value;
    }
    return -1;
}

BOOL BrightnessSet(int percent)
{
    GUID *scheme = NULL;
    BOOL ok = FALSE;
    if (percent < 10) percent = 10; // the driver's lowest level
    if (percent > 100) percent = 100;
    if (PowerGetActiveScheme(NULL, &scheme) == ERROR_SUCCESS) {
        ok = PowerWriteACValueIndex(NULL, scheme, &SubVideo, &VideoBrightness, percent) == ERROR_SUCCESS &&
             PowerWriteDCValueIndex(NULL, scheme, &SubVideo, &VideoBrightness, percent) == ERROR_SUCCESS &&
             PowerSetActiveScheme(NULL, scheme) == ERROR_SUCCESS;
        LocalFree(scheme);
    }
    // Apply at once as well, in case the power manager waits.
    HANDLE lcd = OpenLcd();
    if (lcd != INVALID_HANDLE_VALUE) {
        BYTE level[3] = {3 /* AC and DC */, (BYTE)percent, (BYTE)percent};
        DWORD got;
        ok = DeviceIoControl(lcd, VC_IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS, level, sizeof(level), NULL, 0,
                             &got, NULL) || ok;
        CloseHandle(lcd);
    }
    return ok;
}

// ---- Volume -----------------------------------------------------------------

static const GUID VcClsidMMDeviceEnumerator = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const GUID VcIidMMDeviceEnumerator = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const GUID VcIidAudioEndpointVolume = {0x5cdf2c82, 0x841e, 0x4546, {0x97, 0x22, 0x0c, 0xf7, 0x40, 0x78, 0x22, 0x9a}};

static IAudioEndpointVolume *OpenVolume(void)
{
    IMMDeviceEnumerator *enumerator = NULL;
    IMMDevice *device = NULL;
    IAudioEndpointVolume *volume = NULL;
    if (FAILED(CoCreateInstance(&VcClsidMMDeviceEnumerator, NULL, CLSCTX_ALL, &VcIidMMDeviceEnumerator,
                                (void **)&enumerator))) {
        return NULL;
    }
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(enumerator, eRender, eMultimedia, &device))) {
        IMMDevice_Activate(device, &VcIidAudioEndpointVolume, CLSCTX_ALL, NULL, (void **)&volume);
        IMMDevice_Release(device);
    }
    IMMDeviceEnumerator_Release(enumerator);
    return volume;
}

BOOL VolumeGet(int *percent, BOOL *muted)
{
    IAudioEndpointVolume *volume = OpenVolume();
    float level = 0;
    BOOL mute = FALSE;
    if (volume == NULL) {
        return FALSE;
    }
    BOOL ok = SUCCEEDED(IAudioEndpointVolume_GetMasterVolumeLevelScalar(volume, &level)) &&
              SUCCEEDED(IAudioEndpointVolume_GetMute(volume, &mute));
    IAudioEndpointVolume_Release(volume);
    *percent = (int)(level * 100.0f + 0.5f);
    *muted = mute;
    return ok;
}

BOOL VolumeSet(int percent)
{
    IAudioEndpointVolume *volume = OpenVolume();
    if (volume == NULL) {
        return FALSE;
    }
    BOOL ok = SUCCEEDED(IAudioEndpointVolume_SetMasterVolumeLevelScalar(volume, percent / 100.0f, NULL));
    IAudioEndpointVolume_Release(volume);
    return ok;
}

BOOL VolumeMute(BOOL mute)
{
    IAudioEndpointVolume *volume = OpenVolume();
    if (volume == NULL) {
        return FALSE;
    }
    BOOL ok = SUCCEEDED(IAudioEndpointVolume_SetMute(volume, mute, NULL));
    IAudioEndpointVolume_Release(volume);
    return ok;
}

// ---- Power mode -------------------------------------------------------------
// Windows 11's "Power mode" (Settings > System > Power): an overlay scheme,
// set through powrprof's PowerSetActiveOverlayScheme as Settings does.

static const GUID PowerModes[3] = {
    {0x961cc777, 0x2547, 0x4f9d, {0x81, 0x74, 0x7d, 0x86, 0x18, 0x1b, 0x8a, 0x7a}}, // best efficiency
    {0},                                                                           // balanced
    {0xded574b5, 0x45a0, 0x4f42, {0x87, 0x37, 0x46, 0x34, 0x5c, 0x09, 0xc2, 0x38}}, // best performance
};

typedef DWORD(WINAPI *OverlayFn)(GUID *);

static FARPROC Powrprof(const char *name)
{
    HMODULE dll = GetModuleHandleW(L"powrprof.dll");
    if (dll == NULL) {
        dll = LoadLibraryW(L"powrprof.dll");
    }
    return dll ? GetProcAddress(dll, name) : NULL;
}

int PowerModeGet(void)
{
    OverlayFn get = (OverlayFn)(void *)Powrprof("PowerGetEffectiveOverlayScheme");
    GUID current;
    if (get == NULL || get(&current) != ERROR_SUCCESS) {
        return -1;
    }
    for (int i = 0; i < 3; ++i) {
        if (IsEqualGUID(&current, &PowerModes[i])) {
            return i;
        }
    }
    return 1;
}

BOOL PowerModeSet(int mode)
{
    OverlayFn set = (OverlayFn)(void *)Powrprof("PowerSetActiveOverlayScheme");
    GUID scheme;
    if (set == NULL || mode < 0 || mode > 2) {
        return FALSE;
    }
    scheme = PowerModes[mode];
    return set(&scheme) == ERROR_SUCCESS;
}

// ---- Devices ----------------------------------------------------------------

// The first present device whose instance ID starts with the hardware ID
// (ACPI IDs are the instance ID's first two parts).
static BOOL FindDevice(const wchar_t *hardwareId, DEVINST *devinst)
{
    wchar_t list[8192];
    if (CM_Get_Device_ID_ListW(L"ACPI", list, ARRAYSIZE(list), CM_GETIDLIST_FILTER_ENUMERATOR |
                               CM_GETIDLIST_FILTER_PRESENT) != CR_SUCCESS) {
        return FALSE;
    }
    int length = lstrlenW(hardwareId);
    for (wchar_t *id = list; *id; id += lstrlenW(id) + 1) {
        if (CompareStringOrdinal(id, length, hardwareId, length, TRUE) == CSTR_EQUAL && id[length] == L'\\') {
            return CM_Locate_DevNodeW(devinst, id, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS;
        }
    }
    return FALSE;
}

int DeviceGetEnabled(const wchar_t *hardwareId)
{
    DEVINST devinst;
    ULONG status = 0, problem = 0;
    if (!FindDevice(hardwareId, &devinst)) {
        return -1;
    }
    if (CM_Get_DevNode_Status(&status, &problem, devinst, 0) != CR_SUCCESS) {
        return -1;
    }
    return ((status & DN_HAS_PROBLEM) && problem == CM_PROB_DISABLED) ? 0 : 1;
}

BOOL DeviceSetEnabled(const wchar_t *hardwareId, BOOL enable)
{
    DEVINST devinst;
    if (!FindDevice(hardwareId, &devinst)) {
        return FALSE;
    }
    if (enable) {
        return CM_Enable_DevNode(devinst, 0) == CR_SUCCESS;
    }
    return CM_Disable_DevNode(devinst, CM_DISABLE_UI_NOT_OK | CM_DISABLE_PERSIST) == CR_SUCCESS;
}

// Motion sensors on or off without a restart (vitaacc 1.0.0.19): the driver
// looks at VitaAccMuted in its "Device Parameters" key once a second and,
// while it is set, reports a Vita held still the normal way up. Windows
// refuses to disable the device while it runs, and takes the screen to
// portrait when the sensors go away.
static BOOL MotionKey(REGSAM access, HKEY *key)
{
    DEVINST devinst;
    return FindDevice(HWID_MOTION, &devinst) &&
           CM_Open_DevNode_Key(devinst, access, 0, RegDisposition_OpenAlways, key, CM_REGISTRY_HARDWARE) == CR_SUCCESS;
}

int MotionGet(void) // 1 on, 0 off, -1 no vitaacc
{
    HKEY key;
    DWORD muted = 0, size = sizeof(muted);
    int enabled = DeviceGetEnabled(HWID_MOTION);
    if (enabled <= 0) {
        return enabled;
    }
    if (MotionKey(KEY_QUERY_VALUE, &key)) {
        RegQueryValueExW(key, L"VitaAccMuted", NULL, NULL, (BYTE *)&muted, &size);
        RegCloseKey(key);
    }
    return muted ? 0 : 1;
}

BOOL MotionSet(BOOL on)
{
    HKEY key;
    DWORD muted = on ? 0 : 1;
    DEVINST devinst;
    if (FindDevice(HWID_MOTION, &devinst)) {
        // Undo a switch-off stored by VitaControl 1.0.19 and earlier, which
        // disabled the device and took effect at the next restart.
        CM_Enable_DevNode(devinst, 0);
    }
    if (!MotionKey(KEY_SET_VALUE, &key)) {
        return FALSE;
    }
    LSTATUS result = RegSetValueExW(key, L"VitaAccMuted", 0, REG_DWORD, (const BYTE *)&muted, sizeof(muted));
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

BOOL DeviceRestart(const wchar_t *hardwareId)
{
    DEVINST devinst;
    if (!FindDevice(hardwareId, &devinst)) {
        return FALSE;
    }
    // The way Device Manager and pnputil /restart-device do it. (Disable then
    // enable with cfgmgr32 did not restart vitacpufreq: 1.0.14.)
    wchar_t id[MAX_DEVICE_ID_LEN];
    BOOL ok = FALSE;
    if (CM_Get_Device_IDW(devinst, id, ARRAYSIZE(id), 0) == CR_SUCCESS) {
        HDEVINFO set = SetupDiCreateDeviceInfoList(NULL, NULL);
        if (set != INVALID_HANDLE_VALUE) {
            SP_DEVINFO_DATA dev = {sizeof(dev)};
            SP_PROPCHANGE_PARAMS change = {{sizeof(SP_CLASSINSTALL_HEADER), DIF_PROPERTYCHANGE}, DICS_PROPCHANGE,
                                           DICS_FLAG_CONFIGSPECIFIC, 0};
            ok = SetupDiOpenDeviceInfoW(set, id, NULL, 0, &dev) &&
                 SetupDiSetClassInstallParamsW(set, &dev, &change.ClassInstallHeader, sizeof(change)) &&
                 SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &dev);
            SetupDiDestroyDeviceInfoList(set);
        }
    }
    if (ok) {
        return TRUE;
    }
    if (CM_Disable_DevNode(devinst, CM_DISABLE_UI_NOT_OK) != CR_SUCCESS) {
        return FALSE;
    }
    return CM_Enable_DevNode(devinst, 0) == CR_SUCCESS;
}

// ---- CPU and GPU limits -----------------------------------------------------

#define CPU_NORMAL_MAX_MHZ 1800

#define CPUFREQ_PARAMS L"SYSTEM\\CurrentControlSet\\Services\\vitacpufreq\\Parameters"

BOOL CpuFreqPresent(wchar_t *stage, int stageLength)
{
    DEVINST devinst;
    HKEY key;
    stage[0] = 0;
    if (!FindDevice(HWID_CPUFREQ, &devinst)) {
        return FALSE;
    }
    if (CM_Open_DevNode_Key(devinst, KEY_READ, 0, RegDisposition_OpenExisting, &key, CM_REGISTRY_HARDWARE) ==
        CR_SUCCESS) {
        DWORD size = stageLength * sizeof(wchar_t);
        if (RegGetValueW(key, NULL, L"CpuFreqStage", RRF_RT_REG_SZ, NULL, stage, &size) != ERROR_SUCCESS) {
            stage[0] = 0;
        }
        RegCloseKey(key);
    }
    return TRUE;
}

int CpuMaxGet(BOOL big)
{
    DWORD value = 0;
    RegGetDword(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, big ? L"MaxMhzBig" : L"MaxMhzLittle", &value);
    return (int)value;
}

BOOL CpuMaxSet(int littleMhz, int bigMhz)
{
    BOOL ok = TRUE;
    ok &= littleMhz ? RegSetDword(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"MaxMhzLittle", littleMhz)
                    : RegDelete(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"MaxMhzLittle");
    ok &= bigMhz ? RegSetDword(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"MaxMhzBig", bigMhz)
                 : RegDelete(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"MaxMhzBig");
    // vitacpufreq reads its settings when it starts; it parks both clusters
    // at 1200 MHz while it restarts.
    return ok && DeviceRestart(HWID_CPUFREQ);
}

int GpuMhzGet(void)
{
    DWORD value = 0;
    RegGetDword(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"GpuMaxMhz", &value);
    return (int)value;
}

BOOL GpuMhzSet(int mhz)
{
    BOOL ok = mhz ? RegSetDword(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"GpuMaxMhz", mhz)
                  : RegDelete(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"GpuMaxMhz");
    // The driver puts the GPU back as it found it when it stops, then sets the new speed.
    return ok && DeviceRestart(HWID_CPUFREQ);
}

// Opened and closed each time: a handle left open would hold up the driver restarts above.
BOOL CpuFreqStatus(struct vitacpufreq_status *status)
{
    wchar_t list[512];
    DWORD got = 0;
    if (CM_Get_Device_Interface_ListW((LPGUID)&GUID_DEVINTERFACE_VITACPUFREQ, NULL, list, ARRAYSIZE(list),
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || list[0] == 0) {
        return FALSE;
    }
    HANDLE device = CreateFileW(list, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (device == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    BOOL ok = DeviceIoControl(device, IOCTL_VITACPUFREQ_STATUS, NULL, 0, status, sizeof(*status), &got, NULL) &&
              got == sizeof(*status) && status->size == sizeof(*status);
    CloseHandle(device);
    return ok;
}

BOOL GpuScaleGet(void)
{
    DWORD value = 1;
    RegGetDword(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"GpuScale", &value);
    return value != 0;
}

BOOL GpuScaleSet(BOOL on)
{
    BOOL ok = on ? RegDelete(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"GpuScale")
                 : RegSetDword(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"GpuScale", 0);
    return ok && DeviceRestart(HWID_CPUFREQ);
}

BOOL CpuHighGet(void)
{
    DWORD value = 0;
    RegGetDword(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"HighSpeeds", &value);
    return value == 1;
}

BOOL CpuHighSet(BOOL on)
{
    int little = CpuMaxGet(FALSE), big = CpuMaxGet(TRUE);
    if (on) {
        little = 2016;
        big = 2208;
    } else {
        little = little > CPU_NORMAL_MAX_MHZ ? 0 : little;
        big = big > CPU_NORMAL_MAX_MHZ ? 0 : big;
    }
    BOOL ok = on ? RegSetDword(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"HighSpeeds", 1)
                 : RegDelete(HKEY_LOCAL_MACHINE, CPUFREQ_PARAMS, L"HighSpeeds");
    return CpuMaxSet(little, big) && ok;   // CpuMaxSet restarts the driver, which reads all three
}

#define RK3576_SETUP_GUID L"{8B4F2E3D-AC5E-4F9B-C2D6-3E7E9F1B4D8C}"

int GpuRailGet(void)
{
    BYTE value = 0;
    DWORD attributes = 0;
    EnablePrivilege(SE_SYSTEM_ENVIRONMENT_NAME);
    if (GetFirmwareEnvironmentVariableExW(L"GpuRail775", RK3576_SETUP_GUID, &value, 1, &attributes) != 1) {
        return -1;
    }
    return value ? 1 : 0;
}

BOOL GpuRailSet(int value)
{
    BYTE byte = value ? 1 : 0;
    EnablePrivilege(SE_SYSTEM_ENVIRONMENT_NAME);
    return SetFirmwareEnvironmentVariableExW(L"GpuRail775", RK3576_SETUP_GUID, &byte, 1,
                                             7 /* non-volatile, boot service, runtime */);
}

// ---- Charge limit ---------------------------------------------------------

#define VITA_USB_PORT_GUID L"{3cd950e1-0d53-49d8-ab2c-e8614b1579cf}"
#define VC_SETTINGS L"SOFTWARE\\VitaControl"

int ChargeLimitGet(BOOL *holding)
{
    BYTE state[8] = {0};
    DWORD attributes = 0;
    if (holding) {
        *holding = FALSE;
    }
    EnablePrivilege(SE_SYSTEM_ENVIRONMENT_NAME);
    // The firmware answers with eight bytes; anything else is a stored
    // variable on a firmware that does not act on it.
    if (GetFirmwareEnvironmentVariableExW(L"VitaProChargeLimit", VITA_USB_PORT_GUID, state, sizeof(state),
                                          &attributes) != sizeof(state)) {
        return -1;
    }
    if (holding) {
        *holding = state[1] != 0;
    }
    return state[0];
}

static BOOL ChargeLimitWrite(int percent)
{
    BYTE byte = (BYTE)percent;
    EnablePrivilege(SE_SYSTEM_ENVIRONMENT_NAME);
    return SetFirmwareEnvironmentVariableExW(L"VitaProChargeLimit", VITA_USB_PORT_GUID, &byte, 1,
                                             7 /* non-volatile, boot service, runtime */);
}

BOOL ChargeLimitSet(int percent)
{
    if (percent != 0 && (percent < 50 || percent > 99)) {
        return FALSE;
    }
    if (!ChargeLimitWrite(percent)) {
        return FALSE;
    }
    RegSetDword(HKEY_LOCAL_MACHINE, VC_SETTINGS, L"ChargeLimit", (DWORD)percent);
    return TRUE;
}

void ChargeLimitRestore(void)
{
    DWORD saved = 0;
    int now = ChargeLimitGet(NULL);
    if (now < 0 || !RegGetDword(HKEY_LOCAL_MACHINE, VC_SETTINGS, L"ChargeLimit", &saved)) {
        return;
    }
    if ((saved == 0 || (saved >= 50 && saved <= 99)) && (int)saved != now) {
        ChargeLimitWrite((int)saved);
    }
}

// ---- Rotation and Game Bar --------------------------------------------------

#define CODEC_PARAMETERS L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\RKCP8388\\0\\Device Parameters"

int SpeakerBoostGet(void)
{
    DWORD value = 0;
    HKEY key;
    // The key is there once the codec's driver has started; the value is not
    // until the switch is first used.
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, CODEC_PARAMETERS, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return -1;
    }
    RegCloseKey(key);
    RegGetDword(HKEY_LOCAL_MACHINE, CODEC_PARAMETERS, L"SpeakerBoost", &value);
    return value == 1;
}

BOOL SpeakerBoostSet(BOOL on)
{
    return RegSetDword(HKEY_LOCAL_MACHINE, CODEC_PARAMETERS, L"SpeakerBoost", on ? 1 : 0);
}

// The audio codec driver's version, read from its driver key: TRUE when it is
// 1.0.0.<build> or later. Older drivers ignore "HeadphoneBoost".
static BOOL CodecDriverAtLeast(unsigned build)
{
    WCHAR drv[128], path[260], ver[64];
    DWORD size = sizeof(drv);
    unsigned v[4] = { 0, 0, 0, 0 }, n = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\RKCP8388\\0",
                     L"Driver", RRF_RT_REG_SZ, NULL, drv, &size) != ERROR_SUCCESS) {
        return FALSE;
    }
    wsprintfW(path, L"SYSTEM\\CurrentControlSet\\Control\\Class\\%s", drv);
    size = sizeof(ver);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, path, L"DriverVersion", RRF_RT_REG_SZ, NULL, ver, &size) != ERROR_SUCCESS) {
        return FALSE;
    }
    for (const WCHAR *c = ver; *c && n < 4; c++) {
        if (*c >= L'0' && *c <= L'9') {
            v[n] = v[n] * 10 + (unsigned)(*c - L'0');
        } else if (*c == L'.') {
            n++;
        }
    }
    return v[0] > 1 || v[1] > 0 || v[2] > 0 || v[3] >= build;
}

int HeadphoneBoostGet(void)
{
    DWORD value = 0;
    if (SpeakerBoostGet() < 0 || !CodecDriverAtLeast(20)) {
        return -1;
    }
    RegGetDword(HKEY_LOCAL_MACHINE, CODEC_PARAMETERS, L"HeadphoneBoost", &value);
    return value == 1;
}

BOOL HeadphoneBoostSet(BOOL on)
{
    return RegSetDword(HKEY_LOCAL_MACHINE, CODEC_PARAMETERS, L"HeadphoneBoost", on ? 1 : 0);
}

int EmuScaleGet(void)
{
    WCHAR value[32];
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Environment", L"QT_SCALE_FACTOR", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                     NULL, value, &size) != ERROR_SUCCESS) {
        return 100;
    }
    // "0.8", "1", "0.75": hundredths, without the C runtime's locale.
    int whole = 0, hundredths = 0, digits = 0;
    const WCHAR *c = value;
    while (*c == L' ') c++;
    for (; *c >= L'0' && *c <= L'9'; c++) {
        whole = whole < 100 ? whole * 10 + (*c - L'0') : whole;
    }
    if (*c == L'.' || *c == L',') {
        for (c++; *c >= L'0' && *c <= L'9' && digits < 2; c++, digits++) {
            hundredths = hundredths * 10 + (*c - L'0');
        }
        hundredths *= digits == 1 ? 10 : 1;
    }
    int percent = whole * 100 + hundredths;
    if (percent <= 0) {
        return 100;
    }
    percent = (percent + 5) / 10 * 10;
    return percent < 60 ? 60 : percent > 100 ? 100 : percent;
}

BOOL EmuScaleSet(int percent)
{
    HKEY key;
    LONG status = RegCreateKeyExW(HKEY_CURRENT_USER, L"Environment", 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL);
    if (status != ERROR_SUCCESS) {
        return FALSE;
    }
    if (percent >= 100) {
        status = RegDeleteValueW(key, L"QT_SCALE_FACTOR");
        status = status == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : status;
    } else {
        WCHAR value[8];
        wsprintfW(value, L"0.%d", percent / 10);
        status = RegSetValueExW(key, L"QT_SCALE_FACTOR", 0, REG_SZ, (const BYTE *)value,
                                (DWORD)(lstrlenW(value) + 1) * sizeof(WCHAR));
    }
    RegCloseKey(key);
    // Explorer reloads the environment, so programs it starts next get the new value.
    DWORD_PTR result;
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment", SMTO_ABORTIFHUNG, 1000, &result);
    return status == ERROR_SUCCESS;
}

int AutoRotateGet(void)
{
    AR_STATE state;
    if (!GetAutoRotationState(&state)) {
        return -1;
    }
    if (state & (AR_NOSENSOR | AR_NOT_SUPPORTED | AR_MULTIMON | AR_REMOTESESSION)) {
        return -1;
    }
    return (state & AR_DISABLED) ? 0 : 1;
}

BOOL AutoRotateSet(BOOL on)
{
    // user32's SetAutoRotation (ordinal 2507) is what the rotation-lock tile
    // calls; the registry value is its stored state.
    typedef BOOL(WINAPI * SetAutoRotationFn)(BOOL);
    SetAutoRotationFn set = (SetAutoRotationFn)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                                                     MAKEINTRESOURCEA(2507));
    if (set != NULL && set(on)) {
        return TRUE;
    }
    return RegSetDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AutoRotation",
                       L"Enable", on ? 1 : 0);
}

#define GAMEBAR_KEY L"Software\\Microsoft\\GameBar"

int GameBarButtonGet(void)
{
    DWORD value = 1;
    RegGetDword(HKEY_CURRENT_USER, GAMEBAR_KEY, L"UseNexusForGameBarEnabled", &value);
    return value ? 1 : 0;
}

BOOL GameBarButtonSet(BOOL on)
{
    return RegSetDword(HKEY_CURRENT_USER, GAMEBAR_KEY, L"UseNexusForGameBarEnabled", on ? 1 : 0);
}

// ---- Temperatures -----------------------------------------------------------

#define VC_SETTINGS_KEY L"Software\\VitaControl"

BOOL TempFahrenheitGet(void)
{
    DWORD value;
    if (RegGetDword(HKEY_CURRENT_USER, VC_SETTINGS_KEY, L"TempFahrenheit", &value)) {
        return value != 0;
    }
    DWORD measure = 0;   // 0 metric, 1 US
    if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_IMEASURE | LOCALE_RETURN_NUMBER, (LPWSTR)&measure,
                        sizeof(measure) / sizeof(wchar_t))) {
        return measure == 1;
    }
    return FALSE;
}

BOOL TempFahrenheitSet(BOOL on)
{
    return RegSetDword(HKEY_CURRENT_USER, VC_SETTINGS_KEY, L"TempFahrenheit", on ? 1 : 0);
}

// "\Thermal Zone Information(*)\High Precision Temperature": tenths of a
// kelvin, instances \_SB.TZ00 to \_SB.TZ05, live (the WMI class
// MSAcpi_ThermalZoneTemperature lags on this machine). The query stays open.
int ThermalZonesRead(int tenthsC[6])
{
    static PDH_HQUERY query;
    static PDH_HCOUNTER counter;
    static BOOL failed;
    for (int i = 0; i < 6; ++i) {
        tenthsC[i] = TEMP_NONE;
    }
    if (failed) {
        return 0;
    }
    if (!query) {
        if (PdhOpenQueryW(NULL, 0, &query) != ERROR_SUCCESS) {
            query = NULL;
            failed = TRUE;
            return 0;
        }
        if (PdhAddEnglishCounterW(query, L"\\Thermal Zone Information(*)\\High Precision Temperature", 0, &counter) !=
            ERROR_SUCCESS) {
            PdhCloseQuery(query);
            query = NULL;
            failed = TRUE;
            return 0;
        }
    }
    if (PdhCollectQueryData(query) != ERROR_SUCCESS) {
        return 0;
    }
    DWORD size = 0, count = 0;
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &size, &count, NULL) != (PDH_STATUS)PDH_MORE_DATA) {
        return 0;
    }
    PDH_FMT_COUNTERVALUE_ITEM_W *items = HeapAlloc(GetProcessHeap(), 0, size);
    if (!items) {
        return 0;
    }
    int found = 0;
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE, &size, &count, items) == ERROR_SUCCESS) {
        for (DWORD k = 0; k < count; ++k) {
            const wchar_t *name = items[k].szName;
            int n = name ? lstrlenW(name) : 0;
            if (n < 2 || (items[k].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
                          items[k].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA)) {
                continue;
            }
            wchar_t a = name[n - 2], b = name[n - 1];
            if (a < L'0' || a > L'9' || b < L'0' || b > L'9') {
                continue;
            }
            int zone = (a - L'0') * 10 + (b - L'0');
            double kelvin10 = items[k].FmtValue.doubleValue;
            if (zone > 5 || kelvin10 < 1000.0) {
                continue;
            }
            // tenths of a kelvin to tenths of a degree Celsius, rounded
            tenthsC[zone] = (int)(kelvin10 - 2731.5 + 1000.5) - 1000;
            ++found;
        }
    }
    HeapFree(GetProcessHeap(), 0, items);
    return found;
}

// ---- Status and actions -----------------------------------------------------

void BatteryText(wchar_t *text, int length)
{
    SYSTEM_POWER_STATUS power;
    wchar_t buffer[96];
    if (!GetSystemPowerStatus(&power) || power.BatteryLifePercent > 100) {
        lstrcpynW(text, L"Battery: unknown", length);
        return;
    }
    const wchar_t *state = power.ACLineStatus == 1 ? ((power.BatteryFlag & 8) ? L"charging" : L"plugged in")
                                                   : L"on battery";
    if (power.ACLineStatus != 1 && power.BatteryLifeTime != (DWORD)-1) {
        wsprintfW(buffer, L"Battery %d%%, %s, %d:%02d left", power.BatteryLifePercent, state,
                  power.BatteryLifeTime / 3600, (power.BatteryLifeTime / 60) % 60);
    } else {
        wsprintfW(buffer, L"Battery %d%%, %s", power.BatteryLifePercent, state);
    }
    lstrcpynW(text, buffer, length);
}

static void SendKeys(const WORD *keys, int count)
{
    INPUT input[8] = {0};
    int n = 0;
    for (int i = 0; i < count && n < 8; ++i, ++n) {
        input[n].type = INPUT_KEYBOARD;
        input[n].ki.wVk = keys[i];
    }
    for (int i = count - 1; i >= 0 && n < 8; --i, ++n) {
        input[n].type = INPUT_KEYBOARD;
        input[n].ki.wVk = keys[i];
        input[n].ki.dwFlags = KEYEVENTF_KEYUP;
    }
    SendInput(n, input, sizeof(INPUT));
}

void ShowTouchKeyboard(void)
{
    // The touch keyboard through its shell interface (ITipInvocation::Toggle),
    // as the taskbar button does; the classic on-screen keyboard otherwise.
    static const GUID clsid = {0x4ce576fa, 0x83dc, 0x4f88, {0x95, 0x1c, 0x9d, 0x07, 0x82, 0xb4, 0xe3, 0x76}};
    static const GUID iid = {0x37c994e7, 0x432b, 0x4834, {0xa2, 0xf7, 0xdc, 0xe1, 0xf1, 0x3b, 0x83, 0x4b}};
    typedef struct TipVtbl {
        HRESULT(STDMETHODCALLTYPE *QueryInterface)(void *, REFIID, void **);
        ULONG(STDMETHODCALLTYPE *AddRef)(void *);
        ULONG(STDMETHODCALLTYPE *Release)(void *);
        HRESULT(STDMETHODCALLTYPE *Toggle)(void *, HWND);
    } TipVtbl;
    struct {
        TipVtbl *vtbl;
    } *tip = NULL;

    if (SUCCEEDED(CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER | CLSCTX_LOCAL_SERVER, &iid,
                                   (void **)&tip))) {
        HRESULT hr = tip->vtbl->Toggle(tip, GetDesktopWindow());
        tip->vtbl->Release(tip);
        if (SUCCEEDED(hr)) {
            return;
        }
    }
    ShellExecuteW(NULL, L"open", L"osk.exe", NULL, NULL, SW_SHOWNORMAL);
}

void ShowDesktop(void)
{
    static const WORD keys[] = {VK_LWIN, 'D'};
    SendKeys(keys, 2);
}

void CloseForegroundApp(HWND self)
{
    HWND window = GetForegroundWindow();
    if (window != NULL && window != self && window != GetShellWindow()) {
        PostMessageW(window, WM_CLOSE, 0, 0);
    }
}

void OpenTaskManager(void)
{
    ShellExecuteW(NULL, L"open", L"taskmgr.exe", NULL, NULL, SW_SHOWNORMAL);
}

void PowerAction(int action)
{
    EnablePrivilege(SE_SHUTDOWN_NAME);
    switch (action) {
    case 0:
        // On a Modern Standby system SetSuspendState is refused; turning the
        // screen off is how the power button sleeps it.
        if (!SetSuspendState(FALSE, FALSE, FALSE)) {
            PostMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, 2);
        }
        break;
    case 1:
        ExitWindowsEx(EWX_REBOOT, SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_FLAG_PLANNED);
        break;
    case 2:
        ExitWindowsEx(EWX_SHUTDOWN | EWX_POWEROFF, SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_FLAG_PLANNED);
        break;
    }
}
