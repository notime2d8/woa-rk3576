// SPDX-License-Identifier: GPL-2.0-only
//
// VitaControl: the RG Vita Pro's quick settings panel for Windows.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <stdint.h>

#include "../../drivers/input/vitapad/vitapadctl.h"

#define VC_VERSION L"1.0.38"
#define VC_TASK_NAME L"VitaControl"
#define VC_CLASS L"VitaControlPanel"
// Sent by a second copy (VitaControl.exe --toggle) to the running one.
#define VC_TOGGLE_MESSAGE L"VitaControl.Toggle"
// Sent by VitaControl.exe --keyboard: show or hide the on-screen keyboard.
#define VC_KEYBOARD_MESSAGE L"VitaControl.Keyboard"

// ---- Controller (pad.c) --------------------------------------------------

typedef struct {
    BOOL present;            // the vitapad control interface opened
    struct vitapad_state state;
} PadInfo;

BOOL PadOpen(void);
void PadClose(void);
BOOL PadRead(PadInfo *info);
BOOL PadSetLeds(const struct vitapad_leds *leds);
BOOL PadSetConfig(uint32_t mask, uint32_t mode, const uint16_t deadzone[2], uint32_t flags);
BOOL PadCalibrate(ULONG step);
// Starts a thread that waits for the driver's shortcut events and posts
// WM_APP_PADEVENT (wParam = VITAPAD_EVENT_*) to hwnd.
void PadStartEvents(HWND hwnd);
// Fallback navigation through XInput when the driver interface is absent:
// returns VITAPAD_BTN_* and the left stick.
BOOL PadReadXInput(uint32_t *controls, int16_t axes[4]);

// ---- System settings (system.c) ----------------------------------------

typedef struct {
    wchar_t device[32];      // \\.\DISPLAY1
    wchar_t name[48];        // "Built-in screen", "HDMI", "DisplayPort"
    int width, height, hz;
    int modeCount;
    struct { int width, height, hz; } modes[96];
    BOOL primary;
} DisplayInfo;

int DisplayList(DisplayInfo *out, int max);
BOOL DisplaySetMode(const wchar_t *device, int width, int height, int hz);
BOOL DisplaySetLandscape(void); // the built-in panel back to its upright rotation
// 0 built-in only, 1 duplicate, 2 extend, 3 external only
BOOL DisplaySetProjection(int topology);
int DisplayGetProjection(void);

BOOL BrightnessAvailable(void);
int BrightnessGet(void);
BOOL BrightnessSet(int percent);

BOOL VolumeGet(int *percent, BOOL *muted);
BOOL VolumeSet(int percent);
BOOL VolumeMute(BOOL mute);
// The built-in speakers' louder level (es8323 1.0.0.16: "SpeakerBoost" in the
// codec's Device Parameters; the driver follows a change within 2 s).
int SpeakerBoostGet(void); // 1 on, 0 off, -1 no such codec
BOOL SpeakerBoostSet(BOOL on);
// The headphones' full level (es8323 1.0.0.20: "HeadphoneBoost", same key, same 2 s).
// Off, the driver holds the headphone output at -19.5 dB.
int HeadphoneBoostGet(void); // 1 on, 0 off, -1 no such codec
BOOL HeadphoneBoostSet(BOOL on);

// Charge limit (firmware with VitaProChargeLimit, December 1, 2026): the
// firmware stops charging at the percentage and starts again 3 points below.
// Get: -1 the firmware has no limit, 0 off, else the percentage; *holding is
// set while charging is stopped by it. Set: 0 off, or 50 to 99; also saved
// in the registry. Restore: at start, gives the saved value to the firmware
// again (it forgets a limit its variable store did not keep).
int ChargeLimitGet(BOOL *holding);
BOOL ChargeLimitSet(int percent);
void ChargeLimitRestore(void);

// Qt programs' window size (DuckStation, ARMSX2, Dolphin): QT_SCALE_FACTOR in
// HKCU\Environment, which multiplies with the Windows zoom. Percent, 60 to 100;
// 100 = no value. Absent or unreadable is 100; other values give the nearest step.
// Set tells Explorer, so programs started afterwards get it.
int EmuScaleGet(void);
BOOL EmuScaleSet(int percent);

// 0 best power efficiency, 1 balanced, 2 best performance
int PowerModeGet(void);
BOOL PowerModeSet(int mode);

// vitacpufreq: 0 = automatic
BOOL CpuFreqPresent(wchar_t *stage, int stageLength);
int CpuMaxGet(BOOL big);
BOOL CpuMaxSet(int littleMhz, int bigMhz);
// vitacpufreq 1.0.0.5's HighSpeeds: the speeds above 1800 MHz. Switching it on
// also sets both limits to the top (2016 / 2208 MHz); off takes them back to
// Automatic if they were above 1800.
BOOL CpuHighGet(void);
BOOL CpuHighSet(BOOL on);
// vitacpufreq 1.0.0.6's GpuMaxMhz: 0 = the GPU is left to the graphics driver,
// else 300 to 900 MHz with the voltage that speed needs. Applies at once.
int GpuMhzGet(void);
BOOL GpuMhzSet(int mhz);
// vitacpufreq 1.0.0.8's GpuScale (on unless set to 0): the speed follows the GPU's load.
BOOL GpuScaleGet(void);
// vitacpufreq 1.0.0.11's status (vitacpufreqctl.h): speeds, loads and temperature now.
struct vitacpufreq_status;
BOOL CpuFreqStatus(struct vitacpufreq_status *status);
BOOL GpuScaleSet(BOOL on);
// GpuRail775 firmware option: -1 not available, 0 = 594 MHz, 1 = 702 MHz
int GpuRailGet(void);
// Temperatures: the six ACPI thermal zones (TSADC channels 0-5) from the
// "Thermal Zone Information" performance counter, in tenths of a degree
// Celsius; TEMP_NONE where a zone gave nothing. Returns how many it read.
#define TEMP_NONE (-100000)
int ThermalZonesRead(int tenthsC[6]);
// Show temperatures in Fahrenheit: HKCU\Software\VitaControl TempFahrenheit,
// or by default what Windows' measurement system says (US = Fahrenheit).
BOOL TempFahrenheitGet(void);
BOOL TempFahrenheitSet(BOOL on);
BOOL GpuRailSet(int value);


// Devices by ACPI hardware ID: 1 enabled, 0 disabled, -1 absent.
int DeviceGetEnabled(const wchar_t *hardwareId);
BOOL DeviceSetEnabled(const wchar_t *hardwareId, BOOL enable);
BOOL DeviceRestart(const wchar_t *hardwareId);
#define HWID_MOTION L"ACPI\\RKCP0A18"
#define HWID_TOUCH L"ACPI\\RKCP0A12"
#define HWID_CPUFREQ L"ACPI\\RKCP0CF1"

int MotionGet(void); // 1 on, 0 off, -1 no vitaacc
BOOL MotionSet(BOOL on);
int AutoRotateGet(void); // 1 on, 0 locked, -1 unknown
BOOL AutoRotateSet(BOOL on);
int GameBarButtonGet(void); // 1 Guide opens Game Bar, 0 not
BOOL GameBarButtonSet(BOOL on);

void BatteryText(wchar_t *text, int length);
void ShowTouchKeyboard(void);
void ShowDesktop(void);
void CloseForegroundApp(HWND self);
void OpenTaskManager(void);
void PowerAction(int action); // 0 sleep, 1 restart, 2 shut down
BOOL EnablePrivilege(const wchar_t *name);

// ---- Mouse mode (main.c) ------------------------------------------------
#define WM_APP_PADEVENT (WM_APP + 1)

// ---- On-screen keyboard (keyboard.c) ------------------------------------
void KeyboardInit(HINSTANCE instance);
void KeyboardShow(BOOL show);
void KeyboardToggle(void);
void KeyboardAutoShow(BOOL show);
#define WM_APP_KEYBOARD_FOCUS (WM_APP + 4)
#define WM_APP_KEYBOARD_TOUCH (WM_APP + 5) // wParam, lParam: screen x, y of a touch press
#define TIMER_KEYBOARD_FOCUS 10
void KeyboardFocusStart(HWND window, HINSTANCE instance);
BOOL KeyboardFocusEnabled(void);
BOOL KeyboardFocusSetEnabled(BOOL enabled);
void KeyboardFocusManual(BOOL show);
void KeyboardFocusTimer(void);
void KeyboardFocusTouch(int x, int y);
void KeyboardFocusChanged(void);
void KeyboardFocusStop(void);
BOOL KeyboardVisible(void);
// While a sink is set, typed keys go to it (virtual key, with Shift or not)
// instead of to the focused window. NULL: back to normal.
void KeyboardSetSink(void (*sink)(WORD vk, BOOL shift));
void KeyboardPadTick(uint32_t controls, const int16_t axes[4]);
int KeyboardRender(int layer, const wchar_t *path);
// In main.c: the keyboard was shown or hidden.
void KeyboardChanged(void);
