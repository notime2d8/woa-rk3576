// SPDX-License-Identifier: GPL-2.0-only
//
// VitaControl: a quick settings panel for the RG Vita Pro under Windows.
//
// Opens with the HOME key (which otherwise opens the browser), with
// Menu + R1 on the gamepad (vitapad 1.0.0.18+), from the tray icon, or with
// "VitaControl.exe --toggle". Driven with the D-pad or left stick, A, B and
// L1/R1, or by touch. While it is open the driver gives games a released
// pad, so nothing leaks into the game.
//
//   VitaControl.exe [--background] [--toggle] [--render <page> <file.bmp> [width height]]
//
// --background  start in the tray without showing the panel (logon task)
// --toggle      show or hide the panel of the copy already running
// --render      draw one page to a bitmap and exit (for previews)
// --gfxtest <file.txt>  step the Graphics page's rows on a scratch key and
//               log the registry after each step (a developer check)
// --sharetest <file.txt>  step the Tools page's Wi-Fi transfer section
//               through its states with made-up results, check the rows and
//               the tab row (a developer check; changes nothing in Windows)
#include "vitacontrol.h"
#include "../../drivers/power/vitacpufreq/vitacpufreqctl.h"
#include <shellapi.h>
#include <shellscalingapi.h>
#include <dbt.h>
#include <wchar.h>

#include "graphics_store.h"
#include "graphics_options.h"
#include "share.h"

// ---- Model ------------------------------------------------------------------

// IT_TEXT: a help topic, a heading and a wrapped paragraph. It takes the
// focus only so the D-pad can scroll through the help.
// IT_INFO: a line of small text; with a body, a wrapped paragraph instead.
// IT_VALUE: a label and a value to read (Wi-Fi transfer); with an id it is
// selectable and A does its action word ("Show").
typedef enum { IT_HEADER, IT_INFO, IT_TOGGLE, IT_SLIDER, IT_CHOICE, IT_ACTION, IT_TEXT, IT_VALUE } ItemType;

#define MAX_CHOICES 32
#define MAX_ITEMS 96           // the Graphics page lists up to 80 games

typedef struct {
    ItemType type;
    int id;
    int arg;
    wchar_t label[48];
    wchar_t detail[96];        // info text, or a note under the label
    int value;                 // toggle 0/1, slider value, choice index
    int min, max, step;        // slider
    int count;                 // choices
    wchar_t choice[MAX_CHOICES][40];
    int choiceValue[MAX_CHOICES];
    BOOL disabled;
    ULONGLONG armedUntil;      // actions that ask for a second press
    const wchar_t *body;       // IT_TEXT and IT_INFO paragraph
    int height;                // IT_TEXT and IT_INFO with a body, measured when drawn
    // Graphics options:
    BOOL wide;                 // the label has the first line to itself
    BOOL warn;                 // the detail in the warning colour
    BOOL dimValue;             // the value is inherited: drawn dimmed
    const wchar_t *help;       // shown under the list while the row is selected
    // Wi-Fi transfer:
    const wchar_t *action;     // IT_VALUE: the word at the right, in the accent colour
} Item;

enum {
    PAGE_QUICK, PAGE_CONTROLLER, PAGE_DISPLAY, PAGE_PERFORMANCE, PAGE_GRAPHICS, PAGE_SYSTEM, PAGE_TOOLS, PAGE_HELP,
    PAGE_COUNT
};
static const wchar_t *PageNames[PAGE_COUNT] = {L"Quick", L"Controller", L"Display", L"Performance", L"Graphics",
                                               L"System", L"Tools", L"Help"};

enum {
    ID_NONE, ID_BATTERY, ID_BRIGHTNESS, ID_VOLUME, ID_MUTE, ID_SPEAKER_BOOST, ID_HEADPHONE_BOOST, ID_CHARGE_LIMIT, ID_POWERMODE, ID_PADMODE, ID_MOUSE,
    ID_AUTOROTATE, ID_KEYBOARD, ID_DESKTOP, ID_CLOSEAPP, ID_TASKMGR,
    ID_PADINFO, ID_SWAP, ID_SHORTCUTS, ID_GAMEBAR, ID_DZ_LEFT, ID_DZ_RIGHT, ID_CALIBRATE, ID_CAL_RESET,
    ID_LED_ON, ID_LED_LEFT, ID_LED_RIGHT, ID_LED_LEVEL, ID_LED_EFFECT, ID_LED_SPEED, ID_STICKS,
    ID_RESOLUTION, ID_REFRESH, ID_DISPLAY_APPLY, ID_PROJECTION, ID_EMU_SCALE,
    ID_CPU_INFO, ID_CPU_BIG, ID_CPU_LITTLE, ID_CPU_HIGH, ID_GPU, ID_GPU_MHZ, ID_GPU_SCALE, ID_LOAD, ID_LOAD_LITTLE, ID_GPU_LOAD,
    ID_TEMPS, ID_TEMPS2, ID_TEMP_F,
    ID_MOTION, ID_TOUCH, ID_KEYBOARD_AUTO, ID_SLEEP, ID_RESTART, ID_SHUTDOWN, ID_ABOUT, ID_EXIT, ID_HELP, ID_TOPIC,
    ID_GFX_ENABLED, ID_GFX_SCOPE, ID_GFX_PICK, ID_GFX_OPTION, ID_GFX_FOLD, ID_GFX_RESET_APP, ID_GFX_FORGET,
    ID_GFX_RESET_ALL,
    ID_SHARE, ID_SHARE_PASSWORD, ID_SHARE_NEWPASS, ID_SHARE_FOLDER,
};

// Why the Motion sensors [0] or Touchscreen [1] switch did not change, if it did not.
#define DEVICE_REFUSED L"Applies after the next restart"
static const wchar_t *DeviceNote[2];

static Item Items[MAX_ITEMS];
static BOOL TempF(void);   // temperatures in Fahrenheit (Performance page)
static int ItemCount;
static int Page;
static int Focus;
static int Scroll;            // first pixel row of the list shown
static HWND Window;
// The list was dragged by touch or the mouse: it stays where it was put,
// instead of following the selected row, until a row is picked again.
static BOOL FreeScroll;
static BOOL Visible;
static BOOL Elevated;
static BOOL MouseMode;
static UINT ToggleMessage;
static UINT KeyboardMessage;   // a second copy with --keyboard
static BOOL HomePending;       // one HOME press seen, waiting for a second
#define WM_APP_HOME (WM_APP + 3)
#define TIMER_HOME 9
#define HOME_DOUBLE_MS 320
static UINT TaskbarCreated;
static PadInfo Pad;
static uint32_t PadFlags;     // saved driver flags (swap, passthrough)
static DisplayInfo Displays[4];
static int DisplayCount;
// Resolution and refresh rate are picked first and set with the Apply row:
// stepping through the list used to switch the screen at every step, so
// one press left could land on a mode that showed an enlarged picture with
// no way to tell which one it was (user, November 30, 2026).
static struct {
    BOOL on;
    int size;                 // width << 16 | height
    int hz;
} Pending[4];
static ULONGLONG LastTouch;   // last change by the user, to hold refreshes back
static NOTIFYICONDATAW Tray;
static HICON AppIcon;
static BOOL Preview;          // --render: sample data, no driver or devices

// Calibration wizard (Controller page).
static int CalStep;           // 0 off; 1 let go; 2 centring; 3 rotate; 4 done
static wchar_t CalMessage[96];

// Layout, in pixels at the current DPI.
static int Dpi = 96;
static int S(int v) { return MulDiv(v, Dpi, 96); }
static HFONT FontTitle, FontText, FontSmall, FontTab, FontBody;

// ---- Colours ----------------------------------------------------------------

#define RGBC(r, g, b) RGB(r, g, b)
static const COLORREF ColBack = RGBC(0x17, 0x19, 0x1e);
static const COLORREF ColPanel = RGBC(0x20, 0x23, 0x2a);
static const COLORREF ColFocus = RGBC(0x2c, 0x3e, 0x5c);
static const COLORREF ColAccent = RGBC(0x4c, 0x9a, 0xff);
static const COLORREF ColText = RGBC(0xec, 0xee, 0xf2);
static const COLORREF ColDim = RGBC(0x8d, 0x93, 0x9e);
static const COLORREF ColTrack = RGBC(0x3a, 0x3e, 0x48);
static const COLORREF ColWarn = RGBC(0xff, 0xb0, 0x4c);

// The colour presets of the Vita's Android settings (losrock DeviceSettings).
// ---- Help -------------------------------------------------------------------

static const struct { const wchar_t *title, *body; } HelpTopics[] = {
    {L"Opening and closing",
     L"Press HOME once, or hold Menu and press R1. Press B, HOME or Menu + R1 again to close it. "
     L"Pressing HOME twice quickly is for the on-screen keyboard, so the panel waits a moment after "
     L"one press. "
     L"You can also click the blue V in the taskbar's notification area. While the panel is open, "
     L"games get no input from the gamepad, so nothing you press here reaches the game."},
    {L"Moving around",
     L"Up and down on the D-pad or left stick pick a row; left and right change it. A selects or "
     L"switches. L1 and R1 change tabs. With touch, tap a tab or a row, tap the left or right half "
     L"of a value to step it back or forward, or tap a slider where you want it. Tabs that do not "
     L"fit slide into view as you move along the row."},
    {L"On-screen keyboard",
     L"Press HOME twice quickly to open it, and twice again to close it. Menu + L1 and On-screen "
     L"keyboard on the Quick and System tabs do the same; Hide at its top right always closes it. "
     L"It types into whichever window you were using. With touch, tap the keys; backspace, space "
     L"and the arrows repeat while held. With the gamepad: D-pad or left stick moves, A types, "
     L"B is backspace, X is space, Y is shift, L1 and R1 move the text cursor, L2 switches to "
     L"symbols, Start is Enter, Select hides it and R3 moves it. Games get no gamepad input while "
     L"it is open."},
    {L"Keyboard pages, numbers and shortcuts",
     L"Hold a letter on the top row for the small number shown on it. ?123 has numbers and common "
     L"symbols; =\\< from there has the rest and the PC keys: Esc, Tab, Del, arrows, Home, End, "
     L"Page Up, Page Down, Ctrl, Alt and Win. ABC goes back to letters. Shift once is for one "
     L"capital, twice is caps lock. Ctrl, Alt and Win apply to the next key you press, so Ctrl "
     L"then C copies; Win twice opens Start."},
    {L"Keyboard size and position",
     L"The keyboard fits the screen it opens on, the built-in screen or an HDMI or DisplayPort "
     L"monitor. Size at its top right steps through small, medium and large and is remembered. "
     L"Move puts it at the top of the screen when it covers what you are typing into."},
    {L"Menu button shortcuts",
     L"Hold Menu and press R1 for this panel, L1 for the on-screen keyboard, X to show the desktop, "
     L"or Y for sticks as mouse. Hold Menu + Select + Start for 2 seconds to switch the controller "
     L"type. On its own, Menu reaches games as a short tap when you let go: it is the Xbox button "
     L"in Xbox mode. Turn off Menu shortcuts on the Controller tab to make Menu a plain button."},
    {L"Controller type",
     L"Xbox controller is what most PC games expect (XInput); use it unless a game misbehaves. "
     L"HID gamepad is a generic controller for emulators, Steam Input and older games. Switching "
     L"takes a few seconds while Windows replaces the device."},
    {L"Swap A/B and X/Y",
     L"Games show Xbox button names. If their prompts feel the wrong way round on the Vita's "
     L"buttons, turn this on to swap A with B and X with Y. It changes what games see, not this panel."},
    {L"Deadzones",
     L"How far a stick must move from the centre before it counts. Raise it if something drifts "
     L"while you are not touching the stick; lower it if small movements are lost. The default is 9%."},
    {L"Calibrating the sticks",
     L"1. Choose Calibrate sticks on the Controller tab and let go of both sticks. "
     L"2. Press A; the centre is measured in under a second. "
     L"3. Turn both sticks slowly around their outer edge three times. "
     L"4. Press A to save. If a stick did not reach far enough, you are asked to start again. "
     L"Reset calibration goes back to the defaults. Calibrate again if a stick drifts or cannot "
     L"reach full speed in games."},
    {L"Stick lights",
     L"Turn Lights on, then pick an effect. Solid and Breathing use the colour chosen for each "
     L"stick; the rainbow effects choose their own. Effect speed is for the animated effects. Light "
     L"brightness sets both rings. The lights go out during sleep and come back when it wakes."},
    {L"Sticks as mouse",
     L"For the Windows desktop. The left stick moves the pointer and the right stick scrolls. "
     L"A or R2 clicks, B or L2 right-clicks. The D-pad sends arrow keys, Start is Enter, Select is "
     L"Escape and X opens the keyboard. Games get no gamepad input while it is on. Turn it off with "
     L"Menu + Y or on the Quick tab."},
    {L"Screens, resolution and refresh rate",
     L"On the Display tab, Screens picks the built-in screen only, duplicate, extend, or the "
     L"external screen only (HDMI, or DisplayPort over USB-C). Each connected screen has its own "
     L"resolution and refresh rate: pick them with left and right, then choose Apply under them. "
     L"Nothing changes until Apply. After any change, press A or tap to keep it within 15 seconds; "
     L"otherwise it is undone, so a blank screen puts itself right."},
    {L"Screens and cables",
     L"At the end of the Display tab. Vsync at the screen's own rate, HDMI 2.0 modes, Largest HDMI mode, "
     L"DisplayPort sound, Three screens, TV plugged in after start, 4K at 60 Hz on HDMI 2.0 TVs and Largest "
     L"DisplayPort mode are settings of the Mali display driver itself. They apply to every "
     L"program and take effect after Windows restarts. The two HDMI ones only matter with a TV or "
     L"monitor attached. Per-game graphics settings and Reset all graphics settings leave them alone: "
     L"to undo one, set it back to its default (On, On, 3840x2160, Normal, Off, First plugged, Offered, 2560x1600). "
     L"TV plugged in after start shows a TV or DisplayPort screen plugged in while the Vita runs on its own screen "
     L"next to it (choose Extend with Win+P the first time); HDMI and DisplayPort take turns. 4K at 60 Hz on HDMI "
     L"2.0 TVs lists 3840x2160 at 60 Hz in YCbCr 4:2:0 for TVs that take it only that way (new, untested). "
     L"Three screens shows the built-in "
     L"screen, an HDMI TV and a USB-C DisplayPort screen at once when both are plugged in at start (new, "
     L"untested; DisplayPort is then 1920x1080 at most). DisplayPort sound sends "
     L"sound to a USB-C DisplayPort screen as a second output, Digital Output, in Windows' sound "
     L"settings: Normal only to a screen that says it has speakers, Always to any screen, Never to "
     L"none. USB-C DisplayPort needs no setting: a USB-C monitor, or a USB-C to HDMI or "
     L"DisplayPort cable, shows the desktop either way up, plugged in before or after the Vita is "
     L"switched on. A monitor that charges laptops "
     L"through USB-C is not supported. Two DisplayPort lanes carry up to 1080p at 60 Hz."},
    {L"Emulator window size",
     L"At the end of the Display tab, under Programs. DuckStation, ARMSX2 and Dolphin draw their "
     L"settings windows larger than the screen at the Vita's 175% zoom; this shrinks them, 80% by "
     L"default. It applies the next time each program starts, and 100% leaves them at full size."},
    {L"Brightness and auto-rotate",
     L"Brightness works on the built-in screen when the Mali display driver runs it; otherwise the "
     L"slider is greyed out. Auto-rotate needs the motion sensors switched on."},
    {L"Power mode and CPU limits",
     L"Power mode is Windows' own setting: Best efficiency saves battery, Best performance favours "
     L"speed. The core limits cap the CPU clock to save battery or heat; Automatic lets the CPU "
     L"scaling driver use up to 1800 MHz. Higher CPU speeds allows 2016 MHz on the little cores and "
     L"2208 MHz on the big ones, after a warning: the Vita then runs hotter and the battery drains "
     L"faster; the driver still slows the CPU down at 85 degrees. These need the vitacpufreq driver, "
     L"and the CPU briefly runs at 1.2 GHz while a change applies. GPU max speed sets the graphics chip's clock and voltage at once: lower saves battery and heat, "
     L"800 and 900 MHz are faster than the usual speed but hotter, and ask first; the driver slows the "
     L"GPU down when it gets hot. Slow the GPU down when idle lets the speed follow the load, from 300 MHz "
     L"up to the max you chose. Automatic leaves the GPU to the graphics driver at its usual fixed speed."},
    {L"Graphics settings",
     L"The Graphics tab changes options of the graphics drivers (Vulkan, OpenGL and Direct3D) that "
     L"otherwise need typed commands. All games (defaults) sets them for everything. To give one game "
     L"its own settings, choose it under Settings for: a game appears in that list after it has been "
     L"run once, and Add by name is for one that has not. Changes apply the next time a game starts, "
     L"not to a game that is already running. The display driver's own settings are on the Display tab, under Screens and cables."},
    {L"Graphics: changing a setting",
     L"Select a row, or tap its name, to read at the bottom what it does and which driver build has "
     L"it; tap its value to change it. For one game, Same as all games follows the defaults and "
     L"Driver default ignores them. The list is longer than the screen: drag it with a finger, or "
     L"move with the D-pad."},
    {L"Graphics: undoing and switching off",
     L"Experimental options can make a game slower or draw wrongly. To undo that, choose the game, "
     L"then Reset this game at the bottom of the tab, and start the game again. Reset all graphics "
     L"settings clears every setting and keeps the list of games. Switching off Per-game graphics "
     L"settings makes the drivers ignore the whole tab without clearing it; while it is off they also "
     L"stop adding games to the list. A game started with one of these options set as an environment "
     L"variable, in a shortcut or a script, uses that value whatever this tab says."},
    // Every option's label is named in these topics: gen_options.py
    // checks it, so a new driver switch cannot arrive without its help.
    {L"Graphics options: drawing (Vulkan)",
     L"Faster Direct3D 9 games, Send GPU work in larger batches and Reuse vertex output memory are "
     L"experimental ways to gain speed or save memory; the last two made a benchmark much slower at "
     L"times. ARMSX2 combined draw calls reduces Vulkan CPU overhead and is on for ARMSX2 by default. "
     L"16-bit shader maths is off: it may speed up games but can change image quality, so try it per "
     L"game. 16-bit float shaders, also off, tells games the GPU runs 16-bit floating-point shaders; "
     L"it is new, so try it per game. Options that were only ever right one way (15 of them, up to "
     L"1.0.26) are no longer listed: the drivers keep them at that value."},
    {L"Graphics options: memory",
     L"Vertex output memory kept and Geometry heap size are sizes in megabytes; lower the first if a "
     L"32-bit game runs out of memory. Vertex output memory idle time gives back kept memory that no "
     L"frame has used for that many milliseconds (2000 by default). Automatic is right for nearly "
     L"everything. Large draw splitting, "
     L"off by default, splits very large indexed draws so they fit the geometry heap; a draw that "
     L"cannot fit even alone fails cleanly."},
    {L"Graphics options: showing frames (Vulkan and OpenGL)",
     L"Frame pacing and Present frames on a separate thread decide how finished frames reach the "
     L"screen and how they are held to the display's rate; Frame pacing can also cap a game at 30 or "
     L"45 frames a second. Present frames on a separate thread is on, so games do not wait for the "
     L"copy to the window. Turn it off for one game if that game's picture stutters, tears or shows "
     L"old frames. Fast frames (no CPU copy), on from Mali 7.11.47.2771 (OpenGL from 7.11.47.2772), "
     L"shows frames through Windows without a copy on the CPU, in every Vulkan and OpenGL program and in "
     L"games that use DXVK; turn it off for a game whose window is black or cropped or that no longer "
     L"starts."},
    {L"Graphics options: OpenGL",
     L"OpenGL renderer and Report another OpenGL version are for a game that refuses to start or "
     L"draws wrongly; leave them alone otherwise. Games get OpenGL 3.3, the most the GPU supports. "
     L"Report another OpenGL version makes the driver claim a higher version without the features "
     L"behind it: a game that only checks the number then starts, and may still fail later. OpenGL "
     L"renderer does not change Direct3D, which always draws on the Mali. OpenGL tiler memory, 128 MB "
     L"from Mali 7.11.47.2773, holds each frame's triangles sorted into screen tiles: raise it for a "
     L"game whose window stays black or shows old memory while its frame counter runs. Geometry "
     L"shaders (OpenGL, Direct3D), on from Mali 7.11.47.2787, also covers Direct3D 10 and 11 games; "
     L"turn it off for one program that draws wrongly or crashes with it. OpenGL frames side by side "
     L"(off) and Second OpenGL tiler memory, from Mali 7.11.47.2802, let the GPU start a frame while "
     L"the previous one draws; turn it off for a game that flickers or stops."},
    {L"Graphics options: Direct3D speed",
     L"Direct3D fast clears, Direct3D queries without a flush and Direct3D discards (all on, from Mali "
     L"7.11.47.2804) keep each frame in fewer, cheaper GPU passes, which matters most for the desktop on "
     L"a 4K TV; turn one off for a program that draws wrongly. Compressed window buffers (off, "
     L"untested) compresses a game's own window buffers to save memory traffic. Direct3D 11 for video "
     L"players (Mali 7.11.47.2815) lets one program use the hardware video decoder at feature level "
     L"11.0, as VLC, Moonlight and browsers do by default; set it for a player that warns about "
     L"no hardware decoding. Keep it off for games."},
    {L"Motion sensors and touchscreen",
     L"Switch off the motion sensors (gyro and accelerometer) for games that misread them. It "
     L"works at once: the Vita then reports itself held still the normal way up, so the screen "
     L"stays in landscape and auto-rotate stops. Switch off the touchscreen to stop stray "
     L"touches, and switch it back on here with the gamepad; if its row says so, that change "
     L"applies after the next restart. Both stay as set after a restart."},
    {L"Wi-Fi transfer",
     L"Share over Wi-Fi, on the Tools tab, lets a PC copy games onto the Vita. Use it on your home Wi-Fi "
     L"only: switching it on makes that Wi-Fi network Private, so that PCs on it can find the Vita. Folder "
     L"chooses where the files go: C:\\Games or a memory card. The password shown is only for this share, "
     L"not for Windows. Switch Share over Wi-Fi off when you are done; the files stay on the Vita."},
    {L"Wi-Fi transfer: connecting",
     L"On a Windows PC, open File Explorer, type the address shown, such as \\\\VITA-PRO\\Games, in the "
     L"address bar and press Enter, then give the user name and password shown. If the address is not found, "
     L"use the one with numbers. If Windows refuses the name, type the computer name, a backslash and "
     L"VitaShare. On a Mac, in Finder choose Go, then Connect to Server, and type smb:// with the number "
     L"address, such as smb://192.0.2.23/Games."},
    {L"Sleep, restart and shut down",
     L"On the System tab. Each needs A pressed twice, so one stray press does nothing."},
    {L"If something does not work",
     L"HOME does nothing: switch on ADC keys in the firmware setup (RK3576 Platform Configuration, "
     L"ACPI / Device Tree). HOME opens the browser: the panel is not running; restart Windows or run "
     L"Install.cmd from the kit again. Controller settings are greyed out: vitapad 1.0.0.18 or later "
     L"is not installed. To remove the panel, run Remove.cmd from the kit."},
};

static const struct { const wchar_t *name; BYTE r, g, b; } LedColours[] = {
    {L"Red", 255, 0, 0},      {L"Orange", 255, 80, 0}, {L"Yellow", 255, 200, 0},
    {L"Green", 0, 255, 0},    {L"Cyan", 0, 255, 255},  {L"Blue", 0, 0, 255},
    {L"Purple", 140, 0, 255}, {L"Pink", 255, 0, 120},  {L"White", 255, 255, 255},
};

// ---- Item builders ----------------------------------------------------------

static Item *Add(ItemType type, int id, const wchar_t *label)
{
    if (ItemCount >= MAX_ITEMS) {
        return &Items[MAX_ITEMS - 1];
    }
    Item *item = &Items[ItemCount++];
    ZeroMemory(item, sizeof(*item));
    item->type = type;
    item->id = id;
    lstrcpynW(item->label, label, ARRAYSIZE(item->label));
    return item;
}

static Item *AddChoice(int id, const wchar_t *label)
{
    return Add(IT_CHOICE, id, label);
}

static void Choice(Item *item, const wchar_t *text, int value)
{
    if (item->count < MAX_CHOICES) {
        lstrcpynW(item->choice[item->count], text, ARRAYSIZE(item->choice[0]));
        item->choiceValue[item->count] = value;
        ++item->count;
    }
}

static void Select(Item *item, int value)
{
    for (int i = 0; i < item->count; ++i) {
        if (item->choiceValue[i] == value) {
            item->value = i;
            return;
        }
    }
}

static Item *AddSlider(int id, const wchar_t *label, int value, int min, int max, int step)
{
    Item *item = Add(IT_SLIDER, id, label);
    item->value = value;
    item->min = min;
    item->max = max;
    item->step = step;
    return item;
}

static Item *Find(int id)
{
    for (int i = 0; i < ItemCount; ++i) {
        if (Items[i].id == id) {
            return &Items[i];
        }
    }
    return NULL;
}

static BOOL Selectable(const Item *item)
{
    return item->type != IT_HEADER && item->type != IT_INFO && !(item->type == IT_VALUE && item->id == ID_NONE) &&
           !item->disabled;
}

static void SwitchPage(int direction);

// As in the Android settings: speed only matters for the animated effects,
// the colours only for solid and breathing (the rainbows ignore them).
static void UpdateLedRows(void)
{
    Item *effect = Find(ID_LED_EFFECT), *item;
    if (effect == NULL || effect->disabled || effect->count == 0) {
        return;
    }
    int mode = effect->choiceValue[effect->value];
    if ((item = Find(ID_LED_SPEED)) != NULL) item->disabled = mode == VITAPAD_LED_MODE_SOLID;
    for (int id = ID_LED_LEFT; id <= ID_LED_RIGHT; ++id) {
        if ((item = Find(id)) != NULL) {
            item->disabled = mode != VITAPAD_LED_MODE_SOLID && mode != VITAPAD_LED_MODE_BREATHING;
        }
    }
}

// ---- Graphics page ----------------------------------------------------------
// Edits the drivers' option store (graphics_store.h), for all games or for
// one. The rows come from the generated table in graphics_options.h; nothing
// here knows a particular option. The registry is read again at every
// rebuild, so what a row shows is what the drivers will read.

static void BuildPage(void);

#define GFX_MAX_APPS 80
#define GFX_MAX_PICKS 28
#define WM_APP_GFX_NAME (WM_APP + 6)       // wParam: 1 add the typed name, 0 cancel
enum { GFX_PICK_ALL = -1, GFX_PICK_NAME = -2, GFX_PICK_CURRENT = -3 };

// --render: sample data in a scratch key, through the same store functions.
static const GfxStore PreviewStore = {
    HKEY_CURRENT_USER, L"Software\\VitaControl\\Preview\\Graphics",
    HKEY_CURRENT_USER, L"Software\\VitaControl\\Preview\\Seen",
    HKEY_CURRENT_USER, L"Software\\VitaControl\\Preview\\Display",
};
static const GfxStore *Store = &GfxStoreReal;
static int GfxView;                        // 0 the options, 1 the list of games
static wchar_t GfxScope[GFX_EXE_MAX + 1];  // "" all games, else the game
static BOOL GfxFold;                       // experimental options shown
static int GfxConfirm;                     // 0, or the ID_GFX_RESET_* / ID_GFX_FORGET asked about
static BOOL GfxNaming;                     // typing a name for "Add by name"
static BOOL GfxNamingKeyboard;             // the keyboard was opened for it
static wchar_t GfxName[GFX_EXE_MAX + 1];
static wchar_t GfxNameNote[96];
static BOOL GfxFailed;                     // the last write did not go through
static GfxApp GfxApps[GFX_MAX_APPS];
static int GfxAppCount;
// After the pad's owner changes (panel or keyboard), wait for every button
// to be let go, so the A that opened the name entry does not type a letter.
static BOOL PadHandover;
static int HelpHeight;                     // the help under the list, set when painting

typedef struct {
    BOOL set;                              // write the value; else delete it
    wchar_t value[GFX_VALUE_MAX];
    wchar_t label[40];
} GfxPick;

static BOOL GfxWritable(void)
{
    return Preview || Elevated;
}

// The display driver's settings (GFX_DISPLAY) are REG_DWORDs of its device,
// for every program; the rest are the per-game store's REG_SZ values. Every
// read and write of an option goes through these three.
static BOOL GfxIsDisplay(const GfxOption *option)
{
    return (option->drivers & GFX_DISPLAY) != 0;
}

static GfxState GfxOptGet(const GfxOption *option, const wchar_t *app, wchar_t *value, int length)
{
    return GfxIsDisplay(option) ? GfxDeviceGet(Store, option->name, value, length)
                                : GfxGet(Store, app, option->name, value, length);
}

static BOOL GfxOptSet(const GfxOption *option, const wchar_t *app, const wchar_t *value)
{
    return GfxIsDisplay(option) ? GfxDeviceSet(Store, option->name, value) : GfxSet(Store, app, option->name, value);
}

static BOOL GfxOptUnset(const GfxOption *option, const wchar_t *app)
{
    return GfxIsDisplay(option) ? GfxDeviceUnset(Store, option->name) : GfxUnset(Store, app, option->name);
}

static BOOL GfxBoolValue(const GfxOption *option, const wchar_t *value, BOOL *on)
{
    static const wchar_t *const yes[] = {L"1", L"true", L"yes", L"on"};
    static const wchar_t *const no[] = {L"0", L"false", L"no", L"off"};
    if (lstrcmpiW(value, option->on) == 0 || lstrcmpiW(value, option->off) == 0) {
        *on = lstrcmpiW(value, option->on) == 0;
        return TRUE;
    }
    for (int i = 0; i < (int)ARRAYSIZE(yes); ++i) {
        if (lstrcmpiW(value, yes[i]) == 0 || lstrcmpiW(value, no[i]) == 0) {
            *on = lstrcmpiW(value, yes[i]) == 0;
            return TRUE;
        }
    }
    return FALSE;
}

// A stored value in the row's words: "On", a choice's label, the number.
static void GfxValueLabel(const GfxOption *option, const wchar_t *value, wchar_t *text, int length)
{
    BOOL on;
    if (option->type == GFX_BOOL && value[0] && GfxBoolValue(option, value, &on)) {
        lstrcpynW(text, on ? L"On" : L"Off", length);
        return;
    }
    for (int i = 0; i < option->choiceCount; ++i) {
        if (lstrcmpiW(option->choices[i].value, value) == 0) {
            lstrcpynW(text, option->choices[i].label, length);
            return;
        }
    }
    lstrcpynW(text, value[0] ? value : L"driver default", length);
}

// What all games get: the Global value, or the driver's default.
static BOOL GfxGlobalValue(const GfxOption *option, wchar_t *value, int length)
{
    if (GfxOptGet(option, NULL, value, length) == GFX_VALUE) {
        return TRUE;
    }
    lstrcpynW(value, option->def, length);
    return FALSE;
}

static void GfxAddPick(GfxPick *picks, int *count, BOOL set, const wchar_t *value, const wchar_t *label)
{
    if (*count < GFX_MAX_PICKS) {
        picks[*count].set = set;
        lstrcpynW(picks[*count].value, value, ARRAYSIZE(picks[0].value));
        lstrcpynW(picks[*count].label, label, ARRAYSIZE(picks[0].label));
        ++*count;
    }
}

// The states a bool or choice row steps through. For all games, the state
// that is the driver's default deletes the value (absent = default). For one
// game: "Same as all games" deletes it, "Driver default" writes it empty.
static int GfxPicks(const GfxOption *option, BOOL game, GfxPick *picks)
{
    int count = 0;
    if (game) {
        GfxAddPick(picks, &count, FALSE, L"", L"Same as all games");
    }
    if (option->type == GFX_BOOL) {
        GfxAddPick(picks, &count, game || lstrcmpW(option->def, option->on) != 0, option->on, L"On");
        GfxAddPick(picks, &count, game || lstrcmpW(option->def, option->off) != 0, option->off, L"Off");
    } else {
        for (int i = 0; i < option->choiceCount; ++i) {
            const GfxChoice *choice = &option->choices[i];
            if (game && choice->value[0] == 0) {
                continue;          // "leave unset": for one game that is Driver default
            }
            GfxAddPick(picks, &count, game || (choice->value[0] && lstrcmpW(choice->value, option->def) != 0),
                       choice->value, choice->label);
        }
    }
    if (game) {
        GfxAddPick(picks, &count, TRUE, L"", L"Driver default");
    }
    return count;
}

// Which of the picks the registry has now. A value that is none of them
// (set by hand) is added to the list as it is.
static int GfxCurrent(const GfxOption *option, BOOL game, GfxPick *picks, int *count)
{
    wchar_t value[GFX_VALUE_MAX];
    GfxState state = GfxOptGet(option, game ? GfxScope : NULL, value, ARRAYSIZE(value));
    int first = 0, last = *count;
    if (game) {
        if (state == GFX_ABSENT) return 0;
        if (state == GFX_EMPTY) return *count - 1;
        first = 1;
        last = *count - 1;
    } else if (state != GFX_VALUE) {
        lstrcpyW(value, option->def);
    }
    BOOL on = FALSE, isBool = option->type == GFX_BOOL && GfxBoolValue(option, value, &on);
    for (int i = first; i < last; ++i) {
        if (isBool ? on == (lstrcmpW(picks[i].value, option->on) == 0) : lstrcmpiW(picks[i].value, value) == 0) {
            return i;
        }
    }
    GfxAddPick(picks, count, TRUE, value, value);
    return *count - 1;
}

// A number row. All games: - and + around the default, and the default
// itself deletes the value. One game: Same as all games, Driver default,
// then the numbers.
static BOOL GfxStepNumber(const GfxOption *option, BOOL game, int direction)
{
    wchar_t value[GFX_VALUE_MAX];
    const wchar_t *app = game ? GfxScope : NULL;
    GfxState state = GfxGet(Store, app, option->name, value, ARRAYSIZE(value));
    BOOL hasDefault = option->def[0] != 0;
    int start = hasDefault ? _wtoi(option->def) : option->min;
    int number;
    if (state == GFX_VALUE) {
        int now = _wtoi(value);
        number = now + direction * option->step;
        if (number < option->min && now <= option->min && (game || !hasDefault)) {
            // Below the range: back to the driver's default.
            return game ? GfxSet(Store, app, option->name, L"") : GfxUnset(Store, app, option->name);
        }
    } else if (game && state == GFX_ABSENT) {
        return direction > 0 ? GfxSet(Store, app, option->name, L"") : TRUE;
    } else if (game) {
        if (direction < 0) {
            return GfxUnset(Store, app, option->name);
        }
        number = start;
    } else if (hasDefault) {
        number = start + direction * option->step;
    } else if (direction > 0) {
        number = start;
    } else {
        return TRUE;
    }
    number = number < option->min ? option->min : number > option->max ? option->max : number;
    if (!game && hasDefault && number == start) {
        return GfxUnset(Store, app, option->name);
    }
    wsprintfW(value, L"%d", number);
    return GfxSet(Store, app, option->name, value);
}

static void GfxChange(Item *item, int direction)
{
    const GfxOption *option = &GfxOptions[item->arg];
    BOOL game = GfxScope[0] != 0 && !GfxIsDisplay(option), ok;
    LastTouch = GetTickCount64();
    if (option->type == GFX_NUMBER) {
        ok = GfxStepNumber(option, game, direction);
    } else {
        GfxPick picks[GFX_MAX_PICKS];
        int count = GfxPicks(option, game, picks);
        int current = GfxCurrent(option, game, picks, &count);
        const GfxPick *pick = &picks[(current + direction + count) % count];
        const wchar_t *app = game ? GfxScope : NULL;
        ok = pick->set ? GfxOptSet(option, app, pick->value) : GfxOptUnset(option, app);
    }
    GfxFailed = !ok;
    BuildPage();
}

static void GfxDriversText(unsigned drivers, wchar_t *text)
{
    static const struct { unsigned bit; const wchar_t *name; } names[] = {
        {GFX_VULKAN, L"Vulkan"}, {GFX_OPENGL, L"OpenGL"}, {GFX_D3D, L"Direct3D"},
    };
    text[0] = 0;
    if (drivers & GFX_DISPLAY) {
        lstrcpyW(text, L"Display driver \x00b7 after a restart");
        return;
    }
    if (drivers == (GFX_VULKAN | GFX_OPENGL | GFX_D3D)) {
        lstrcpyW(text, L"All drivers");
        return;
    }
    for (int i = 0; i < (int)ARRAYSIZE(names); ++i) {
        if (drivers & names[i].bit) {
            if (text[0]) lstrcatW(text, L", ");
            lstrcatW(text, names[i].name);
        }
    }
}

static void GfxAddOption(int index, BOOL game)
{
    const GfxOption *option = &GfxOptions[index];
    wchar_t value[GFX_VALUE_MAX], global[GFX_VALUE_MAX], label[GFX_VALUE_MAX], drivers[40];
    const wchar_t *app = game ? GfxScope : NULL;
    GfxState state = GfxOptGet(option, app, value, ARRAYSIZE(value));
    Item *item;

    if (option->type == GFX_BOOL && !game) {
        BOOL on = FALSE;
        item = Add(IT_TOGGLE, ID_GFX_OPTION, option->label);
        GfxBoolValue(option, option->def, &on);
        if (state == GFX_VALUE) {
            GfxBoolValue(option, value, &on);
        }
        item->value = on;
    } else {
        item = Add(IT_CHOICE, ID_GFX_OPTION, option->label);
        item->count = 1;
        if (option->type == GFX_NUMBER) {
            item->step = option->step;     // drawn with - and + instead of the arrows
            lstrcpynW(label, state == GFX_VALUE ? value : game && state == GFX_ABSENT ? L"Same as all games"
                             : game || !option->def[0] ? L"Driver default" : option->def, ARRAYSIZE(label));
        } else {
            GfxPick picks[GFX_MAX_PICKS];
            int count = GfxPicks(option, game, picks);
            lstrcpyW(label, picks[GfxCurrent(option, game, picks, &count)].label);
        }
        lstrcpynW(item->choice[0], label, ARRAYSIZE(item->choice[0]));
        item->dimValue = game && state == GFX_ABSENT;
    }
    item->arg = index;
    item->wide = TRUE;
    item->help = option->help;
    item->disabled = !GfxWritable();

    // The second line: where the value comes from, in dimmed text.
    GfxDriversText(option->drivers, drivers);
    if (!game) {
        wsprintfW(item->detail, state == GFX_VALUE ? L"%s \x00b7 changed" : L"%s", drivers);
        return;
    }
    GfxGlobalValue(option, global, ARRAYSIZE(global));
    if (state == GFX_ABSENT) {
        GfxValueLabel(option, global, label, ARRAYSIZE(label));
        wsprintfW(item->detail, L"Now: %s", label);
    } else if (state == GFX_EMPTY) {
        GfxValueLabel(option, option->def, label, ARRAYSIZE(label));
        if (option->def[0] == 0 && lstrcmpW(label, L"driver default") == 0) {
            lstrcpyW(item->detail, L"Ignores the All games setting");
        } else {
            wsprintfW(item->detail, L"Driver default: %s", label);
        }
    } else {
        GfxValueLabel(option, global, label, ARRAYSIZE(label));
        wsprintfW(item->detail, L"All games: %s", label);
    }
}

static const GfxApp *GfxFindApp(const wchar_t *exe)
{
    for (int i = 0; i < GfxAppCount; ++i) {
        if (lstrcmpiW(GfxApps[i].exe, exe) == 0) {
            return &GfxApps[i];
        }
    }
    return NULL;
}

// "Vulkan · last played 3 days ago · 2 own settings"
static void GfxAppText(const GfxApp *app, wchar_t *text)
{
    wchar_t ago[32], own[32] = L"";
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    if (app->values) {
        wsprintfW(own, L" \x00b7 %d own setting%s", app->values, app->values == 1 ? L"" : L"s");
    }
    if (!app->seen) {
        wsprintfW(text, L"Not run yet%s", own);
        return;
    }
    GfxAgoText(app->lastRun, ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime, ago, ARRAYSIZE(ago));
    const wchar_t *api = lstrcmpiW(app->api, L"vulkan") == 0 ? L"Vulkan" : lstrcmpiW(app->api, L"opengl") == 0
                         ? L"OpenGL" : lstrcmpiW(app->api, L"d3d") == 0 ? L"Direct3D" : L"";
    wsprintfW(text, L"%s%s%slast played %s%s", api, app->bits == 32 ? L" 32-bit" : L"", api[0] ? L" \x00b7 " : L"",
              ago, own);
}

static int GfxExperimentalSet(BOOL game)
{
    int set = 0;
    for (int i = 0; i < (int)ARRAYSIZE(GfxOptions); ++i) {
        if (GfxOptions[i].experimental && !GfxIsDisplay(&GfxOptions[i]) &&
            GfxOptGet(&GfxOptions[i], game ? GfxScope : NULL, NULL, 0) != GFX_ABSENT) {
            ++set;
        }
    }
    return set;
}

static void GfxFocus(int id, int arg)
{
    for (int i = 0; i < ItemCount; ++i) {
        if (Items[i].id == id && (id != ID_GFX_PICK || Items[i].arg == arg)) {
            Focus = i;
            return;
        }
    }
}

static void BuildGraphics(void)
{
    BOOL game = GfxScope[0] != 0, writable = GfxWritable();
    Item *item;
    GfxAppCount = GfxListApps(Store, GfxApps, GFX_MAX_APPS);

    if (GfxView == 1) {
        // The list of games.
        Add(IT_HEADER, ID_NONE, L"Settings for");
        item = Add(IT_ACTION, ID_GFX_PICK, L"All games (defaults)");
        item->arg = GFX_PICK_ALL;
        lstrcpyW(item->detail, L"What every game starts with");
        Add(IT_HEADER, ID_NONE, L"One game");
        if (game && GfxFindApp(GfxScope) == NULL) {
            item = Add(IT_ACTION, ID_GFX_PICK, GfxScope);
            item->arg = GFX_PICK_CURRENT;
            lstrcpyW(item->detail, L"Added by name \x00b7 no settings yet");
        }
        for (int i = 0; i < GfxAppCount; ++i) {
            item = Add(IT_ACTION, ID_GFX_PICK, GfxApps[i].exe);
            item->arg = i;
            GfxAppText(&GfxApps[i], item->detail);
        }
        if (GfxAppCount == 0) {
            item = Add(IT_INFO, ID_NONE, L"");
            lstrcpyW(item->detail, L"A game appears here after it has been run once.");
        } else if (GfxAppCount == GFX_MAX_APPS) {
            item = Add(IT_INFO, ID_NONE, L"");
            wsprintfW(item->detail, L"The %d most recent are listed.", GFX_MAX_APPS);
        }
        item = Add(IT_ACTION, ID_GFX_PICK, L"Add by name\x2026");
        item->arg = GFX_PICK_NAME;
        lstrcpyW(item->detail, L"Type a program's file name, such as game.exe");
        item->disabled = !writable;
        return;
    }

    item = Add(IT_INFO, ID_NONE, L"");
    lstrcpyW(item->detail, L"Changes apply the next time a game starts.");
    item = Add(IT_TOGGLE, ID_GFX_ENABLED, L"Per-game graphics settings");
    item->value = GfxEnabledGet(Store);
    item->disabled = !writable;
    item->warn = !writable || GfxFailed || !item->value;
    lstrcpyW(item->detail, !writable ? L"Run VitaControl as administrator to change these"
                           : GfxFailed ? L"The last change could not be saved"
                           : item->value ? L"The drivers use the settings on this page"
                                         : L"Off: the drivers ignore this page and list no new games");

    Add(IT_HEADER, ID_NONE, L"Settings for");
    item = Add(IT_ACTION, ID_GFX_SCOPE, game ? GfxScope : L"All games (defaults)");
    if (!game) {
        lstrcpyW(item->detail, L"Choose a game to give it its own settings");
    } else if (GfxFindApp(GfxScope)) {
        GfxAppText(GfxFindApp(GfxScope), item->detail);
    } else {
        lstrcpyW(item->detail, L"Added by name \x00b7 no settings yet");
    }

    Add(IT_HEADER, ID_NONE, L"Safe options");
    for (int i = 0; i < (int)ARRAYSIZE(GfxOptions); ++i) {
        if (!GfxOptions[i].experimental && !GfxIsDisplay(&GfxOptions[i])) {
            GfxAddOption(i, game);
        }
    }
    Add(IT_HEADER, ID_NONE, L"Experimental options");
    int used = GfxExperimentalSet(game);
    item = Add(IT_TOGGLE, ID_GFX_FOLD, L"Show experimental options");
    item->value = GfxFold;
    item->warn = TRUE;
    if (used && !GfxFold) {
        wsprintfW(item->detail, L"%d in use \x00b7 can make a game slower or draw wrongly", used);
    } else {
        lstrcpyW(item->detail, L"These can make a game slower or draw wrongly");
    }
    for (int i = 0; GfxFold && i < (int)ARRAYSIZE(GfxOptions); ++i) {
        if (GfxOptions[i].experimental && !GfxIsDisplay(&GfxOptions[i])) {
            GfxAddOption(i, game);
        }
    }

    Add(IT_HEADER, ID_NONE, L"Reset");
    if (game) {
        BOOL own = GfxCount(Store, GfxScope) != 0;
        item = Add(IT_ACTION, ID_GFX_RESET_APP, L"Reset this game");
        item->disabled = !writable || !own;
        lstrcpyW(item->detail, own ? L"Remove its own settings; it follows All games again"
                                   : L"It has no settings of its own");
        item = Add(IT_ACTION, ID_GFX_FORGET, L"Forget this game");
        item->disabled = !writable;
        lstrcpyW(item->detail, L"Reset it and take it off the list of games");
    }
    item = Add(IT_ACTION, ID_GFX_RESET_ALL, L"Reset all graphics settings");
    item->disabled = !writable;
    lstrcpyW(item->detail, L"All games and every game, back to the driver defaults");
}

static void GfxSetScope(const wchar_t *exe)
{
    if (exe != GfxScope) {
        lstrcpynW(GfxScope, exe, ARRAYSIZE(GfxScope));
    }
    GfxView = 0;
    Scroll = 0;
    // Never hide experimental options that are in use behind the fold.
    if (GfxExperimentalSet(GfxScope[0] != 0)) {
        GfxFold = TRUE;
    }
    BuildPage();
    GfxFocus(ID_GFX_SCOPE, 0);
}

// ---- Graphics page: typing a name -------------------------------------------
// "Add by name" uses the on-screen keyboard: while the entry is open its keys
// come here through KeyboardSetSink instead of going to the focused window,
// and the pad drives the keyboard instead of the panel.

static void GfxNameEnd(BOOL accept)
{
    if (!GfxNaming) {
        return;
    }
    wchar_t name[GFX_EXE_MAX + 8];
    if (accept) {
        lstrcpyW(name, GfxName);
        int length = lstrlenW(name);
        while (length > 0 && name[length - 1] == L' ') {
            name[--length] = 0;
        }
        BOOL dot = FALSE;
        for (int i = 0; i < length; ++i) {
            dot |= name[i] == L'.';
        }
        if (length > 0 && !dot) {
            lstrcatW(name, L".exe");   // "heaven" means heaven.exe
        }
        if (!GfxValidExe(name)) {
            lstrcpyW(GfxNameNote, length == 0 ? L"Type the program's file name first"
                                 : lstrlenW(name) > GFX_EXE_MAX ? L"Too long: 64 characters at most, with .exe"
                                 : L"It must be a program's file name ending in .exe");
            InvalidateRect(Window, NULL, FALSE);
            return;
        }
        GfxNormalizeExe(name);
    }
    GfxNaming = FALSE;
    KeyboardSetSink(NULL);
    PadHandover = TRUE;
    if (GfxNamingKeyboard && KeyboardVisible()) {
        KeyboardShow(FALSE);
    }
    if (accept) {
        GfxSetScope(name);
    }
    InvalidateRect(Window, NULL, FALSE);
}

static void GfxNameChar(wchar_t c)
{
    int length = lstrlenW(GfxName);
    if (c == L'\b') {
        if (length > 0) GfxName[length - 1] = 0;
    } else if (length < GFX_EXE_MAX && (IsCharAlphaNumericW(c) || c == L'.' || c == L'_' || c == L'-' ||
                                        c == L'(' || c == L')' || (c == L' ' && length > 0))) {
        GfxName[length] = c;
        GfxName[length + 1] = 0;
    } else {
        return;
    }
    GfxNameNote[0] = 0;
    InvalidateRect(Window, NULL, FALSE);
}

// A key of the on-screen keyboard. Enter and Esc are posted, so the entry
// closes (and hides the keyboard) after the keyboard has finished its key.
static void GfxNameKey(WORD vk, BOOL shift)
{
    if (vk == VK_RETURN || vk == VK_ESCAPE) {
        PostMessageW(Window, WM_APP_GFX_NAME, vk == VK_RETURN, 0);
    } else if (vk == VK_BACK) {
        GfxNameChar(L'\b');
    } else if (vk >= 'A' && vk <= 'Z') {
        GfxNameChar((wchar_t)(shift ? vk : vk + 32));
    } else if (vk >= '0' && vk <= '9' && !shift) {
        GfxNameChar((wchar_t)vk);
    } else if (shift && (vk == '9' || vk == '0')) {
        GfxNameChar(vk == '9' ? L'(' : L')');
    } else if (vk == VK_SPACE) {
        GfxNameChar(L' ');
    } else if (vk == VK_OEM_PERIOD && !shift) {
        GfxNameChar(L'.');
    } else if (vk == VK_OEM_MINUS) {
        GfxNameChar(shift ? L'_' : L'-');
    }
}

static void GfxNameBegin(void)
{
    GfxNaming = TRUE;
    GfxName[0] = 0;
    GfxNameNote[0] = 0;
    KeyboardSetSink(GfxNameKey);
    GfxNamingKeyboard = !KeyboardVisible();
    PadHandover = TRUE;
    if (!Preview) {
        KeyboardShow(TRUE);
    }
}

// ---- Wi-Fi transfer (Tools page) ---------------------------------------------
// share.c changes Windows, and that takes seconds (the account, the
// permissions of a full card, the Server service, the firewall), so each job
// runs on a thread of its own, which posts WM_APP_SHARE with what it did and
// the state it read afterwards, as the focus and pad threads post theirs. One
// job at a time: meanwhile the row it is about says "Working..." and the
// switch waits.
// The page shows the last state a job read (ShareNow).

#define WM_APP_SHARE (WM_APP + 7)          // lParam: the finished ShareWork
#define TIMER_SHARE_FOLDER 11
#define SHARE_FOLDER_DELAY_MS 1200
enum { SHARE_JOB_QUERY = 1, SHARE_JOB_ON, SHARE_JOB_OFF, SHARE_JOB_MOVE, SHARE_JOB_PASSWORD };

typedef struct {
    int job;
    wchar_t folder[MAX_PATH];              // ON and MOVE
    ShareInfo info;                        // the state after the job
    ShareResult result;
} ShareWork;

static ShareInfo ShareNow;                 // the last state read
static BOOL ShareKnown;                    // read at least once
static int ShareRunning;                   // the job under way, 0 none
static BOOL ShareQueryAgain;               // a query asked for while a job ran
static ULONGLONG ShareQueriedAt;
static wchar_t ShareError[SHARE_TEXT_MAX]; // the last job's failure
static wchar_t ShareNote[SHARE_TEXT_MAX];  // and what else it had to say
static BOOL ShareNoteWarn;
static wchar_t ShareTrouble[SHARE_TEXT_MAX];
static wchar_t ShareHint[96];
static BOOL ShareShowPassword;             // hidden again when the panel closes
// A folder picked while sharing: the share moves there after a pause, so
// that stepping through the choices does not share each one on the way.
static wchar_t SharePending[MAX_PATH];
static ShareFolder ShareFolderList[SHARE_MAX_FOLDERS];
static int ShareFolderCount;
// --render and --sharetest: no thread; the job waits here for made-up results.
static ShareWork *SharePreviewWork;

static DWORD WINAPI ShareThread(void *param)
{
    ShareWork *work = param;
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    switch (work->job) {
    case SHARE_JOB_ON:
        ShareOn(work->folder, &work->result);
        break;
    case SHARE_JOB_OFF:
        ShareOff(&work->result);
        break;
    case SHARE_JOB_MOVE:
        ShareMove(work->folder, &work->result);
        break;
    case SHARE_JOB_PASSWORD:
        ShareNewPassword(&work->result);
        break;
    }
    ShareQuery(&work->info);
    if (work->job == SHARE_JOB_QUERY) {
        ShareCheck(&work->info, &work->result);    // the shared card taken out
    }
    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
    if (!PostMessageW(Window, WM_APP_SHARE, 0, (LPARAM)work)) {
        SecureZeroMemory(work, sizeof(*work));
        HeapFree(GetProcessHeap(), 0, work);
    }
    return 0;
}

static void ShareStart(int job, const wchar_t *folder)
{
    if (ShareRunning) {
        ShareQueryAgain |= job == SHARE_JOB_QUERY;
        return;
    }
    if (!Preview && !Elevated) {
        return;
    }
    ShareWork *work = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*work));
    if (work == NULL) {
        return;
    }
    work->job = job;
    if (folder != NULL) {
        lstrcpynW(work->folder, folder, ARRAYSIZE(work->folder));
    }
    if (Preview) {
        SharePreviewWork = work;
    } else {
        HANDLE thread = CreateThread(NULL, 0, ShareThread, work, 0, NULL);
        if (thread == NULL) {
            HeapFree(GetProcessHeap(), 0, work);
            return;
        }
        CloseHandle(thread);
    }
    ShareRunning = job;
    ShareQueriedAt = GetTickCount64();
    if (job != SHARE_JOB_QUERY) {
        ShareError[0] = ShareNote[0] = 0;
    }
}

// A fresh state now and then while the Tools page is open (an address
// that changed, a card put in).
static void ShareRefresh(DWORD age)
{
    if (!Preview && Elevated && !ShareRunning && GetTickCount64() - ShareQueriedAt >= age) {
        ShareStart(SHARE_JOB_QUERY, NULL);
    }
}

// The page again after a change, with the same row selected even when rows
// came or went above it; the switch when the row itself went (the password
// row, when sharing stopped).
static void ShareRebuild(void)
{
    if (!Visible || Page != PAGE_TOOLS) {
        return;
    }
    int id = Focus < ItemCount ? Items[Focus].id : ID_NONE;
    BuildPage();
    for (int pass = 0; pass < 2 && id != ID_NONE; ++pass, id = ID_SHARE) {
        int i = 0;
        while (i < ItemCount && !(Items[i].id == id && Selectable(&Items[i]))) {
            ++i;
        }
        if (i < ItemCount) {
            Focus = i;
            break;
        }
    }
    if (Window) {
        InvalidateRect(Window, NULL, FALSE);
    }
}

static void ShareDone(ShareWork *work)
{
    ShareRunning = 0;
    ShareQueriedAt = GetTickCount64();
    ShareNow = work->info;
    ShareKnown = TRUE;
    if (work->result.error[0]) {
        lstrcpyW(ShareError, work->result.error);
    }
    if (work->result.note[0]) {
        lstrcpyW(ShareNote, work->result.note);
        ShareNoteWarn = work->result.warn;
    }
    if (work->job == SHARE_JOB_PASSWORD && !work->result.error[0]) {
        ShareShowPassword = TRUE;          // to type it on the PC
    }
    if (work->job == SHARE_JOB_MOVE && lstrcmpiW(SharePending, work->folder) == 0) {
        SharePending[0] = 0;
    }
    if (!ShareNow.shared) {
        SharePending[0] = 0;
    }
    SecureZeroMemory(work, sizeof(*work));
    HeapFree(GetProcessHeap(), 0, work);
    if (SharePending[0]) {
        // Another folder was picked while the job ran.
        if (Window) {
            SetTimer(Window, TIMER_SHARE_FOLDER, SHARE_FOLDER_DELAY_MS, NULL);
        }
    } else if (ShareQueryAgain) {
        ShareQueryAgain = FALSE;
        ShareStart(SHARE_JOB_QUERY, NULL);
    }
    ShareRebuild();
}

// The pause after a folder was picked while sharing is over.
static void ShareFolderTimer(void)
{
    if (Window) {
        KillTimer(Window, TIMER_SHARE_FOLDER);
    }
    if (!SharePending[0] || ShareRunning) {
        return;                            // a job is on: ShareDone comes back here
    }
    if (lstrcmpiW(SharePending, ShareNow.folder) == 0) {
        SharePending[0] = 0;               // stepped back to where it is
    } else {
        ShareStart(SHARE_JOB_MOVE, SharePending);
    }
    ShareRebuild();
}

// Shared, or about to be.
static BOOL ShareSharing(void)
{
    return ShareRunning == SHARE_JOB_ON || (ShareNow.shared && ShareRunning != SHARE_JOB_OFF);
}

static void ShareSwitch(Item *item)
{
    if (ShareRunning || !ShareKnown) {
        item->value = !item->value;        // the switch waits for the job
        return;
    }
    SharePending[0] = 0;
    if (Window) {
        KillTimer(Window, TIMER_SHARE_FOLDER);
    }
    ShareShowPassword = FALSE;
    ShareStart(item->value ? SHARE_JOB_ON : SHARE_JOB_OFF, ShareNow.folder);
    ShareRebuild();
}

static void SharePickFolder(int index)
{
    if (index < 0 || index >= ShareFolderCount) {
        return;
    }
    const wchar_t *path = ShareFolderList[index].path;
    if (ShareSharing()) {
        lstrcpynW(SharePending, path, ARRAYSIZE(SharePending));
        if (Window) {
            SetTimer(Window, TIMER_SHARE_FOLDER, SHARE_FOLDER_DELAY_MS, NULL);
        }
    } else {
        // Off: only the setting, at once; a query reads the rest again.
        if (!Preview && !ShareSetFolder(path)) {
            lstrcpyW(ShareError, L"Could not save the folder setting.");
        }
        lstrcpynW(ShareNow.folder, path, ARRAYSIZE(ShareNow.folder));
        ShareStart(SHARE_JOB_QUERY, NULL);
    }
    ShareRebuild();
}

static void ShareAddNote(const wchar_t *text, BOOL warn)
{
    Item *item = Add(IT_INFO, ID_NONE, L"");
    item->body = text;
    item->warn = warn;
}

static Item *ShareAddValue(int id, const wchar_t *label, const wchar_t *value)
{
    Item *item = Add(IT_VALUE, id, label);
    lstrcpynW(item->choice[0], value, ARRAYSIZE(item->choice[0]));
    item->count = 1;
    return item;
}

static void BuildShare(void)
{
    const ShareInfo *info = &ShareNow;
    BOOL writable = Preview || Elevated;
    BOOL switching = ShareRunning == SHARE_JOB_ON || ShareRunning == SHARE_JOB_OFF;
    BOOL working = ShareRunning != 0 && ShareRunning != SHARE_JOB_QUERY;
    // What a PC needs, while it is shared and stays so.
    BOOL shown = writable && info->shared && !switching;
    wchar_t text[64];
    Item *item;

    Add(IT_HEADER, ID_NONE, L"Wi-Fi transfer");
    item = Add(IT_TOGGLE, ID_SHARE, L"Share over Wi-Fi");
    item->value = ShareSharing();
    item->disabled = !writable;
    item->warn = !writable;
    lstrcpyW(item->detail, !writable ? L"Run VitaControl as administrator to share files"
                           : switching ? L"Working\x2026"
                           : !ShareKnown ? L"Checking\x2026"
                           : item->value ? L"On: PCs on your Wi-Fi can open the folder"
                                         : L"Copy games from a PC over home Wi-Fi");
    if (writable && !working) {
        if (ShareError[0]) {
            ShareAddNote(ShareError, TRUE);
        }
        if (ShareNote[0]) {
            ShareAddNote(ShareNote, ShareNoteWarn);
        }
        if (shown && ShareProblem(info, ShareTrouble, ARRAYSIZE(ShareTrouble))) {
            ShareAddNote(ShareTrouble, TRUE);
        }
    }

    if (shown) {
        const wchar_t *host = info->computer[0] ? info->computer : info->addressCount ? info->addresses[0] : NULL;
        if (host != NULL) {
            wsprintfW(ShareHint, L"On a PC: File Explorer > address bar > \\\\%s\\%s", host, SHARE_NAME);
            ShareAddNote(ShareHint, FALSE);
        }
        BOOL first = TRUE;
        if (info->computer[0]) {
            wsprintfW(text, L"\\\\%s\\%s", info->computer, SHARE_NAME);
            ShareAddValue(ID_NONE, L"Address", text);
            first = FALSE;
        }
        for (int i = 0; i < info->addressCount; ++i) {
            wsprintfW(text, L"\\\\%s\\%s", info->addresses[i], SHARE_NAME);
            ShareAddValue(ID_NONE, first ? L"Address" : L"", text);
            first = FALSE;
        }
        item = ShareAddValue(ID_NONE, L"User name", SHARE_USER);
        if (info->computer[0]) {
            wsprintfW(item->detail, L"A Windows PC may need %s\\%s", info->computer, SHARE_USER);
        }
        if (info->password[0]) {
            item = ShareAddValue(ID_SHARE_PASSWORD, L"Password", ShareShowPassword ? info->password
                                 : L"\x2022\x2022\x2022\x2022\x2022\x2022\x2022\x2022\x2022\x2022\x2022\x2022\x2022"
                                   L"\x2022\x2022\x2022");
            item->action = ShareShowPassword ? L"Hide" : L"Show";
            lstrcpyW(item->detail, L"Only for this share, not for Windows");
        } else {
            ShareAddValue(ID_NONE, L"Password", L"Unknown");
        }
        item = Add(IT_ACTION, ID_SHARE_NEWPASS, L"New password");
        lstrcpyW(item->detail, ShareRunning == SHARE_JOB_PASSWORD ? L"Working\x2026" : L"A PC then needs the new one");
    }

    // The folder: C:\Games or a card, chosen while off or on.
    int current = 0;
    ShareFolderCount = ShareFolders(info, ShareFolderList, SHARE_MAX_FOLDERS, &current);
    for (int i = 0; SharePending[0] && i < ShareFolderCount; ++i) {
        if (lstrcmpiW(ShareFolderList[i].path, SharePending) == 0) {
            current = i;
        }
    }
    item = AddChoice(ID_SHARE_FOLDER, L"Folder");
    for (int i = 0; i < ShareFolderCount; ++i) {
        Choice(item, ShareFolderList[i].label, i);
    }
    item->value = current;
    item->wide = TRUE;
    item->disabled = !writable;
    lstrcpyW(item->detail, ShareRunning == SHARE_JOB_MOVE ? L"Working\x2026"
                           : SharePending[0] ? L"Moving the share here\x2026" : L"Copies go here");

    if (shown) {
        item = ShareAddValue(ID_NONE, info->wifi ? L"Wi-Fi" : L"Network",
                             !info->connected ? L"Not connected" : info->network[0] ? info->network : L"(no name)");
        item->warn = !info->connected || info->category == SHARE_NET_PUBLIC;
        lstrcpyW(item->detail, !info->connected ? L"Connect to your home Wi-Fi"
                               : info->category == SHARE_NET_PUBLIC
                               ? (info->wifi ? L"Public: switch sharing off and on to make it Private"
                                             : L"Public: PCs on it cannot reach the Vita")
                               : info->category == SHARE_NET_DOMAIN ? L"Domain network"
                               : info->madePrivate ? L"Private (set by VitaControl)" : L"Private");
    }
}

// --render and --sharetest: a Vita sharing C:\Games over a home Wi-Fi, with
// an SD card in its second slot.
static void ShareSample(ShareInfo *info, BOOL shared)
{
    ZeroMemory(info, sizeof(*info));
    info->shared = shared;
    lstrcpyW(info->folder, SHARE_DEFAULT_FOLDER);
    if (shared) {
        lstrcpyW(info->sharePath, SHARE_DEFAULT_FOLDER);
    }
    info->folderDrive = info->folderExists = TRUE;
    info->defaultFree = 22876028928ull;
    info->driveCount = 1;
    lstrcpyW(info->drives[0].root, L"D:\\");
    info->drives[0].kind = L"SD card";
    info->drives[0].freeBytes = 63350767616ull;
    info->account = info->accountEnabled = shared;
    info->serverRunning = TRUE;
    lstrcpyW(info->password, L"k7Pm3xQa9TzW4bHn");
    lstrcpyW(info->computer, L"VITA-PRO");
    info->addressCount = 1;
    lstrcpyW(info->addresses[0], L"192.0.2.23");
    info->connected = info->wifi = TRUE;
    lstrcpyW(info->network, L"HomeNet");
    info->category = SHARE_NET_PRIVATE;
    info->madePrivate = TRUE;
}

// ---- Graphics page: the confirm box -----------------------------------------
// Also asks before the Tools page's "New password" and the Performance page's
// "Higher CPU speeds".

static void RefreshLive(void);
static int GpuPendingMhz;   // the fast GPU speed waiting for its heat warning

static void GfxConfirmDo(void)
{
    BOOL ok = TRUE;
    if (GfxConfirm == ID_CPU_HIGH) {
        GfxConfirm = 0;
        CpuHighSet(TRUE);
        BuildPage();
        return;
    }
    if (GfxConfirm == ID_HEADPHONE_BOOST) {
        GfxConfirm = 0;
        HeadphoneBoostSet(TRUE);
        BuildPage();
        return;
    }
    if (GfxConfirm == ID_GPU_MHZ) {
        GfxConfirm = 0;
        GpuMhzSet(GpuPendingMhz);
        BuildPage();
        return;
    }
    if (GfxConfirm == ID_SHARE_NEWPASS) {
        GfxConfirm = 0;
        ShareShowPassword = FALSE;
        ShareStart(SHARE_JOB_PASSWORD, NULL);
        ShareRebuild();
        return;
    }
    switch (GfxConfirm) {
    case ID_GFX_RESET_APP:
        ok = GfxResetApp(Store, GfxScope);
        break;
    case ID_GFX_FORGET:
        ok = GfxForgetApp(Store, GfxScope);
        if (ok) {
            GfxScope[0] = 0;
            Focus = 0;
            Scroll = 0;
        }
        break;
    case ID_GFX_RESET_ALL:
        ok = GfxResetAll(Store);
        break;
    }
    GfxConfirm = 0;
    GfxFailed = !ok;
    BuildPage();
}

// Leaving the page or the panel: nothing half-done stays behind, and the
// file sharing password is hidden again.
static void GfxLeave(void)
{
    GfxConfirm = 0;
    GfxNameEnd(FALSE);
    GfxView = 0;
    ShareShowPassword = FALSE;
}

// The two buttons of the confirm box and of the name entry.
static void GfxButtons(int width, int top, RECT *first, RECT *second)
{
    int pad = S(20), gap = S(12), w = (width - 2 * pad - gap) / 2;
    SetRect(first, pad, top, pad + w, top + S(44));
    SetRect(second, pad + w + gap, top, width - pad, top + S(44));
}

#define GFX_CONFIRM_HEIGHT S(160)
static int GfxConfirmTop(int height)
{
    return height - S(40) - GFX_CONFIRM_HEIGHT - S(12);
}

#define GFX_LIST_TOP (S(60) + S(36) + S(14))
#define GFX_NAME_BUTTONS (GFX_LIST_TOP + S(134))

// ---- Pages ------------------------------------------------------------------

static void PadInfoText(wchar_t *text, int length)
{
    if (!Pad.present) {
        lstrcpynW(text, Elevated ? L"vitapad 1.0.0.18 or later is not running: controller settings are off"
                                 : L"Run VitaControl as administrator for controller settings", length);
        return;
    }
    uint32_t v = Pad.state.driver_version;
    wsprintfW(text, L"vitapad %u.%u.%u.%u, %s, MCU %u ok / %u errors", v >> 24, (v >> 16) & 0xff,
              (v >> 8) & 0xff, v & 0xff, Pad.state.mode_active == 1 ? L"Xbox controller" :
              Pad.state.mode_active == 0 ? L"HID gamepad" : L"switching", Pad.state.spi_frames,
              Pad.state.spi_errors);
}

static void SticksText(wchar_t *text)
{
    wsprintfW(text, L"Left %d, %d   Right %d, %d", Pad.state.axes[0] * 100 / 32767,
              Pad.state.axes[1] * 100 / 32767, Pad.state.axes[2] * 100 / 32767, Pad.state.axes[3] * 100 / 32767);
}

static int NearestColour(const uint8_t rgb[3])
{
    for (int i = 0; i < (int)ARRAYSIZE(LedColours); ++i) {
        if (LedColours[i].r == rgb[0] && LedColours[i].g == rgb[1] && LedColours[i].b == rgb[2]) {
            return i;
        }
    }
    return (int)ARRAYSIZE(LedColours) - 1;
}

static void AddPowerMode(void)
{
    Item *item = AddChoice(ID_POWERMODE, L"Power mode");
    Choice(item, L"Best efficiency", 0);
    Choice(item, L"Balanced", 1);
    Choice(item, L"Best performance", 2);
    int mode = PowerModeGet();
    item->disabled = mode < 0;
    Select(item, mode < 0 ? 1 : mode);
}

static void AddBrightness(void)
{
    BOOL available = BrightnessAvailable();
    Item *item = AddSlider(ID_BRIGHTNESS, L"Brightness", available ? BrightnessGet() : 0, 10, 100, 5);
    if (!available) {
        item->disabled = TRUE;
        lstrcpyW(item->detail, L"Needs the Mali display driver on the built-in screen");
    }
}

static void AddPadMode(void)
{
    Item *item = AddChoice(ID_PADMODE, L"Controller type");
    Choice(item, L"HID gamepad", 0);
    Choice(item, L"Xbox controller", 1);
    Select(item, Pad.present ? (int)Pad.state.mode : 0);
    item->disabled = !Pad.present;
}

// --render: sample controller data, so a preview needs no driver.

static BOOL ReadPad(PadInfo *info)
{
    if (!Preview) {
        return PadRead(info);
    }
    ZeroMemory(info, sizeof(*info));
    info->present = TRUE;
    struct vitapad_state *s = &info->state;
    s->size = sizeof(*s);
    s->version = VITAPAD_CTL_VERSION;
    s->driver_version = 0x01000012;
    s->mode = s->mode_active = 1;
    s->spi_frames = 123456;
    s->deadzone[0] = s->deadzone[1] = 3000;
    s->axes[0] = 12000; s->axes[1] = -20000; s->axes[2] = -5000; s->axes[3] = 26000;
    for (int i = 0; i < 4; ++i) {
        s->center[i] = 13600; s->min[i] = 3100; s->max[i] = 24400; s->raw[i] = 13600;
    }
    s->leds.mode = VITAPAD_LED_MODE_SOLID; s->leds.enabled = 1; s->leds.level = 191; s->leds.speed = 1;
    s->leds.rgb[0][0] = 0; s->leds.rgb[0][1] = 0; s->leds.rgb[0][2] = 255;
    s->leds.rgb[1][0] = 255; s->leds.rgb[1][1] = 0; s->leds.rgb[1][2] = 120;
    return TRUE;
}

static void BuildPage(void)
{
    wchar_t text[128];
    ItemCount = 0;
    ReadPad(&Pad);
    if (Pad.present) {
        PadFlags = Pad.state.flags & (VITAPAD_FLAG_SWAP_AB | VITAPAD_FLAG_MENU_PASSTHROUGH);
    }

    switch (Page) {
    case PAGE_QUICK: {
        Item *info = Add(IT_INFO, ID_BATTERY, L"");
        BatteryText(info->detail, ARRAYSIZE(info->detail));
        Add(IT_ACTION, ID_HELP, L"Help and instructions");
        AddBrightness();
        int volume = 0;
        BOOL muted = FALSE;
        BOOL haveVolume = VolumeGet(&volume, &muted);
        Item *item = AddSlider(ID_VOLUME, L"Volume", volume, 0, 100, 5);
        item->disabled = !haveVolume;
        item = Add(IT_TOGGLE, ID_MUTE, L"Mute");
        item->value = muted;
        item->disabled = !haveVolume;
        {
            int boost = SpeakerBoostGet();
            item = Add(IT_TOGGLE, ID_SPEAKER_BOOST, L"Speaker boost");
            item->value = boost == 1;
            item->disabled = boost < 0;
            lstrcpyW(item->detail, boost < 0 ? L"Needs the es8323 audio driver 1.0.0.16 or later"
                                             : L"Louder built-in speakers (+4.5 dB)");
            boost = Preview ? 0 : HeadphoneBoostGet();
            item = Add(IT_TOGGLE, ID_HEADPHONE_BOOST, L"Headphone boost");
            item->value = boost == 1;
            item->disabled = boost < 0;
            lstrcpyW(item->detail, boost < 0 ? L"Needs the es8323 audio driver 1.0.0.20 or later"
                                   : boost ? L"Full level: can be very loud" : L"Off: headphones held to a safe level");
        }
        AddPowerMode();
        AddPadMode();
        item = Add(IT_TOGGLE, ID_MOUSE, L"Sticks as mouse");
        item->value = MouseMode;
        lstrcpyW(item->detail, L"Left stick moves, A clicks, B right-clicks, right stick scrolls");
        int rotate = AutoRotateGet();
        item = Add(IT_TOGGLE, ID_AUTOROTATE, L"Auto-rotate");
        item->value = rotate == 1;
        item->disabled = rotate < 0;
        Add(IT_ACTION, ID_KEYBOARD, L"On-screen keyboard");
        Add(IT_ACTION, ID_DESKTOP, L"Show desktop");
        Add(IT_ACTION, ID_CLOSEAPP, L"Close the current app");
        Add(IT_ACTION, ID_TASKMGR, L"Task Manager");
        break;
    }
    case PAGE_CONTROLLER: {
        Item *info = Add(IT_INFO, ID_PADINFO, L"");
        PadInfoText(info->detail, ARRAYSIZE(info->detail));
        AddPadMode();
        Item *item = Add(IT_TOGGLE, ID_SWAP, L"Swap A/B and X/Y");
        item->value = (PadFlags & VITAPAD_FLAG_SWAP_AB) != 0;
        item->disabled = !Pad.present;
        lstrcpyW(item->detail, L"Xbox positions instead of the case labels");
        item = Add(IT_TOGGLE, ID_SHORTCUTS, L"Menu shortcuts");
        item->value = !(PadFlags & VITAPAD_FLAG_MENU_PASSTHROUGH);
        item->disabled = !Pad.present;
        lstrcpyW(item->detail, L"Menu+R1 panel, +L1 keyboard, +X desktop, +Y mouse");
        item = Add(IT_TOGGLE, ID_GAMEBAR, L"Menu opens Game Bar");
        item->value = GameBarButtonGet();

        Add(IT_HEADER, ID_NONE, L"Sticks");
        Item *sticks = Add(IT_INFO, ID_STICKS, L"");
        SticksText(sticks->detail);
        uint16_t dzl = Pad.present ? Pad.state.deadzone[0] : 3000;
        uint16_t dzr = Pad.present ? Pad.state.deadzone[1] : 3000;
        item = AddSlider(ID_DZ_LEFT, L"Left deadzone", MulDiv(dzl, 100, 32767), 0, 40, 1);
        item->disabled = !Pad.present;
        item = AddSlider(ID_DZ_RIGHT, L"Right deadzone", MulDiv(dzr, 100, 32767), 0, 40, 1);
        item->disabled = !Pad.present;
        item = Add(IT_ACTION, ID_CALIBRATE, L"Calibrate sticks");
        item->disabled = !Pad.present;
        item = Add(IT_ACTION, ID_CAL_RESET, L"Reset calibration");
        item->disabled = !Pad.present;

        Add(IT_HEADER, ID_NONE, L"Stick lights");
        const struct vitapad_leds *leds = &Pad.state.leds;
        item = Add(IT_TOGGLE, ID_LED_ON, L"Lights");
        item->value = Pad.present && leds->enabled;
        item->disabled = !Pad.present;
        for (int side = 0; side < 2; ++side) {
            item = AddChoice(side ? ID_LED_RIGHT : ID_LED_LEFT, side ? L"Right colour" : L"Left colour");
            for (int i = 0; i < (int)ARRAYSIZE(LedColours); ++i) {
                Choice(item, LedColours[i].name, i);
            }
            item->value = NearestColour(leds->rgb[side]);
            item->disabled = !Pad.present;
        }
        item = AddSlider(ID_LED_LEVEL, L"Light brightness", Pad.present ? MulDiv(leds->level, 100, 255) : 50,
                         5, 100, 5);
        item->disabled = !Pad.present;
        item = AddChoice(ID_LED_EFFECT, L"Effect");
        Choice(item, L"Solid", VITAPAD_LED_MODE_SOLID);
        Choice(item, L"Breathing", VITAPAD_LED_MODE_BREATHING);
        Choice(item, L"Rainbow fade", VITAPAD_LED_MODE_RAINBOW_FADE);
        Choice(item, L"Rainbow spin", VITAPAD_LED_MODE_RAINBOW_SPIN);
        Select(item, Pad.present ? leds->mode : VITAPAD_LED_MODE_SOLID);
        item->disabled = !Pad.present;
        item = AddChoice(ID_LED_SPEED, L"Effect speed");
        Choice(item, L"Fast", VITAPAD_LED_SPEED_FAST);
        Choice(item, L"Medium", VITAPAD_LED_SPEED_MEDIUM);
        Choice(item, L"Slow", VITAPAD_LED_SPEED_SLOW);
        Select(item, Pad.present ? leds->speed : VITAPAD_LED_SPEED_MEDIUM);
        item->disabled = !Pad.present;
        UpdateLedRows();
        break;
    }
    case PAGE_DISPLAY: {
        DisplayCount = DisplayList(Displays, ARRAYSIZE(Displays));
        AddBrightness();
        int rotate = AutoRotateGet();
        Item *item = Add(IT_TOGGLE, ID_AUTOROTATE, L"Auto-rotate");
        item->value = rotate == 1;
        item->disabled = rotate < 0;
        item = AddChoice(ID_PROJECTION, L"Screens");
        Choice(item, L"Built-in only", 0);
        Choice(item, L"Duplicate", 1);
        Choice(item, L"Extend", 2);
        Choice(item, L"External only", 3);
        int projection = DisplayGetProjection();
        Select(item, projection < 0 ? 0 : projection);
        item->disabled = projection < 0;
        for (int d = 0; d < DisplayCount; ++d) {
            DisplayInfo *display = &Displays[d];
            wsprintfW(text, L"%s%s", display->name, display->primary ? L" (main)" : L"");
            Add(IT_HEADER, ID_NONE, text);
            Item *resolution = AddChoice(ID_RESOLUTION, L"Resolution");
            resolution->arg = d;
            for (int m = 0; m < display->modeCount; ++m) {
                int w = display->modes[m].width, h = display->modes[m].height;
                BOOL seen = FALSE;
                for (int k = 0; k < resolution->count; ++k) {
                    seen |= resolution->choiceValue[k] == (w << 16 | h);
                }
                if (!seen) {
                    wsprintfW(text, L"%d x %d", w, h);
                    Choice(resolution, text, w << 16 | h);
                }
            }
            if (resolution->count == 0) {
                wsprintfW(text, L"%d x %d", display->width, display->height);
                Choice(resolution, text, display->width << 16 | display->height);
            }
            int nowSize = display->width << 16 | display->height;
            int size = Pending[d].on ? Pending[d].size : nowSize;
            int hz = Pending[d].on ? Pending[d].hz : display->hz;
            Select(resolution, size);
            Item *refresh = AddChoice(ID_REFRESH, L"Refresh rate");
            refresh->arg = d;
            for (int m = 0; m < display->modeCount; ++m) {
                if (display->modes[m].width == size >> 16 && display->modes[m].height == (size & 0xffff)) {
                    wsprintfW(text, L"%d Hz", display->modes[m].hz);
                    Choice(refresh, text, display->modes[m].hz);
                }
            }
            if (refresh->count == 0) {
                wsprintfW(text, L"%d Hz", hz);
                Choice(refresh, text, hz);
            }
            Select(refresh, hz);
            Item *apply = Add(IT_ACTION, ID_DISPLAY_APPLY, L"Apply");
            apply->arg = d;
            apply->disabled = size == nowSize && hz == display->hz;
            if (apply->disabled) {
                wsprintfW(apply->detail, L"Now %d x %d, %d Hz. Pick above, then Apply", display->width,
                          display->height, display->hz);
            } else {
                wsprintfW(apply->detail, L"Change to %d x %d, %d Hz (now %d x %d, %d Hz)", size >> 16,
                          size & 0xffff, hz, display->width, display->height, display->hz);
            }
        }
        // The display driver's own settings, for every program (they were on
        // the Graphics page until 1.0.21).
        Add(IT_HEADER, ID_NONE, L"Screens and cables");
        for (int i = 0; i < (int)ARRAYSIZE(GfxOptions); ++i) {
            if (GfxIsDisplay(&GfxOptions[i])) {
                GfxAddOption(i, FALSE);
            }
        }
        // Qt emulators' windows at the Vita's 175% zoom (QT_SCALE_FACTOR).
        Add(IT_HEADER, ID_NONE, L"Programs");
        item = AddChoice(ID_EMU_SCALE, L"Emulator window size");
        for (int percent = 60; percent <= 100; percent += 10) {
            wsprintfW(text, L"%d%%", percent);
            Choice(item, text, percent);
        }
        Select(item, Preview ? 80 : EmuScaleGet());
        lstrcpyW(item->detail, L"DuckStation, ARMSX2 and Dolphin: from the next time each starts");
        break;
    }
    case PAGE_PERFORMANCE: {
        static const int little[] = {1008, 1200, 1416, 1608, 1800, 2016};
        static const int big[] = {1008, 1200, 1416, 1608, 1800, 2016, 2208};
        AddPowerMode();
        Add(IT_HEADER, ID_NONE, L"CPU");
        wchar_t stage[64];
        BOOL cpufreq = Preview ? (lstrcpyW(stage, L"Running"), TRUE) : CpuFreqPresent(stage, ARRAYSIZE(stage));
        Item *info = Add(IT_INFO, ID_CPU_INFO, L"");
        if (cpufreq) {
            wsprintfW(info->detail, L"vitacpufreq: %s", stage[0] ? stage : L"installed");
        } else {
            lstrcpyW(info->detail, L"Fixed clock set by the firmware (vitacpufreq not installed)");
        }
        // Above 1800 MHz only with "Higher CPU speeds" on (vitacpufreq 1.0.0.5's HighSpeeds).
        BOOL high = !Preview && cpufreq && CpuHighGet();
        Item *item = AddChoice(ID_CPU_BIG, L"Big cores (A72) max");
        Choice(item, L"Automatic (1800 MHz)", 0);
        for (int i = (int)ARRAYSIZE(big) - 1; i >= 0; --i) {
            if (big[i] > 1800 && !high) {
                continue;
            }
            wsprintfW(text, L"%d MHz", big[i]);
            Choice(item, text, big[i]);
        }
        Select(item, CpuMaxGet(TRUE));
        item->disabled = !cpufreq;
        item = AddChoice(ID_CPU_LITTLE, L"Little cores (A53) max");
        Choice(item, L"Automatic (1800 MHz)", 0);
        for (int i = (int)ARRAYSIZE(little) - 1; i >= 0; --i) {
            if (little[i] > 1800 && !high) {
                continue;
            }
            wsprintfW(text, L"%d MHz", little[i]);
            Choice(item, text, little[i]);
        }
        Select(item, CpuMaxGet(FALSE));
        item->disabled = !cpufreq;
        item = Add(IT_TOGGLE, ID_CPU_HIGH, L"Higher CPU speeds");
        item->value = high;
        item->disabled = !cpufreq || !Elevated;
        lstrcpyW(item->detail, high ? L"Up to 2208 / 2016 MHz: runs hotter" : L"Off: 1800 MHz at most");
        Add(IT_INFO, ID_LOAD, L"")->detail[0] = 0;
        Add(IT_INFO, ID_LOAD_LITTLE, L"")->detail[0] = 0;

        Add(IT_HEADER, ID_NONE, L"GPU");
        Add(IT_INFO, ID_GPU_LOAD, L"")->detail[0] = 0;
        if (cpufreq) {
            // vitacpufreq 1.0.0.6's GpuMaxMhz: clock and voltage together, at once.
            static const int gpu[] = {900, 800, 700, 600, 500, 400, 300};
            item = AddChoice(ID_GPU_MHZ, L"GPU max speed");
            Choice(item, L"Automatic (graphics driver)", 0);
            for (int i = 0; i < (int)ARRAYSIZE(gpu); ++i) {
                wsprintfW(text, gpu[i] >= 800 ? L"%d MHz (hotter)" : L"%d MHz", gpu[i]);
                Choice(item, text, gpu[i]);
            }
            int gpuMhz = Preview ? 0 : GpuMhzGet();
            Select(item, gpuMhz);
            item->disabled = !Elevated;
            item = Add(IT_TOGGLE, ID_GPU_SCALE, L"Slow the GPU down when idle");
            item->value = Preview ? 1 : GpuScaleGet();
            item->disabled = !Elevated || gpuMhz == 0;
            lstrcpyW(item->detail, gpuMhz == 0 ? L"Needs a GPU max speed"
                                   : item->value ? L"Speed follows the load, from 300 MHz up to the max"
                                                 : L"Off: always at the max speed");
        }
        // The firmware's boot voltage choice only matters without vitacpufreq, which sets the voltage itself.
        int rail = Preview || cpufreq ? -1 : GpuRailGet();
        if (cpufreq) {
            // the rows above are all there is
        } else if (rail < 0) {
            info = Add(IT_INFO, ID_NONE, L"");
            lstrcpyW(info->detail, L"GPU clock is set by the firmware; Windows has no control for it yet");
        } else {
            item = AddChoice(ID_GPU, L"GPU max (after restart)");
            Choice(item, L"594 MHz (750 mV)", 0);
            Choice(item, L"702 MHz (775 mV)", 1);
            item->value = rail;
        }
        // The six thermal zones, live (the perf counter Performance Monitor shows).
        Add(IT_HEADER, ID_NONE, L"Temperatures");
        Add(IT_INFO, ID_TEMPS, L"")->detail[0] = 0;
        Add(IT_INFO, ID_TEMPS2, L"")->detail[0] = 0;
        item = Add(IT_TOGGLE, ID_TEMP_F, L"Show in Fahrenheit");
        item->value = TempF();
        lstrcpyW(item->detail, item->value ? L"Temperatures in \x00B0" L"F" : L"Temperatures in \x00B0" L"C");
        RefreshLive();   // the "Now:" lines at once, not a second later
        break;
    }
    case PAGE_GRAPHICS:
        BuildGraphics();
        break;
    case PAGE_SYSTEM: {
        int motion = Preview ? 1 : MotionGet();
        Item *item = Add(IT_TOGGLE, ID_MOTION, L"Motion sensors");
        item->value = motion == 1;
        item->disabled = motion < 0 || !Elevated;
        lstrcpyW(item->detail, motion < 0 ? L"vitaacc not installed"
                               : DeviceNote[0] ? DeviceNote[0]
                               : motion ? L"Accelerometer and gyro (vitaacc)" : L"Off: no tilt or gyro data, screen stays in landscape");
        int touch = Preview ? 1 : DeviceGetEnabled(HWID_TOUCH);
        item = Add(IT_TOGGLE, ID_TOUCH, L"Touchscreen");
        item->value = touch == 1;
        item->disabled = touch < 0 || !Elevated;
        if (DeviceNote[1]) {
            lstrcpyW(item->detail, DeviceNote[1]);
        }
        Add(IT_ACTION, ID_KEYBOARD, L"On-screen keyboard");
        item = Add(IT_TOGGLE, ID_KEYBOARD_AUTO, L"Keyboard on text-field tap");
        item->value = Preview || KeyboardFocusEnabled();
        Add(IT_ACTION, ID_TASKMGR, L"Task Manager");
        Add(IT_HEADER, ID_NONE, L"Battery");
        {
            BOOL holding = FALSE;
            int limit = Preview ? 80 : ChargeLimitGet(&holding);
            item = AddChoice(ID_CHARGE_LIMIT, L"Charge limit");
            Choice(item, L"Off (100%)", 0);
            Choice(item, L"80%", 80);
            Choice(item, L"85%", 85);
            Choice(item, L"90%", 90);
            Choice(item, L"95%", 95);
            if (limit > 0 && limit != 80 && limit != 85 && limit != 90 && limit != 95) {
                // A value set some other way: show it as it is.
                wchar_t text[16];
                wsprintfW(text, L"%d%%", limit);
                Choice(item, text, limit);
            }
            item->disabled = limit < 0 || !Elevated;
            Select(item, limit < 0 ? 0 : limit);
            lstrcpyW(item->detail, limit < 0 ? L"Needs the firmware with the charge limit"
                                   : holding ? L"At the limit: running from the charger, battery resting"
                                   : limit   ? L"Charging stops here and resumes 3 points lower"
                                             : L"Stop charging early to spare the battery");
        }
        Add(IT_HEADER, ID_NONE, L"Power");
        Add(IT_ACTION, ID_SLEEP, L"Sleep");
        Add(IT_ACTION, ID_RESTART, L"Restart");
        Add(IT_ACTION, ID_SHUTDOWN, L"Shut down");
        Add(IT_HEADER, ID_NONE, L"VitaControl");
        Item *about = Add(IT_INFO, ID_ABOUT, L"");
        wsprintfW(about->detail, L"Version %s%s. HOME or Menu+R1 opens this panel.", VC_VERSION,
                  Elevated ? L"" : L" (not elevated)");
        Add(IT_ACTION, ID_HELP, L"Help and instructions");
        Add(IT_ACTION, ID_EXIT, L"Quit VitaControl");
        break;
    }
    case PAGE_TOOLS:
        // Wi-Fi transfer is the first section.
        ShareRefresh(3000);
        BuildShare();
        break;
    case PAGE_HELP: {
        for (int i = 0; i < (int)ARRAYSIZE(HelpTopics); ++i) {
            Item *topic = Add(IT_TEXT, ID_TOPIC, HelpTopics[i].title);
            topic->body = HelpTopics[i].body;
        }
        Item *about = Add(IT_INFO, ID_ABOUT, L"");
        wsprintfW(about->detail, L"VitaControl %s", VC_VERSION);
        break;
    }
    }
    if (Focus >= ItemCount || !Selectable(&Items[Focus])) {
        Focus = 0;
        while (Focus < ItemCount && !Selectable(&Items[Focus])) {
            ++Focus;
        }
    }
}

// Temperatures in Fahrenheit (the Performance page's switch), read once.
static int TempUnitF = -1;

static BOOL TempF(void)
{
    if (TempUnitF < 0) {
        TempUnitF = Preview ? 0 : TempFahrenheitGet();
    }
    return TempUnitF;
}

// A temperature in tenths of a degree Celsius as whole degrees in the chosen
// unit, with the unit: "63 \x00B0C" or "145 \x00B0F"; "--" if there is none.
static void TempText(wchar_t *text, int tenthsC)
{
    if (tenthsC == TEMP_NONE) {
        lstrcpyW(text, L"--");
    } else if (TempF()) {
        int f = tenthsC * 9 / 5 + 320;   // tenths of a degree Fahrenheit
        wsprintfW(text, L"%d \x00B0" L"F", (f >= 0 ? f + 5 : f - 5) / 10);
    } else {
        wsprintfW(text, L"%d \x00B0" L"C", (tenthsC >= 0 ? tenthsC + 5 : tenthsC - 5) / 10);
    }
}

// Updates what can change on its own (battery, sticks, volume) without
// rebuilding the page, unless the user has just changed something.
static void RefreshLive(void)
{
    Item *item;
    if ((item = Find(ID_BATTERY)) != NULL) {
        BatteryText(item->detail, ARRAYSIZE(item->detail));
    }
    if ((item = Find(ID_PADINFO)) != NULL) {
        PadInfoText(item->detail, ARRAYSIZE(item->detail));
    }
    if ((item = Find(ID_STICKS)) != NULL && Pad.present) {
        SticksText(item->detail);
    }
    if ((item = Find(ID_LOAD)) != NULL) {
        struct vitacpufreq_status s;
        Item *little = Find(ID_LOAD_LITTLE), *gpu = Find(ID_GPU_LOAD);
        if (Preview) {
            wchar_t t[16];
            TempText(t, 620);
            wsprintfW(item->detail, L"Now: big cores 1800 MHz, 45%% load, %s", t);
            lstrcpyW(little->detail, L"Now: little cores 1416 MHz, 30% load");
            lstrcpyW(gpu->detail, L"Now: 600 MHz, 55% busy");
        } else if (CpuFreqStatus(&s)) {
            // vitacpufreq 1.0.0.11: what the driver itself runs and measures (means of the last second).
            if (s.temp_c > -273) {
                wchar_t t[16];
                TempText(t, s.temp_c * 10);
                wsprintfW(item->detail, L"Now: big cores %u MHz, %u%% load, %s", s.cpu_mhz[1], s.cpu_load[1], t);
            } else {
                wsprintfW(item->detail, L"Now: big cores %u MHz, %u%% load", s.cpu_mhz[1], s.cpu_load[1]);
            }
            wsprintfW(little->detail, L"Now: little cores %u MHz, %u%% load", s.cpu_mhz[0], s.cpu_load[0]);
            if (s.gpu_busy == VITACPUFREQ_UNKNOWN) {
                if (s.gpu_mhz) {
                    wsprintfW(gpu->detail, L"Now: %u MHz", s.gpu_mhz);
                } else {
                    gpu->detail[0] = 0;
                }
            } else if (s.gpu_mhz == 0) {
                wsprintfW(gpu->detail, L"Now: %u%% busy, speed set by the graphics driver", s.gpu_busy);
            } else if (s.gpu_cap_mhz < (unsigned)GpuMhzGet()) {
                wsprintfW(gpu->detail, L"Now: %u MHz, %u%% busy (held to %u MHz: hot)", s.gpu_mhz, s.gpu_busy,
                          s.gpu_cap_mhz);
            } else {
                wsprintfW(gpu->detail, L"Now: %u MHz, %u%% busy", s.gpu_mhz, s.gpu_busy);
            }
        } else {
            // No vitacpufreq, or one before 1.0.0.11: Windows' own figure for all cores.
            static ULONGLONG lastIdle, lastTotal;
            FILETIME idle, kernel, user;
            if (GetSystemTimes(&idle, &kernel, &user)) {
                ULONGLONG i = ((ULONGLONG)idle.dwHighDateTime << 32) | idle.dwLowDateTime;
                ULONGLONG t = (((ULONGLONG)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime) +
                              (((ULONGLONG)user.dwHighDateTime << 32) | user.dwLowDateTime);
                if (lastTotal != 0 && t > lastTotal) {
                    wsprintfW(item->detail, L"CPU load %d%%", (int)(100 - (i - lastIdle) * 100 / (t - lastTotal)));
                }
                lastIdle = i;
                lastTotal = t;
            }
        }
    }
    if ((item = Find(ID_TEMPS)) != NULL) {
        Item *second = Find(ID_TEMPS2);
        int z[6];
        int found;
        if (Preview) {
            static const int sample[6] = {612, 628, 645, 640, 601, 667};
            memcpy(z, sample, sizeof(z));
            found = 6;
        } else {
            found = ThermalZonesRead(z);
        }
        if (found == 0) {
            lstrcpyW(item->detail, L"Temperatures not available");
            second->detail[0] = 0;
        } else {
            // TSADC 5 is the GPU and 3 the memory (measured with a GPU load, December 9, 2026).
            wchar_t gpu[16], mem[16], big[16], little[16], centre[16], npu[16];
            TempText(gpu, z[5]);
            TempText(mem, z[3]);
            TempText(big, z[1]);
            TempText(little, z[2]);
            TempText(centre, z[0]);
            TempText(npu, z[4]);
            wsprintfW(item->detail, L"GPU %s   Memory %s   Chip centre %s", gpu, mem, centre);
            wsprintfW(second->detail, L"Big cores %s   Little cores %s   NPU %s", big, little, npu);
        }
    }
    if (Page == PAGE_TOOLS) {
        ShareRefresh(10000);
    }
    if (GetTickCount64() - LastTouch < 1500) {
        return;
    }
    if ((item = Find(ID_VOLUME)) != NULL) {
        int volume;
        BOOL muted;
        if (VolumeGet(&volume, &muted)) {
            item->value = volume;
            if ((item = Find(ID_MUTE)) != NULL) {
                item->value = muted;
            }
        }
    }
    if ((item = Find(ID_BRIGHTNESS)) != NULL && !item->disabled) {
        int level = BrightnessGet();
        if (level >= 0) {
            item->value = level;
        }
    }
}

// ---- Applying changes -------------------------------------------------------

#define TIMER_PAD 1
#define TIMER_REFRESH 2
#define TIMER_REVERT 3
#define REVERT_MS 15000

// A display change waits for a "keep" (A or a tap) and is undone after
// 15 seconds without one, as Windows' own display settings do, so a mode
// the screen cannot show puts itself right.
static struct {
    BOOL active;
    BOOL projection;           // else a mode change
    ULONGLONG until;
    wchar_t device[32];
    int width, height, hz;
    int topology;
} Revert;

static void BuildPage(void);

static void RevertArm(void)
{
    Revert.active = TRUE;
    Revert.until = GetTickCount64() + REVERT_MS;
    SetTimer(Window, TIMER_REVERT, 250, NULL);
}

static void RevertKeep(void)
{
    Revert.active = FALSE;
    KillTimer(Window, TIMER_REVERT);
}

static void RevertNow(void)
{
    if (!Revert.active) {
        return;
    }
    RevertKeep();
    if (Revert.projection) {
        DisplaySetProjection(Revert.topology);
    } else {
        DisplaySetMode(Revert.device, Revert.width, Revert.height, Revert.hz);
    }
    if (Visible && Page == PAGE_DISPLAY) {
        Sleep(300);
        BuildPage();
    }
}

static void ApplyLeds(void)
{
    struct vitapad_leds leds = Pad.state.leds;
    Item *item;
    if ((item = Find(ID_LED_ON)) != NULL) leds.enabled = (uint8_t)item->value;
    for (int side = 0; side < 2; ++side) {
        if ((item = Find(side ? ID_LED_RIGHT : ID_LED_LEFT)) != NULL) {
            int c = item->choiceValue[item->value];
            leds.rgb[side][0] = LedColours[c].r;
            leds.rgb[side][1] = LedColours[c].g;
            leds.rgb[side][2] = LedColours[c].b;
        }
    }
    if ((item = Find(ID_LED_LEVEL)) != NULL) leds.level = (uint8_t)MulDiv(item->value, 255, 100);
    if ((item = Find(ID_LED_EFFECT)) != NULL) leds.mode = (uint8_t)item->choiceValue[item->value];
    if ((item = Find(ID_LED_SPEED)) != NULL) leds.speed = (uint8_t)item->choiceValue[item->value];
    // Never set, or set by an older build: the solid default.
    if (leds.mode < VITAPAD_LED_MODE_BREATHING || leds.mode > VITAPAD_LED_MODE_SOLID) {
        leds.mode = VITAPAD_LED_MODE_SOLID;
    }
    if (PadSetLeds(&leds)) {
        Pad.state.leds = leds;
    }
    UpdateLedRows();
}

#define SAVED_FLAGS (VITAPAD_FLAG_SWAP_AB | VITAPAD_FLAG_MENU_PASSTHROUGH)

// Sends the driver its flags: the saved ones as the driver has them now
// (with Set/Clear applied), plus suppress while the panel or mouse mode is
// on. Reading first means a stale copy here can never undo a saved flag.
static void PushFlags(uint32_t set, uint32_t clear)
{
    PadInfo info;
    if (Preview || !PadRead(&info)) {
        return;
    }
    PadFlags = ((info.state.flags & SAVED_FLAGS) & ~clear) | set;
    PadSetConfig(VITAPAD_CFG_FLAGS, 0, NULL,
                 PadFlags | ((Visible || MouseMode || KeyboardVisible()) ? VITAPAD_FLAG_SUPPRESS : 0));
}

static void SetMouseMode(BOOL on);

static void Apply(Item *item)
{
    LastTouch = GetTickCount64();
    int choice = item->type == IT_CHOICE && item->count ? item->choiceValue[item->value] : 0;
    switch (item->id) {
    case ID_BRIGHTNESS:
        BrightnessSet(item->value);
        break;
    case ID_VOLUME:
        VolumeSet(item->value);
        break;
    case ID_MUTE:
        VolumeMute(item->value);
        break;
    case ID_POWERMODE:
        PowerModeSet(choice);
        break;
    case ID_PADMODE:
        PadSetConfig(VITAPAD_CFG_MODE, choice, NULL, 0);
        break;
    case ID_MOUSE:
        SetMouseMode(item->value);
        break;
    case ID_AUTOROTATE:
        AutoRotateSet(item->value);
        break;
    case ID_SPEAKER_BOOST:
        SpeakerBoostSet(item->value);
        break;
    case ID_HEADPHONE_BOOST:
        if (item->value) {
            item->value = 0;           // on only after the loudness warning is accepted
            GfxConfirm = ID_HEADPHONE_BOOST;
        } else {
            HeadphoneBoostSet(FALSE);
            BuildPage();
        }
        break;
    case ID_CHARGE_LIMIT:
        ChargeLimitSet(choice);
        break;
    case ID_EMU_SCALE:
        if (!Preview) {
            EmuScaleSet(choice);
        }
        break;
    case ID_SWAP:
        PushFlags(item->value ? VITAPAD_FLAG_SWAP_AB : 0, VITAPAD_FLAG_SWAP_AB);
        break;
    case ID_SHORTCUTS:
        PushFlags(item->value ? 0 : VITAPAD_FLAG_MENU_PASSTHROUGH, VITAPAD_FLAG_MENU_PASSTHROUGH);
        break;
    case ID_GAMEBAR:
        GameBarButtonSet(item->value);
        break;
    case ID_DZ_LEFT:
    case ID_DZ_RIGHT: {
        uint16_t dz[2];
        dz[0] = (uint16_t)MulDiv(Find(ID_DZ_LEFT)->value, 32767, 100);
        dz[1] = (uint16_t)MulDiv(Find(ID_DZ_RIGHT)->value, 32767, 100);
        PadSetConfig(VITAPAD_CFG_DEADZONE, 0, dz, 0);
        break;
    }
    case ID_LED_ON:
    case ID_LED_LEFT:
    case ID_LED_RIGHT:
    case ID_LED_LEVEL:
    case ID_LED_EFFECT:
    case ID_LED_SPEED:
        ApplyLeds();
        break;
    case ID_RESOLUTION:
    case ID_REFRESH: {
        // Only a pick: nothing changes on the screen until Apply.
        DisplayInfo *display = &Displays[item->arg];
        int d = item->arg;
        int width = Pending[d].on ? Pending[d].size >> 16 : display->width;
        int height = Pending[d].on ? Pending[d].size & 0xffff : display->height;
        int hz = Pending[d].on ? Pending[d].hz : display->hz;
        if (item->id == ID_RESOLUTION) {
            width = choice >> 16;
            height = choice & 0xffff;
            // Keep the refresh rate if the new size has it, else its fastest.
            int best = 0;
            for (int m = 0; m < display->modeCount; ++m) {
                if (display->modes[m].width == width && display->modes[m].height == height) {
                    if (display->modes[m].hz == hz) {
                        best = hz;
                        break;
                    }
                    if (display->modes[m].hz > best) {
                        best = display->modes[m].hz;
                    }
                }
            }
            hz = best ? best : hz;
        } else {
            hz = choice;
        }
        Pending[d].size = width << 16 | height;
        Pending[d].hz = hz;
        Pending[d].on = Pending[d].size != (display->width << 16 | display->height) || hz != display->hz;
        BuildPage();
        break;
    }
    case ID_DISPLAY_APPLY: {
        int d = item->arg;
        DisplayInfo *display = &Displays[d];
        if (!Pending[d].on) {
            break;
        }
        int width = Pending[d].size >> 16, height = Pending[d].size & 0xffff, hz = Pending[d].hz;
        Pending[d].on = FALSE;
        RevertKeep();
        lstrcpynW(Revert.device, display->device, ARRAYSIZE(Revert.device));
        Revert.width = display->width;
        Revert.height = display->height;
        Revert.hz = display->hz;
        Revert.projection = FALSE;
        if (DisplaySetMode(display->device, width, height, hz)) {
            RevertArm();
        }
        BuildPage();
        break;
    }
    case ID_PROJECTION: {
        int before = DisplayGetProjection();
        RevertKeep();
        if (DisplaySetProjection(choice) && before >= 0) {
            Revert.projection = TRUE;
            Revert.topology = before;
            RevertArm();
        }
        Sleep(500);
        BuildPage();
        break;
    }
    case ID_CPU_BIG:
    case ID_CPU_LITTLE: {
        Item *bigItem = Find(ID_CPU_BIG), *littleItem = Find(ID_CPU_LITTLE);
        CpuMaxSet(littleItem->choiceValue[littleItem->value], bigItem->choiceValue[bigItem->value]);
        break;
    }
    case ID_CPU_HIGH:
        if (item->value) {
            item->value = 0;           // on only after the heat warning is accepted
            GfxConfirm = ID_CPU_HIGH;
        } else {
            CpuHighSet(FALSE);
            BuildPage();
        }
        break;
    case ID_GPU_MHZ: {
        int mhz = item->choiceValue[item->value];
        if (mhz >= 800) {
            Select(item, GpuMhzGet());   // changes only after the heat warning is accepted
            GpuPendingMhz = mhz;
            GfxConfirm = ID_GPU_MHZ;
        } else {
            GpuMhzSet(mhz);
            BuildPage();
        }
        break;
    }
    case ID_GPU_SCALE:
        GpuScaleSet(item->value);
        BuildPage();
        break;
    case ID_TEMP_F:
        TempUnitF = item->value ? 1 : 0;
        if (!Preview) {
            TempFahrenheitSet(item->value);
        }
        lstrcpyW(item->detail, item->value ? L"Temperatures in \x00B0" L"F" : L"Temperatures in \x00B0" L"C");
        RefreshLive();
        break;
    case ID_GPU:
        if (!GpuRailSet(choice)) {
            lstrcpyW(item->detail, L"The firmware refused the change");
        } else {
            lstrcpyW(item->detail, L"Applies at the next restart");
        }
        break;
    case ID_MOTION:
        DeviceNote[0] = MotionSet(item->value) ? NULL : L"Could not save the setting";
        if (!DeviceNote[0] && !item->value) {
            // vitaacc now reports the Vita held the normal way up; make sure
            // the panel is there even with auto-rotate locked.
            DisplaySetLandscape();
        }
        BuildPage();
        break;
    case ID_TOUCH:
        DeviceNote[1] = DeviceSetEnabled(HWID_TOUCH, item->value) ? NULL : DEVICE_REFUSED;
        BuildPage();
        break;
    case ID_GFX_ENABLED:
        GfxFailed = !GfxEnabledSet(Store, item->value);
        BuildPage();
        break;
    case ID_GFX_FOLD:
        GfxFold = item->value;
        BuildPage();
        break;
    case ID_SHARE:
        ShareSwitch(item);
        break;
    case ID_SHARE_FOLDER:
        SharePickFolder(choice);
        break;
    }
}

static void ShowPanel(BOOL show);

static void Activate(Item *item)
{
    ULONGLONG now = GetTickCount64();
    switch (item->id) {
    case ID_DISPLAY_APPLY:
        Apply(item);
        return;
    case ID_KEYBOARD:
        // The A that chose this row is still down: the keyboard must not
        // take it for a press of its focused key.
        PadHandover = TRUE;
        ShowPanel(FALSE);
        KeyboardToggle();
        return;
    case ID_DESKTOP:
        ShowPanel(FALSE);
        ShowDesktop();
        return;
    case ID_CLOSEAPP:
        ShowPanel(FALSE);
        CloseForegroundApp(Window);
        return;
    case ID_TASKMGR:
        ShowPanel(FALSE);
        OpenTaskManager();
        return;
    case ID_CALIBRATE:
        CalStep = 1;
        lstrcpyW(CalMessage, L"Let go of both sticks, then press A.");
        return;
    case ID_CAL_RESET:
        PadCalibrate(VITAPAD_CAL_RESET);
        lstrcpyW(item->detail, L"Back to the defaults; the centre is learned again now");
        return;
    case ID_SLEEP:
    case ID_RESTART:
    case ID_SHUTDOWN:
        if (now > item->armedUntil) {
            item->armedUntil = now + 3000;
            lstrcpyW(item->detail, L"Press A again to confirm");
            return;
        }
        ShowPanel(FALSE);
        PowerAction(item->id == ID_SLEEP ? 0 : item->id == ID_RESTART ? 1 : 2);
        return;
    case ID_EXIT:
        DestroyWindow(Window);
        return;
    case ID_HELP:
        SwitchPage(PAGE_HELP - Page);
        return;
    case ID_GFX_SCOPE:
        GfxView = 1;
        Scroll = 0;
        BuildPage();
        GfxFocus(ID_GFX_PICK, !GfxScope[0] ? GFX_PICK_ALL : GfxFindApp(GfxScope)
                 ? (int)(GfxFindApp(GfxScope) - GfxApps) : GFX_PICK_CURRENT);
        return;
    case ID_GFX_PICK:
        if (item->arg == GFX_PICK_NAME) {
            GfxNameBegin();
        } else if (item->arg == GFX_PICK_CURRENT) {
            GfxSetScope(GfxScope);
        } else {
            wchar_t exe[GFX_EXE_MAX + 1] = L"";
            if (item->arg >= 0 && item->arg < GfxAppCount) {
                lstrcpyW(exe, GfxApps[item->arg].exe);
            }
            GfxSetScope(exe);
        }
        return;
    case ID_GFX_RESET_APP:
    case ID_GFX_FORGET:
    case ID_GFX_RESET_ALL:
        GfxConfirm = item->id;
        return;
    case ID_SHARE_PASSWORD:
        ShareShowPassword = !ShareShowPassword;
        ShareRebuild();
        return;
    case ID_SHARE_NEWPASS:
        if (!ShareRunning) {
            GfxConfirm = item->id;
        }
        return;
    }
}

// Left (-1) or right (+1) on an item; A is +1 on toggles and choices.
static void Change(Item *item, int direction)
{
    if (item->disabled) {
        return;
    }
    if (item->id == ID_GFX_OPTION) {
        GfxChange(item, direction);
        return;
    }
    switch (item->type) {
    case IT_TOGGLE:
        item->value = !item->value;
        Apply(item);
        break;
    case IT_SLIDER: {
        int value = item->value + direction * item->step;
        value = value < item->min ? item->min : value > item->max ? item->max : value;
        if (value != item->value) {
            item->value = value;
            Apply(item);
        }
        break;
    }
    case IT_CHOICE:
        if (item->count > 1) {
            item->value = (item->value + direction + item->count) % item->count;
            Apply(item);
        }
        break;
    case IT_ACTION:
    case IT_VALUE:
        if (direction > 0) {
            Activate(item);
        }
        break;
    default:
        break;
    }
}

// ---- Calibration wizard -----------------------------------------------------

static void CalibrationButton(BOOL accept)
{
    if (!accept) {
        if (CalStep == 3) {
            PadCalibrate(VITAPAD_CAL_RANGE_CANCEL);
        }
        CalStep = 0;
        return;
    }
    switch (CalStep) {
    case 1:
        if (PadCalibrate(VITAPAD_CAL_CENTER)) {
            CalStep = 2;
            // The state in hand was read before this request: without this, CalibrationTick took
            // its "idle" for the finished measurement in the same tick and always failed.
            Pad.state.cal_state = VITAPAD_CALST_CENTER;
            lstrcpyW(CalMessage, L"Measuring the centre...");
        } else {
            lstrcpyW(CalMessage, L"The driver did not accept it. Press B.");
        }
        break;
    case 3:
        if (PadCalibrate(VITAPAD_CAL_RANGE_END)) {
            lstrcpyW(CalMessage, L"Saved. Press A to finish.");
        } else {
            lstrcpyW(CalMessage, L"A stick did not reach far enough. Press A to try again, B to stop.");
            CalStep = 1;
            return;
        }
        CalStep = 4;
        break;
    case 4:
        CalStep = 0;
        BuildPage();
        break;
    }
}

static void CalibrationTick(void)
{
    if (CalStep == 2 && Pad.present && Pad.state.cal_state == VITAPAD_CALST_IDLE) {
        if (Pad.state.cal_result >= 0 && PadCalibrate(VITAPAD_CAL_RANGE_BEGIN)) {
            CalStep = 3;
            lstrcpyW(CalMessage, L"Turn both sticks around their edge three times, then press A.");
        } else {
            CalStep = 1;
            lstrcpyW(CalMessage, L"A stick was not at rest. Let go of both, then press A.");
        }
    }
}

// ---- Drawing ----------------------------------------------------------------

static void Fill(HDC dc, int x, int y, int w, int h, COLORREF colour)
{
    RECT r = {x, y, x + w, y + h};
    SetBkColor(dc, colour);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &r, NULL, 0, NULL);
}

static void RoundFill(HDC dc, int x, int y, int w, int h, int radius, COLORREF colour)
{
    HBRUSH brush = CreateSolidBrush(colour);
    HPEN pen = CreatePen(PS_SOLID, 1, colour);
    HGDIOBJ oldBrush = SelectObject(dc, brush), oldPen = SelectObject(dc, pen);
    RoundRect(dc, x, y, x + w, y + h, radius, radius);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

static void Text(HDC dc, HFONT font, COLORREF colour, int x, int y, int w, int h, const wchar_t *text, UINT format)
{
    RECT r = {x, y, x + w, y + h};
    SelectObject(dc, font);
    SetTextColor(dc, colour);
    SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, text, -1, &r, format | DT_NOPREFIX | DT_SINGLELINE | DT_END_ELLIPSIS);
}

static int ItemHeight(const Item *item)
{
    if (item->type == IT_HEADER) return S(40);
    if (item->type == IT_INFO) return item->body && item->height ? item->height : S(34);
    if (item->type == IT_VALUE && item->id == ID_NONE) return item->detail[0] ? S(60) : S(38);
    if (item->type == IT_TEXT) return item->height ? item->height : S(120);
    return item->detail[0] ? S(64) : S(50);
}

static void DrawStick(HDC dc, int cx, int cy, int radius, int x, int y, const wchar_t *label)
{
    HBRUSH hollow = GetStockObject(HOLLOW_BRUSH);
    HPEN pen = CreatePen(PS_SOLID, S(2), ColTrack);
    HGDIOBJ oldPen = SelectObject(dc, pen), oldBrush = SelectObject(dc, hollow);
    Ellipse(dc, cx - radius, cy - radius, cx + radius, cy + radius);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(pen);
    int px = cx + MulDiv(x, radius, 32767), py = cy + MulDiv(y, radius, 32767);
    RoundFill(dc, px - S(7), py - S(7), S(14), S(14), S(14), ColAccent);
    Text(dc, FontSmall, ColDim, cx - radius, cy + radius + S(6), radius * 2, S(20), label, DT_CENTER);
}

// Tab positions, shifted left when needed so the current tab is in view.
static void TabLayout(HDC dc, int width, int x[PAGE_COUNT], int w[PAGE_COUNT])
{
    int pos = S(20), shift = 0;
    SelectObject(dc, FontTab);
    for (int p = 0; p < PAGE_COUNT; ++p) {
        SIZE size;
        GetTextExtentPoint32W(dc, PageNames[p], lstrlenW(PageNames[p]), &size);
        x[p] = pos;
        w[p] = size.cx + S(16);
        pos += w[p] + S(4);
    }
    // The current tab in view, and the one after it too when both fit, so
    // that every tab can be reached by tapping along the row.
    int last = Page + 1 < PAGE_COUNT ? Page + 1 : Page;
    if (x[last] + w[last] > width - S(20)) {
        shift = x[last] + w[last] - (width - S(20));
    }
    if (shift > x[Page] - S(20)) {
        shift = x[Page] - S(20);
    }
    for (int p = 0; p < PAGE_COUNT; ++p) {
        x[p] -= shift;
    }
}

// Measures each help topic, and each paragraph of small text, for the
// current width.
static void MeasureText(HDC dc, int inner)
{
    for (int i = 0; i < ItemCount; ++i) {
        Item *item = &Items[i];
        if (item->type == IT_TEXT) {
            RECT r = {0, 0, inner, 0};
            SelectObject(dc, FontBody);
            DrawTextW(dc, item->body, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
            item->height = S(44) + (r.bottom - r.top) + S(14);
        } else if (item->type == IT_INFO && item->body) {
            RECT r = {0, 0, inner, 0};
            SelectObject(dc, FontSmall);
            DrawTextW(dc, item->body, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
            item->height = (r.bottom - r.top) + S(14);
        }
    }
}

static void Paint(HDC dc, int width, int height)
{
    wchar_t text[96];
    Fill(dc, 0, 0, width, height, ColBack);

    // Title row: name and the time.
    int pad = S(20);
    Text(dc, FontTitle, ColText, pad, S(16), width - 2 * pad, S(36), L"Vita Pro", DT_LEFT | DT_VCENTER);
    SYSTEMTIME time;
    GetLocalTime(&time);
    wsprintfW(text, L"%02d:%02d", time.wHour, time.wMinute);
    Text(dc, FontText, ColDim, pad, S(16), width - 2 * pad, S(36), text, DT_RIGHT | DT_VCENTER);

    // Page tabs.
    int tabY = S(60), tabH = S(36);
    int tabX[PAGE_COUNT], tabW[PAGE_COUNT];
    TabLayout(dc, width, tabX, tabW);
    for (int p = 0; p < PAGE_COUNT; ++p) {
        if (p == Page) {
            RoundFill(dc, tabX[p], tabY, tabW[p], tabH, S(18), ColAccent);
        }
        Text(dc, FontTab, p == Page ? RGB(255, 255, 255) : ColDim, tabX[p], tabY, tabW[p], tabH, PageNames[p],
             DT_CENTER | DT_VCENTER);
    }
    // The tab row may run past the edges: fade it into the background there.
    Fill(dc, 0, tabY, S(10), tabH, ColBack);
    Fill(dc, width - S(10), tabY, S(10), tabH, ColBack);
    MeasureText(dc, width - 2 * pad - S(4));

    int listTop = tabY + tabH + S(14);
    int footer = S(40);
    int bottom = height - footer;

    // Graphics options: what the selected row does, under the list.
    const Item *helped = CalStep == 0 && !GfxNaming && Focus < ItemCount && Items[Focus].help ? &Items[Focus] : NULL;
    wchar_t help[720] = L"";
    HelpHeight = 0;
    if (helped) {
        RECT r = {0, 0, width - 2 * pad, 0};
        const GfxOption *option = &GfxOptions[helped->arg];
        lstrcpynW(help, helped->help, 520);
        if (option->needs) {
            lstrcatW(help, L" Needs: ");
            lstrcpynW(help + lstrlenW(help), option->needs, 180);
        }
        SelectObject(dc, FontSmall);
        DrawTextW(dc, help, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        HelpHeight = S(32) + (r.bottom - r.top) + S(10);
    }
    int listBottom = bottom - HelpHeight;

    if (GfxNaming) {
        RECT add, cancel;
        Fill(dc, 0, listTop, width, listBottom - listTop, ColBack);
        Text(dc, FontTitle, ColText, pad, listTop + S(4), width - 2 * pad, S(36), L"Add a game by name", DT_LEFT);
        RoundFill(dc, pad - S(10), listTop + S(48), width - 2 * pad + S(20), S(44), S(14), ColPanel);
        SIZE size = {0, 0};
        SelectObject(dc, FontText);
        GetTextExtentPoint32W(dc, GfxName, lstrlenW(GfxName), &size);
        int inner = width - 2 * pad, caret = size.cx < inner - S(4) ? pad + size.cx + S(2) : pad + inner - S(2);
        // A name longer than the box shows its end, where the typing is.
        Text(dc, FontText, ColText, size.cx < inner - S(4) ? pad : pad + inner - S(4) - size.cx, listTop + S(48),
             size.cx < inner - S(4) ? inner : size.cx, S(44), GfxName, DT_LEFT | DT_VCENTER);
        Fill(dc, 0, listTop + S(48), pad - S(10), S(44), ColBack);
        Fill(dc, caret, listTop + S(58), S(2), S(24), ColAccent);
        RECT r = {pad, listTop + S(98), width - pad, listTop + S(132)};
        SelectObject(dc, FontSmall);
        SetTextColor(dc, GfxNameNote[0] ? ColWarn : ColDim);
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, GfxNameNote[0] ? GfxNameNote : L"The program's file name, such as game.exe. Enter adds it.", -1,
                  &r, DT_WORDBREAK | DT_NOPREFIX);
        GfxButtons(width, GFX_NAME_BUTTONS, &add, &cancel);
        RoundFill(dc, add.left, add.top, add.right - add.left, add.bottom - add.top, S(14), ColAccent);
        Text(dc, FontTab, RGB(255, 255, 255), add.left, add.top, add.right - add.left, add.bottom - add.top, L"Add",
             DT_CENTER | DT_VCENTER);
        RoundFill(dc, cancel.left, cancel.top, cancel.right - cancel.left, cancel.bottom - cancel.top, S(14),
                  ColTrack);
        Text(dc, FontTab, ColText, cancel.left, cancel.top, cancel.right - cancel.left, cancel.bottom - cancel.top,
             L"Cancel", DT_CENTER | DT_VCENTER);
    } else if (CalStep != 0) {
        Fill(dc, 0, listTop, width, listBottom - listTop, ColBack);
        Text(dc, FontTitle, ColText, pad, listTop + S(10), width - 2 * pad, S(36), L"Calibrate sticks", DT_LEFT);
        RECT r = {pad, listTop + S(56), width - pad, listTop + S(130)};
        SelectObject(dc, FontText);
        SetTextColor(dc, ColText);
        DrawTextW(dc, CalMessage, -1, &r, DT_WORDBREAK | DT_NOPREFIX);
        int radius = S(70), cy = listTop + S(240);
        DrawStick(dc, width / 4 + S(10), cy, radius, Pad.state.axes[0], Pad.state.axes[1], L"Left");
        DrawStick(dc, width * 3 / 4 - S(10), cy, radius, Pad.state.axes[2], Pad.state.axes[3], L"Right");
        wsprintfW(text, L"raw  L %u,%u  R %u,%u", Pad.state.raw[0], Pad.state.raw[1], Pad.state.raw[2],
                  Pad.state.raw[3]);
        Text(dc, FontSmall, ColDim, pad, cy + radius + S(36), width - 2 * pad, S(20), text, DT_CENTER);
        if (CalStep == 3) {
            wsprintfW(text, L"range  L %u-%u / %u-%u  R %u-%u / %u-%u", Pad.state.min[0], Pad.state.max[0],
                      Pad.state.min[1], Pad.state.max[1], Pad.state.min[2], Pad.state.max[2], Pad.state.min[3],
                      Pad.state.max[3]);
            Text(dc, FontSmall, ColDim, pad, cy + radius + S(58), width - 2 * pad, S(20), text, DT_CENTER);
        }
    } else {
        // Keep the focused item in view.
        int y = 0, focusTop = 0, focusBottom = 0, total = 0;
        for (int i = 0; i < ItemCount; ++i) {
            if (i == Focus) {
                focusTop = y;
                focusBottom = y + ItemHeight(&Items[i]);
            }
            y += ItemHeight(&Items[i]);
        }
        total = y;
        int view = listBottom - listTop;
        if (!FreeScroll) {
            if (focusTop - S(40) < Scroll) Scroll = focusTop - S(40);
            if (focusBottom + S(10) > Scroll + view) Scroll = focusBottom + S(10) - view;
        }
        if (Scroll > total - view) Scroll = total - view;
        if (Scroll < 0) Scroll = 0;

        HRGN clip = CreateRectRgn(0, listTop, width, listBottom);
        SelectClipRgn(dc, clip);
        y = listTop - Scroll;
        for (int i = 0; i < ItemCount; ++i) {
            Item *item = &Items[i];
            int h = ItemHeight(item);
            if (y + h >= listTop && y <= listBottom) {
                COLORREF labelColour = item->disabled || (item->type == IT_VALUE && item->id == ID_NONE) ? ColDim
                                                                                                         : ColText;
                int inner = width - 2 * pad;
                if (item->type == IT_HEADER) {
                    Text(dc, FontSmall, ColAccent, pad, y + S(14), inner, S(22), item->label, DT_LEFT | DT_BOTTOM);
                } else if (item->type == IT_INFO && item->body) {
                    RECT r = {pad, y + S(7), pad + inner - S(4), y + h};
                    SelectObject(dc, FontSmall);
                    SetTextColor(dc, item->warn ? ColWarn : ColDim);
                    SetBkMode(dc, TRANSPARENT);
                    DrawTextW(dc, item->body, -1, &r, DT_WORDBREAK | DT_NOPREFIX);
                } else if (item->type == IT_INFO) {
                    Text(dc, FontSmall, ColDim, pad, y, inner, h, item->detail, DT_LEFT | DT_VCENTER);
                } else if (item->type == IT_TEXT) {
                    if (i == Focus) {
                        RoundFill(dc, pad - S(10), y + S(2), inner + S(20), h - S(4), S(14), ColPanel);
                    }
                    Text(dc, FontTab, ColText, pad, y + S(10), inner, S(26), item->label, DT_LEFT | DT_VCENTER);
                    RECT r = {pad, y + S(40), pad + inner - S(4), y + h};
                    SelectObject(dc, FontBody);
                    SetTextColor(dc, ColDim);
                    SetBkMode(dc, TRANSPARENT);
                    DrawTextW(dc, item->body, -1, &r, DT_WORDBREAK | DT_NOPREFIX);
                } else {
                    if (i == Focus) {
                        RoundFill(dc, pad - S(10), y + S(2), inner + S(20), h - S(4), S(14), ColFocus);
                    }
                    int labelH = item->detail[0] ? S(32) : h;
                    // A Graphics option's value is on the second line (a
                    // choice) or a switch: the label gets the rest.
                    int labelW = item->wide && item->type == IT_TOGGLE ? inner - S(56) : inner;
                    int detailW = inner;
                    if (item->wide && item->type == IT_CHOICE) {
                        SIZE size = {0, 0};
                        wsprintfW(text, item->step ? L"\x2212  %s  +" : L"\x2039  %s  \x203a",
                                  item->choice[item->value]);
                        SelectObject(dc, FontText);
                        GetTextExtentPoint32W(dc, text, lstrlenW(text), &size);
                        detailW = inner - size.cx - S(10);
                    }
                    // A value row: the label gets what the value and its
                    // action word leave.
                    int actionW = 0;
                    if (item->type == IT_VALUE) {
                        SIZE value = {0, 0}, action = {0, 0};
                        SelectObject(dc, FontText);
                        GetTextExtentPoint32W(dc, item->choice[0], lstrlenW(item->choice[0]), &value);
                        if (item->action) {
                            GetTextExtentPoint32W(dc, item->action, lstrlenW(item->action), &action);
                            actionW = action.cx + S(16);
                        }
                        labelW = inner - actionW - value.cx - S(12);
                    }
                    Text(dc, FontText, labelColour, pad, y + (item->detail[0] ? S(8) : 0), labelW, labelH,
                         item->label, DT_LEFT | DT_VCENTER);
                    if (item->detail[0] && detailW > 0) {
                        Text(dc, FontSmall, item->warn || item->armedUntil > GetTickCount64() ? ColWarn : ColDim,
                             pad, y + S(36), detailW, S(20), item->detail, DT_LEFT | DT_VCENTER);
                    }
                    int vx = pad + inner / 2, vw = inner / 2;
                    int vy = y + (item->detail[0] ? S(8) : 0);
                    switch (item->type) {
                    case IT_TOGGLE: {
                        int tw = S(46), th = S(26), tx = pad + inner - tw, ty = vy + (labelH - th) / 2;
                        RoundFill(dc, tx, ty, tw, th, th, item->value && !item->disabled ? ColAccent : ColTrack);
                        int knob = th - S(6);
                        RoundFill(dc, item->value ? tx + tw - knob - S(3) : tx + S(3), ty + S(3), knob, knob, knob,
                                  RGB(255, 255, 255));
                        break;
                    }
                    case IT_SLIDER: {
                        int bw = vw - S(56), bx = vx, by = vy + labelH / 2 - S(3);
                        RoundFill(dc, bx, by, bw, S(6), S(6), ColTrack);
                        int fill = item->max > item->min ? MulDiv(item->value - item->min, bw, item->max - item->min) : 0;
                        if (!item->disabled) {
                            RoundFill(dc, bx, by, fill > S(6) ? fill : S(6), S(6), S(6), ColAccent);
                            RoundFill(dc, bx + fill - S(8), by - S(5), S(16), S(16), S(16), RGB(255, 255, 255));
                        }
                        wsprintfW(text, L"%d%%", item->value);
                        Text(dc, FontText, labelColour, vx, vy, vw, labelH, item->disabled ? L"-" : text,
                             DT_RIGHT | DT_VCENTER);
                        break;
                    }
                    case IT_CHOICE:
                        wsprintfW(text, item->wide && item->step ? L"\x2212  %s  +" : L"\x2039  %s  \x203a",
                                  item->count ? item->choice[item->value] : L"-");
                        if (item->wide) {
                            Text(dc, FontText, item->disabled || item->dimValue ? ColDim : ColAccent, pad, y + S(33),
                                 inner, S(26), text, DT_RIGHT | DT_VCENTER);
                            break;
                        }
                        Text(dc, FontText, item->disabled ? ColDim : ColAccent, vx - S(40), vy, vw + S(40), labelH,
                             text, DT_RIGHT | DT_VCENTER);
                        break;
                    case IT_ACTION:
                        Text(dc, FontText, ColDim, vx, vy, vw, labelH, L"\x203a", DT_RIGHT | DT_VCENTER);
                        break;
                    case IT_VALUE:
                        if (item->action) {
                            Text(dc, FontText, ColAccent, pad + inner - actionW + S(16), vy, actionW - S(16), labelH,
                                 item->action, DT_RIGHT | DT_VCENTER);
                        }
                        Text(dc, FontText, ColText, pad, vy, inner - actionW, labelH, item->choice[0],
                             DT_RIGHT | DT_VCENTER);
                        break;
                    default:
                        break;
                    }
                }
            }
            y += h;
        }
        SelectClipRgn(dc, NULL);
        DeleteObject(clip);
        if (total > view && view > S(40)) {
            // More than fits: a thin bar at the right edge shows where the
            // list is. Drag the list, or move with the D-pad, to scroll.
            int bar = view * view / total;
            if (bar < S(24)) bar = S(24);
            RoundFill(dc, width - S(6), listTop + MulDiv(view - bar, Scroll, total - view), S(3), bar, S(3),
                      ColTrack);
        }
    }

    if (Revert.active) {
        ULONGLONG now = GetTickCount64();
        int left = Revert.until > now ? (int)((Revert.until - now + 999) / 1000) : 0;
        int boxH = S(96), boxY = listBottom - boxH - S(12);
        RoundFill(dc, pad - S(10), boxY, width - 2 * pad + S(20), boxH, S(16), ColFocus);
        Text(dc, FontTab, ColText, pad, boxY + S(14), width - 2 * pad, S(26), L"Keep these display settings?",
             DT_LEFT | DT_VCENTER);
        wsprintfW(text, L"Undoing them in %d s. A or tap keeps them, B undoes them now.", left);
        Text(dc, FontSmall, ColWarn, pad, boxY + S(50), width - 2 * pad, S(22), text, DT_LEFT | DT_VCENTER);
    }

    if (helped) {
        const GfxOption *option = &GfxOptions[helped->arg];
        wchar_t drivers[40], line[160];
        Fill(dc, 0, listBottom, width, HelpHeight, ColPanel);
        Fill(dc, 0, listBottom, width, 1, ColTrack);
        GfxDriversText(option->drivers, drivers);
        wsprintfW(line, L"%s  \x00b7  %s  \x00b7  %s", option->name, drivers,
                  option->experimental ? L"Experimental" : L"Safe");
        Text(dc, FontSmall, option->experimental ? ColWarn : ColAccent, pad, listBottom + S(8), width - 2 * pad,
             S(20), line, DT_LEFT | DT_VCENTER);
        RECT r = {pad, listBottom + S(30), width - pad, bottom};
        SelectObject(dc, FontSmall);
        SetTextColor(dc, ColText);
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, help, -1, &r, DT_WORDBREAK | DT_NOPREFIX);
    }

    if (GfxConfirm) {
        RECT yes, no;
        int boxY = GfxConfirmTop(height);
        wchar_t title[GFX_EXE_MAX + 16];
        wsprintfW(title, GfxConfirm == ID_CPU_HIGH ? L"Allow higher CPU speeds?"
                         : GfxConfirm == ID_GPU_MHZ ? L"Run the GPU faster?"
                         : GfxConfirm == ID_HEADPHONE_BOOST ? L"Allow full headphone level?"
                         : GfxConfirm == ID_SHARE_NEWPASS ? L"Make a new password?"
                         : GfxConfirm == ID_GFX_RESET_ALL ? L"Reset all graphics settings?"
                         : GfxConfirm == ID_GFX_FORGET ? L"Forget %s?" : L"Reset %s?", GfxScope);
        RoundFill(dc, pad - S(10), boxY, width - 2 * pad + S(20), GFX_CONFIRM_HEIGHT, S(16), ColFocus);
        Text(dc, FontTab, ColText, pad, boxY + S(12), width - 2 * pad, S(26), title, DT_LEFT | DT_VCENTER);
        RECT r = {pad, boxY + S(44), width - pad, boxY + S(96)};
        SelectObject(dc, FontSmall);
        SetTextColor(dc, ColWarn);
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, GfxConfirm == ID_CPU_HIGH
                      ? L"The CPU may then run at 2208 / 2016 MHz. The Vita runs hotter and the battery "
                        L"drains faster."
                      : GfxConfirm == ID_HEADPHONE_BOOST
                      ? L"Headphones can then be very loud. Turn the volume down before you put them on."
                      : GfxConfirm == ID_GPU_MHZ
                      ? L"800 and 900 MHz raise the GPU's voltage. The Vita runs hotter and the battery drains "
                        L"faster."
                      : GfxConfirm == ID_SHARE_NEWPASS
                      ? L"The old one stops working. A PC that saved it asks for the new one the next time it "
                        L"connects."
                      : GfxConfirm == ID_GFX_RESET_ALL
                      ? L"The All games settings and every game's own settings are removed. The list of games "
                        L"is kept."
                      : GfxConfirm == ID_GFX_FORGET
                      ? L"Its own settings are removed and it leaves the list of games until it is run again."
                      : L"Its own settings are removed. It follows the All games settings the next time it starts.",
                  -1, &r, DT_WORDBREAK | DT_NOPREFIX);
        GfxButtons(width, boxY + S(104), &yes, &no);
        RoundFill(dc, yes.left, yes.top, yes.right - yes.left, yes.bottom - yes.top, S(14), ColAccent);
        Text(dc, FontTab, RGB(255, 255, 255), yes.left, yes.top, yes.right - yes.left, yes.bottom - yes.top,
             GfxConfirm == ID_CPU_HIGH || GfxConfirm == ID_GPU_MHZ || GfxConfirm == ID_HEADPHONE_BOOST ? L"Allow" : GfxConfirm == ID_SHARE_NEWPASS ? L"Make new"
             : GfxConfirm == ID_GFX_FORGET ? L"Forget" : L"Reset",
             DT_CENTER | DT_VCENTER);
        RoundFill(dc, no.left, no.top, no.right - no.left, no.bottom - no.top, S(14), ColTrack);
        Text(dc, FontTab, ColText, no.left, no.top, no.right - no.left, no.bottom - no.top, L"Cancel",
             DT_CENTER | DT_VCENTER);
    }

    // Footer: the buttons.
    Fill(dc, 0, bottom, width, footer, ColPanel);
    Text(dc, FontSmall, ColDim, pad, bottom, width - 2 * pad, footer,
         Revert.active ? L"A keep     B undo" : CalStep ? L"A next     B cancel"
         : GfxConfirm ? L"A yes     B cancel"
         : GfxNaming ? L"Start or Enter adds it     Select, then B cancels"
         : Page == PAGE_GRAPHICS && GfxView == 1 ? L"A choose    B back    L1 R1 page"
         : Page == PAGE_GRAPHICS ? L"A change    B close    Tap a name for its help"
         : Page == PAGE_HELP ? L"D-pad scroll    B close    L1 R1 page"
         : L"A select    B close    D-pad change    L1 R1 page",
         DT_CENTER | DT_VCENTER);
}

static void MakeFonts(void)
{
    HFONT *fonts[] = {&FontTitle, &FontText, &FontSmall, &FontTab, &FontBody};
    for (int i = 0; i < 5; ++i) {
        if (*fonts[i]) DeleteObject(*fonts[i]);
    }
    const wchar_t *face = L"Segoe UI";
    FontTitle = CreateFontW(-S(24), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
    FontText = CreateFontW(-S(17), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
    FontSmall = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
    FontTab = CreateFontW(-S(15), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
    FontBody = CreateFontW(-S(15), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
}

// ---- Input ------------------------------------------------------------------

static void MoveFocus(int direction)
{
    int i = Focus;
    for (int n = 0; n < ItemCount; ++n) {
        i += direction;
        if (i < 0 || i >= ItemCount) {
            return; // stop at the ends
        }
        if (Selectable(&Items[i])) {
            Focus = i;
            return;
        }
    }
}

static void SwitchPage(int direction)
{
    GfxLeave();
    FreeScroll = FALSE;
    Page = (Page + direction + PAGE_COUNT) % PAGE_COUNT;
    Focus = 0;
    Scroll = 0;
    BuildPage();
}

// One navigation step from a button or key.
typedef enum { NAV_UP, NAV_DOWN, NAV_LEFT, NAV_RIGHT, NAV_ACCEPT, NAV_BACK, NAV_PREV, NAV_NEXT } Nav;

static void Navigate(Nav nav)
{
    FreeScroll = FALSE;
    if (Revert.active) {
        if (nav == NAV_ACCEPT) {
            RevertKeep();
        } else if (nav == NAV_BACK) {
            RevertNow();
        }
        InvalidateRect(Window, NULL, FALSE);
        return;
    }
    if (CalStep != 0) {
        if (nav == NAV_ACCEPT || nav == NAV_BACK) {
            CalibrationButton(nav == NAV_ACCEPT);
        }
        InvalidateRect(Window, NULL, FALSE);
        return;
    }
    if (GfxConfirm) {
        if (nav == NAV_ACCEPT) {
            GfxConfirmDo();
        } else if (nav == NAV_BACK) {
            GfxConfirm = 0;
        }
        InvalidateRect(Window, NULL, FALSE);
        return;
    }
    if (GfxNaming) {
        // Only when the keyboard has been hidden: otherwise the pad is its.
        if (nav == NAV_ACCEPT || nav == NAV_BACK) {
            GfxNameEnd(nav == NAV_ACCEPT);
        }
        InvalidateRect(Window, NULL, FALSE);
        return;
    }
    Item *item = Focus < ItemCount ? &Items[Focus] : NULL;
    switch (nav) {
    case NAV_UP: MoveFocus(-1); break;
    case NAV_DOWN: MoveFocus(1); break;
    case NAV_LEFT: if (item) Change(item, -1); break;
    case NAV_RIGHT: if (item) Change(item, 1); break;
    case NAV_ACCEPT: if (item) Change(item, 1); break;
    case NAV_BACK:
        if (Page == PAGE_GRAPHICS && GfxView == 1) {
            // From the list of games back to the options.
            GfxSetScope(GfxScope);
            break;
        }
        ShowPanel(FALSE);
        return;
    case NAV_PREV: SwitchPage(-1); break;
    case NAV_NEXT: SwitchPage(1); break;
    }
    InvalidateRect(Window, NULL, FALSE);
}

// Gamepad state to navigation, with key repeat on the directions.
static void PanelPadTick(uint32_t controls, const int16_t axes[4])
{
    static uint32_t previous;
    static ULONGLONG repeatAt;
    ULONGLONG now = GetTickCount64();
    const int16_t threshold = 20000;

    uint32_t held = controls;
    if (axes[1] < -threshold) held |= VITAPAD_BTN_UP;
    if (axes[1] > threshold) held |= VITAPAD_BTN_DOWN;
    if (axes[0] < -threshold) held |= VITAPAD_BTN_LEFT;
    if (axes[0] > threshold) held |= VITAPAD_BTN_RIGHT;
    uint32_t pressed = held & ~previous;
    previous = held;

    static const struct { uint32_t button; Nav nav; } map[] = {
        {VITAPAD_BTN_UP, NAV_UP}, {VITAPAD_BTN_DOWN, NAV_DOWN}, {VITAPAD_BTN_LEFT, NAV_LEFT},
        {VITAPAD_BTN_RIGHT, NAV_RIGHT}, {VITAPAD_BTN_A, NAV_ACCEPT}, {VITAPAD_BTN_B, NAV_BACK},
        {VITAPAD_BTN_L1, NAV_PREV}, {VITAPAD_BTN_R1, NAV_NEXT},
    };
    const uint32_t directions = VITAPAD_BTN_UP | VITAPAD_BTN_DOWN | VITAPAD_BTN_LEFT | VITAPAD_BTN_RIGHT;
    // With swap on, the driver's state is still physical: A is the case's A.
    for (int i = 0; i < (int)ARRAYSIZE(map); ++i) {
        if (pressed & map[i].button) {
            Navigate(map[i].nav);
            repeatAt = now + 400;
        }
    }
    if ((held & directions) && !(pressed & directions) && now >= repeatAt) {
        for (int i = 0; i < 4; ++i) {
            if (held & map[i].button) {
                Navigate(map[i].nav);
            }
        }
        repeatAt = now + 90;
    }
}

// ---- Mouse mode -------------------------------------------------------------

static void MouseTick(uint32_t controls, const int16_t axes[4])
{
    static uint32_t previous;
    static int carryX, carryY, carryWheel;
    INPUT input[4] = {0};
    int n = 0;

    // Cursor speed grows with the square of the deflection: fine control
    // near the centre, about 1400 px/s at full tilt.
    int x = axes[0], y = axes[1];
    carryX += (int)((long long)x * (x < 0 ? -x : x) * 1400 / ((long long)32767 * 32767));
    carryY += (int)((long long)y * (y < 0 ? -y : y) * 1400 / ((long long)32767 * 32767));
    int dx = carryX / 100, dy = carryY / 100;
    carryX -= dx * 100;
    carryY -= dy * 100;
    if (dx || dy) {
        input[n].type = INPUT_MOUSE;
        input[n].mi.dx = dx;
        input[n].mi.dy = dy;
        input[n].mi.dwFlags = MOUSEEVENTF_MOVE;
        ++n;
    }
    carryWheel += -axes[3] / 256;
    if (carryWheel / 120) {
        input[n].type = INPUT_MOUSE;
        input[n].mi.mouseData = (DWORD)(carryWheel / 120 * 120);
        input[n].mi.dwFlags = MOUSEEVENTF_WHEEL;
        carryWheel %= 120;
        ++n;
    }
    uint32_t changed = controls ^ previous;
    if (changed & (VITAPAD_BTN_A | VITAPAD_BTN_R2)) {
        input[n].type = INPUT_MOUSE;
        input[n].mi.dwFlags = (controls & (VITAPAD_BTN_A | VITAPAD_BTN_R2)) ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        ++n;
    }
    if (changed & (VITAPAD_BTN_B | VITAPAD_BTN_L2)) {
        input[n].type = INPUT_MOUSE;
        input[n].mi.dwFlags = (controls & (VITAPAD_BTN_B | VITAPAD_BTN_L2)) ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
        ++n;
    }
    if (n) {
        SendInput(n, input, sizeof(INPUT));
    }
    // D-pad as arrow keys, Start as Enter, Select as Escape.
    static const struct { uint32_t button; WORD key; } keys[] = {
        {VITAPAD_BTN_UP, VK_UP}, {VITAPAD_BTN_DOWN, VK_DOWN}, {VITAPAD_BTN_LEFT, VK_LEFT},
        {VITAPAD_BTN_RIGHT, VK_RIGHT}, {VITAPAD_BTN_START, VK_RETURN}, {VITAPAD_BTN_SELECT, VK_ESCAPE},
    };
    for (int i = 0; i < (int)ARRAYSIZE(keys); ++i) {
        if (changed & keys[i].button) {
            INPUT key = {0};
            key.type = INPUT_KEYBOARD;
            key.ki.wVk = keys[i].key;
            key.ki.dwFlags = (controls & keys[i].button) ? 0 : KEYEVENTF_KEYUP;
            SendInput(1, &key, sizeof(key));
        }
    }
    if ((controls & ~previous) & VITAPAD_BTN_X) {
        ShowTouchKeyboard();
    }
    previous = controls;
}


static void UpdateTimer(void)
{
    if (Visible || MouseMode || KeyboardVisible()) {
        SetTimer(Window, TIMER_PAD, MouseMode && !Visible && !KeyboardVisible() ? 10 : 16, NULL);
    } else {
        KillTimer(Window, TIMER_PAD);
    }
}

// keyboard.c shows or hides the keyboard: the pad goes to it and away from
// games while it is up.
void KeyboardChanged(void)
{
    PushFlags(0, 0);
    UpdateTimer();
    if (GfxNaming) {
        PadHandover = TRUE;        // the pad goes to the keyboard, or back to the panel
    }
}

static void SetMouseMode(BOOL on)
{
    MouseMode = on;
    PushFlags(0, 0);
    UpdateTimer();
}

static void PadTick(void)
{
    uint32_t controls = 0;
    int16_t axes[4] = {0};
    if (ReadPad(&Pad)) {
        controls = Pad.state.controls;
        for (int i = 0; i < 4; ++i) {
            axes[i] = Pad.state.axes[i];
        }
        // The state has the physical sticks (after deadzone), not the
        // released pad games get while suppressed.
    } else {
        PadReadXInput(&controls, axes);
    }
    if (PadHandover) {
        if (controls != 0) {
            return;
        }
        PadHandover = FALSE;
    }
    if (Visible && !(GfxNaming && KeyboardVisible())) {
        PanelPadTick(controls, axes);
        CalibrationTick();
        if (CalStep) {
            InvalidateRect(Window, NULL, FALSE);
        }
    } else if (KeyboardVisible()) {
        KeyboardPadTick(controls, axes);
    } else if (MouseMode) {
        MouseTick(controls, axes);
    }
}

// ---- Window -----------------------------------------------------------------

static void Place(void)
{
    POINT point = {0, 0};
    HWND foreground = GetForegroundWindow();
    HMONITOR monitor = foreground ? MonitorFromWindow(foreground, MONITOR_DEFAULTTOPRIMARY)
                                  : MonitorFromPoint(point, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info = {.cbSize = sizeof(info)};
    GetMonitorInfoW(monitor, &info);
    UINT dpiX = 96, dpiY = 96;
    GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
    if ((int)dpiX != Dpi) {
        Dpi = dpiX;
        MakeFonts();
    }
    RECT m = info.rcMonitor;
    int width = S(440);
    if (width > (m.right - m.left) * 6 / 10) width = (m.right - m.left) * 6 / 10;
    SetWindowPos(Window, HWND_TOPMOST, m.right - width, m.top, width, m.bottom - m.top,
                 SWP_NOACTIVATE);
}

static void ShowPanel(BOOL show)
{
    if (show == Visible) {
        return;
    }
    Visible = show;
    if (show) {
        CalStep = 0;
        Place();
        BuildPage();
        ShowWindow(Window, SW_SHOWNOACTIVATE);
        SetTimer(Window, TIMER_REFRESH, 1000, NULL);
    } else {
        if (CalStep == 3) {
            PadCalibrate(VITAPAD_CAL_RANGE_CANCEL);
        }
        CalStep = 0;
        GfxLeave();
        // Closed before keeping a display change: undo it (the panel may
        // have been closed because the screen went blank).
        RevertNow();
        ShowWindow(Window, SW_HIDE);
        KillTimer(Window, TIMER_REFRESH);
    }
    PushFlags(0, 0);
    UpdateTimer();
    InvalidateRect(Window, NULL, FALSE);
}

static int HitItem(int py, int height)
{
    int listTop = S(60) + S(36) + S(14);
    int y = listTop - Scroll;
    if (py < listTop || py > height - S(40) - HelpHeight) {
        return -1;
    }
    for (int i = 0; i < ItemCount; ++i) {
        int h = ItemHeight(&Items[i]);
        if (py >= y && py < y + h) {
            return i;
        }
        y += h;
    }
    return -1;
}

static void Click(int px, int py)
{
    RECT client;
    GetClientRect(Window, &client);
    int width = client.right;
    LastTouch = GetTickCount64();
    if (Revert.active) {
        // If the change can be seen to tap, it works.
        RevertKeep();
        InvalidateRect(Window, NULL, FALSE);
        return;
    }
    if (CalStep) {
        CalibrationButton(TRUE);
        InvalidateRect(Window, NULL, FALSE);
        return;
    }
    if (GfxConfirm || GfxNaming) {
        // Only the two buttons: a stray tap neither resets nor cancels.
        RECT first, second;
        POINT point = {px, py};
        GfxButtons(width, GfxConfirm ? GfxConfirmTop(client.bottom) + S(104) : GFX_NAME_BUTTONS, &first, &second);
        if (PtInRect(&first, point) || PtInRect(&second, point)) {
            if (GfxConfirm && PtInRect(&first, point)) {
                GfxConfirmDo();
            } else if (GfxConfirm) {
                GfxConfirm = 0;
            } else {
                GfxNameEnd(PtInRect(&first, point));
            }
        }
        InvalidateRect(Window, NULL, FALSE);
        return;
    }
    // Tabs.
    if (py >= S(60) && py < S(96)) {
        HDC dc = GetDC(Window);
        int tabX[PAGE_COUNT], tabW[PAGE_COUNT];
        TabLayout(dc, width, tabX, tabW);
        for (int p = 0; p < PAGE_COUNT; ++p) {
            if (px >= tabX[p] && px < tabX[p] + tabW[p]) {
                GfxLeave();
                FreeScroll = FALSE;
                Page = p;
                Focus = 0;
                Scroll = 0;
                BuildPage();
                break;
            }
        }
        ReleaseDC(Window, dc);
        InvalidateRect(Window, NULL, FALSE);
        return;
    }
    int i = HitItem(py, client.bottom);
    if (i < 0 || !Selectable(&Items[i])) {
        return;
    }
    Focus = i;
    FreeScroll = FALSE;
    Item *item = &Items[i];
    int pad = S(20), inner = width - 2 * pad;
    if (item->help && px < pad + inner / 2) {
        // A Graphics option's name: only select it, to read what it does.
        // Its value, on the right, changes it.
    } else if (item->type == IT_SLIDER) {
        int bx = pad + inner / 2, bw = inner / 2 - S(56);
        if (px >= bx - S(10) && px <= bx + bw + S(10)) {
            int value = item->min + MulDiv(px - bx, item->max - item->min, bw);
            value = value < item->min ? item->min : value > item->max ? item->max : value;
            value = value / item->step * item->step;
            if (value < item->min) value = item->min;
            item->value = value;
            Apply(item);
        }
    } else if (item->type == IT_CHOICE) {
        // Left half of the value steps back, right half forward.
        Change(item, px < pad + inner * 3 / 4 ? -1 : 1);
    } else {
        Change(item, 1);
    }
    InvalidateRect(Window, NULL, FALSE);
}

// A press by touch or the mouse. Lifting without having moved is a tap (or
// click) where the press began; moving up or down drags the list, as on the
// Help tab and the Graphics tab, which are longer than the screen.
static struct {
    BOOL down, dragging;
    UINT32 pointer;            // the touch pointer; 0 for the mouse
    int x, y, lastY;
} Press;

static void PressDown(int x, int y)
{
    Press.down = TRUE;
    Press.dragging = FALSE;
    Press.x = x;
    Press.y = Press.lastY = y;
}

static void PressMove(int y)
{
    RECT client;
    if (!Press.down) {
        return;
    }
    GetClientRect(Window, &client);
    if (!Press.dragging) {
        int moved = y - Press.y;
        // Only the list, and not under a prompt that waits for an answer.
        if ((moved < 0 ? -moved : moved) < S(12) || Revert.active || CalStep || GfxConfirm || GfxNaming ||
            HitItem(Press.y, client.bottom) < 0) {
            return;
        }
        Press.dragging = TRUE;
        Press.lastY = Press.y;
    }
    Scroll -= y - Press.lastY;
    if (Scroll < 0) Scroll = 0;        // the far end is clamped when painting
    Press.lastY = y;
    FreeScroll = TRUE;
    LastTouch = GetTickCount64();
    InvalidateRect(Window, NULL, FALSE);
}

static void PressUp(void)
{
    if (Press.down && !Press.dragging) {
        Click(Press.x, Press.y);
    }
    Press.down = FALSE;
}

static void AddTray(void)
{
    ZeroMemory(&Tray, sizeof(Tray));
    Tray.cbSize = sizeof(Tray);
    Tray.hWnd = Window;
    Tray.uID = 1;
    Tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    Tray.uCallbackMessage = WM_APP + 2;
    Tray.hIcon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), LR_SHARED);
    lstrcpyW(Tray.szTip, L"Vita Pro controls (HOME)");
    Shell_NotifyIconW(NIM_ADD, &Tray);
}

static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == ToggleMessage && ToggleMessage != 0) {
        ShowPanel(!Visible);
        return 0;
    }
    if (message == KeyboardMessage && KeyboardMessage != 0) {
        ShowPanel(FALSE);
        KeyboardToggle();
        return 0;
    }
    if (message == TaskbarCreated && TaskbarCreated != 0) {
        AddTray();
        return 0;
    }
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        RECT client;
        HDC dc = BeginPaint(hwnd, &ps);
        GetClientRect(hwnd, &client);
        HDC memory = CreateCompatibleDC(dc);
        HBITMAP bitmap = CreateCompatibleBitmap(dc, client.right, client.bottom);
        HGDIOBJ old = SelectObject(memory, bitmap);
        Paint(memory, client.right, client.bottom);
        BitBlt(dc, 0, 0, client.right, client.bottom, memory, 0, 0, SRCCOPY);
        SelectObject(memory, old);
        DeleteObject(bitmap);
        DeleteDC(memory);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEACTIVATE:
        // Touch and clicks work without taking focus from the game.
        return MA_NOACTIVATE;
    case WM_POINTERDOWN:
    case WM_POINTERUPDATE:
    case WM_POINTERUP: {
        // Touch, handled here as the keyboard does, so that a finger can
        // drag the list. Nothing is passed on, so no mouse message follows.
        POINT point = {(short)LOWORD(lParam), (short)HIWORD(lParam)};
        UINT32 id = GET_POINTERID_WPARAM(wParam);
        ScreenToClient(hwnd, &point);
        if (message == WM_POINTERDOWN && !Press.down) {
            Press.pointer = id;
            PressDown(point.x, point.y);
        } else if (Press.down && Press.pointer == id) {
            if (message == WM_POINTERUP) {
                PressUp();
            } else {
                PressMove(point.y);
            }
        }
        return 0;
    }
    case WM_POINTERCAPTURECHANGED:
    case WM_CAPTURECHANGED:
        Press.down = FALSE;
        return 0;
    case WM_LBUTTONDOWN:
        SetCapture(hwnd);
        Press.pointer = 0;
        PressDown((short)LOWORD(lParam), (short)HIWORD(lParam));
        return 0;
    case WM_MOUSEMOVE:
        if (wParam & MK_LBUTTON) {
            PressMove((short)HIWORD(lParam));
        }
        return 0;
    case WM_LBUTTONUP:
        PressUp();
        ReleaseCapture();
        return 0;
    case WM_MOUSEWHEEL:
        FreeScroll = FALSE;
        Scroll -= GET_WHEEL_DELTA_WPARAM(wParam) * S(50) / WHEEL_DELTA;
        MoveFocus(GET_WHEEL_DELTA_WPARAM(wParam) > 0 ? -1 : 1);
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_KEYDOWN:
        if (GfxNaming && wParam != VK_RETURN && wParam != VK_ESCAPE) {
            return 0;              // typing a name: the characters come as WM_CHAR
        }
        switch (wParam) {
        case VK_UP: Navigate(NAV_UP); break;
        case VK_DOWN: Navigate(NAV_DOWN); break;
        case VK_LEFT: Navigate(NAV_LEFT); break;
        case VK_RIGHT: Navigate(NAV_RIGHT); break;
        case VK_RETURN: case VK_SPACE: Navigate(NAV_ACCEPT); break;
        case VK_ESCAPE: Navigate(NAV_BACK); break;
        case VK_PRIOR: Navigate(NAV_PREV); break;
        case VK_NEXT: case VK_TAB: Navigate(NAV_NEXT); break;
        }
        return 0;
    case WM_APP_GFX_NAME:
        GfxNameEnd(wParam != 0);
        return 0;
    case WM_APP_SHARE:
        ShareDone((ShareWork *)lParam);
        return 0;
    case WM_DEVICECHANGE:
        // A card or a USB drive came or went: the folder choices change, and
        // a share on a card that was taken out is removed.
        if ((wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE) && lParam != 0 &&
            ((const DEV_BROADCAST_HDR *)lParam)->dbch_devicetype == DBT_DEVTYP_VOLUME) {
            ShareStart(SHARE_JOB_QUERY, NULL);
        }
        return TRUE;
    case WM_CHAR:
        // A real keyboard, when the panel has the focus.
        if (GfxNaming && wParam != L'\r' && wParam != 0x1b) {
            GfxNameChar((wchar_t)wParam);
        }
        return 0;
    case WM_APP_KEYBOARD_FOCUS:
        KeyboardFocusChanged();
        return 0;
    case WM_APP_KEYBOARD_TOUCH:
        KeyboardFocusTouch((int)(INT_PTR)wParam, (int)(INT_PTR)lParam);
        return 0;
    case WM_TIMER:
        if (wParam == TIMER_KEYBOARD_FOCUS) {
            KeyboardFocusTimer();
        } else if (wParam == TIMER_PAD) {
            PadTick();
        } else if (wParam == TIMER_REFRESH && Visible) {
            RefreshLive();
            InvalidateRect(hwnd, NULL, FALSE);
        } else if (wParam == TIMER_HOME) {
            KillTimer(hwnd, TIMER_HOME);
            if (HomePending) {
                HomePending = FALSE;
                ShowPanel(!Visible);
            }
        } else if (wParam == TIMER_REVERT) {
            if (GetTickCount64() >= Revert.until) {
                RevertNow();
            }
            InvalidateRect(hwnd, NULL, FALSE);
        } else if (wParam == TIMER_SHARE_FOLDER) {
            ShareFolderTimer();
        }
        return 0;
    case WM_APP_HOME:
        // The HOME button: once for the panel, twice quickly for the
        // on-screen keyboard (the user, December 1, 2026). The panel waits
        // HOME_DOUBLE_MS to see whether a second press follows.
        if (HomePending) {
            HomePending = FALSE;
            KillTimer(hwnd, TIMER_HOME);
            ShowPanel(FALSE);
            KeyboardToggle();
        } else {
            HomePending = TRUE;
            SetTimer(hwnd, TIMER_HOME, HOME_DOUBLE_MS, NULL);
        }
        return 0;
    case WM_APP_PADEVENT:
        switch (wParam) {
        case VITAPAD_EVENT_PANEL:
            ShowPanel(!Visible);
            break;
        case VITAPAD_EVENT_KEYBOARD:
            KeyboardToggle();
            break;
        case VITAPAD_EVENT_MOUSE:
            SetMouseMode(!MouseMode);
            if (Visible) {
                BuildPage();
                InvalidateRect(hwnd, NULL, FALSE);
            }
            break;
        case VITAPAD_EVENT_DESKTOP:
            ShowDesktop();
            break;
        case VITAPAD_EVENT_MODE:
            if (Visible) {
                BuildPage();
                InvalidateRect(hwnd, NULL, FALSE);
            }
            break;
        }
        return 0;
    case WM_APP + 2: // tray
        if (LOWORD(lParam) == WM_LBUTTONUP || LOWORD(lParam) == NIN_SELECT) {
            ShowPanel(!Visible);
        } else if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
            HMENU menu = CreatePopupMenu();
            POINT point;
            AppendMenuW(menu, MF_STRING, 1, L"Open the panel");
            AppendMenuW(menu, MF_STRING, 2, L"Quit VitaControl");
            GetCursorPos(&point);
            SetForegroundWindow(hwnd);
            int command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y, 0, hwnd, NULL);
            DestroyMenu(menu);
            if (command == 1) ShowPanel(TRUE);
            if (command == 2) DestroyWindow(hwnd);
        }
        return 0;
    case WM_DPICHANGED:
        Dpi = HIWORD(wParam);
        MakeFonts();
        Place();
        return 0;
    case WM_DISPLAYCHANGE:
        if (Visible) {
            Place();
            ZeroMemory(Pending, sizeof(Pending));
            if (Page == PAGE_DISPLAY) BuildPage();
        }
        return 0;
    case WM_DESTROY:
        Visible = FALSE;
        MouseMode = FALSE;
        PushFlags(0, 0);
        Shell_NotifyIconW(NIM_DELETE, &Tray);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// ---- HOME key ---------------------------------------------------------------
// The SARADC driver reports HOME as Consumer "AC Home", which Windows turns
// into VK_BROWSER_HOME and opens the browser. Swallow it and open the panel.

static HHOOK KeyboardHook;
static DWORD HookThreadId;

static LRESULT CALLBACK KeyboardProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION) {
        const KBDLLHOOKSTRUCT *key = (const KBDLLHOOKSTRUCT *)lParam;
        if (key->vkCode == VK_BROWSER_HOME) {
            // One message a press (not its auto-repeat): the window tells a
            // single press, the panel, from a double one, the keyboard.
            static BOOL held;
            if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
                if (!held) {
                    PostMessageW(Window, WM_APP_HOME, 0, 0);
                }
                held = TRUE;
            } else {
                held = FALSE;
            }
            return 1;
        }
    }
    return CallNextHookEx(KeyboardHook, code, wParam, lParam);
}

// The hook runs on its own thread: Windows drops a low-level hook whose
// thread does not answer in time, and the window's thread can be busy for
// a moment (display or CPU changes).
static DWORD WINAPI HookThread(void *param)
{
    MSG msg;
    KeyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardProc, (HINSTANCE)param, 0);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    }
    if (KeyboardHook) {
        UnhookWindowsHookEx(KeyboardHook);
    }
    return 0;
}

// ---- Start ------------------------------------------------------------------

static BOOL IsElevated(void)
{
    HANDLE token;
    TOKEN_ELEVATION elevation = {0};
    DWORD size;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
        CloseHandle(token);
    }
    return elevation.TokenIsElevated != 0;
}

static BOOL HasArg(const wchar_t *line, const wchar_t *arg)
{
    int length = lstrlenW(arg);
    for (const wchar_t *p = line; *p; ++p) {
        if (CompareStringOrdinal(p, length, arg, length, TRUE) == CSTR_EQUAL &&
            (p[length] == 0 || p[length] == L' ')) {
            return TRUE;
        }
    }
    return FALSE;
}

// The running copy's window, waiting up to Wait ms for it.
static HWND FindRunning(DWORD wait)
{
    ULONGLONG until = GetTickCount64() + wait;
    HWND hwnd;
    while ((hwnd = FindWindowW(VC_CLASS, NULL)) == NULL && GetTickCount64() < until) {
        Sleep(100);
    }
    return hwnd;
}

// --render: sample data for the Graphics page, written to a scratch key with
// the store's own functions (the Seen entries, which only the drivers write,
// directly).
static void RenderSeen(const wchar_t *exe, const wchar_t *api, DWORD bits, DWORD runs, int daysAgo)
{
    wchar_t path[200];
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULONGLONG lastRun = (((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime) - daysAgo * 864000000000ull;
    wsprintfW(path, L"%s\\%s", PreviewStore.seenPath, exe);
    RegSetKeyValueW(HKEY_CURRENT_USER, path, L"Api", REG_SZ, api, (DWORD)((lstrlenW(api) + 1) * sizeof(wchar_t)));
    RegSetKeyValueW(HKEY_CURRENT_USER, path, L"LastRun", REG_QWORD, &lastRun, sizeof(lastRun));
    RegSetKeyValueW(HKEY_CURRENT_USER, path, L"Bits", REG_DWORD, &bits, sizeof(bits));
    RegSetKeyValueW(HKEY_CURRENT_USER, path, L"Runs", REG_DWORD, &runs, sizeof(runs));
}

static void RenderGraphicsData(BOOL create)
{
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\VitaControl\\Preview");
    RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\VitaControl\\Preview");
    if (!create) {
        return;
    }
    Store = &PreviewStore;
    GfxSet(Store, NULL, L"PANVK_V7_LINK_VARYINGS", L"1");
    GfxSet(Store, L"heaven.exe", L"PANVK_MEDIUMP", L"1");
    GfxSet(Store, L"heaven.exe", L"PANVK_SUBMIT_MERGE", L"2");
    GfxSet(Store, L"heaven.exe", L"PANVK_V7_LINK_VARYINGS", L"");
    GfxSet(Store, L"oldgame.exe", L"MALIKM_ONDEMAND", L"1");
    GfxDeviceSet(Store, L"HdmiMaxPixels", L"4096000");
    RenderSeen(L"heaven.exe", L"vulkan", 64, 12, 0);
    RenderSeen(L"dx9demo.exe", L"vulkan", 32, 3, 1);
    RenderSeen(L"glxgears.exe", L"opengl", 64, 2, 3);
    RenderSeen(L"valley.exe", L"d3d", 64, 1, 23);
}

// --gfxtest <file.txt>: a developer check of the Graphics page's rows. On
// the scratch store it steps every option through all its states, for all
// games and for one game, as the D-pad would (right, then left), and logs
// what the row showed and what the registry held after each step.
static void GfxTestLine(HANDLE out, const wchar_t *text)
{
    char utf8[1600];
    DWORD written;
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, sizeof(utf8) - 2, NULL, NULL);
    if (bytes > 0) {
        utf8[bytes - 1] = '\n';
        WriteFile(out, utf8, (DWORD)bytes, &written, NULL);
    }
}

static int GfxSelfTest(const wchar_t *path)
{
    wchar_t line[400], value[GFX_VALUE_MAX];
    HANDLE out = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (out == INVALID_HANDLE_VALUE) {
        return 1;
    }
    Preview = TRUE;
    RenderGraphicsData(FALSE);
    Store = &PreviewStore;
    Page = PAGE_GRAPHICS;
    GfxFold = TRUE;
    for (int scope = 0; scope < 2; ++scope) {
        lstrcpyW(GfxScope, scope ? L"test.exe" : L"");
        for (int i = 0; i < (int)ARRAYSIZE(GfxOptions); ++i) {
            const GfxOption *option = &GfxOptions[i];
            wsprintfW(line, L"%s  [%s]  default \"%s\"", option->name,
                      GfxIsDisplay(option) ? L"Device Parameters" : scope ? L"Apps\\test.exe" : L"Global",
                      option->def);
            GfxTestLine(out, line);
            int steps = option->type == GFX_NUMBER ? 6 : option->choiceCount + 4;
            Page = GfxIsDisplay(option) ? PAGE_DISPLAY : PAGE_GRAPHICS;
            for (int step = 0; step <= 2 * steps; ++step) {
                BuildPage();
                Item *item = NULL;
                for (int k = 0; k < ItemCount; ++k) {
                    if (Items[k].id == ID_GFX_OPTION && Items[k].arg == i) {
                        item = &Items[k];
                    }
                }
                if (item == NULL) {
                    break;
                }
                GfxState state = GfxOptGet(option, scope ? GfxScope : NULL, value, ARRAYSIZE(value));
                wsprintfW(line, L"    %-8s row: %-24s detail: %-28s registry: %s%s%s",
                          step == 0 ? L"start" : step <= steps ? L"right ->" : L"<- left",
                          item->type == IT_TOGGLE ? (item->value ? L"switch On" : L"switch Off") : item->choice[0],
                          item->detail, state == GFX_ABSENT ? L"(no value)" : state == GFX_EMPTY ? L"\"\" (empty)" : L"\"",
                          state == GFX_VALUE ? value : L"", state == GFX_VALUE ? L"\"" : L"");
                GfxTestLine(out, line);
                Change(item, step < steps ? 1 : -1);
            }
            // Leave nothing behind for the next option.
            GfxOptUnset(option, scope ? GfxScope : NULL);
        }
    }
    wsprintfW(line, L"write failures: %s", GfxFailed ? L"yes" : L"none");
    GfxTestLine(out, line);
    CloseHandle(out);
    RenderGraphicsData(FALSE);
    return 0;
}

// --sharetest <file.txt>: a developer check of the Wi-Fi transfer section's
// logic. With made-up states and job results (no thread; nothing in Windows
// is changed) it steps the section as the pad would, checks what its rows
// say and logs them.
static HANDLE ShareTestOut;
static int ShareTestPassed, ShareTestFailed;

static void ShareTestCheck(BOOL ok, const wchar_t *what)
{
    wchar_t line[400];
    wsprintfW(line, L"%s  %s", ok ? L"PASS" : L"FAIL", what);
    GfxTestLine(ShareTestOut, line);
    if (ok) ++ShareTestPassed; else ++ShareTestFailed;
}

// The rows of the Wi-Fi transfer section, one line each; > marks the selected.
static void ShareTestRows(const wchar_t *step)
{
    wchar_t line[1024], value[64];
    BOOL in = FALSE;
    wsprintfW(line, L"-- %s", step);
    GfxTestLine(ShareTestOut, line);
    for (int i = 0; i < ItemCount; ++i) {
        const Item *item = &Items[i];
        if (item->type == IT_HEADER) {
            in = lstrcmpW(item->label, L"Wi-Fi transfer") == 0;
            continue;
        }
        if (!in) {
            continue;
        }
        value[0] = 0;
        if (item->type == IT_TOGGLE) {
            lstrcpyW(value, item->value ? L"[on]" : L"[off]");
        } else if (item->type == IT_CHOICE) {
            wsprintfW(value, L"< %s >", item->choice[item->value]);
        } else if (item->type == IT_VALUE) {
            wsprintfW(value, L"%s%s%s", item->choice[0], item->action ? L"  " : L"", item->action ? item->action : L"");
        }
        wsprintfW(line, L"   %s %-12s %-27s %s%s", i == Focus ? L">" : L" ", item->label, value,
                  item->warn ? L"(orange) " : L"", item->type == IT_INFO ? item->body : item->detail);
        GfxTestLine(ShareTestOut, line);
    }
}

// The section's row with this label (the first), or NULL.
static Item *ShareTestRow(const wchar_t *label)
{
    BOOL in = FALSE;
    for (int i = 0; i < ItemCount; ++i) {
        if (Items[i].type == IT_HEADER) {
            in = lstrcmpW(Items[i].label, L"Wi-Fi transfer") == 0;
        } else if (in && lstrcmpW(Items[i].label, label) == 0) {
            return &Items[i];
        }
    }
    return NULL;
}

// Some row of the section shows this text.
static BOOL ShareTestShows(const wchar_t *text)
{
    BOOL in = FALSE;
    for (int i = 0; i < ItemCount; ++i) {
        const Item *item = &Items[i];
        if (item->type == IT_HEADER) {
            in = lstrcmpW(item->label, L"Wi-Fi transfer") == 0;
        } else if (in && (wcsstr(item->label, text) || wcsstr(item->detail, text) ||
                          (item->body && wcsstr(item->body, text)) ||
                          (item->count && wcsstr(item->choice[item->type == IT_CHOICE ? item->value : 0], text)))) {
            return TRUE;
        }
    }
    return FALSE;
}

static void ShareTestSelect(int id)
{
    Item *item = Find(id);
    Focus = item ? (int)(item - Items) : 0;
}

// Finishes the job the page started, as its thread would.
static void ShareTestFinish(int job, const ShareInfo *after, const wchar_t *error, const wchar_t *note, BOOL warn,
                            const wchar_t *what)
{
    ShareWork *work = SharePreviewWork;
    SharePreviewWork = NULL;
    ShareTestCheck(work != NULL && work->job == job, what);
    if (work == NULL) {
        return;
    }
    work->info = *after;
    lstrcpyW(work->result.error, error ? error : L"");
    lstrcpyW(work->result.note, note ? note : L"");
    work->result.warn = warn;
    ShareDone(work);
}

// Every tab reachable by touch with eight tabs: on each page, at 440 and
// 384 pixels, the current tab is whole and both its neighbours show at least
// 24 pixels inside the faded edges, so a tap steps along the row both ways.
static void ShareTestTabs(void)
{
    static const int widths[] = {440, 384};
    int saved = Page, x[PAGE_COUNT], w[PAGE_COUNT];
    wchar_t line[400], part[64];
    HDC dc = CreateCompatibleDC(NULL);
    for (int k = 0; k < (int)ARRAYSIZE(widths); ++k) {
        int width = widths[k];
        BOOL ok = TRUE;
        for (Page = 0; Page < PAGE_COUNT; ++Page) {
            TabLayout(dc, width, x, w);
            wsprintfW(line, L"   %d px, on %-11s", width, PageNames[Page]);
            for (int p = 0; p < PAGE_COUNT; ++p) {
                int left = x[p] > S(10) ? x[p] : S(10), right = x[p] + w[p] < width - S(10) ? x[p] + w[p] : width - S(10);
                int shown = right > left ? right - left : 0;
                if (shown > 0) {
                    wsprintfW(part, L" %s%s(%d)", p == Page ? L"*" : L"", PageNames[p], shown);
                    lstrcatW(line, part);
                }
                if (p == Page) {
                    ok &= x[p] >= S(10) && x[p] + w[p] <= width - S(10);
                } else if (p == Page - 1 || p == Page + 1) {
                    ok &= shown >= S(24);
                }
            }
            GfxTestLine(ShareTestOut, line);
        }
        wsprintfW(line, L"tab row at %d px: on every page the current tab is whole and both neighbours show 24 px or more",
                  width);
        ShareTestCheck(ok, line);
    }
    DeleteDC(dc);
    Page = saved;
}

static int ShareSelfTest(const wchar_t *path)
{
    ShareInfo off, on, card, out;
    Item *item;
    ShareTestOut = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (ShareTestOut == INVALID_HANDLE_VALUE) {
        return 1;
    }
    Preview = TRUE;
    Visible = TRUE;
    Window = NULL;
    MakeFonts();
    Page = PAGE_TOOLS;
    ShareSample(&off, FALSE);
    ShareSample(&on, TRUE);
    ShareSample(&card, TRUE);
    lstrcpyW(card.folder, L"D:\\");
    lstrcpyW(card.sharePath, L"D:\\");
    ShareSample(&out, FALSE);              // the card taken out: sharing off, D:\ chosen and absent
    lstrcpyW(out.folder, L"D:\\");
    out.folderDrive = out.folderExists = FALSE;
    out.driveCount = 0;

    ShareNow = off;
    ShareKnown = TRUE;
    BuildPage();
    ShareTestSelect(ID_SHARE);
    ShareTestRows(L"off");
    item = Find(ID_SHARE_FOLDER);
    ShareTestCheck(!Find(ID_SHARE)->value && ShareTestShows(L"Copy games from a PC over home Wi-Fi") &&
                   !ShareTestRow(L"Address") && !Find(ID_SHARE_PASSWORD),
                   L"off: the switch, its line, no address or password");
    ShareTestCheck(item && item->count == 2 && item->value == 0 &&
                   lstrcmpW(item->choice[0], L"C:\\Games (21 GB free)") == 0 &&
                   lstrcmpW(item->choice[1], L"D:\\ (SD card, 59 GB free)") == 0,
                   L"off: Folder offers C:\\Games (21 GB free) and D:\\ (SD card, 59 GB free)");

    Navigate(NAV_ACCEPT);
    ShareTestRows(L"A on the switch");
    ShareTestCheck(SharePreviewWork && SharePreviewWork->job == SHARE_JOB_ON &&
                   lstrcmpW(SharePreviewWork->folder, L"C:\\Games") == 0, L"a job to switch on with C:\\Games");
    ShareTestCheck(Find(ID_SHARE)->value && lstrcmpW(Find(ID_SHARE)->detail, L"Working\x2026") == 0 &&
                   !ShareTestRow(L"Address"), L"while it works: the switch on, Working..., no address yet");
    ShareWork *first = SharePreviewWork;
    Navigate(NAV_ACCEPT);
    ShareTestCheck(SharePreviewWork == first && ShareRunning == SHARE_JOB_ON && Find(ID_SHARE)->value,
                   L"A again while it works: ignored");
    ShareTestFinish(SHARE_JOB_ON, &on, NULL,
                    L"The Wi-Fi network HomeNet was Public. It is Private now, so PCs on it can reach the Vita.", FALSE,
                    L"the job finishes");
    ShareTestRows(L"on");
    item = ShareTestRow(L"User name");
    ShareTestCheck(Find(ID_SHARE)->value && ShareTestShows(L"On: PCs on your Wi-Fi can open the folder") &&
                   Items[Focus].id == ID_SHARE, L"on: the switch says so and stays selected");
    ShareTestCheck(ShareTestShows(L"On a PC: File Explorer > address bar > \\\\VITA-PRO\\Games") &&
                   ShareTestShows(L"\\\\VITA-PRO\\Games") && ShareTestShows(L"\\\\192.0.2.23\\Games"),
                   L"on: the hint line, \\\\VITA-PRO\\Games and \\\\192.0.2.23\\Games");
    ShareTestCheck(item && lstrcmpW(item->choice[0], L"VitaShare") == 0 &&
                   lstrcmpW(item->detail, L"A Windows PC may need VITA-PRO\\VitaShare") == 0,
                   L"on: user name VitaShare, and VITA-PRO\\VitaShare for a Windows PC");
    item = Find(ID_SHARE_PASSWORD);
    ShareTestCheck(item && item->choice[0][0] == 0x2022 && lstrlenW(item->choice[0]) == 16 &&
                   lstrcmpW(item->action, L"Show") == 0 && !ShareTestShows(L"k7Pm3xQa9TzW4bHn"),
                   L"on: the password hidden (16 dots), Show");
    ShareTestCheck(ShareTestShows(L"It is Private now") && ShareTestShows(L"Private (set by VitaControl)"),
                   L"on: the network made Private is said, and its row says so");

    ShareTestSelect(ID_SHARE_PASSWORD);
    Navigate(NAV_ACCEPT);
    item = Find(ID_SHARE_PASSWORD);
    ShareTestRows(L"A on Password");
    ShareTestCheck(item && lstrcmpW(item->choice[0], L"k7Pm3xQa9TzW4bHn") == 0 && lstrcmpW(item->action, L"Hide") == 0 &&
                   Items[Focus].id == ID_SHARE_PASSWORD, L"Show: the password, Hide, the row still selected");
    Navigate(NAV_ACCEPT);
    ShareTestCheck(!ShareTestShows(L"k7Pm3xQa9TzW4bHn"), L"Hide: dots again");
    Navigate(NAV_ACCEPT);
    SwitchPage(1);
    SwitchPage(-1);
    ShareTestCheck(Page == PAGE_TOOLS && !ShareTestShows(L"k7Pm3xQa9TzW4bHn"), L"shown, then another tab and back: hidden");

    ShareTestSelect(ID_SHARE_FOLDER);
    Navigate(NAV_RIGHT);
    ShareTestRows(L"right on Folder while on");
    ShareTestCheck(!SharePreviewWork && lstrcmpW(SharePending, L"D:\\") == 0 &&
                   ShareTestShows(L"Moving the share here") && Find(ID_SHARE_FOLDER)->value == 1,
                   L"a card picked while on: no job yet, the row shows D:\\ and Moving the share here...");
    Navigate(NAV_RIGHT);
    ShareFolderTimer();
    ShareTestCheck(!SharePreviewWork && !SharePending[0] && Find(ID_SHARE_FOLDER)->value == 0 &&
                   ShareTestShows(L"Copies go here"), L"stepped on, back to C:\\Games before the pause ends: nothing done");
    Navigate(NAV_RIGHT);
    ShareFolderTimer();
    ShareTestRows(L"the pause after picking D:\\");
    ShareTestCheck(SharePreviewWork && SharePreviewWork->job == SHARE_JOB_MOVE &&
                   lstrcmpW(SharePreviewWork->folder, L"D:\\") == 0 && ShareTestShows(L"Working\x2026"),
                   L"after the pause: a job moves the share to D:\\, the row says Working...");
    Navigate(NAV_RIGHT);
    ShareTestCheck(ShareRunning == SHARE_JOB_MOVE && lstrcmpW(SharePending, L"C:\\Games") == 0,
                   L"C:\\Games picked while it moves: waits");
    ShareTestFinish(SHARE_JOB_MOVE, &card, NULL, NULL, FALSE, L"the move to D:\\ finishes");
    ShareTestCheck(lstrcmpW(SharePending, L"C:\\Games") == 0 && Find(ID_SHARE_FOLDER)->value == 0 &&
                   ShareTestShows(L"Moving the share here"), L"then C:\\Games is still to come");
    ShareFolderTimer();
    ShareTestFinish(SHARE_JOB_MOVE, &on, NULL, NULL, FALSE, L"after the pause, the move back to C:\\Games");
    ShareTestCheck(!SharePending[0] && Find(ID_SHARE_FOLDER)->value == 0 && ShareTestShows(L"Copies go here") &&
                   Items[Focus].id == ID_SHARE_FOLDER, L"done: C:\\Games, nothing pending, Folder still selected");

    ShareTestSelect(ID_SHARE_NEWPASS);
    Navigate(NAV_ACCEPT);
    ShareTestCheck(GfxConfirm == ID_SHARE_NEWPASS && !SharePreviewWork, L"New password: asks first");
    Navigate(NAV_BACK);
    ShareTestCheck(GfxConfirm == 0 && !SharePreviewWork && Visible, L"B: nothing done, the panel stays");
    Navigate(NAV_ACCEPT);
    Navigate(NAV_ACCEPT);
    ShareTestRows(L"New password, A twice");
    ShareTestCheck(SharePreviewWork && SharePreviewWork->job == SHARE_JOB_PASSWORD && ShareTestShows(L"Working\x2026"),
                   L"A on the box: a job for a new password, its row says Working...");
    ShareInfo renewed = on;
    lstrcpyW(renewed.password, L"Nw8xKp2mQr5tYz3a");
    ShareTestFinish(SHARE_JOB_PASSWORD, &renewed, NULL, NULL, FALSE, L"the new password job finishes");
    ShareTestCheck(ShareTestShows(L"Nw8xKp2mQr5tYz3a") && lstrcmpW(Find(ID_SHARE_PASSWORD)->action, L"Hide") == 0,
                   L"the new password is shown at once, to type on the PC");

    ShareNow = card;
    ShareRebuild();
    ShareStart(SHARE_JOB_QUERY, NULL);
    ShareTestFinish(SHARE_JOB_QUERY, &out, NULL,
                    L"D:\\ is not there any more (card taken out?), so sharing was switched off. Put it back and "
                    L"switch sharing on, or choose another folder.", TRUE, L"sharing D:\\, a query finds the card gone");
    ShareTestRows(L"the card taken out");
    item = Find(ID_SHARE_FOLDER);
    ShareTestCheck(!Find(ID_SHARE)->value && ShareTestShows(L"D:\\ is not there any more") && !ShareTestRow(L"Address") &&
                   !ShareTestShows(L"Nw8xKp2mQr5tYz3a"), L"off, the orange note says why, no address or password");
    ShareTestCheck(item && item->count == 2 && item->value == 1 && lstrcmpW(item->choice[1], L"D:\\ (not present)") == 0,
                   L"Folder: D:\\ (not present), still chosen");
    ShareTestCheck(Items[Focus].id == ID_SHARE, L"the password row it was on went: the switch is selected");

    ShareTestSelect(ID_SHARE);
    Navigate(NAV_ACCEPT);
    ShareTestCheck(SharePreviewWork && lstrcmpW(SharePreviewWork->folder, L"D:\\") == 0 &&
                   !ShareTestShows(L"is not there any more"), L"switched on with the card out: tried on D:\\, the old note gone");
    ShareTestFinish(SHARE_JOB_ON, &out, L"Could not use D:\\: the drive is not there.", NULL, FALSE,
                    L"the job fails");
    ShareTestRows(L"switching on failed");
    ShareTestCheck(!Find(ID_SHARE)->value && ShareTestShows(L"Could not use D:\\: the drive is not there."),
                   L"off, with the reason in orange");

    ShareTestSelect(ID_SHARE_FOLDER);
    Navigate(NAV_LEFT);
    ShareTestCheck(SharePreviewWork && SharePreviewWork->job == SHARE_JOB_QUERY && !SharePending[0] &&
                   lstrcmpW(ShareNow.folder, L"C:\\Games") == 0 && Find(ID_SHARE_FOLDER)->value == 0,
                   L"C:\\Games picked while off: kept at once, no move, only a query");
    ShareTestFinish(SHARE_JOB_QUERY, &off, NULL, NULL, FALSE, L"the query finishes");
    ShareTestCheck(ShareTestShows(L"Could not use D:\\"), L"a query keeps the last failure on the page");

    ShareTestSelect(ID_SHARE);
    Navigate(NAV_ACCEPT);
    ShareTestFinish(SHARE_JOB_ON, &on, NULL, NULL, FALSE, L"switch on again");
    ShareTestCheck(!ShareTestShows(L"Could not") && ShareTestRow(L"Address"), L"on: the failure gone, the address shown");
    Navigate(NAV_ACCEPT);
    ShareTestRows(L"A on the switch while on");
    ShareTestCheck(SharePreviewWork && SharePreviewWork->job == SHARE_JOB_OFF && !Find(ID_SHARE)->value &&
                   !ShareTestRow(L"Address") && ShareTestShows(L"Working\x2026"),
                   L"switching off: the switch off at once, the address gone, Working...");
    ShareTestFinish(SHARE_JOB_OFF, &off, NULL, NULL, FALSE, L"the job finishes");
    ShareTestCheck(!Find(ID_SHARE)->value && ShareTestShows(L"Copy games from a PC over home Wi-Fi"), L"off again");

    ShareStart(SHARE_JOB_QUERY, NULL);
    Navigate(NAV_ACCEPT);
    ShareTestCheck(ShareRunning == SHARE_JOB_QUERY && !Find(ID_SHARE)->value, L"A while a query runs: ignored");
    ShareTestFinish(SHARE_JOB_QUERY, &off, NULL, NULL, FALSE, L"the query finishes");

    ShareInfo trouble = on;
    trouble.accountEnabled = FALSE;
    trouble.category = SHARE_NET_PUBLIC;
    trouble.madePrivate = FALSE;
    ShareNow = trouble;
    ShareRebuild();
    ShareTestRows(L"on, but the account is off and the Wi-Fi is Public");
    item = ShareTestRow(L"Wi-Fi");
    ShareTestCheck(ShareTestShows(L"The account VitaShare is missing or switched off") && item && item->warn &&
                   lstrcmpW(item->detail, L"Public: switch sharing off and on to make it Private") == 0,
                   L"problems while on: in orange");

    // Only the section: the rest of the page would ask the drivers.
    Preview = FALSE;
    Elevated = FALSE;
    ItemCount = 0;
    BuildShare();
    ShareTestRows(L"not elevated");
    ShareTestCheck(Find(ID_SHARE)->disabled && Find(ID_SHARE_FOLDER)->disabled && !ShareTestRow(L"Address") &&
                   ShareTestShows(L"Run VitaControl as administrator to share files"),
                   L"without elevation: greyed out, says why");
    Preview = TRUE;

    GfxTestLine(ShareTestOut, L"-- the tab row (the tab's visible width in pixels; * the current one)");
    ShareTestCheck(PAGE_COUNT == 8 && lstrcmpW(PageNames[PAGE_TOOLS], L"Tools") == 0 && PAGE_TOOLS + 1 == PAGE_HELP &&
                   PAGE_TOOLS == PAGE_SYSTEM + 1, L"eight tabs, Tools between System and Help");
    ShareTestTabs();
    Page = PAGE_SYSTEM;
    BuildPage();
    ShareTestCheck(!ShareTestRow(L"Share over Wi-Fi") && Find(ID_SHARE) == NULL, L"System no longer has the section");
    Navigate(NAV_NEXT);
    ShareTestCheck(Page == PAGE_TOOLS && Find(ID_SHARE) != NULL, L"R1 on System: Tools, with Wi-Fi transfer");
    Navigate(NAV_NEXT);
    ShareTestCheck(Page == PAGE_HELP, L"R1 on Tools: Help");
    Navigate(NAV_PREV);
    Navigate(NAV_PREV);
    ShareTestCheck(Page == PAGE_SYSTEM, L"L1 twice from Help: Tools, then System");

    wchar_t line[96];
    wsprintfW(line, L"sharetest (page): %d passed, %d failed", ShareTestPassed, ShareTestFailed);
    GfxTestLine(ShareTestOut, line);
    CloseHandle(ShareTestOut);
    return ShareTestFailed ? 1 : 0;
}

// What --render draws. The numbers stay as they were in 1.0.2 (the notes use
// them): 0 Quick, 1 Controller, 2 Display, 3 Performance, 4 System, 5 Help,
// 6 the calibration screen, 7 the display keep/undo prompt, 8 to 10 the
// keyboard. New: 11 Graphics for all games, 12 for one game, 13 for all
// games with the experimental options, 14 the list of games, 15 a confirm
// box, 16 Add by name, 17 the Graphics help topics, 18 the end of the
// all-games list after a drag, 19 one game with a number row selected,
// 20 the Graphics options help topics, 21 the Reset all confirm box.
// 1.0.4, the Tools page's Wi-Fi transfer section (sample data): 22 off, 23 on
// with the password hidden, 24 shown, 25 sharing the SD card with Folder
// selected, 26 and 27 its help topics, 28 the New password box, 29 the card
// taken out, 30 switching on.
// 1.0.5: 31 the Display tab with a Screens and cables option selected (on
// the Graphics tab until 1.0.21), 32 its help topic.
static int RenderToFile(int page, const wchar_t *path, int width, int height)
{
    static const int pages[] = {PAGE_QUICK, PAGE_CONTROLLER, PAGE_DISPLAY, PAGE_PERFORMANCE, PAGE_SYSTEM, PAGE_HELP};
    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);
    BITMAPINFO bi = {0};
    void *bits;
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = height;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 24;
    HBITMAP bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    SelectObject(dc, bitmap);
    MakeFonts();
    Preview = TRUE;
    Visible = TRUE;
    Window = NULL;
    // Wi-Fi transfer as it reads when off, as the other rows have sample data.
    ShareSample(&ShareNow, FALSE);
    ShareKnown = TRUE;
    if (page >= 0 && page < (int)ARRAYSIZE(pages)) {
        Page = pages[page];
        BuildPage();
    } else if (page == 7) {
        // The display page with the keep/undo prompt.
        Page = PAGE_DISPLAY;
        BuildPage();
        Revert.active = TRUE;
        Revert.until = GetTickCount64() + 12000;
    } else if (page == 6) {
        // The calibration wizard.
        Page = PAGE_CONTROLLER;
        BuildPage();
        CalStep = 3;
        lstrcpyW(CalMessage, L"Turn both sticks around their edge three times, then press A.");
    } else if ((page >= 11 && page <= 16) || page == 18 || page == 19 || page == 21 || page == 31) {
        RenderGraphicsData(TRUE);
        Page = page == 31 ? PAGE_DISPLAY : PAGE_GRAPHICS;
        if (page == 12 || page == 15 || page == 19) {
            GfxSetScope(L"heaven.exe");
        } else {
            GfxFold = page == 13 || page == 18;
            BuildPage();
        }
        if (page == 18) {
            // Dragged to the end of the list by touch.
            FreeScroll = TRUE;
            Scroll = 100000;
        } else if (page == 31) {
            // The last Screens and cables option selected (Display tab): its help is under the list.
            for (int i = 0; i < ItemCount; ++i) {
                if (Items[i].id == ID_GFX_OPTION && GfxIsDisplay(&GfxOptions[Items[i].arg])) {
                    Focus = i;
                }
            }
        } else if (page == 19) {
            // A number row selected.
            for (int i = 0; i < ItemCount; ++i) {
                if (Items[i].id == ID_GFX_OPTION && GfxOptions[Items[i].arg].type == GFX_NUMBER) {
                    Focus = i;
                    break;
                }
            }
        }
        if (page == 12 || page == 13) {
            // An experimental row selected: its help is under the list.
            for (int i = 0; i < ItemCount; ++i) {
                if (Items[i].id == ID_GFX_OPTION && GfxOptions[Items[i].arg].experimental) {
                    Focus = i + (page == 12);
                    break;
                }
            }
        } else if (page == 14) {
            Activate(Find(ID_GFX_SCOPE));
        } else if (page == 15 || page == 21) {
            Focus = (int)(Find(page == 15 ? ID_GFX_RESET_APP : ID_GFX_RESET_ALL) - Items);
            Activate(&Items[Focus]);
        } else if (page == 16) {
            GfxView = 1;
            GfxNameBegin();
            lstrcpyW(GfxName, L"my game (2).ex");
        }
    } else if (page == 17 || page == 20 || page == 26 || page == 27 || page == 32) {
        Page = PAGE_HELP;
        BuildPage();
        for (int i = 0; i < ItemCount; ++i) {
            if (lstrcmpW(Items[i].label, page == 17 ? L"Graphics: undoing and switching off"
                                         : page == 20 ? L"Graphics options: OpenGL"
                                         : page == 32 ? L"Screens and cables"
                                         : page == 26 ? L"Wi-Fi transfer" : L"Wi-Fi transfer: connecting") == 0) {
                Focus = i;
            }
        }
    } else if (page >= 22 && page <= 30) {
        Page = PAGE_TOOLS;
        ShareSample(&ShareNow, page >= 23 && page <= 28);
        ShareKnown = TRUE;
        if (page == 23) {
            lstrcpyW(ShareNote, L"The Wi-Fi network HomeNet was Public. It is Private now, so PCs on it can reach "
                                L"the Vita.");
        } else if (page == 25) {
            lstrcpyW(ShareNow.folder, L"D:\\");
            lstrcpyW(ShareNow.sharePath, L"D:\\");
        } else if (page == 29) {
            lstrcpyW(ShareNow.folder, L"D:\\");
            ShareNow.folderDrive = ShareNow.folderExists = FALSE;
            ShareNow.driveCount = 0;
            lstrcpyW(ShareNote, L"D:\\ is not there any more (card taken out?), so sharing was switched off. Put it "
                                L"back and switch sharing on, or choose another folder.");
            ShareNoteWarn = TRUE;
        }
        ShareShowPassword = page == 24;
        BuildPage();
        int id = page == 23 || page == 24 ? ID_SHARE_PASSWORD : page == 25 ? ID_SHARE_FOLDER
               : page == 28 ? ID_SHARE_NEWPASS : ID_SHARE;
        Focus = (int)(Find(id) - Items);
        if (page == 28 || page == 30) {
            // The box asking first; the switch just pressed.
            Change(&Items[Focus], 1);
        }
        // The section's heading at the top, unless the selected row would
        // be out of view (as on the panel, the list then follows it).
        Scroll = 0;
        for (int i = 0; i < ItemCount && lstrcmpW(Items[i].label, L"Wi-Fi transfer") != 0; ++i) {
            Scroll += ItemHeight(&Items[i]);
        }
    } else {
        return 1;
    }
    Paint(dc, width, height);
    if (Scroll != 0 || HelpHeight != 0) {
        // The first pass measured the help topics and the help under the
        // list, which move the scroll position; as on screen, draw again.
        Paint(dc, width, height);
    }
    RenderGraphicsData(FALSE);
    GdiFlush();
    DWORD stride = (width * 3 + 3) & ~3u, size = stride * height;
    BITMAPFILEHEADER file = {0x4d42, sizeof(file) + sizeof(bi.bmiHeader) + size, 0, 0,
                             sizeof(file) + sizeof(bi.bmiHeader)};
    HANDLE out = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD written;
    bi.bmiHeader.biSizeImage = size;
    WriteFile(out, &file, sizeof(file), &written, NULL);
    WriteFile(out, &bi.bmiHeader, sizeof(bi.bmiHeader), &written, NULL);
    WriteFile(out, bits, size, &written, NULL);
    CloseHandle(out);
    return 0;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, PWSTR line, int show)
{
    (void)previous;
    (void)show;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    Elevated = IsElevated();

    if (HasArg(line, L"--gfxtest")) {
        int argc = 0;
        wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        for (int i = 1; i + 1 < argc; ++i) {
            if (lstrcmpiW(argv[i], L"--gfxtest") == 0) {
                return GfxSelfTest(argv[i + 1]);
            }
        }
        return 1;
    }
    if (HasArg(line, L"--sharetest")) {
        int argc = 0;
        wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        for (int i = 1; i + 1 < argc; ++i) {
            if (lstrcmpiW(argv[i], L"--sharetest") == 0) {
                return ShareSelfTest(argv[i + 1]);
            }
        }
        return 1;
    }
    if (HasArg(line, L"--render")) {
        int argc = 0;
        wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        for (int i = 1; i + 2 < argc; ++i) {
            if (lstrcmpiW(argv[i], L"--render") == 0) {
                int page = _wtoi(argv[i + 1]);
                if (page >= 8 && page <= 10) {
                    return KeyboardRender(page - 8, argv[i + 2]);
                }
                // An optional size, in pixels at 100% scale (default 440 x 900).
                int width = i + 4 < argc ? _wtoi(argv[i + 3]) : 440;
                int height = i + 4 < argc ? _wtoi(argv[i + 4]) : 900;
                if (width < 200 || width > 2000 || height < 200 || height > 2000) {
                    return 1;
                }
                return RenderToFile(page, argv[i + 2], width, height);
            }
        }
        return 1;
    }

    ToggleMessage = RegisterWindowMessageW(VC_TOGGLE_MESSAGE);
    KeyboardMessage = RegisterWindowMessageW(VC_KEYBOARD_MESSAGE);
    BOOL toggle = HasArg(line, L"--toggle");
    BOOL keyboard = HasArg(line, L"--keyboard");
    BOOL background = HasArg(line, L"--background");

    HANDLE mutex = CreateMutexW(NULL, TRUE, L"VitaControl.Instance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND running = FindRunning(3000);
        if (running && !background) {
            PostMessageW(running, keyboard ? KeyboardMessage : ToggleMessage, 0, 0);
        }
        return 0;
    }
    if (!Elevated && !background) {
        // Started by hand or by the HOME key's shell fallback: hand over to
        // the elevated logon task when it is installed, so the panel has
        // full control without a UAC prompt.
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        SHELLEXECUTEINFOW run = {.cbSize = sizeof(run), .fMask = SEE_MASK_NOCLOSEPROCESS,
                                 .lpFile = L"schtasks.exe", .lpParameters = L"/run /tn \"" VC_TASK_NAME L"\"",
                                 .nShow = SW_HIDE};
        if (ShellExecuteExW(&run) && run.hProcess) {
            DWORD code = 1;
            WaitForSingleObject(run.hProcess, 5000);
            GetExitCodeProcess(run.hProcess, &code);
            CloseHandle(run.hProcess);
            HWND running = code == 0 ? FindRunning(5000) : NULL;
            if (running) {
                PostMessageW(running, keyboard ? KeyboardMessage : ToggleMessage, 0, 0);
                return 0;
            }
        }
        mutex = CreateMutexW(NULL, TRUE, L"VitaControl.Instance");
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            return 0;
        }
    }

    WNDCLASSEXW wc = {.cbSize = sizeof(wc)};
    // vitacontrol.ico (make_icon.py), resource 1; also what Start and Explorer show for the program.
    AppIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = VC_CLASS;
    wc.hIcon = AppIcon;
    RegisterClassExW(&wc);
    Window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, VC_CLASS, L"Vita Pro controls",
                             WS_POPUP, 0, 0, 100, 100, NULL, NULL, instance, NULL);
    if (Window == NULL) {
        return 1;
    }
    // Let an unelevated --toggle (and Explorer's taskbar restart) reach us.
    ChangeWindowMessageFilterEx(Window, ToggleMessage, MSGFLT_ALLOW, NULL);
    ChangeWindowMessageFilterEx(Window, KeyboardMessage, MSGFLT_ALLOW, NULL);
    KeyboardInit(instance);
    KeyboardFocusStart(Window, instance);
    TaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(Window, TaskbarCreated, MSGFLT_ALLOW, NULL);
    // The tray icon's callbacks come from Explorer, which is not elevated.
    ChangeWindowMessageFilterEx(Window, WM_APP + 2, MSGFLT_ALLOW, NULL);
    Dpi = GetDpiForWindow(Window);
    MakeFonts();
    AddTray();
    HANDLE hook = CreateThread(NULL, 0, HookThread, instance, 0, &HookThreadId);
    ChargeLimitRestore();
    PadStartEvents(Window);
    if (PadRead(&Pad)) {
        PadFlags = Pad.state.flags & (VITAPAD_FLAG_SWAP_AB | VITAPAD_FLAG_MENU_PASSTHROUGH);
    }
    if (keyboard) {
        KeyboardShow(TRUE);
    } else if (!background || toggle) {
        ShowPanel(TRUE);
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KeyboardFocusStop();
    if (hook) {
        PostThreadMessageW(HookThreadId, WM_QUIT, 0, 0);
        WaitForSingleObject(hook, 1000);
        CloseHandle(hook);
    }
    ReleaseMutex(mutex);
    return 0;
}
