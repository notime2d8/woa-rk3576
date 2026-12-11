// SPDX-License-Identifier: GPL-2.0-only
#include "vitacontrol.h"
#include <objbase.h>
#include <oleauto.h>
#include <UIAutomationClient.h>
#include <string.h>

#define FOCUS_SETTINGS L"Software\\VitaControl"
#define FOCUS_SETTING L"KeyboardAutoOnTouch"
#define TOUCH_SIGNATURE 0xff515700u
#define TOUCH_SIGNATURE_MASK 0xffffff00u
#define TOUCH_FLAG 0x80u
#define TOUCH_INTERVAL_MS 60
#define TOUCH_MAX_AGE_MS 450
#define MAX_RUNTIME_ID 64

typedef struct {
    HWND foreground;
    BOOL valid, editable;
    RECT bounds;
    LONG idCount;
    int id[MAX_RUNTIME_ID];
} FocusSnapshot;

static HWND MainWindow;
static HHOOK MouseHook;
static HANDLE TouchThread;
static DWORD TouchThreadId;
static HINSTANCE HookInstance;
#define TM_TOUCH_HOOK WM_APP // thread message to TouchHookThread: wParam = hook on or off
static HWINEVENTHOOK ForegroundHook;
static HANDLE ChangeEvent, StopEvent, Worker;
static SRWLOCK SharedLock = SRWLOCK_INIT;
static FocusSnapshot Pending, Current;
static BOOL ResultPosted;
static LONG Enabled;
static BOOL AutoOpened, Suppressed;
static struct {
    HWND target;
    POINT point;
    ULONGLONG tick;
} Touch;

static void RequestSnapshot(void)
{
    AcquireSRWLockShared(&SharedLock);
    if (ChangeEvent && InterlockedCompareExchange(&Enabled, 0, 0)) {
        SetEvent(ChangeEvent);
    }
    ReleaseSRWLockShared(&SharedLock);
}

static ULONG STDMETHODCALLTYPE HandlerAddRef(IUIAutomationFocusChangedEventHandler *self)
{
    // The handler lives for the process.
    return 1;
}

static ULONG STDMETHODCALLTYPE HandlerRelease(IUIAutomationFocusChangedEventHandler *self)
{
    return 1;
}

static HRESULT STDMETHODCALLTYPE HandlerQuery(IUIAutomationFocusChangedEventHandler *self,
                                               REFIID iid, void **result)
{
    *result = NULL;
    if (!IsEqualIID(iid, &IID_IUnknown) && !IsEqualIID(iid, &IID_IUIAutomationFocusChangedEventHandler)) {
        return E_NOINTERFACE;
    }
    *result = self;
    IUIAutomationFocusChangedEventHandler_AddRef(self);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE HandlerFocus(IUIAutomationFocusChangedEventHandler *self,
                                               IUIAutomationElement *sender)
{
    // Sample the current focus on the MTA worker. Event callbacks can arrive out of order.
    RequestSnapshot();
    return S_OK;
}

static IUIAutomationFocusChangedEventHandlerVtbl HandlerVtbl = {
    HandlerQuery, HandlerAddRef, HandlerRelease, HandlerFocus
};
static IUIAutomationFocusChangedEventHandler Handler = { &HandlerVtbl };

static BOOL ReadIdentity(IUIAutomationElement *element, FocusSnapshot *focus)
{
    SAFEARRAY *ids = NULL;
    if (FAILED(IUIAutomationElement_GetRuntimeId(element, &ids)) || !ids) {
        return FALSE;
    }
    LONG first, last;
    int *data = NULL;
    if (SafeArrayGetDim(ids) == 1 && SafeArrayGetElemsize(ids) == sizeof(*data) &&
        SUCCEEDED(SafeArrayGetLBound(ids, 1, &first)) && SUCCEEDED(SafeArrayGetUBound(ids, 1, &last)) &&
        last >= first && (int64_t)last - first < MAX_RUNTIME_ID &&
        SUCCEEDED(SafeArrayAccessData(ids, (void **)&data))) {
        focus->idCount = last - first + 1;
        memcpy(focus->id, data, (size_t)focus->idCount * sizeof(*data));
        SafeArrayUnaccessData(ids);
    }
    SafeArrayDestroy(ids);
    return focus->idCount != 0;
}

static BOOL IsEditable(IUIAutomationElement *element)
{
    CONTROLTYPEID type = 0;
    BOOL enabled = FALSE, focused = FALSE;
    if (FAILED(IUIAutomationElement_get_CurrentIsEnabled(element, &enabled)) || !enabled ||
        FAILED(IUIAutomationElement_get_CurrentHasKeyboardFocus(element, &focused)) || !focused ||
        FAILED(IUIAutomationElement_get_CurrentControlType(element, &type))) {
        return FALSE;
    }

    if (type == UIA_EditControlTypeId || type == UIA_ComboBoxControlTypeId || type == UIA_DocumentControlTypeId) {
        IUIAutomationValuePattern *value = NULL;
        if (SUCCEEDED(IUIAutomationElement_GetCurrentPatternAs(element, UIA_ValuePatternId,
                &IID_IUIAutomationValuePattern, (void **)&value)) && value) {
            BOOL readOnly = TRUE;
            HRESULT hr = IUIAutomationValuePattern_get_CurrentIsReadOnly(value, &readOnly);
            IUIAutomationValuePattern_Release(value);
            if (SUCCEEDED(hr)) {
                return !readOnly;
            }
        }
    }
    if (type != UIA_EditControlTypeId && type != UIA_DocumentControlTypeId &&
        type != UIA_CustomControlTypeId) {
        return FALSE;
    }

    IUIAutomationTextPattern *text = NULL;
    if (FAILED(IUIAutomationElement_GetCurrentPatternAs(element, UIA_TextPatternId,
            &IID_IUIAutomationTextPattern, (void **)&text)) || !text) {
        return FALSE;
    }
    IUIAutomationTextRange *document = NULL;
    BOOL writable = FALSE;
    if (SUCCEEDED(IUIAutomationTextPattern_get_DocumentRange(text, &document)) && document) {
        VARIANT readOnly;
        VariantInit(&readOnly);
        HRESULT hr = IUIAutomationTextRange_GetAttributeValue(document, UIA_IsReadOnlyAttributeId, &readOnly);
        writable = SUCCEEDED(hr) && V_VT(&readOnly) == VT_BOOL && V_BOOL(&readOnly) == VARIANT_FALSE;
        VariantClear(&readOnly);
        IUIAutomationTextRange_Release(document);
    }
    IUIAutomationTextPattern_Release(text);
    return writable;
}

static FocusSnapshot Snapshot(IUIAutomation *automation)
{
    FocusSnapshot focus = {.foreground = GetForegroundWindow()};
    DWORD pid = 0;
    GetWindowThreadProcessId(focus.foreground, &pid);
    if (!pid || pid == GetCurrentProcessId()) {
        focus.valid = TRUE;
        return focus;
    }

    IUIAutomationElement *element = NULL;
    if (SUCCEEDED(IUIAutomation_GetFocusedElement(automation, &element)) && element) {
        int elementPid = 0;
        // Chromium and other multiprocess providers can use a different PID.
        // The foreground HWND is sampled both before and after the UIA query.
        if (SUCCEEDED(IUIAutomationElement_get_CurrentProcessId(element, &elementPid)) &&
            elementPid != (int)GetCurrentProcessId()) {
            focus.valid = ReadIdentity(element, &focus);
            focus.editable = focus.valid && IsEditable(element);
            if (focus.editable) {
                IUIAutomationElement_get_CurrentBoundingRectangle(element, &focus.bounds);
            }
        }
        IUIAutomationElement_Release(element);
    }
    if (focus.foreground != GetForegroundWindow()) {
        focus.valid = FALSE;
    }
    return focus;
}

static DWORD WINAPI FocusThread(void *unused)
{
    if (FAILED(CoInitializeEx(NULL, COINIT_MULTITHREADED))) {
        OutputDebugStringW(L"VitaControl: touch keyboard COM initialization failed.\n");
        return 1;
    }
    IUIAutomation *automation = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_CUIAutomation8, NULL, CLSCTX_INPROC_SERVER, &IID_IUIAutomation,
                                  (void **)&automation);
    if (FAILED(hr)) {
        OutputDebugStringW(L"VitaControl: could not create UI Automation client.\n");
        CoUninitialize();
        return 1;
    }
    IUIAutomation2 *automation2 = NULL;
    if (SUCCEEDED(IUIAutomation_QueryInterface(automation, &IID_IUIAutomation2, (void **)&automation2))) {
        IUIAutomation2_put_ConnectionTimeout(automation2, 400);
        IUIAutomation2_put_TransactionTimeout(automation2, 500);
        IUIAutomation2_Release(automation2);
    }
    hr = IUIAutomation_AddFocusChangedEventHandler(automation, NULL, &Handler);
    if (FAILED(hr)) {
        OutputDebugStringW(L"VitaControl: could not subscribe to UI Automation focus.\n");
    }
    const HANDLE events[] = {StopEvent, ChangeEvent};
    while (WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        FocusSnapshot focus = Snapshot(automation);
        AcquireSRWLockExclusive(&SharedLock);
        Pending = focus;
        if (!ResultPosted) {
            ResultPosted = PostMessageW(MainWindow, WM_APP_KEYBOARD_FOCUS, 0, 0);
        }
        ReleaseSRWLockExclusive(&SharedLock);
    }
    if (SUCCEEDED(hr)) {
        IUIAutomation_RemoveFocusChangedEventHandler(automation, &Handler);
    }
    IUIAutomation_Release(automation);
    CoUninitialize();
    return 0;
}

static void CALLBACK ForegroundChanged(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
                                       LONG object, LONG child, DWORD thread, DWORD time)
{
    if (Enabled) {
        RequestSnapshot();
    }
}

// Runs on TouchHookThread, never on the window's thread: Windows drops a
// low-level hook whose thread does not answer in time, and every mouse and
// touch event in the system waits for this callback (see HookThread in
// main.c). It only recognises a touch-promoted button press and hands the
// point to the window.
static LRESULT CALLBACK TouchMouse(int code, WPARAM message, LPARAM data)
{
    if (code == HC_ACTION && message == WM_LBUTTONDOWN && InterlockedCompareExchange(&Enabled, 0, 0)) {
        const MSLLHOOKSTRUCT *mouse = (const MSLLHOOKSTRUCT *)data;
        if ((mouse->dwExtraInfo & TOUCH_SIGNATURE_MASK) == TOUCH_SIGNATURE &&
            (mouse->dwExtraInfo & TOUCH_FLAG)) {
            PostMessageW(MainWindow, WM_APP_KEYBOARD_TOUCH, (WPARAM)(INT_PTR)mouse->pt.x,
                         (LPARAM)(INT_PTR)mouse->pt.y);
        }
    }
    return CallNextHookEx(NULL, code, message, data);
}

// The hook is installed only while the setting is on, so that an app with
// the setting off costs the system's mouse path nothing.
static DWORD WINAPI TouchHookThread(void *unused)
{
    MSG msg;
    PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE); // make the queue before the first post
    if (InterlockedCompareExchange(&Enabled, 0, 0)) {
        MouseHook = SetWindowsHookExW(WH_MOUSE_LL, TouchMouse, HookInstance, 0);
        if (!MouseHook) {
            OutputDebugStringW(L"VitaControl: touch mouse hook unavailable.\n");
        }
    }
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.hwnd == NULL && msg.message == TM_TOUCH_HOOK) {
            if (msg.wParam && !MouseHook) {
                MouseHook = SetWindowsHookExW(WH_MOUSE_LL, TouchMouse, HookInstance, 0);
            } else if (!msg.wParam && MouseHook) {
                UnhookWindowsHookEx(MouseHook);
                MouseHook = NULL;
            }
        }
    }
    if (MouseHook) {
        UnhookWindowsHookEx(MouseHook);
        MouseHook = NULL;
    }
    return 0;
}

// WM_APP_KEYBOARD_TOUCH, on the window's thread: a touch went down at (x, y).
void KeyboardFocusTouch(int x, int y)
{
    POINT point = {x, y};
    Touch.target = NULL;
    if (!Enabled) {
        return;
    }
    HWND target = GetAncestor(WindowFromPoint(point), GA_ROOT);
    DWORD pid = 0;
    GetWindowThreadProcessId(target, &pid);
    if (pid && pid != GetCurrentProcessId()) {
        Touch.target = target;
        Touch.point = point;
        Touch.tick = GetTickCount64();
        SetTimer(MainWindow, TIMER_KEYBOARD_FOCUS, TOUCH_INTERVAL_MS, NULL);
        RequestSnapshot();
    }
}

void KeyboardFocusStart(HWND window, HINSTANCE instance)
{
    MainWindow = window;
    DWORD value = 1, size = sizeof(value);
    RegGetValueW(HKEY_CURRENT_USER, FOCUS_SETTINGS, FOCUS_SETTING, RRF_RT_REG_DWORD, NULL, &value, &size);
    InterlockedExchange(&Enabled, value != 0);
    StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    ChangeEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (StopEvent && ChangeEvent) {
        Worker = CreateThread(NULL, 0, FocusThread, NULL, 0, NULL);
    }
    if (Worker) {
        HookInstance = instance;
        TouchThread = CreateThread(NULL, 0, TouchHookThread, NULL, 0, &TouchThreadId);
        ForegroundHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                                       NULL, ForegroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
        RequestSnapshot();
    }
}

BOOL KeyboardFocusEnabled(void)
{
    return Enabled;
}

BOOL KeyboardFocusSetEnabled(BOOL enabled)
{
    DWORD value = enabled != 0;
    if (RegSetKeyValueW(HKEY_CURRENT_USER, FOCUS_SETTINGS, FOCUS_SETTING,
                       REG_DWORD, &value, sizeof(value)) != ERROR_SUCCESS) {
        return FALSE;
    }
    InterlockedExchange(&Enabled, enabled != 0);
    Touch.target = NULL;
    if (TouchThread) {
        PostThreadMessageW(TouchThreadId, TM_TOUCH_HOOK, enabled != 0, 0);
    }
    if (!enabled && AutoOpened) {
        AutoOpened = FALSE;
        KeyboardAutoShow(FALSE);
    }
    if (enabled) {
        RequestSnapshot();
    }
    return TRUE;
}

void KeyboardFocusTimer(void)
{
    if (!Touch.target || GetTickCount64() - Touch.tick > TOUCH_MAX_AGE_MS) {
        Touch.target = NULL;
        KillTimer(MainWindow, TIMER_KEYBOARD_FOCUS);
        return;
    }
    RequestSnapshot();
}

void KeyboardFocusManual(BOOL show)
{
    AutoOpened = FALSE;
    if (!show) {
        Suppressed = Current.valid && Current.idCount != 0;
        Touch.target = NULL;
    }
}

void KeyboardFocusChanged(void)
{
    AcquireSRWLockExclusive(&SharedLock);
    FocusSnapshot next = Pending;
    ResultPosted = FALSE;
    ReleaseSRWLockExclusive(&SharedLock);
    HWND foreground = GetForegroundWindow();
    if (!Enabled || next.foreground != foreground) {
        return;
    }
    if (!next.valid) {
        if (AutoOpened && Current.foreground != foreground) {
            AutoOpened = FALSE;
            KeyboardAutoShow(FALSE);
        }
        return;
    }
    BOOL same = Current.foreground == next.foreground && Current.idCount == next.idCount &&
                memcmp(Current.id, next.id, (size_t)next.idCount * sizeof(next.id[0])) == 0;
    if (!same) {
        Suppressed = FALSE;
    }
    Current = next;
    BOOL touched = next.editable && !Suppressed && Touch.target && Touch.target == GetAncestor(foreground, GA_ROOT) &&
                   GetTickCount64() - Touch.tick <= TOUCH_MAX_AGE_MS && PtInRect(&next.bounds, Touch.point);
    // Close only when focus is no longer in a text field: moving on to another
    // field (Tab on this keyboard, a search box that hands over to its results
    // window) keeps the keyboard the user is typing on.
    if (AutoOpened && !next.editable) {
        AutoOpened = FALSE;
        KeyboardAutoShow(FALSE);
    }
    if (touched) {
        Touch.target = NULL;
        if (!KeyboardVisible()) {
            AutoOpened = TRUE;
            KeyboardAutoShow(TRUE);
        }
    }
}

void KeyboardFocusStop(void)
{
    if (TouchThread) {
        PostThreadMessageW(TouchThreadId, WM_QUIT, 0, 0);
        WaitForSingleObject(TouchThread, 1000);
        CloseHandle(TouchThread);
        TouchThread = NULL;
    }
    if (ForegroundHook) { UnhookWinEvent(ForegroundHook); }
    if (Worker) {
        SetEvent(StopEvent);
        DWORD stopped = WaitForSingleObject(Worker, 1500);
        CloseHandle(Worker);
        if (stopped != WAIT_OBJECT_0) {
            // An unresponsive UIA provider can outlive the GUI's exit deadline.
            // Process teardown will close the handles still accessible to the worker.
            return;
        }
    }
    AcquireSRWLockExclusive(&SharedLock);
    if (ChangeEvent) { CloseHandle(ChangeEvent); ChangeEvent = NULL; }
    ReleaseSRWLockExclusive(&SharedLock);
    if (StopEvent) { CloseHandle(StopEvent); }
}
