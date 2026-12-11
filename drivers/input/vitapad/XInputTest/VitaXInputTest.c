// SPDX-License-Identifier: GPL-2.0-only
//
// VitaXInputTest: reads the pad through XInput, the way most PC games do,
// and checks that every control arrives. Built for ARM64 and x64 (an x64
// game goes through the x64 XInput DLL under emulation).
//
//   VitaXInputTest [seconds] [rumble] [dll=xinput1_3.dll]
//
// seconds  how long to watch the pad (default 60). It stops 3 seconds after
//          every control has been seen.
// rumble   afterwards, asks for the left motor, the right, a light
//          rumble, then off, each for about 1.6 s, and prints what the
//          driver received and the duty it gave the Vita's motor
//          (VitaPadRumble* values).
// dll=     the XInput DLL to load (default xinput1_4.dll, then
//          xinput1_3.dll, then xinput9_1_0.dll).
//
// Prints to the console and to VitaXInputTest-<arch>.log in the current
// directory. No C runtime: Win32 declarations are below, not windows.h.

typedef unsigned char BYTE;
typedef unsigned short WORD;
typedef short SHORT;
typedef unsigned long DWORD;
typedef int BOOL;
typedef unsigned short WCHAR;
typedef void *HANDLE;
typedef void *HMODULE;
typedef void *HKEY;
typedef unsigned long long ULONGLONG;
typedef unsigned long long size_t;

#define WINAPI __stdcall
#define IMPORT __declspec(dllimport)
#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define INVALID_HANDLE_VALUE ((HANDLE)(long long)-1)
#define GENERIC_WRITE 0x40000000
#define FILE_SHARE_READ 1
#define CREATE_ALWAYS 2
#define HKEY_LOCAL_MACHINE ((HKEY)(long long)(int)0x80000002)
#define KEY_READ 0x20019
#define REG_DWORD 4
#define REG_BINARY 3
#define ERROR_SUCCESS 0
#define ERROR_DEVICE_NOT_CONNECTED 1167

IMPORT HANDLE WINAPI GetStdHandle(DWORD);
IMPORT BOOL WINAPI WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
IMPORT HANDLE WINAPI CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
IMPORT BOOL WINAPI CloseHandle(HANDLE);
IMPORT void WINAPI Sleep(DWORD);
IMPORT ULONGLONG WINAPI GetTickCount64(void);
IMPORT HMODULE WINAPI LoadLibraryW(const WCHAR *);
IMPORT void *WINAPI GetProcAddress(HMODULE, const char *);
IMPORT DWORD WINAPI GetModuleFileNameW(HMODULE, WCHAR *, DWORD);
IMPORT WCHAR *WINAPI GetCommandLineW(void);
IMPORT void WINAPI ExitProcess(unsigned int);
IMPORT long WINAPI RegOpenKeyExW(HKEY, const WCHAR *, DWORD, DWORD, HKEY *);
IMPORT long WINAPI RegEnumKeyExW(HKEY, DWORD, WCHAR *, DWORD *, DWORD *, WCHAR *, DWORD *, void *);
IMPORT long WINAPI RegQueryValueExW(HKEY, const WCHAR *, DWORD *, DWORD *, BYTE *, DWORD *);
IMPORT long WINAPI RegCloseKey(HKEY);

typedef struct {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
} XINPUT_GAMEPAD;

typedef struct {
    DWORD dwPacketNumber;
    XINPUT_GAMEPAD Gamepad;
} XINPUT_STATE;

typedef struct {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
} XINPUT_VIBRATION;

typedef struct {
    BYTE Type;
    BYTE SubType;
    WORD Flags;
    XINPUT_GAMEPAD Gamepad;
    XINPUT_VIBRATION Vibration;
} XINPUT_CAPABILITIES;

typedef struct {
    BYTE BatteryType;
    BYTE BatteryLevel;
} XINPUT_BATTERY_INFORMATION;

typedef DWORD(WINAPI *GET_STATE)(DWORD, XINPUT_STATE *);
typedef DWORD(WINAPI *SET_STATE)(DWORD, XINPUT_VIBRATION *);
typedef DWORD(WINAPI *GET_CAPABILITIES)(DWORD, DWORD, XINPUT_CAPABILITIES *);
typedef DWORD(WINAPI *GET_BATTERY)(DWORD, BYTE, XINPUT_BATTERY_INFORMATION *);

#if defined(__aarch64__)
#define ARCH "arm64"
#define ARCH_W u"arm64"
#elif defined(__x86_64__)
#define ARCH "x64"
#define ARCH_W u"x64"
#else
#error unsupported architecture
#endif

// clang may emit calls to these for struct copies and zero fills.
void *memset(void *d, int c, size_t n)
{
    volatile BYTE *p = d;
    while (n--) {
        *p++ = (BYTE)c;
    }
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    volatile BYTE *p = d;
    const BYTE *q = s;
    while (n--) {
        *p++ = *q++;
    }
    return d;
}

static HANDLE out_console;
static HANDLE out_log = INVALID_HANDLE_VALUE;
static char line[1024];
static unsigned int line_length;

static void flush(void)
{
    DWORD written;
    if (line_length == 0) {
        return;
    }
    WriteFile(out_console, line, line_length, &written, 0);
    if (out_log != INVALID_HANDLE_VALUE) {
        WriteFile(out_log, line, line_length, &written, 0);
    }
    line_length = 0;
}

static void put(const char *text)
{
    while (*text) {
        if (line_length >= sizeof(line) - 2) {
            flush();
        }
        if (*text == '\n') {
            line[line_length++] = '\r';
        }
        line[line_length++] = *text++;
    }
}

static void put_w(const WCHAR *text)
{
    char one[2] = {0, 0};
    for (; *text; ++text) {
        one[0] = *text < 0x80 ? (char)*text : '?';
        put(one);
    }
}

static void put_int(long long value)
{
    char digits[24];
    int n = 0;
    unsigned long long magnitude = value < 0 ? (unsigned long long)-value : (unsigned long long)value;
    if (value < 0) {
        put("-");
    }
    do {
        digits[n++] = (char)('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude);
    while (n) {
        char one[2] = {digits[--n], 0};
        put(one);
    }
}

static void put_hex(unsigned long long value, int width)
{
    static const char hex[] = "0123456789abcdef";
    for (int shift = (width - 1) * 4; shift >= 0; shift -= 4) {
        char one[2] = {hex[(value >> shift) & 15], 0};
        put(one);
    }
}

// Seconds with one decimal, from milliseconds.
static void put_seconds(ULONGLONG ms)
{
    put_int((long long)(ms / 1000));
    put(".");
    put_int((long long)(ms % 1000 / 100));
}

static int same_w(const WCHAR *a, const WCHAR *b, int length)
{
    for (int i = 0; i < length; ++i) {
        WCHAR x = a[i] >= 'A' && a[i] <= 'Z' ? (WCHAR)(a[i] + 32) : a[i];
        WCHAR y = b[i] >= 'A' && b[i] <= 'Z' ? (WCHAR)(b[i] + 32) : b[i];
        if (x != y) {
            return 0;
        }
    }
    return 1;
}

static const struct {
    WORD bit;
    const char *name;
} buttons[] = {
    {0x1000, "A"},          {0x2000, "B"},          {0x4000, "X"},         {0x8000, "Y"},
    {0x0100, "LB"},         {0x0200, "RB"},         {0x0020, "Back"},      {0x0010, "Start"},
    {0x0040, "LS"},         {0x0080, "RS"},         {0x0001, "Up"},        {0x0002, "Down"},
    {0x0004, "Left"},       {0x0008, "Right"},      {0x0400, "Guide"},
};
#define BUTTON_COUNT (sizeof(buttons) / sizeof(buttons[0]))

static void put_buttons(WORD pressed)
{
    int any = 0;
    for (unsigned int i = 0; i < BUTTON_COUNT; ++i) {
        if (pressed & buttons[i].bit) {
            put(any ? "," : "");
            put(buttons[i].name);
            any = 1;
        }
    }
    if (!any) {
        put("-");
    }
}

// The gamepad driver's diagnostics, under its device's Device Parameters.
static long pad_key_error;

static HKEY open_pad_key(void)
{
    static const WCHAR base[] = u"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\RKCP0A17";
    static WCHAR path[200];
    WCHAR instance[64];
    DWORD size = 64;
    HKEY key = 0;
    HKEY parent;
    int n = 0;

    pad_key_error = RegOpenKeyExW(HKEY_LOCAL_MACHINE, base, 0, KEY_READ, &parent);
    if (pad_key_error != ERROR_SUCCESS) {
        return 0;
    }
    if (RegEnumKeyExW(parent, 0, instance, &size, 0, 0, 0, 0) == ERROR_SUCCESS) {
        for (const WCHAR *s = base; *s; ++s) {
            path[n++] = *s;
        }
        path[n++] = '\\';
        for (DWORD i = 0; i < size; ++i) {
            path[n++] = instance[i];
        }
        for (const WCHAR *s = u"\\Device Parameters"; *s; ++s) {
            path[n++] = *s;
        }
        path[n] = 0;
        pad_key_error = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &key);
        if (pad_key_error != ERROR_SUCCESS) {
            key = 0;
        }
    }
    RegCloseKey(parent);
    return key;
}

static void put_pad_value(HKEY key, const WCHAR *name)
{
    BYTE data[32];
    DWORD size = sizeof(data);
    DWORD type = 0;

    put("  ");
    put_w(name);
    put(" = ");
    if (RegQueryValueExW(key, name, 0, &type, data, &size) != ERROR_SUCCESS) {
        put("(none)\n");
        return;
    }
    if (type == REG_DWORD && size == 4) {
        DWORD value = data[0] | (DWORD)data[1] << 8 | (DWORD)data[2] << 16 | (DWORD)data[3] << 24;
        put_int((long long)value);
        put(" (0x");
        put_hex(value, 8);
        put(")\n");
        return;
    }
    for (DWORD i = 0; i < size; ++i) {
        put_hex(data[i], 2);
        put(i + 1 < size ? " " : "");
    }
    put("\n");
}

static void put_pad_values(const char *title, int rumble_only)
{
    static const WCHAR *const all[] = {
        u"VitaPadMode", u"VitaPadDefaultMode", u"VitaPadModeActive", u"VitaPadModeSwitches", u"VitaPadVhfCreate",
        u"VitaPadVhfStart", u"VitaPadXboxCreate", u"VitaPadSpiRead",
    };
    static const WCHAR *const rumble[] = {
        u"VitaPadRumbleWrites", u"VitaPadRumbleBytes", u"VitaPadRumbleReport", u"VitaPadRumbleMotors",
        u"VitaPadRumblePwm", u"VitaPadRumblePeriod", u"VitaPadRumbleDuty",
    };
    HKEY key = open_pad_key();

    put(title);
    put("\n");
    if (!key) {
        put(pad_key_error == 5 ? "  (access denied: run from an administrator prompt)\n"
                               : "  (no RKCP0A17 gamepad device in the registry)\n");
        flush();
        return;
    }
    if (!rumble_only) {
        for (unsigned int i = 0; i < sizeof(all) / sizeof(all[0]); ++i) {
            put_pad_value(key, all[i]);
        }
    }
    for (unsigned int i = 0; i < sizeof(rumble) / sizeof(rumble[0]); ++i) {
        put_pad_value(key, rumble[i]);
    }
    RegCloseKey(key);
    flush();
}

static int parse_int(const WCHAR *s, int length)
{
    int value = 0;
    for (int i = 0; i < length; ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return -1;
        }
        value = value * 10 + (s[i] - '0');
    }
    return length ? value : -1;
}

void Start(void)
{
    static const WCHAR *const default_dlls[] = {u"xinput1_4.dll", u"xinput1_3.dll", u"xinput9_1_0.dll"};
    static WCHAR dll_name[64];
    static WCHAR module_path[260];
    const WCHAR *dll_choice = 0;
    int seconds = 60;
    int rumble = 0;
    HMODULE dll = 0;
    int failures = 0;

    out_console = GetStdHandle(STD_OUTPUT_HANDLE);
    out_log = CreateFileW(u"VitaXInputTest-" ARCH_W u".log", GENERIC_WRITE, FILE_SHARE_READ, 0, CREATE_ALWAYS,
                          0x80, 0);

    // Arguments: skip the program name, then words separated by spaces.
    const WCHAR *cmd = GetCommandLineW();
    if (*cmd == '"') {
        for (++cmd; *cmd && *cmd != '"'; ++cmd) {
        }
        if (*cmd) {
            ++cmd;
        }
    } else {
        while (*cmd && *cmd != ' ') {
            ++cmd;
        }
    }
    for (;;) {
        while (*cmd == ' ') {
            ++cmd;
        }
        if (!*cmd) {
            break;
        }
        const WCHAR *word = cmd;
        while (*cmd && *cmd != ' ') {
            ++cmd;
        }
        int n = (int)(cmd - word);
        int value = parse_int(word, n);
        if (value > 0) {
            seconds = value;
        } else if (n == 6 && same_w(word, u"rumble", 6)) {
            rumble = 1;
        } else if (n > 4 && n < 60 && same_w(word, u"dll=", 4)) {
            for (int i = 0; i < n - 4; ++i) {
                dll_name[i] = word[4 + i];
            }
            dll_name[n - 4] = 0;
            dll_choice = dll_name;
        }
    }

    put("VitaXInputTest (" ARCH ")\n");
    if (dll_choice) {
        dll = LoadLibraryW(dll_choice);
    } else {
        for (unsigned int i = 0; i < 3 && !dll; ++i) {
            dll = LoadLibraryW(default_dlls[i]);
        }
    }
    if (!dll) {
        put("FAIL: no XInput DLL could be loaded\n");
        flush();
        ExitProcess(2);
    }
    GetModuleFileNameW(dll, module_path, 260);
    put("XInput: ");
    put_w(module_path);
    put("\n");

    GET_STATE get_state = (GET_STATE)GetProcAddress(dll, (const char *)(size_t)100); // XInputGetStateEx
    int with_guide = get_state != 0;
    if (!get_state) {
        get_state = (GET_STATE)GetProcAddress(dll, "XInputGetState");
    }
    SET_STATE set_state = (SET_STATE)GetProcAddress(dll, "XInputSetState");
    GET_CAPABILITIES get_caps = (GET_CAPABILITIES)GetProcAddress(dll, "XInputGetCapabilities");
    GET_BATTERY get_battery = (GET_BATTERY)GetProcAddress(dll, "XInputGetBatteryInformation");
    if (!get_state) {
        put("FAIL: the DLL has no XInputGetState\n");
        flush();
        ExitProcess(2);
    }
    put(with_guide ? "Guide button: readable (XInputGetStateEx)\n"
                   : "Guide button: not readable with this DLL\n");
    put_pad_values("Gamepad driver:", 0);

    // Find the pad.
    int slot = -1;
    for (int i = 0; i < 4; ++i) {
        XINPUT_STATE state;
        DWORD result = get_state((DWORD)i, &state);
        put("Slot ");
        put_int(i);
        if (result != ERROR_SUCCESS) {
            put(result == ERROR_DEVICE_NOT_CONNECTED ? ": not connected\n" : ": error ");
            if (result != ERROR_DEVICE_NOT_CONNECTED) {
                put_int((long long)result);
                put("\n");
            }
            continue;
        }
        put(": connected");
        if (get_caps) {
            XINPUT_CAPABILITIES caps;
            if (get_caps((DWORD)i, 0, &caps) == ERROR_SUCCESS) {
                put(", type ");
                put_int(caps.Type);
                put(" subtype ");
                put_int(caps.SubType);
                put(caps.SubType == 1 ? " (gamepad)" : "");
                put(" flags 0x");
                put_hex(caps.Flags, 4);
                put(" vibration ");
                put(caps.Vibration.wLeftMotorSpeed || caps.Vibration.wRightMotorSpeed ? "yes" : "no");
            }
        }
        if (get_battery) {
            XINPUT_BATTERY_INFORMATION battery;
            if (get_battery((DWORD)i, 0, &battery) == ERROR_SUCCESS) {
                put(", battery type ");
                put_int(battery.BatteryType);
                put(battery.BatteryType == 1 ? " (wired)" : "");
            }
        }
        put("\n");
        if (slot < 0) {
            slot = i;
        }
    }
    flush();
    if (slot < 0) {
        put("FAIL: XInput sees no controller. Is the pad in Xbox mode (VitaPadModeActive = 1)?\n");
        flush();
        ExitProcess(1);
    }

    put("\nPress every button, the D-pad in all four directions, both triggers, and move both\n"
        "sticks to all four edges. Watching slot ");
    put_int(slot);
    put(" for up to ");
    put_int(seconds);
    put(" s.\n");
    flush();

    WORD seen = 0;
    int lt_max = 0;
    int rt_max = 0;
    int low[4] = {0, 0, 0, 0};
    int high[4] = {0, 0, 0, 0};
    DWORD packet = 0xffffffff;
    ULONGLONG start = GetTickCount64();
    ULONGLONG printed = 0;
    ULONGLONG done_at = 0;
    XINPUT_STATE state;
    WORD want = 0;
    for (unsigned int i = 0; i < BUTTON_COUNT; ++i) {
        if (buttons[i].bit != 0x0400 || with_guide) {
            want |= buttons[i].bit;
        }
    }
    int lost = 0;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now - start >= (ULONGLONG)seconds * 1000 || (done_at && now >= done_at)) {
            break;
        }
        DWORD result = get_state((DWORD)slot, &state);
        if (result != ERROR_SUCCESS) {
            if (!lost) {
                put("t=");
                put_seconds(now - start);
                put(" slot disconnected (error ");
                put_int((long long)result);
                put(")\n");
                flush();
            }
            lost = 1;
            Sleep(50);
            continue;
        }
        if (lost) {
            put("t=");
            put_seconds(now - start);
            put(" slot connected again\n");
            lost = 0;
        }
        if (state.dwPacketNumber != packet) {
            const XINPUT_GAMEPAD *g = &state.Gamepad;
            const int axes[4] = {g->sThumbLX, g->sThumbLY, g->sThumbRX, g->sThumbRY};
            packet = state.dwPacketNumber;
            seen |= g->wButtons;
            lt_max = g->bLeftTrigger > lt_max ? g->bLeftTrigger : lt_max;
            rt_max = g->bRightTrigger > rt_max ? g->bRightTrigger : rt_max;
            for (int i = 0; i < 4; ++i) {
                low[i] = axes[i] < low[i] ? axes[i] : low[i];
                high[i] = axes[i] > high[i] ? axes[i] : high[i];
            }
            if (now - printed >= 100) {
                printed = now;
                put("t=");
                put_seconds(now - start);
                put(" buttons ");
                put_buttons(g->wButtons);
                put(" LT ");
                put_int(g->bLeftTrigger);
                put(" RT ");
                put_int(g->bRightTrigger);
                put(" L(");
                put_int(g->sThumbLX);
                put(",");
                put_int(g->sThumbLY);
                put(") R(");
                put_int(g->sThumbRX);
                put(",");
                put_int(g->sThumbRY);
                put(")\n");
                flush();
            }
            int sticks_done = 1;
            for (int i = 0; i < 4; ++i) {
                sticks_done &= low[i] <= -24000 && high[i] >= 24000;
            }
            if (!done_at && (seen & want) == want && lt_max == 255 && rt_max == 255 && sticks_done) {
                put("Everything seen; stopping in 3 s.\n");
                flush();
                done_at = now + 3000;
            }
        }
        Sleep(8);
    }

    // Summary.
    put("\nSummary (slot ");
    put_int(slot);
    put(")\n  buttons seen: ");
    put_buttons(seen);
    put("\n  not seen:     ");
    put_buttons((WORD)(want & ~seen));
    put("\n  LT max ");
    put_int(lt_max);
    put(", RT max ");
    put_int(rt_max);
    put(" (255 expected; L2 and R2 are digital)\n");
    static const char *const axis_names[4] = {"LX", "LY", "RX", "RY"};
    for (int i = 0; i < 4; ++i) {
        put("  ");
        put(axis_names[i]);
        put(" ");
        put_int(low[i]);
        put(" .. ");
        put_int(high[i]);
        put(low[i] <= -24000 && high[i] >= 24000 ? "\n" : "  (did not reach both edges)\n");
    }
    if (get_state((DWORD)slot, &state) == ERROR_SUCCESS) {
        const XINPUT_GAMEPAD *g = &state.Gamepad;
        put("  at rest now: buttons ");
        put_buttons(g->wButtons);
        put(" L(");
        put_int(g->sThumbLX);
        put(",");
        put_int(g->sThumbLY);
        put(") R(");
        put_int(g->sThumbRX);
        put(",");
        put_int(g->sThumbRY);
        put(")\n");
    }
    if ((seen & want) != want) {
        ++failures;
    }
    if (lt_max != 255 || rt_max != 255) {
        ++failures;
    }
    for (int i = 0; i < 4; ++i) {
        if (low[i] > -24000 || high[i] < 24000) {
            ++failures;
            break;
        }
    }
    put(failures ? "RESULT: incomplete, see above\n" : "RESULT: PASS, every control arrived through XInput\n");
    flush();

    if (rumble) {
        static const struct {
            WORD left;
            WORD right;
            const char *what;
        } steps[] = {
            {65535, 0, "left (strong) motor full: the motor runs hard"},
            {0, 65535, "right (weak) motor full: the motor runs hard"},
            {16384, 0, "left motor 25%: a light buzz"},
            {0, 0, "both off: the motor stops"},
        };
        put("\nRumble: the Vita has one motor; each step lasts about 1.6 s.\n"
            "VitaPadRumblePwm 1 = motor ready (0 = firmware without it), Duty is out of Period\n");
        if (!set_state) {
            put("  this DLL has no XInputSetState\n");
        }
        for (unsigned int i = 0; set_state && i < sizeof(steps) / sizeof(steps[0]); ++i) {
            XINPUT_VIBRATION vibration = {steps[i].left, steps[i].right};
            DWORD result = set_state((DWORD)slot, &vibration);
            put("XInputSetState ");
            put(steps[i].what);
            put(": result ");
            put_int((long long)result);
            put("\n");
            flush();
            Sleep(1600); // the driver records at most once a second
            put_pad_values("  driver received:", 1);
        }
    }
    put_pad_values("\nGamepad driver at the end:", 0);
    flush();
    if (out_log != INVALID_HANDLE_VALUE) {
        CloseHandle(out_log);
    }
    ExitProcess(failures ? 1 : 0);
}
