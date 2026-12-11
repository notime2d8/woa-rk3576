// SPDX-License-Identifier: GPL-2.0-only
//
// The graphics drivers' option store (VitaControl 1.0.3). The Vulkan,
// OpenGL and Direct3D drivers read it when a program starts:
//
//   HKLM\SOFTWARE\VitaMali\Graphics            Enabled (REG_DWORD; absent or 1 = on)
//   HKLM\SOFTWARE\VitaMali\Graphics\Global     one REG_SZ per option, name = the variable
//   HKLM\SOFTWARE\VitaMali\Graphics\Apps\<exe> the same for one program (lower-case file name)
//   HKCU\Software\VitaMali\Seen\<exe>          written by the drivers: Path, LastRun, Api, Bits, Runs
//
// 1.0.5: the Mali display driver's (maliwddm) own settings are REG_DWORDs in
// its device's Device Parameters key, read when the adapter starts (so after
// a restart), for every program; absent = the driver's default:
//
//   HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0\Device Parameters
//
// In Global, an absent value is the driver's default. In Apps\<exe>, an
// absent value follows Global and a value with empty data is the driver's
// default whatever Global says. Always the 64-bit registry view.
//
// Every write the Graphics page makes goes through this file. The roots are
// a parameter so that storetest and the previews work on a scratch path.
#pragma once

#include <windows.h>

#define GFX_EXE_MAX 64         // characters in an executable's name
#define GFX_VALUE_MAX 64       // characters in a value, with the terminator

typedef struct {
    HKEY settingsHive;
    const wchar_t *settingsPath;   // ...\Graphics
    HKEY seenHive;
    const wchar_t *seenPath;       // ...\Seen
    HKEY deviceHive;
    const wchar_t *devicePath;     // the display driver's Device Parameters
} GfxStore;

// The real keys.
extern const GfxStore GfxStoreReal;

typedef enum { GFX_ABSENT, GFX_VALUE, GFX_EMPTY } GfxState;

typedef struct {
    wchar_t exe[GFX_EXE_MAX + 1];
    BOOL seen;                 // has a Seen entry
    wchar_t api[12];           // vulkan, opengl, d3d
    ULONGLONG lastRun;         // FILETIME, UTC; 0 unknown
    DWORD bits, runs;
    int values;                // values under Apps\<exe>
} GfxApp;

// app: NULL or "" for Global, else the executable's name.
GfxState GfxGet(const GfxStore *store, const wchar_t *app, const wchar_t *name, wchar_t *value, int length);
// Writes the value; "" is the empty value (meant for Apps: the driver default).
BOOL GfxSet(const GfxStore *store, const wchar_t *app, const wchar_t *name, const wchar_t *value);
// Removes the value; an Apps\<exe> key left without values is removed too.
BOOL GfxUnset(const GfxStore *store, const wchar_t *app, const wchar_t *name);
// Number of values in Global (app NULL) or Apps\<exe>.
int GfxCount(const GfxStore *store, const wchar_t *app);

// The display driver's REG_DWORDs, as decimal text so that the page treats
// them as it does the others. Get: GFX_VALUE or GFX_ABSENT (a value of
// another type counts as absent, as the driver ignores it). Set: value is a
// decimal number below 2^32. Unset: deletes the value (the driver default).
GfxState GfxDeviceGet(const GfxStore *store, const wchar_t *name, wchar_t *value, int length);
BOOL GfxDeviceSet(const GfxStore *store, const wchar_t *name, const wchar_t *value);
BOOL GfxDeviceUnset(const GfxStore *store, const wchar_t *name);

BOOL GfxEnabledGet(const GfxStore *store);
BOOL GfxEnabledSet(const GfxStore *store, BOOL enabled);

// Seen entries, newest first, then Apps keys that have values but were never
// seen, by name. Returns how many were written to out (at most max).
int GfxListApps(const GfxStore *store, GfxApp *out, int max);

// Deletes Apps\<exe>.
BOOL GfxResetApp(const GfxStore *store, const wchar_t *app);
// Deletes Apps\<exe> and Seen\<exe>.
BOOL GfxForgetApp(const GfxStore *store, const wchar_t *app);
// Deletes every value in Global and every key under Apps. Enabled is kept.
BOOL GfxResetAll(const GfxStore *store);

// Letters, digits, space and . _ - ( ), ending in .exe, at most 64 characters.
BOOL GfxValidExe(const wchar_t *name);
// Lower-case, in place.
void GfxNormalizeExe(wchar_t *name);
// "today", "yesterday", "3 days ago", "2 weeks ago", ... for a UTC FILETIME.
void GfxAgoText(ULONGLONG then, ULONGLONG now, wchar_t *text, int length);
