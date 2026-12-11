// SPDX-License-Identifier: GPL-2.0-only
//
// The graphics drivers' option store: see graphics_store.h for the layout.
// Plain registry calls, no window and nothing from the rest of VitaControl,
// so that storetest can link this file alone.
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include "graphics_store.h"

#define VIEW KEY_WOW64_64KEY

const GfxStore GfxStoreReal = {
    HKEY_LOCAL_MACHINE, L"SOFTWARE\\VitaMali\\Graphics",
    HKEY_CURRENT_USER, L"Software\\VitaMali\\Seen",
    HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\RKCP7402\\0\\Device Parameters",
};

static BOOL Missing(LONG status)
{
    return status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
}

// "<settingsPath>\Global" or "<settingsPath>\Apps\<exe>".
static BOOL ScopePath(const GfxStore *store, const wchar_t *app, wchar_t *path, int length)
{
    BOOL global = app == NULL || app[0] == 0;
    if (!global && !GfxValidExe(app)) {
        return FALSE;
    }
    if (lstrlenW(store->settingsPath) + (global ? 7 : 6 + lstrlenW(app)) >= length) {
        return FALSE;
    }
    lstrcpyW(path, store->settingsPath);
    lstrcatW(path, global ? L"\\Global" : L"\\Apps\\");
    if (!global) {
        lstrcatW(path, app);
        GfxNormalizeExe(path + lstrlenW(path) - lstrlenW(app));
    }
    return TRUE;
}

static int CountValues(HKEY key)
{
    DWORD values = 0;
    if (RegQueryInfoKeyW(key, NULL, NULL, NULL, NULL, NULL, NULL, &values, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
        return 0;
    }
    return (int)values;
}

GfxState GfxGet(const GfxStore *store, const wchar_t *app, const wchar_t *name, wchar_t *value, int length)
{
    wchar_t path[320], data[GFX_VALUE_MAX];
    HKEY key;
    DWORD type = 0, bytes = sizeof(data) - sizeof(wchar_t);
    if (value && length > 0) {
        value[0] = 0;
    }
    if (!ScopePath(store, app, path, ARRAYSIZE(path)) ||
        RegOpenKeyExW(store->settingsHive, path, 0, KEY_QUERY_VALUE | VIEW, &key) != ERROR_SUCCESS) {
        return GFX_ABSENT;
    }
    LONG status = RegQueryValueExW(key, name, NULL, &type, (BYTE *)data, &bytes);
    RegCloseKey(key);
    if (status == ERROR_MORE_DATA && type == REG_SZ) {
        // Longer than anything the page writes: there, and not empty.
        lstrcpyW(data, L"?");
        bytes = 2 * sizeof(wchar_t);
    } else if (status != ERROR_SUCCESS || type != REG_SZ) {
        return GFX_ABSENT;
    }
    data[bytes / sizeof(wchar_t)] = 0;
    if (data[0] == 0) {
        return GFX_EMPTY;
    }
    if (value && length > 0) {
        lstrcpynW(value, data, length);
    }
    return GFX_VALUE;
}

BOOL GfxSet(const GfxStore *store, const wchar_t *app, const wchar_t *name, const wchar_t *value)
{
    wchar_t path[320];
    HKEY key;
    if (name == NULL || name[0] == 0 || value == NULL || lstrlenW(value) >= GFX_VALUE_MAX ||
        !ScopePath(store, app, path, ARRAYSIZE(path))) {
        return FALSE;
    }
    LONG status = RegCreateKeyExW(store->settingsHive, path, 0, NULL, 0, KEY_SET_VALUE | VIEW, NULL, &key, NULL);
    if (status == ERROR_SUCCESS) {
        status = RegSetValueExW(key, name, 0, REG_SZ, (const BYTE *)value,
                                (DWORD)((lstrlenW(value) + 1) * sizeof(wchar_t)));
        RegCloseKey(key);
    }
    return status == ERROR_SUCCESS;
}

BOOL GfxUnset(const GfxStore *store, const wchar_t *app, const wchar_t *name)
{
    wchar_t path[320];
    HKEY key;
    BOOL global = app == NULL || app[0] == 0;
    if (name == NULL || name[0] == 0 || !ScopePath(store, app, path, ARRAYSIZE(path))) {
        return FALSE;
    }
    LONG status = RegOpenKeyExW(store->settingsHive, path, 0, KEY_SET_VALUE | KEY_QUERY_VALUE | VIEW, &key);
    if (Missing(status)) {
        return TRUE;
    }
    if (status != ERROR_SUCCESS) {
        return FALSE;
    }
    status = RegDeleteValueW(key, name);
    BOOL empty = !global && CountValues(key) == 0;
    RegCloseKey(key);
    if (status != ERROR_SUCCESS && !Missing(status)) {
        return FALSE;
    }
    if (empty) {
        // Nothing left for this program: it follows Global again, and its
        // key goes so that the list does not keep an empty entry.
        GfxResetApp(store, app);
    }
    return TRUE;
}

GfxState GfxDeviceGet(const GfxStore *store, const wchar_t *name, wchar_t *value, int length)
{
    HKEY key;
    DWORD type = 0, data = 0, bytes = sizeof(data);
    if (value && length > 0) {
        value[0] = 0;
    }
    if (store->devicePath == NULL || name == NULL || name[0] == 0 ||
        RegOpenKeyExW(store->deviceHive, store->devicePath, 0, KEY_QUERY_VALUE | VIEW, &key) != ERROR_SUCCESS) {
        return GFX_ABSENT;
    }
    LONG status = RegQueryValueExW(key, name, NULL, &type, (BYTE *)&data, &bytes);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS || type != REG_DWORD || bytes != sizeof(data)) {
        return GFX_ABSENT;
    }
    if (value && length > 0) {
        wchar_t text[12];
        wsprintfW(text, L"%lu", data);
        lstrcpynW(value, text, length);
    }
    return GFX_VALUE;
}

BOOL GfxDeviceSet(const GfxStore *store, const wchar_t *name, const wchar_t *value)
{
    HKEY key;
    ULONGLONG number = 0;
    if (store->devicePath == NULL || name == NULL || name[0] == 0 || value == NULL || value[0] == 0) {
        return FALSE;
    }
    for (const wchar_t *c = value; *c; ++c) {
        if (*c < L'0' || *c > L'9' || (number = number * 10 + (ULONGLONG)(*c - L'0')) > 0xFFFFFFFFull) {
            return FALSE;
        }
    }
    DWORD data = (DWORD)number;
    // Open, not create: Device Parameters exists once the driver is installed,
    // and a key made here without it would be one the driver never reads.
    LONG status = RegOpenKeyExW(store->deviceHive, store->devicePath, 0, KEY_SET_VALUE | VIEW, &key);
    if (status == ERROR_FILE_NOT_FOUND && store->deviceHive == HKEY_CURRENT_USER) {
        // The scratch keys of storetest and the previews.
        status = RegCreateKeyExW(store->deviceHive, store->devicePath, 0, NULL, 0, KEY_SET_VALUE | VIEW, NULL, &key,
                                 NULL);
    }
    if (status == ERROR_SUCCESS) {
        status = RegSetValueExW(key, name, 0, REG_DWORD, (const BYTE *)&data, sizeof(data));
        RegCloseKey(key);
    }
    return status == ERROR_SUCCESS;
}

BOOL GfxDeviceUnset(const GfxStore *store, const wchar_t *name)
{
    HKEY key;
    if (store->devicePath == NULL || name == NULL || name[0] == 0) {
        return FALSE;
    }
    LONG status = RegOpenKeyExW(store->deviceHive, store->devicePath, 0, KEY_SET_VALUE | VIEW, &key);
    if (Missing(status)) {
        return TRUE;
    }
    if (status != ERROR_SUCCESS) {
        return FALSE;
    }
    status = RegDeleteValueW(key, name);
    RegCloseKey(key);
    return status == ERROR_SUCCESS || Missing(status);
}

int GfxCount(const GfxStore *store, const wchar_t *app)
{
    wchar_t path[320];
    HKEY key;
    if (!ScopePath(store, app, path, ARRAYSIZE(path)) ||
        RegOpenKeyExW(store->settingsHive, path, 0, KEY_QUERY_VALUE | VIEW, &key) != ERROR_SUCCESS) {
        return 0;
    }
    int count = CountValues(key);
    RegCloseKey(key);
    return count;
}

BOOL GfxEnabledGet(const GfxStore *store)
{
    HKEY key;
    DWORD value = 1, type = 0, bytes = sizeof(value);
    if (RegOpenKeyExW(store->settingsHive, store->settingsPath, 0, KEY_QUERY_VALUE | VIEW, &key) != ERROR_SUCCESS) {
        return TRUE;
    }
    LONG status = RegQueryValueExW(key, L"Enabled", NULL, &type, (BYTE *)&value, &bytes);
    RegCloseKey(key);
    return status != ERROR_SUCCESS || type != REG_DWORD || value != 0;
}

BOOL GfxEnabledSet(const GfxStore *store, BOOL enabled)
{
    HKEY key;
    DWORD value = enabled ? 1 : 0;
    LONG status = RegCreateKeyExW(store->settingsHive, store->settingsPath, 0, NULL, 0, KEY_SET_VALUE | VIEW, NULL,
                                  &key, NULL);
    if (status == ERROR_SUCCESS) {
        status = RegSetValueExW(key, L"Enabled", 0, REG_DWORD, (const BYTE *)&value, sizeof(value));
        RegCloseKey(key);
    }
    return status == ERROR_SUCCESS;
}

// ---- The list of programs ---------------------------------------------------

static int FindApp(const GfxApp *apps, int count, const wchar_t *exe)
{
    for (int i = 0; i < count; ++i) {
        if (lstrcmpiW(apps[i].exe, exe) == 0) {
            return i;
        }
    }
    return -1;
}

// Seen entries first, newest first; then the never-seen ones by name.
static BOOL Before(const GfxApp *a, const GfxApp *b)
{
    if (a->seen != b->seen) {
        return a->seen;
    }
    if (a->seen && a->lastRun != b->lastRun) {
        return a->lastRun > b->lastRun;
    }
    return lstrcmpiW(a->exe, b->exe) < 0;
}

int GfxListApps(const GfxStore *store, GfxApp *out, int max)
{
    int count = 0;
    HKEY root, key;
    wchar_t name[256];
    DWORD length;

    if (RegOpenKeyExW(store->seenHive, store->seenPath, 0, KEY_READ | VIEW, &root) == ERROR_SUCCESS) {
        for (DWORD i = 0; length = ARRAYSIZE(name),
             RegEnumKeyExW(root, i, name, &length, NULL, NULL, NULL, NULL) == ERROR_SUCCESS; ++i) {
            if (!GfxValidExe(name)) {
                continue;
            }
            GfxApp app = {0};
            lstrcpynW(app.exe, name, ARRAYSIZE(app.exe));
            GfxNormalizeExe(app.exe);
            app.seen = TRUE;
            if (RegOpenKeyExW(root, name, 0, KEY_QUERY_VALUE | VIEW, &key) == ERROR_SUCCESS) {
                DWORD bytes = sizeof(app.lastRun);
                RegGetValueW(key, NULL, L"LastRun", RRF_RT_REG_QWORD, NULL, &app.lastRun, &bytes);
                bytes = sizeof(app.api);
                if (RegGetValueW(key, NULL, L"Api", RRF_RT_REG_SZ, NULL, app.api, &bytes) != ERROR_SUCCESS) {
                    app.api[0] = 0;
                }
                bytes = sizeof(app.bits);
                RegGetValueW(key, NULL, L"Bits", RRF_RT_REG_DWORD, NULL, &app.bits, &bytes);
                bytes = sizeof(app.runs);
                RegGetValueW(key, NULL, L"Runs", RRF_RT_REG_DWORD, NULL, &app.runs, &bytes);
                RegCloseKey(key);
            }
            app.values = GfxCount(store, app.exe);
            // Kept sorted; when the list is full the oldest falls off.
            int at = count;
            while (at > 0 && Before(&app, &out[at - 1])) {
                --at;
            }
            if (at >= max) {
                continue;
            }
            if (count < max) {
                ++count;
            }
            for (int k = count - 1; k > at; --k) {
                out[k] = out[k - 1];
            }
            out[at] = app;
        }
        RegCloseKey(root);
    }

    wchar_t path[320];
    if (lstrlenW(store->settingsPath) + 6 < (int)ARRAYSIZE(path)) {
        lstrcpyW(path, store->settingsPath);
        lstrcatW(path, L"\\Apps");
        if (RegOpenKeyExW(store->settingsHive, path, 0, KEY_READ | VIEW, &root) == ERROR_SUCCESS) {
            for (DWORD i = 0; length = ARRAYSIZE(name),
                 RegEnumKeyExW(root, i, name, &length, NULL, NULL, NULL, NULL) == ERROR_SUCCESS; ++i) {
                if (!GfxValidExe(name) || FindApp(out, count, name) >= 0) {
                    continue;
                }
                GfxApp app = {0};
                lstrcpynW(app.exe, name, ARRAYSIZE(app.exe));
                GfxNormalizeExe(app.exe);
                app.values = GfxCount(store, app.exe);
                if (app.values == 0) {
                    continue;
                }
                int at = count;
                while (at > 0 && Before(&app, &out[at - 1])) {
                    --at;
                }
                if (at >= max) {
                    continue;
                }
                if (count < max) {
                    ++count;
                }
                for (int k = count - 1; k > at; --k) {
                    out[k] = out[k - 1];
                }
                out[at] = app;
            }
            RegCloseKey(root);
        }
    }
    return count;
}

// ---- Deleting ---------------------------------------------------------------

static BOOL DeleteSubkey(HKEY hive, const wchar_t *parentPath, const wchar_t *sub)
{
    HKEY parent;
    LONG status = RegOpenKeyExW(hive, parentPath, 0, KEY_READ | KEY_WRITE | DELETE | VIEW, &parent);
    if (Missing(status)) {
        return TRUE;
    }
    if (status != ERROR_SUCCESS) {
        return FALSE;
    }
    status = RegDeleteTreeW(parent, sub);
    RegCloseKey(parent);
    return status == ERROR_SUCCESS || Missing(status);
}

BOOL GfxResetApp(const GfxStore *store, const wchar_t *app)
{
    wchar_t path[320];
    if (app == NULL || !GfxValidExe(app) || lstrlenW(store->settingsPath) + 6 >= (int)ARRAYSIZE(path)) {
        return FALSE;
    }
    lstrcpyW(path, store->settingsPath);
    lstrcatW(path, L"\\Apps");
    return DeleteSubkey(store->settingsHive, path, app);
}

BOOL GfxForgetApp(const GfxStore *store, const wchar_t *app)
{
    if (!GfxResetApp(store, app)) {
        return FALSE;
    }
    return DeleteSubkey(store->seenHive, store->seenPath, app);
}

BOOL GfxResetAll(const GfxStore *store)
{
    wchar_t path[320], name[256];
    HKEY key;
    BOOL ok = TRUE;
    if (lstrlenW(store->settingsPath) + 8 >= (int)ARRAYSIZE(path)) {
        return FALSE;
    }
    lstrcpyW(path, store->settingsPath);
    lstrcatW(path, L"\\Global");
    LONG status = RegOpenKeyExW(store->settingsHive, path, 0, KEY_QUERY_VALUE | KEY_SET_VALUE | VIEW, &key);
    if (status == ERROR_SUCCESS) {
        DWORD length;
        // Always index 0: each delete moves the rest up.
        while (length = ARRAYSIZE(name),
               RegEnumValueW(key, 0, name, &length, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
            if (RegDeleteValueW(key, name) != ERROR_SUCCESS) {
                ok = FALSE;
                break;
            }
        }
        RegCloseKey(key);
    } else if (!Missing(status)) {
        ok = FALSE;
    }
    // Every key under Apps; Apps itself stays.
    lstrcpyW(path, store->settingsPath);
    lstrcatW(path, L"\\Apps");
    status = RegOpenKeyExW(store->settingsHive, path, 0, KEY_READ | KEY_WRITE | DELETE | VIEW, &key);
    if (status == ERROR_SUCCESS) {
        if (RegDeleteTreeW(key, NULL) != ERROR_SUCCESS) {
            ok = FALSE;
        }
        RegCloseKey(key);
    } else if (!Missing(status)) {
        ok = FALSE;
    }
    return ok;
}

// ---- Names and dates --------------------------------------------------------

BOOL GfxValidExe(const wchar_t *name)
{
    int length = name ? lstrlenW(name) : 0;
    if (length < 5 || length > GFX_EXE_MAX || name[0] == L' ' || name[0] == L'.') {
        return FALSE;
    }
    for (int i = 0; i < length; ++i) {
        wchar_t c = name[i];
        if (!IsCharAlphaNumericW(c) && c != L' ' && c != L'.' && c != L'_' && c != L'-' && c != L'(' && c != L')') {
            return FALSE;
        }
    }
    return CompareStringOrdinal(name + length - 4, 4, L".exe", 4, TRUE) == CSTR_EQUAL && name[length - 5] != L' ';
}

void GfxNormalizeExe(wchar_t *name)
{
    CharLowerBuffW(name, (DWORD)lstrlenW(name));
}

static LONGLONG LocalDay(ULONGLONG utc)
{
    FILETIME in = {(DWORD)utc, (DWORD)(utc >> 32)}, local;
    if (!FileTimeToLocalFileTime(&in, &local)) {
        local = in;
    }
    return (LONGLONG)((((ULONGLONG)local.dwHighDateTime << 32) | local.dwLowDateTime) / 864000000000ull);
}

void GfxAgoText(ULONGLONG then, ULONGLONG now, wchar_t *text, int length)
{
    wchar_t buffer[32];
    if (then == 0) {
        lstrcpynW(text, L"date unknown", length);
        return;
    }
    LONGLONG days = LocalDay(now) - LocalDay(then);
    if (days <= 0) {
        lstrcpyW(buffer, L"today");
    } else if (days == 1) {
        lstrcpyW(buffer, L"yesterday");
    } else if (days < 14) {
        wsprintfW(buffer, L"%d days ago", (int)days);
    } else if (days < 60) {
        wsprintfW(buffer, L"%d weeks ago", (int)(days / 7));
    } else if (days < 365) {
        wsprintfW(buffer, L"%d months ago", (int)(days / 30));
    } else if (days < 730) {
        lstrcpyW(buffer, L"over a year ago");
    } else {
        wsprintfW(buffer, L"%d years ago", (int)(days / 365));
    }
    lstrcpynW(text, buffer, length);
}
