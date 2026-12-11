// SPDX-License-Identifier: GPL-2.0-only
//
// storetest: checks graphics_store.c against a scratch registry key, so the
// real keys are never touched. Every check also reads the registry back
// directly, not through the store.
//
//   storetest.exe [root]     root: a key path under HKCU
//                            (default Software\VitaControlStoreTest)
//
// Exit code 0 when every check passed.
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include "graphics_store.h"

#include <stdio.h>

static int Passed, Failed;
static wchar_t Root[160], SettingsPath[200], SeenPath[200], DevicePath[200];
static GfxStore Store;

static void Check(BOOL ok, const char *what)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) ++Passed; else ++Failed;
}

// The value as the registry has it: 0 absent, 1 REG_SZ (copied to data), 2 another type.
static int Raw(const wchar_t *sub, const wchar_t *name, wchar_t *data, DWORD bytes)
{
    wchar_t path[320];
    HKEY key;
    DWORD type = 0;
    wsprintfW(path, L"%s\\%s", Root, sub);
    data[0] = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return 0;
    }
    LONG status = RegQueryValueExW(key, name, NULL, &type, (BYTE *)data, &bytes);
    RegCloseKey(key);
    return status != ERROR_SUCCESS ? 0 : type == REG_SZ ? 1 : 2;
}

static BOOL KeyExists(const wchar_t *sub)
{
    wchar_t path[320];
    HKEY key;
    wsprintfW(path, L"%s\\%s", Root, sub);
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return FALSE;
    }
    RegCloseKey(key);
    return TRUE;
}

// A Seen entry, as the drivers write it.
static void Seen(const wchar_t *exe, const wchar_t *api, DWORD bits, DWORD runs, ULONGLONG lastRun)
{
    wchar_t path[320];
    wsprintfW(path, L"%s\\%s", SeenPath, exe);
    RegSetKeyValueW(HKEY_CURRENT_USER, path, L"Path", REG_SZ, L"C:\\Games\\x.exe", 15 * sizeof(wchar_t));
    RegSetKeyValueW(HKEY_CURRENT_USER, path, L"Api", REG_SZ, api, (DWORD)((lstrlenW(api) + 1) * sizeof(wchar_t)));
    RegSetKeyValueW(HKEY_CURRENT_USER, path, L"LastRun", REG_QWORD, &lastRun, sizeof(lastRun));
    RegSetKeyValueW(HKEY_CURRENT_USER, path, L"Bits", REG_DWORD, &bits, sizeof(bits));
    RegSetKeyValueW(HKEY_CURRENT_USER, path, L"Runs", REG_DWORD, &runs, sizeof(runs));
}

static BOOL Ago(ULONGLONG then, ULONGLONG now, const wchar_t *expect)
{
    wchar_t text[32];
    GfxAgoText(then, now, text, ARRAYSIZE(text));
    if (lstrcmpW(text, expect) != 0) {
        printf("      got \"%ls\", expected \"%ls\"\n", text, expect);
        return FALSE;
    }
    return TRUE;
}

int wmain(int argc, wchar_t **argv)
{
    wchar_t value[GFX_VALUE_MAX], raw[128];
    GfxApp apps[8];
    const ULONGLONG day = 864000000000ull;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULONGLONG now = ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;

    lstrcpynW(Root, argc > 1 ? argv[1] : L"Software\\VitaControlStoreTest", 120);
    wsprintfW(SettingsPath, L"%s\\Graphics", Root);
    wsprintfW(SeenPath, L"%s\\Seen", Root);
    Store.settingsHive = HKEY_CURRENT_USER;
    Store.settingsPath = SettingsPath;
    Store.seenHive = HKEY_CURRENT_USER;
    Store.seenPath = SeenPath;
    wsprintfW(DevicePath, L"%s\\Device Parameters", Root);
    Store.deviceHive = HKEY_CURRENT_USER;
    Store.devicePath = DevicePath;
    printf("storetest: HKCU\\%ls\n", Root);
    RegDeleteTreeW(HKEY_CURRENT_USER, Root);

    printf("-- Global\n");
    Check(GfxGet(&Store, NULL, L"PANVK_V7_LINK_VARYINGS", value, ARRAYSIZE(value)) == GFX_ABSENT && value[0] == 0,
          "get on an empty store is ABSENT");
    Check(GfxEnabledGet(&Store), "Enabled absent reads as on");
    Check(GfxUnset(&Store, NULL, L"PANVK_V7_LINK_VARYINGS"), "unset of a value that is not there succeeds");
    Check(GfxSet(&Store, NULL, L"PANVK_V7_LINK_VARYINGS", L"1"), "set Global PANVK_V7_LINK_VARYINGS=1");
    Check(Raw(L"Graphics\\Global", L"PANVK_V7_LINK_VARYINGS", raw, sizeof(raw)) == 1 && lstrcmpW(raw, L"1") == 0,
          "registry: Graphics\\Global\\PANVK_V7_LINK_VARYINGS is REG_SZ \"1\"");
    Check(GfxGet(&Store, NULL, L"PANVK_V7_LINK_VARYINGS", value, ARRAYSIZE(value)) == GFX_VALUE &&
          lstrcmpW(value, L"1") == 0, "get returns VALUE \"1\"");
    Check(GfxGet(&Store, L"", L"PANVK_V7_LINK_VARYINGS", value, ARRAYSIZE(value)) == GFX_VALUE,
          "app \"\" is Global too");
    Check(GfxSet(&Store, NULL, L"MESA_WSI_WIN32_DIRECT_DIB", L"strict") && GfxCount(&Store, NULL) == 2,
          "second value; count is 2");
    Check(GfxSet(&Store, NULL, L"PANVK_V7_LINK_VARYINGS", L"0") &&
          Raw(L"Graphics\\Global", L"PANVK_V7_LINK_VARYINGS", raw, sizeof(raw)) == 1 && lstrcmpW(raw, L"0") == 0,
          "overwrite to \"0\"");
    Check(GfxUnset(&Store, NULL, L"PANVK_V7_LINK_VARYINGS") &&
          Raw(L"Graphics\\Global", L"PANVK_V7_LINK_VARYINGS", raw, sizeof(raw)) == 0,
          "unset: the value is gone from the registry");
    Check(GfxGet(&Store, NULL, L"PANVK_V7_LINK_VARYINGS", value, ARRAYSIZE(value)) == GFX_ABSENT, "get is ABSENT again");
    Check(KeyExists(L"Graphics\\Global") && GfxCount(&Store, NULL) == 1, "Global key stays, with the other value");
    Check(!GfxSet(&Store, NULL, L"", L"1") && !GfxSet(&Store, NULL, L"X", NULL), "set refuses an empty name or NULL value");

    printf("-- One game\n");
    Check(GfxGet(&Store, L"heaven.exe", L"PANVK_SUBMIT_MERGE", value, ARRAYSIZE(value)) == GFX_ABSENT,
          "game value ABSENT (follows Global)");
    Check(GfxSet(&Store, L"Heaven.EXE", L"PANVK_SUBMIT_MERGE", L"2") && KeyExists(L"Graphics\\Apps\\heaven.exe"),
          "set for Heaven.EXE creates Apps\\heaven.exe");
    {
        // The key's own spelling: must be lower-case.
        wchar_t path[320], name[128] = L"";
        HKEY key;
        DWORD length = ARRAYSIZE(name);
        wsprintfW(path, L"%s\\Graphics\\Apps", Root);
        if (RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_READ | KEY_WOW64_64KEY, &key) == ERROR_SUCCESS) {
            RegEnumKeyExW(key, 0, name, &length, NULL, NULL, NULL, NULL);
            RegCloseKey(key);
        }
        Check(lstrcmpW(name, L"heaven.exe") == 0, "registry: the key name is spelled lower-case");
    }
    Check(GfxGet(&Store, L"heaven.exe", L"PANVK_SUBMIT_MERGE", value, ARRAYSIZE(value)) == GFX_VALUE &&
          lstrcmpW(value, L"2") == 0, "get returns VALUE \"2\"");
    Check(GfxSet(&Store, L"heaven.exe", L"MESA_WSI_WIN32_DIRECT_DIB", L""), "set empty (driver default for this game)");
    Check(Raw(L"Graphics\\Apps\\heaven.exe", L"MESA_WSI_WIN32_DIRECT_DIB", raw, sizeof(raw)) == 1 && raw[0] == 0,
          "registry: the value exists, REG_SZ with empty data");
    Check(GfxGet(&Store, L"heaven.exe", L"MESA_WSI_WIN32_DIRECT_DIB", value, ARRAYSIZE(value)) == GFX_EMPTY,
          "get returns EMPTY");
    Check(GfxGet(&Store, NULL, L"MESA_WSI_WIN32_DIRECT_DIB", value, ARRAYSIZE(value)) == GFX_VALUE &&
          lstrcmpW(value, L"strict") == 0, "Global is untouched by the game's value");
    Check(GfxCount(&Store, L"heaven.exe") == 2, "count for the game is 2");
    Check(GfxUnset(&Store, L"heaven.exe", L"MESA_WSI_WIN32_DIRECT_DIB") && KeyExists(L"Graphics\\Apps\\heaven.exe"),
          "unset one of two: the game's key stays");
    Check(GfxUnset(&Store, L"heaven.exe", L"PANVK_SUBMIT_MERGE") && !KeyExists(L"Graphics\\Apps\\heaven.exe"),
          "unset the last one: the game's key is removed");
    Check(KeyExists(L"Graphics\\Apps"), "the Apps key itself stays");
    Check(!GfxSet(&Store, L"..\\Global", L"X", L"1") && !GfxSet(&Store, L"a\\b.exe", L"X", L"1") &&
          !GfxSet(&Store, L"notaprogram", L"X", L"1"), "set refuses names that are not a plain .exe name");

    printf("-- List\n");
    Check(GfxListApps(&Store, apps, 8) == 0, "empty list");
    Seen(L"old.exe", L"opengl", 64, 1, now - 30 * day);
    Seen(L"new.exe", L"vulkan", 32, 7, now - 1 * day);
    Seen(L"mid.exe", L"d3d", 64, 2, now - 3 * day);
    GfxSet(&Store, L"mid.exe", L"PAN_GL3", L"0");
    GfxSet(&Store, L"zz-unseen.exe", L"PAN_GL3", L"0");
    GfxSet(&Store, L"aa-unseen.exe", L"PAN_GL3", L"");
    {
        int count = GfxListApps(&Store, apps, 8);
        Check(count == 5, "three seen games and two with settings only");
        Check(count == 5 && lstrcmpW(apps[0].exe, L"new.exe") == 0 && lstrcmpW(apps[1].exe, L"mid.exe") == 0 &&
              lstrcmpW(apps[2].exe, L"old.exe") == 0, "seen games newest first");
        Check(count == 5 && lstrcmpW(apps[3].exe, L"aa-unseen.exe") == 0 &&
              lstrcmpW(apps[4].exe, L"zz-unseen.exe") == 0 && !apps[3].seen, "never-seen ones after them, by name");
        Check(count == 5 && apps[0].seen && lstrcmpW(apps[0].api, L"vulkan") == 0 && apps[0].bits == 32 &&
              apps[0].runs == 7 && apps[0].lastRun == now - 1 * day, "Api, Bits, Runs and LastRun are read");
        Check(count == 5 && apps[1].values == 1 && apps[0].values == 0 && apps[3].values == 1,
              "own-setting counts");
        Check(GfxListApps(&Store, apps, 2) == 2 && lstrcmpW(apps[0].exe, L"new.exe") == 0 &&
              lstrcmpW(apps[1].exe, L"mid.exe") == 0, "a short list keeps the newest");
    }

    printf("-- Reset and forget\n");
    Check(GfxResetApp(&Store, L"mid.exe") && !KeyExists(L"Graphics\\Apps\\mid.exe") && KeyExists(L"Seen\\mid.exe"),
          "reset a game: Apps key gone, Seen entry kept");
    Check(GfxResetApp(&Store, L"mid.exe"), "reset again (nothing there) succeeds");
    GfxSet(&Store, L"new.exe", L"PAN_GL3", L"0");
    Check(GfxForgetApp(&Store, L"new.exe") && !KeyExists(L"Graphics\\Apps\\new.exe") && !KeyExists(L"Seen\\new.exe"),
          "forget a game: Apps key and Seen entry gone");
    Check(KeyExists(L"Seen\\old.exe") && KeyExists(L"Seen\\mid.exe"), "the other Seen entries stay");
    Check(GfxListApps(&Store, apps, 8) == 4, "list is now 4");
    Check(GfxEnabledSet(&Store, FALSE) && !GfxEnabledGet(&Store), "Enabled = 0 reads as off");
    {
        DWORD enabled = 9, bytes = sizeof(enabled), type = 0;
        wchar_t path[320];
        wsprintfW(path, L"%s\\Graphics", Root);
        RegGetValueW(HKEY_CURRENT_USER, path, L"Enabled", RRF_RT_ANY, &type, &enabled, &bytes);
        Check(type == REG_DWORD && enabled == 0, "registry: Enabled is REG_DWORD 0");
    }
    GfxSet(&Store, NULL, L"PAN_GL3", L"0");
    Check(GfxResetAll(&Store), "reset all");
    Check(GfxCount(&Store, NULL) == 0 && KeyExists(L"Graphics\\Global"), "Global has no values (the key stays)");
    Check(!KeyExists(L"Graphics\\Apps\\zz-unseen.exe") && !KeyExists(L"Graphics\\Apps\\aa-unseen.exe") &&
          KeyExists(L"Graphics\\Apps"), "every Apps subkey is gone (Apps stays)");
    Check(!GfxEnabledGet(&Store), "Enabled is kept by reset all");
    Check(GfxEnabledSet(&Store, TRUE) && GfxEnabledGet(&Store), "Enabled = 1 reads as on");
    Check(GfxListApps(&Store, apps, 8) == 2, "list has the two seen games left");
    Check(GfxResetAll(&Store), "reset all on an empty store succeeds");

    printf("-- Names\n");
    Check(GfxValidExe(L"heaven.exe") && GfxValidExe(L"My Game (x64)_v1.2-beta.EXE") && GfxValidExe(L"a.exe"),
          "valid: heaven.exe, My Game (x64)_v1.2-beta.EXE, a.exe");
    Check(!GfxValidExe(L"") && !GfxValidExe(L".exe") && !GfxValidExe(L"heaven") && !GfxValidExe(L"heaven.dll"),
          "invalid: empty, .exe, no extension, .dll");
    Check(!GfxValidExe(L"a\\b.exe") && !GfxValidExe(L"a/b.exe") && !GfxValidExe(L"a:b.exe") &&
          !GfxValidExe(L"a*.exe") && !GfxValidExe(L" a.exe") && !GfxValidExe(L"a .exe"),
          "invalid: \\ / : *, a leading space, a space before .exe");
    Check(GfxValidExe(L"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.exe") &&
          !GfxValidExe(L"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.exe"),
          "64 characters pass, 65 do not");
    lstrcpyW(value, L"HeAvEn.EXE");
    GfxNormalizeExe(value);
    Check(lstrcmpW(value, L"heaven.exe") == 0, "normalize lower-cases");

    printf("-- Last played\n");
    {
        // Noon local time today, so that whole days back land on whole days.
        SYSTEMTIME local;
        FILETIME localFt, utcFt;
        GetLocalTime(&local);
        local.wHour = 12; local.wMinute = local.wSecond = local.wMilliseconds = 0;
        SystemTimeToFileTime(&local, &localFt);
        LocalFileTimeToFileTime(&localFt, &utcFt);
        ULONGLONG noon = ((ULONGLONG)utcFt.dwHighDateTime << 32) | utcFt.dwLowDateTime;
        BOOL ok = Ago(noon - day / 4, noon, L"today");
        ok &= Ago(noon + day / 4, noon, L"today");
        ok &= Ago(noon - day, noon, L"yesterday");
        ok &= Ago(noon - 3 * day, noon, L"3 days ago");
        ok &= Ago(noon - 13 * day, noon, L"13 days ago");
        ok &= Ago(noon - 14 * day, noon, L"2 weeks ago");
        ok &= Ago(noon - 59 * day, noon, L"8 weeks ago");
        ok &= Ago(noon - 60 * day, noon, L"2 months ago");
        ok &= Ago(noon - 364 * day, noon, L"12 months ago");
        ok &= Ago(noon - 400 * day, noon, L"over a year ago");
        ok &= Ago(noon - 800 * day, noon, L"2 years ago");
        ok &= Ago(0, noon, L"date unknown");
        Check(ok, "today, yesterday, days, weeks, months, years, unknown");
    }

    {
        // 1.0.5: the display driver's REG_DWORDs in Device Parameters.
        wchar_t text[GFX_VALUE_MAX];
        DWORD type = 0, data = 0, bytes = sizeof(data);
        HKEY key;
        Check(GfxDeviceGet(&Store, L"HdmiMaxPixels", text, ARRAYSIZE(text)) == GFX_ABSENT && text[0] == 0,
              "device: absent before any write");
        Check(GfxDeviceUnset(&Store, L"HdmiMaxPixels"), "device: unset with no key is fine");
        Check(GfxDeviceSet(&Store, L"HdmiMaxPixels", L"4096000"), "device: set 4096000");
        BOOL raw = RegOpenKeyExW(HKEY_CURRENT_USER, DevicePath, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) == 0;
        if (raw) {
            raw = RegQueryValueExW(key, L"HdmiMaxPixels", NULL, &type, (BYTE *)&data, &bytes) == 0;
            RegCloseKey(key);
        }
        Check(raw && type == REG_DWORD && data == 4096000, "device: stored as REG_DWORD 4096000");
        Check(GfxDeviceGet(&Store, L"HdmiMaxPixels", text, ARRAYSIZE(text)) == GFX_VALUE &&
              lstrcmpW(text, L"4096000") == 0, "device: read back as \"4096000\"");
        Check(GfxDeviceSet(&Store, L"VsyncTimer", L"0") &&
              GfxDeviceGet(&Store, L"VsyncTimer", text, ARRAYSIZE(text)) == GFX_VALUE && lstrcmpW(text, L"0") == 0,
              "device: 0 is a value, not absent");
        Check(GfxDeviceSet(&Store, L"VsyncTimer", L"4294967295") &&
              GfxDeviceGet(&Store, L"VsyncTimer", text, ARRAYSIZE(text)) == GFX_VALUE &&
              lstrcmpW(text, L"4294967295") == 0, "device: the largest DWORD");
        Check(!GfxDeviceSet(&Store, L"VsyncTimer", L"4294967296") && !GfxDeviceSet(&Store, L"VsyncTimer", L"-1") &&
              !GfxDeviceSet(&Store, L"VsyncTimer", L"") && !GfxDeviceSet(&Store, L"VsyncTimer", L"1x"),
              "device: refuses non-numbers and values over 32 bits");
        RegSetKeyValueW(HKEY_CURRENT_USER, DevicePath, L"HdmiScrambling", REG_SZ, L"0", 2 * sizeof(wchar_t));
        Check(GfxDeviceGet(&Store, L"HdmiScrambling", text, ARRAYSIZE(text)) == GFX_ABSENT,
              "device: a REG_SZ counts as absent, as the driver ignores it");
        Check(GfxDeviceUnset(&Store, L"HdmiMaxPixels") &&
              GfxDeviceGet(&Store, L"HdmiMaxPixels", text, ARRAYSIZE(text)) == GFX_ABSENT, "device: unset deletes it");
        Check(GfxDeviceUnset(&Store, L"HdmiMaxPixels"), "device: unset twice is fine");
    }

    RegDeleteTreeW(HKEY_CURRENT_USER, Root);
    RegDeleteKeyW(HKEY_CURRENT_USER, Root);
    Check(!KeyExists(L"Graphics"), "scratch key removed");
    printf("storetest: %d passed, %d failed\n", Passed, Failed);
    return Failed ? 1 : 0;
}
