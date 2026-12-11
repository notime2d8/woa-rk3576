// SPDX-License-Identifier: GPL-2.0-only
//
// VitaControl's own on-screen keyboard (1.0.2, December 1, 2026).
//
// The Windows touch keyboard, opened through ITipInvocation::Toggle, came up
// and then would not go down again (the user, twice), and it cannot be
// driven from the pad. This one is a window of ours: never activated, so the
// keys go to whatever has the focus; typed by touch, by the mouse, or from
// the pad. The layout is a phone's (the user's picture of one): letters with
// the digits on a long press of the top row, a "?123" page of symbols and a
// second one with the PC's keys. Keys are sent as virtual keys with
// SendInput, so Ctrl+C and the like work; Ctrl, Alt and Win apply to the next
// key; Shift once is for one letter, twice is caps lock.
#include "vitacontrol.h"

#include <windowsx.h>

#define KB_CLASS L"VitaControlKeyboard"
#define KB_ROWS 4
#define KB_LAYERS 3
#define KB_UNITS 60            // a row is 60 units wide; a letter is 6
#define TIMER_ACT 1
#define HOLD_MS 450

enum { K_KEY, K_SHIFT, K_CTRL, K_ALT, K_WIN, K_LAYER };
enum { G_TEXT, G_SHIFT, G_BACK, G_ENTER };   // how the key is drawn

typedef struct {
    const wchar_t *label;
    WORD vk;                   // K_LAYER: the layer it goes to
    BYTE shift;                // typed with Shift held
    BYTE units;
    BYTE kind;
    BYTE glyph;
    WORD hold;                 // typed instead after a long press (a digit)
} Key;

#define L(c, v, d) {L##c, v, 0, 6, K_KEY, G_TEXT, d}
#define P(c, v) {L##c, v, 0, 6, K_KEY, G_TEXT, 0}
#define S(c, v) {L##c, v, 1, 6, K_KEY, G_TEXT, 0}
#define BOTTOM(name, layer)                                                                        \
    {name, layer, 0, 9, K_LAYER, G_TEXT, 0}, {L",", VK_OEM_COMMA, 0, 6, K_KEY, G_TEXT, 0},        \
    {L"\x2190", VK_LEFT, 0, 5, K_KEY, G_TEXT, 0}, {L"", VK_SPACE, 0, 20, K_KEY, G_TEXT, 0},       \
    {L"\x2192", VK_RIGHT, 0, 5, K_KEY, G_TEXT, 0}, {L".", VK_OEM_PERIOD, 0, 6, K_KEY, G_TEXT, 0}, \
    {L"", VK_RETURN, 0, 9, K_KEY, G_ENTER, 0}
#define BACKSPACE {L"", VK_BACK, 0, 9, K_KEY, G_BACK, 0}

static const Key A0[] = {L("q", 'Q', '1'), L("w", 'W', '2'), L("e", 'E', '3'), L("r", 'R', '4'), L("t", 'T', '5'),
                         L("y", 'Y', '6'), L("u", 'U', '7'), L("i", 'I', '8'), L("o", 'O', '9'), L("p", 'P', '0')};
static const Key A1[] = {P("a", 'A'), P("s", 'S'), P("d", 'D'), P("f", 'F'), P("g", 'G'),
                         P("h", 'H'), P("j", 'J'), P("k", 'K'), P("l", 'L')};
static const Key A2[] = {{L"", 0, 0, 9, K_SHIFT, G_SHIFT, 0}, P("z", 'Z'), P("x", 'X'), P("c", 'C'), P("v", 'V'),
                         P("b", 'B'), P("n", 'N'), P("m", 'M'), BACKSPACE};
static const Key A3[] = {BOTTOM(L"?123", 1)};

static const Key B0[] = {P("1", '1'), P("2", '2'), P("3", '3'), P("4", '4'), P("5", '5'),
                         P("6", '6'), P("7", '7'), P("8", '8'), P("9", '9'), P("0", '0')};
static const Key B1[] = {S("@", '2'), S("#", '3'), S("$", '4'), S("%", '5'), S("&", '7'),
                         P("-", VK_OEM_MINUS), S("+", VK_OEM_PLUS), S("(", '9'), S(")", '0')};
static const Key B2[] = {{L"=\\<", 2, 0, 9, K_LAYER, G_TEXT, 0}, S("*", '8'), S("\"", VK_OEM_7), P("'", VK_OEM_7),
                         S(":", VK_OEM_1), P(";", VK_OEM_1), S("!", '1'), S("?", VK_OEM_2), BACKSPACE};
static const Key B3[] = {BOTTOM(L"ABC", 0)};

static const Key C0[] = {S("~", VK_OEM_3), P("`", VK_OEM_3), S("|", VK_OEM_5), S("^", '6'), P("=", VK_OEM_PLUS),
                         S("{", VK_OEM_4), S("}", VK_OEM_6), P("[", VK_OEM_4), P("]", VK_OEM_6), P("\\", VK_OEM_5)};
static const Key C1[] = {S("_", VK_OEM_MINUS), P("/", VK_OEM_2), S("<", VK_OEM_COMMA), S(">", VK_OEM_PERIOD),
                         P("Esc", VK_ESCAPE), P("Tab", VK_TAB), P("Del", VK_DELETE), P("\x2191", VK_UP),
                         P("\x2193", VK_DOWN)};
static const Key C2[] = {{L"?123", 1, 0, 9, K_LAYER, G_TEXT, 0}, {L"Ctrl", 0, 0, 6, K_CTRL, G_TEXT, 0},
                         {L"Alt", 0, 0, 6, K_ALT, G_TEXT, 0}, {L"Win", 0, 0, 6, K_WIN, G_TEXT, 0},
                         P("Home", VK_HOME), P("End", VK_END), P("PgUp", VK_PRIOR), P("PgDn", VK_NEXT), BACKSPACE};
static const Key C3[] = {BOTTOM(L"ABC", 0)};
#undef S

// Every layer has rows of 10, 9, 9 and 7 keys, so the pad's place holds
// when the layer changes.
static const int RowCount[KB_ROWS] = {10, 9, 9, 7};
static const int RowLead[KB_ROWS] = {0, 3, 0, 0};
static const Key *const Layers[KB_LAYERS][KB_ROWS] = {{A0, A1, A2, A3}, {B0, B1, B2, B3}, {C0, C1, C2, C3}};

static HWND KbWindow;
static BOOL KbVisible;
static BOOL KbTop;             // at the top of the screen instead of the bottom
static int Layer;
static BOOL ModShift, ModCtrl, ModAlt, ModWin, Caps;
static ULONGLONG ShiftAt;
static int FocusRow = 1, FocusKey = 4;
static int KbDpi = 96;
static HFONT KbFont, KbFontSmall, KbFontTiny;
// The key being held, by touch, the mouse or the pad's A.
static int ActRow = -1, ActKey = -1;
static BOOL ActDone;           // already typed (a repeating key, or the long press)
static ULONGLONG ActSince, ActRepeatAt;
static int BarDown;            // 1 Size, 2 Move, 3 Hide, held in the bar
static int KbSize = 1;         // 0 small, 1 medium, 2 large; kept in the registry
#define KB_SETTINGS L"Software\\VitaControl"

static const COLORREF KbBack = RGB(0x20, 0x21, 0x24);
static const COLORREF KbKey = RGB(0x3a, 0x3b, 0x3f);
static const COLORREF KbSpecial = RGB(0x4b, 0x4d, 0x52);
static const COLORREF KbDown = RGB(0x6a, 0x6d, 0x74);
static const COLORREF KbAccent = RGB(0xa8, 0xc7, 0xfa);
static const COLORREF KbOnAccent = RGB(0x0b, 0x2a, 0x5c);
static const COLORREF KbText = RGB(0xee, 0xef, 0xf1);
static const COLORREF KbDim = RGB(0x9a, 0x9d, 0xa3);

static int KS(int v) { return MulDiv(v, KbDpi, 96); }
static const Key *KeyAt(int row, int index) { return &Layers[Layer][row][index]; }

BOOL KeyboardVisible(void)
{
    return KbVisible;
}

// ---- Geometry ---------------------------------------------------------------

static int BarHeight(void) { return KS(30); }

static void KeyRect(int width, int height, int row, int index, RECT *out)
{
    int margin = KS(6);
    int rowHeight = (height - BarHeight() - margin) / KB_ROWS;
    int units = RowLead[row];
    for (int i = 0; i < index; ++i) {
        units += KeyAt(row, i)->units;
    }
    int inner = width - 2 * margin;
    out->left = margin + MulDiv(inner, units, KB_UNITS);
    out->right = margin + MulDiv(inner, units + KeyAt(row, index)->units, KB_UNITS);
    out->top = BarHeight() + row * rowHeight;
    out->bottom = out->top + rowHeight;
}

// The bar's three buttons, at its right end: 1 Size, 2 Move, 3 Hide.
static void BarRect(int width, int which, RECT *out)
{
    int w = KS(84);
    out->right = width - KS(6) - (3 - which) * (w + KS(6));
    out->left = out->right - w;
    out->top = KS(3);
    out->bottom = BarHeight() - KS(1);
}

static BOOL HitKey(int x, int y, int *row, int *index)
{
    RECT client;
    POINT p = {x, y};
    GetClientRect(KbWindow, &client);
    for (int r = 0; r < KB_ROWS; ++r) {
        for (int i = 0; i < RowCount[r]; ++i) {
            RECT k;
            KeyRect(client.right, client.bottom, r, i, &k);
            if (PtInRect(&k, p)) {
                *row = r;
                *index = i;
                return TRUE;
            }
        }
    }
    return FALSE;
}

// ---- Typing -----------------------------------------------------------------

static int AddInput(INPUT *input, int n, WORD vk, BOOL up)
{
    input[n].type = INPUT_KEYBOARD;
    input[n].ki.wVk = vk;
    input[n].ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    input[n].ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    if (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_DELETE || vk == VK_LWIN ||
        vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT) {
        input[n].ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }
    return n + 1;
}

// The panel's own text entry (the Graphics page's "Add by name"): while a
// sink is set the keys go to it and nothing is sent to other windows. The
// panel is never activated, so SendInput could not reach it.
static void (*KbSink)(WORD vk, BOOL shift);

void KeyboardSetSink(void (*sink)(WORD vk, BOOL shift))
{
    KbSink = sink;
}

static void SendVk(WORD vk, BOOL withShift)
{
    INPUT input[10] = {0};
    int n = 0;
    BOOL letter = vk >= 'A' && vk <= 'Z';
    BOOL shift = withShift || ModShift || (Caps && letter);
    if (KbSink) {
        KbSink(vk, shift);
        return;
    }
    if (shift) n = AddInput(input, n, VK_LSHIFT, FALSE);
    if (ModCtrl) n = AddInput(input, n, VK_LCONTROL, FALSE);
    if (ModAlt) n = AddInput(input, n, VK_LMENU, FALSE);
    if (ModWin) n = AddInput(input, n, VK_LWIN, FALSE);
    n = AddInput(input, n, vk, FALSE);
    n = AddInput(input, n, vk, TRUE);
    if (ModWin) n = AddInput(input, n, VK_LWIN, TRUE);
    if (ModAlt) n = AddInput(input, n, VK_LMENU, TRUE);
    if (ModCtrl) n = AddInput(input, n, VK_LCONTROL, TRUE);
    if (shift) n = AddInput(input, n, VK_LSHIFT, TRUE);
    SendInput((UINT)n, input, sizeof(INPUT));
}

static void OneShotsOff(void)
{
    ModShift = ModCtrl = ModAlt = ModWin = FALSE;
}

static void TapShift(void)
{
    ULONGLONG now = GetTickCount64();
    if (Caps) {
        Caps = FALSE;
    } else if (ModShift) {
        // Twice in a row: caps lock.
        Caps = now - ShiftAt < 500;
        ModShift = FALSE;
    } else {
        ModShift = TRUE;
    }
    ShiftAt = now;
}

static BOOL Repeats(const Key *key)
{
    return key->kind == K_KEY && (key->vk == VK_BACK || key->vk == VK_DELETE || key->vk == VK_SPACE ||
                                  key->vk == VK_LEFT || key->vk == VK_RIGHT || key->vk == VK_UP ||
                                  key->vk == VK_DOWN);
}

static void Place(void);

// A key goes down. Letters and symbols are typed when it comes up again,
// so that a long press can give the digit instead; the keys that repeat
// and the ones that only change the keyboard act now.
static void ActBegin(int row, int index)
{
    const Key *key = KeyAt(row, index);
    ULONGLONG now = GetTickCount64();
    FocusRow = ActRow = row;
    FocusKey = ActKey = index;
    ActSince = now;
    ActDone = TRUE;
    switch (key->kind) {
    case K_SHIFT: TapShift(); break;
    case K_CTRL: ModCtrl = !ModCtrl; break;
    case K_ALT: ModAlt = !ModAlt; break;
    case K_WIN:
        if (ModWin) {
            ModWin = FALSE;         // Win twice: the Start menu
            SendVk(VK_LWIN, FALSE);
        } else {
            ModWin = TRUE;
        }
        break;
    case K_LAYER: Layer = key->vk; break;
    default:
        if (Repeats(key)) {
            SendVk(key->vk, key->shift);
            ActRepeatAt = now + HOLD_MS;
        } else {
            ActDone = FALSE;
        }
        break;
    }
    SetTimer(KbWindow, TIMER_ACT, 30, NULL);
    InvalidateRect(KbWindow, NULL, FALSE);
}

static void ActTick(void)
{
    if (ActRow < 0) {
        return;
    }
    const Key *key = KeyAt(ActRow, ActKey);
    ULONGLONG now = GetTickCount64();
    if (Repeats(key)) {
        if (now >= ActRepeatAt) {
            SendVk(key->vk, key->shift);
            ActRepeatAt = now + 60;
        }
    } else if (!ActDone && key->hold && now - ActSince >= HOLD_MS) {
        BOOL shift = ModShift;
        ModShift = FALSE;           // the digit, not its symbol
        SendVk(key->hold, FALSE);
        ModShift = shift;
        ActDone = TRUE;
        OneShotsOff();
        InvalidateRect(KbWindow, NULL, FALSE);
    }
}

static void ActEnd(BOOL cancel)
{
    if (ActRow >= 0 && !ActDone && !cancel) {
        const Key *key = KeyAt(ActRow, ActKey);
        SendVk(key->vk, key->shift);
        OneShotsOff();
    } else if (ActRow >= 0 && KeyAt(ActRow, ActKey)->kind == K_KEY) {
        OneShotsOff();              // after a repeating key or a long press
    }
    ActRow = ActKey = -1;
    if (KbWindow) {
        KillTimer(KbWindow, TIMER_ACT);
        InvalidateRect(KbWindow, NULL, FALSE);
    }
}

// ---- Drawing ----------------------------------------------------------------

static void KbFill(HDC dc, const RECT *r, int radius, COLORREF colour)
{
    HBRUSH brush = CreateSolidBrush(colour);
    HPEN pen = CreatePen(PS_SOLID, 1, colour);
    HGDIOBJ oldBrush = SelectObject(dc, brush), oldPen = SelectObject(dc, pen);
    RoundRect(dc, r->left, r->top, r->right, r->bottom, radius, radius);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

static void Line(HDC dc, int x0, int y0, int x1, int y1)
{
    MoveToEx(dc, x0, y0, NULL);
    LineTo(dc, x1, y1);
}

// Shift, backspace and enter are drawn, not text: no font on the Vita is
// sure to have all three.
static void DrawGlyph(HDC dc, const RECT *k, int glyph, COLORREF colour, BOOL filled)
{
    int cx = (k->left + k->right) / 2, cy = (k->top + k->bottom) / 2;
    int u = (k->bottom - k->top) / 6;
    HPEN pen = CreatePen(PS_SOLID, max(2, u / 3), colour);
    HBRUSH brush = CreateSolidBrush(colour);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBrush = SelectObject(dc, filled ? (HGDIOBJ)brush : GetStockObject(NULL_BRUSH));
    if (glyph == G_SHIFT) {
        POINT arrow[] = {{cx, cy - u - u / 2}, {cx + u + u / 2, cy}, {cx + u * 2 / 3, cy},
                         {cx + u * 2 / 3, cy + u + u / 3}, {cx - u * 2 / 3, cy + u + u / 3},
                         {cx - u * 2 / 3, cy}, {cx - u - u / 2, cy}};
        Polygon(dc, arrow, ARRAYSIZE(arrow));
    } else if (glyph == G_BACK) {
        POINT box[] = {{cx - u * 2, cy}, {cx - u, cy - u}, {cx + u * 2, cy - u}, {cx + u * 2, cy + u}, {cx - u, cy + u}};
        SelectObject(dc, GetStockObject(NULL_BRUSH));
        Polygon(dc, box, ARRAYSIZE(box));
        Line(dc, cx - u / 3, cy - u / 2, cx + u, cy + u / 2 + 1);
        Line(dc, cx + u, cy - u / 2, cx - u / 3, cy + u / 2 + 1);
    } else if (glyph == G_ENTER) {
        Line(dc, cx + u + u / 2, cy - u, cx + u + u / 2, cy + u / 3);
        Line(dc, cx + u + u / 2, cy + u / 3, cx - u - u / 2, cy + u / 3);
        Line(dc, cx - u - u / 2, cy + u / 3, cx - u * 2 / 3, cy - u / 3);
        Line(dc, cx - u - u / 2, cy + u / 3, cx - u * 2 / 3, cy + u);
    }
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(pen);
    DeleteObject(brush);
}

static void KbPaint(HDC dc, int width, int height)
{
    RECT all = {0, 0, width, height};
    SetBkColor(dc, KbBack);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &all, NULL, 0, NULL);
    SetBkMode(dc, TRANSPARENT);

    RECT size, move, hide;
    BarRect(width, 1, &size);
    BarRect(width, 2, &move);
    BarRect(width, 3, &hide);
    RECT hint = {KS(12), 0, size.left - KS(8), BarHeight()};
    SelectObject(dc, KbFontTiny);
    SetTextColor(dc, KbDim);
    DrawTextW(dc, L"A type (hold: number)   B backspace   X space   Y shift   L1 / R1 cursor   L2 symbols   "
                  L"Start enter   Select hide",
              -1, &hint, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    KbFill(dc, &size, KS(10), BarDown == 1 ? KbDown : KbSpecial);
    KbFill(dc, &move, KS(10), BarDown == 2 ? KbDown : KbSpecial);
    KbFill(dc, &hide, KS(10), BarDown == 3 ? KbDown : KbSpecial);
    SetTextColor(dc, KbText);
    DrawTextW(dc, KbSize == 0 ? L"Size: S" : KbSize == 1 ? L"Size: M" : L"Size: L", -1, &size,
              DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
    DrawTextW(dc, KbTop ? L"Move \x2193" : L"Move \x2191", -1, &move, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
    DrawTextW(dc, L"Hide", -1, &hide, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);

    int gap = KS(4);
    for (int r = 0; r < KB_ROWS; ++r) {
        for (int i = 0; i < RowCount[r]; ++i) {
            const Key *key = KeyAt(r, i);
            RECT k;
            KeyRect(width, height, r, i, &k);
            InflateRect(&k, -gap, -gap);
            BOOL letter = key->kind == K_KEY && key->vk >= 'A' && key->vk <= 'Z' && !key->shift && key->label[1] == 0;
            BOOL special = key->kind != K_KEY || key->glyph != G_TEXT || key->label[0] == 0 || key->label[1] != 0 ||
                           key->vk == VK_LEFT || key->vk == VK_RIGHT || key->vk == VK_UP || key->vk == VK_DOWN;
            BOOL space = key->kind == K_KEY && key->vk == VK_SPACE;
            BOOL on = (key->kind == K_SHIFT && (ModShift || Caps)) || (key->kind == K_CTRL && ModCtrl) ||
                      (key->kind == K_ALT && ModAlt) || (key->kind == K_WIN && ModWin);
            BOOL enter = key->glyph == G_ENTER;
            BOOL down = r == ActRow && i == ActKey;
            BOOL focus = r == FocusRow && i == FocusKey;
            BOOL pill = enter || key->kind == K_LAYER;
            COLORREF colour = down ? KbDown : (enter || on) ? KbAccent : (special && !space) ? KbSpecial : KbKey;
            KbFill(dc, &k, pill ? (k.bottom - k.top) : KS(10), colour);
            if (focus) {
                HPEN pen = CreatePen(PS_SOLID, KS(2), enter || on ? KbText : KbAccent);
                HGDIOBJ oldPen = SelectObject(dc, pen), oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
                int radius = pill ? (k.bottom - k.top) : KS(10);
                RoundRect(dc, k.left, k.top, k.right, k.bottom, radius, radius);
                SelectObject(dc, oldPen);
                SelectObject(dc, oldBrush);
                DeleteObject(pen);
            }
            COLORREF ink = (enter || on) && !down ? KbOnAccent : KbText;
            if (key->glyph != G_TEXT) {
                DrawGlyph(dc, &k, key->glyph, ink, key->glyph == G_SHIFT && (ModShift || Caps));
                if (key->glyph == G_SHIFT && Caps) {
                    int cx = (k.left + k.right) / 2, u = (k.bottom - k.top) / 6;
                    RECT bar = {cx - u * 2 / 3, k.bottom - u - u / 3, cx + u * 2 / 3 + 1, k.bottom - u};
                    KbFill(dc, &bar, 0, ink);
                }
                continue;
            }
            wchar_t upper[2] = {0, 0};
            const wchar_t *label = key->label;
            if (letter && (ModShift || Caps)) {
                upper[0] = (wchar_t)key->vk;
                label = upper;
            }
            SelectObject(dc, lstrlenW(label) > 1 ? KbFontSmall : KbFont);
            SetTextColor(dc, ink);
            DrawTextW(dc, label, -1, &k, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
            if (key->hold) {
                wchar_t digit[2] = {(wchar_t)key->hold, 0};
                RECT corner = {k.left, k.top + KS(2), k.right - KS(6), k.bottom};
                SelectObject(dc, KbFontTiny);
                SetTextColor(dc, KbDim);
                DrawTextW(dc, digit, -1, &corner, DT_SINGLELINE | DT_RIGHT | DT_TOP | DT_NOPREFIX);
            }
        }
    }
}

static void KbFonts(int rowHeight)
{
    HFONT *fonts[] = {&KbFont, &KbFontSmall, &KbFontTiny};
    int sizes[] = {rowHeight * 44 / 100, max(rowHeight * 27 / 100, KS(11)), max(rowHeight * 20 / 100, KS(10))};
    for (int i = 0; i < 3; ++i) {
        if (*fonts[i]) DeleteObject(*fonts[i]);
        *fonts[i] = CreateFontW(-sizes[i], 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY,
                                0, L"Segoe UI");
    }
}

// Across the screen the focused window is on: the bottom of it, or the top
// with the Move button.
static void Place(void)
{
    POINT origin = {0, 0};
    HWND foreground = GetForegroundWindow();
    HMONITOR monitor = foreground ? MonitorFromWindow(foreground, MONITOR_DEFAULTTOPRIMARY)
                                  : MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info = {.cbSize = sizeof(info)};
    GetMonitorInfoW(monitor, &info);
    RECT m = info.rcMonitor;
    // Onto that monitor first, so that the window's DPI is that monitor's.
    SetWindowPos(KbWindow, HWND_TOPMOST, m.left, m.top, 100, 100, SWP_NOACTIVATE);
    KbDpi = (int)GetDpiForWindow(KbWindow);
    if (KbDpi <= 0) KbDpi = 96;
    // Sized for the screen it is on (the panel at its scale, an HDMI or
    // DisplayPort monitor at its own): a share of the height, and no more
    // than rows of a comfortable key. The Size button picks one of three.
    static const int share[] = {36, 45, 56}, row[] = {60, 76, 96};
    int height = (m.bottom - m.top) * share[KbSize] / 100;
    int most = KB_ROWS * KS(row[KbSize]) + BarHeight() + KS(6);
    if (height > most) height = most;
    KbFonts((height - BarHeight() - KS(6)) / KB_ROWS);
    SetWindowPos(KbWindow, HWND_TOPMOST, m.left, KbTop ? m.top : m.bottom - height, m.right - m.left, height,
                 SWP_NOACTIVATE);
    InvalidateRect(KbWindow, NULL, FALSE);
}

// ---- The pad ----------------------------------------------------------------

static void MoveFocusRow(int direction)
{
    RECT client, from;
    GetClientRect(KbWindow, &client);
    KeyRect(client.right, client.bottom, FocusRow, FocusKey, &from);
    int centre = (from.left + from.right) / 2;
    int row = (FocusRow + direction + KB_ROWS) % KB_ROWS;
    int best = 0, bestDistance = 0x7fffffff;
    for (int i = 0; i < RowCount[row]; ++i) {
        RECT k;
        KeyRect(client.right, client.bottom, row, i, &k);
        int distance = centre < k.left ? k.left - centre : centre >= k.right ? centre - k.right + 1 : 0;
        if (distance < bestDistance) {
            bestDistance = distance;
            best = i;
        }
    }
    FocusRow = row;
    FocusKey = best;
}

void KeyboardPadTick(uint32_t controls, const int16_t axes[4])
{
    static uint32_t previous;
    static ULONGLONG repeatAt;
    static BOOL padHolds;       // A is what holds the key down
    ULONGLONG now = GetTickCount64();
    const int16_t threshold = 20000;

    uint32_t held = controls;
    if (axes[1] < -threshold) held |= VITAPAD_BTN_UP;
    if (axes[1] > threshold) held |= VITAPAD_BTN_DOWN;
    if (axes[0] < -threshold) held |= VITAPAD_BTN_LEFT;
    if (axes[0] > threshold) held |= VITAPAD_BTN_RIGHT;
    uint32_t pressed = held & ~previous, released = previous & ~held;
    previous = held;

    if (padHolds && (released & VITAPAD_BTN_A)) {
        padHolds = FALSE;
        ActEnd(FALSE);
    }
    // What repeats while held: the directions, backspace, space, the cursor.
    const uint32_t directions = VITAPAD_BTN_UP | VITAPAD_BTN_DOWN | VITAPAD_BTN_LEFT | VITAPAD_BTN_RIGHT;
    const uint32_t repeating = directions | VITAPAD_BTN_B | VITAPAD_BTN_X | VITAPAD_BTN_L1 | VITAPAD_BTN_R1;
    uint32_t act = pressed;
    if (pressed) {
        repeatAt = now + 400;
    } else if ((held & repeating) && now >= repeatAt) {
        act = held & repeating;
        repeatAt = now + 90;
    }
    if (!act) {
        return;
    }
    if ((act & directions) && padHolds) {
        padHolds = FALSE;       // moved off the key: it is not typed
        ActEnd(TRUE);
    }
    if (act & VITAPAD_BTN_UP) MoveFocusRow(-1);
    if (act & VITAPAD_BTN_DOWN) MoveFocusRow(1);
    if (act & VITAPAD_BTN_LEFT) FocusKey = (FocusKey + RowCount[FocusRow] - 1) % RowCount[FocusRow];
    if (act & VITAPAD_BTN_RIGHT) FocusKey = (FocusKey + 1) % RowCount[FocusRow];
    if (act & VITAPAD_BTN_B) SendVk(VK_BACK, FALSE);
    if (act & VITAPAD_BTN_X) SendVk(VK_SPACE, FALSE);
    if (act & VITAPAD_BTN_L1) SendVk(VK_LEFT, FALSE);
    if (act & VITAPAD_BTN_R1) SendVk(VK_RIGHT, FALSE);
    if (pressed & VITAPAD_BTN_Y) TapShift();
    if (pressed & VITAPAD_BTN_L2) Layer = Layer == 0 ? 1 : 0;
    if (pressed & VITAPAD_BTN_START) {
        SendVk(VK_RETURN, FALSE);
        OneShotsOff();
    }
    if ((pressed & VITAPAD_BTN_A) && ActRow < 0) {
        padHolds = TRUE;
        ActBegin(FocusRow, FocusKey);
    }
    if (pressed & VITAPAD_BTN_R3) {
        KbTop = !KbTop;
        Place();
    }
    if (pressed & VITAPAD_BTN_SELECT) {
        padHolds = FALSE;
        KeyboardShow(FALSE);
        return;
    }
    InvalidateRect(KbWindow, NULL, FALSE);
}

// ---- Touch and the mouse ----------------------------------------------------

static void PointerDown(int x, int y)
{
    RECT client, r;
    POINT p = {x, y};
    int row, index;
    GetClientRect(KbWindow, &client);
    for (int which = 1; which <= 3; ++which) {
        BarRect(client.right, which, &r);
        if (PtInRect(&r, p)) {
            BarDown = which;
            InvalidateRect(KbWindow, NULL, FALSE);
            return;
        }
    }
    if (ActRow < 0 && HitKey(x, y, &row, &index)) {
        ActBegin(row, index);
    }
}

static void PointerUp(void)
{
    int bar = BarDown;
    BarDown = 0;
    if (bar == 1) {
        KbSize = (KbSize + 1) % 3;
        DWORD value = (DWORD)KbSize;
        RegSetKeyValueW(HKEY_CURRENT_USER, KB_SETTINGS, L"KeyboardSize", REG_DWORD, &value, sizeof(value));
        Place();
    } else if (bar == 2) {
        KbTop = !KbTop;
        Place();
    } else if (bar == 3) {
        KeyboardShow(FALSE);
    } else {
        ActEnd(FALSE);
    }
}

static LRESULT CALLBACK KbProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        RECT client;
        HDC dc = BeginPaint(hwnd, &ps);
        GetClientRect(hwnd, &client);
        HDC memory = CreateCompatibleDC(dc);
        HBITMAP bitmap = CreateCompatibleBitmap(dc, client.right, client.bottom);
        HGDIOBJ old = SelectObject(memory, bitmap);
        KbPaint(memory, client.right, client.bottom);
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
        return MA_NOACTIVATE;
    case WM_POINTERDOWN: {
        // Touch: handled here, so that there is no wait for the press-and-
        // hold gesture before the mouse message would arrive.
        POINT p = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd, &p);
        PointerDown(p.x, p.y);
        return 0;
    }
    case WM_POINTERUP:
        PointerUp();
        return 0;
    case WM_POINTERUPDATE:
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        SetCapture(hwnd);
        PointerDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        PointerUp();
        return 0;
    case WM_TIMER:
        if (wParam == TIMER_ACT) {
            ActTick();
        }
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        if (KbVisible) {
            Place();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// ---- Outside ----------------------------------------------------------------

void KeyboardInit(HINSTANCE instance)
{
    WNDCLASSEXW wc = {.cbSize = sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = KbProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = KB_CLASS;
    RegisterClassExW(&wc);
    KbWindow = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, KB_CLASS, L"Vita Pro keyboard",
                               WS_POPUP, 0, 0, 100, 100, NULL, NULL, instance, NULL);
    DWORD value = 1, bytes = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, KB_SETTINGS, L"KeyboardSize", RRF_RT_REG_DWORD, NULL, &value, &bytes) ==
            ERROR_SUCCESS && value <= 2) {
        KbSize = (int)value;
    }
}

void KeyboardAutoShow(BOOL show)
{
    if (KbWindow == NULL || show == KbVisible) {
        return;
    }
    KbVisible = show;
    if (show) {
        OneShotsOff();
        Layer = 0;
        ActRow = ActKey = -1;
        BarDown = 0;
        Place();
        ShowWindow(KbWindow, SW_SHOWNOACTIVATE);
    } else {
        ActEnd(TRUE);
        ShowWindow(KbWindow, SW_HIDE);
    }
    KeyboardChanged();
}

void KeyboardShow(BOOL show)
{
    KeyboardFocusManual(show);
    KeyboardAutoShow(show);
}

void KeyboardToggle(void)
{
    KeyboardShow(!KbVisible);
}

// A picture of the keyboard for the previews (--render 8, 9, 10: the three
// layers).
int KeyboardRender(int layer, const wchar_t *path)
{
    int width = 1097, height = 340;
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
    KbDpi = 96;
    Layer = layer >= 0 && layer < KB_LAYERS ? layer : 0;
    KbFonts((height - BarHeight() - KS(6)) / KB_ROWS);
    KbPaint(dc, width, height);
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
    ReleaseDC(NULL, screen);
    return 0;
}
