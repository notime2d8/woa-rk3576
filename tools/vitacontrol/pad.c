// SPDX-License-Identifier: GPL-2.0-only
//
// Talking to vitapad through its control interface (drivers/input/vitapad/vitapadctl.h).
#include "vitacontrol.h"
#include <cfgmgr32.h>

static const GUID ControlGuid = VITAPAD_CONTROL_GUID_INIT;
static HANDLE Pad = INVALID_HANDLE_VALUE;
static SRWLOCK PadLock = SRWLOCK_INIT;

static HANDLE OpenInterface(DWORD flags)
{
    wchar_t list[512];
    if (CM_Get_Device_Interface_ListW((LPGUID)&ControlGuid, NULL, list, ARRAYSIZE(list),
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS ||
        list[0] == 0) {
        return INVALID_HANDLE_VALUE;
    }
    return CreateFileW(list, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_EXISTING, flags, NULL);
}

BOOL PadOpen(void)
{
    AcquireSRWLockExclusive(&PadLock);
    if (Pad == INVALID_HANDLE_VALUE) {
        Pad = OpenInterface(0);
    }
    BOOL ok = Pad != INVALID_HANDLE_VALUE;
    ReleaseSRWLockExclusive(&PadLock);
    return ok;
}

void PadClose(void)
{
    AcquireSRWLockExclusive(&PadLock);
    if (Pad != INVALID_HANDLE_VALUE) {
        CloseHandle(Pad);
        Pad = INVALID_HANDLE_VALUE;
    }
    ReleaseSRWLockExclusive(&PadLock);
}

static BOOL Ioctl(DWORD code, const void *in, DWORD inSize, void *out, DWORD outSize)
{
    DWORD got = 0;
    BOOL ok = FALSE;
    if (!PadOpen()) {
        return FALSE;
    }
    AcquireSRWLockShared(&PadLock);
    if (Pad != INVALID_HANDLE_VALUE) {
        ok = DeviceIoControl(Pad, code, (void *)in, inSize, out, outSize, &got, NULL);
    }
    ReleaseSRWLockShared(&PadLock);
    if (!ok) {
        DWORD error = GetLastError();
        // The device went away (driver update, mode change restart): reopen next time.
        if (error == ERROR_INVALID_HANDLE || error == ERROR_DEVICE_NOT_CONNECTED ||
            error == ERROR_FILE_NOT_FOUND || error == ERROR_GEN_FAILURE) {
            PadClose();
        }
        SetLastError(error);
    }
    return ok;
}

BOOL PadRead(PadInfo *info)
{
    ZeroMemory(info, sizeof(*info));
    info->present = Ioctl(IOCTL_VITAPAD_GET_STATE, NULL, 0, &info->state, sizeof(info->state)) &&
                    info->state.size == sizeof(info->state);
    return info->present;
}

BOOL PadSetLeds(const struct vitapad_leds *leds)
{
    return Ioctl(IOCTL_VITAPAD_SET_LEDS, leds, sizeof(*leds), NULL, 0);
}

BOOL PadSetConfig(uint32_t mask, uint32_t mode, const uint16_t deadzone[2], uint32_t flags)
{
    struct vitapad_config config = {0};
    config.size = sizeof(config);
    config.mask = mask;
    config.mode = mode;
    if (deadzone != NULL) {
        config.deadzone[0] = deadzone[0];
        config.deadzone[1] = deadzone[1];
    }
    config.flags = flags;
    return Ioctl(IOCTL_VITAPAD_SET_CONFIG, &config, sizeof(config), NULL, 0);
}

BOOL PadCalibrate(ULONG step)
{
    return Ioctl(IOCTL_VITAPAD_CALIBRATE, &step, sizeof(step), NULL, 0);
}

// One overlapped WAIT_EVENT at a time on its own handle; reopens after the
// device goes away, and retries every 2 s while it is absent.
static DWORD WINAPI EventThread(void *param)
{
    HWND hwnd = param;
    OVERLAPPED overlapped = {0};
    overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);

    for (;;) {
        HANDLE device = OpenInterface(FILE_FLAG_OVERLAPPED);
        if (device == INVALID_HANDLE_VALUE) {
            Sleep(2000);
            continue;
        }
        for (;;) {
            ULONG event = 0;
            DWORD got = 0;
            ResetEvent(overlapped.hEvent);
            BOOL ok = DeviceIoControl(device, IOCTL_VITAPAD_WAIT_EVENT, NULL, 0, &event, sizeof(event),
                                      NULL, &overlapped);
            if (!ok && GetLastError() != ERROR_IO_PENDING) {
                break;
            }
            if (!GetOverlappedResult(device, &overlapped, &got, TRUE) || got != sizeof(event)) {
                break;
            }
            PostMessageW(hwnd, WM_APP_PADEVENT, event, 0);
        }
        CloseHandle(device);
        Sleep(1000);
    }
}

void PadStartEvents(HWND hwnd)
{
    HANDLE thread = CreateThread(NULL, 0, EventThread, hwnd, 0, NULL);
    if (thread != NULL) {
        CloseHandle(thread);
    }
}

// ---- XInput fallback ----

typedef struct {
    WORD wButtons;
    BYTE bLeftTrigger, bRightTrigger;
    SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY;
} XPAD;
typedef struct {
    DWORD dwPacketNumber;
    XPAD Gamepad;
} XSTATE;
typedef DWORD(WINAPI *XInputGetStateFn)(DWORD, XSTATE *);

BOOL PadReadXInput(uint32_t *controls, int16_t axes[4])
{
    static XInputGetStateFn get;
    static BOOL tried;
    XSTATE state;

    if (!tried) {
        HMODULE dll = LoadLibraryW(L"xinput1_4.dll");
        tried = TRUE;
        if (dll != NULL) {
            get = (XInputGetStateFn)(void *)GetProcAddress(dll, "XInputGetState");
        }
    }
    *controls = 0;
    ZeroMemory(axes, 4 * sizeof(int16_t));
    if (get == NULL) {
        return FALSE;
    }
    for (DWORD user = 0; user < 4; ++user) {
        if (get(user, &state) != ERROR_SUCCESS) {
            continue;
        }
        static const struct { WORD x; uint32_t v; } map[] = {
            {0x0001, VITAPAD_BTN_UP}, {0x0002, VITAPAD_BTN_DOWN}, {0x0004, VITAPAD_BTN_LEFT},
            {0x0008, VITAPAD_BTN_RIGHT}, {0x0010, VITAPAD_BTN_START}, {0x0020, VITAPAD_BTN_SELECT},
            {0x0100, VITAPAD_BTN_L1}, {0x0200, VITAPAD_BTN_R1}, {0x1000, VITAPAD_BTN_A},
            {0x2000, VITAPAD_BTN_B}, {0x4000, VITAPAD_BTN_X}, {0x8000, VITAPAD_BTN_Y},
        };
        for (int i = 0; i < (int)ARRAYSIZE(map); ++i) {
            if (state.Gamepad.wButtons & map[i].x) {
                *controls |= map[i].v;
            }
        }
        if (state.Gamepad.bLeftTrigger > 128) *controls |= VITAPAD_BTN_L2;
        if (state.Gamepad.bRightTrigger > 128) *controls |= VITAPAD_BTN_R2;
        axes[0] = state.Gamepad.sThumbLX;
        // XInput's Y grows upwards; the driver's (HID) grows downwards.
        axes[1] = (int16_t)(state.Gamepad.sThumbLY == -32768 ? 32767 : -state.Gamepad.sThumbLY);
        axes[2] = state.Gamepad.sThumbRX;
        axes[3] = (int16_t)(state.Gamepad.sThumbRY == -32768 ? 32767 : -state.Gamepad.sThumbRY);
        return TRUE;
    }
    return FALSE;
}
