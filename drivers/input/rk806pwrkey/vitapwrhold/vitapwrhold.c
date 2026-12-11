/*
 * vitapwrhold.c - VitaPowerKeyHold: shut Windows down when the power key is held
 *
 * A LocalSystem service installed by rk806pwrkey.inf (1.0.0.14; only its
 * version line changed in 1.0.0.15). It opens the power key's hold
 * interface (pwrkeyhold.h), keeps one IOCTL_PK_WAIT_HOLD pending on it and
 * sleeps; nothing runs until the driver completes that
 * request, which it does only for a hold it has confirmed with the PMIC
 * (LongPressMs, default 2 s). The service then starts a normal Windows power
 * off with InitiateShutdownW: the "Shutting down" screen, services stopped,
 * a User32 1074 event naming this program. It works at the lock screen and
 * with nobody signed in. No polling: it waits on the I/O and on Plug and
 * Play notifications (the interface arriving, the device being removed or
 * updated, when it closes its handle so that the update is not blocked).
 *
 * A tap never reaches the service: the driver reports taps to Windows as
 * the power button, whose action (PBUTTONACTION) is unchanged.
 *
 * Log: %SystemRoot%\VitaPowerKeyHold.log (kept below 64 KB).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsvc.h>
#include <winioctl.h>
#include <cfgmgr32.h>

#include "../pwrkeyhold.h"

#define SERVICE_NAME            L"VitaPowerKeyHold"
#define LOG_NAME                L"\\VitaPowerKeyHold.log"
#define LOG_LIMIT               (64 * 1024)
#define SHUTDOWN_COMMENT        L"Power key held (rk806pwrkey, VitaPowerKeyHold)"
/* "Other (Planned)": a deliberate power off, in event 1074. */
#define SHUTDOWN_REASON         (SHTDN_REASON_FLAG_PLANNED | SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER)
#define CLOSE_WAIT_MS           10000

static const GUID HoldInterface = PK_HOLD_INTERFACE_INIT;

static SERVICE_STATUS_HANDLE StatusHandle;
static HANDLE StopEvent;        /* manual: the service is stopping */
static HANDLE RescanEvent;      /* auto: an interface arrived, or a removal was called off */
static HANDLE CloseEvent;       /* auto: query-remove, close the handle */
static HANDLE ClosedEvent;      /* auto: the handle is closed (the callback waits for it) */
static HANDLE GoneEvent;        /* auto: the device is going or gone */
static HANDLE IoEvent;          /* manual: the pending IOCTL completed */
static HANDLE LogFile = INVALID_HANDLE_VALUE;

static HANDLE Device = INVALID_HANDLE_VALUE;
static HCMNOTIFICATION InterfaceNotify;
static HCMNOTIFICATION HandleNotify;
static OVERLAPPED Overlapped;
static BOOL Pending;
static PK_HOLD_EVENT Hold;
static WCHAR InterfaceList[2048];

/* ---------------------------------------------------------------- log */

static char *
PutText(char *p, const char *text)
{
    while (*text != '\0') {
        *p++ = *text++;
    }
    return p;
}

static char *
PutNumber(char *p, DWORD value, int width)
{
    char digits[10];
    int n = 0;

    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0 && n < 10);
    while (n < width) {
        digits[n++] = '0';
    }
    while (n > 0) {
        *p++ = digits[--n];
    }
    return p;
}

static void
OpenLog(void)
{
    static WCHAR path[MAX_PATH];
    static const WCHAR suffix[] = LOG_NAME;
    UINT length = GetWindowsDirectoryW(path, MAX_PATH);
    UINT i;

    if (length == 0 || length + ARRAYSIZE(suffix) > MAX_PATH) {
        return;
    }
    for (i = 0; i < ARRAYSIZE(suffix); i++) {
        path[length + i] = suffix[i];
    }
    /* Appended to, so that the lines from before a shutdown are still there after it. */
    LogFile = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, NULL);
    if (LogFile != INVALID_HANDLE_VALUE && GetFileSize(LogFile, NULL) > LOG_LIMIT) {
        CloseHandle(LogFile);
        LogFile = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    }
}

/* "2026-12-02 22:41:05 text name=value name=value" */
static void
Log(const char *text, const char *name1, DWORD value1, const char *name2, DWORD value2)
{
    static char line[200];
    SYSTEMTIME now;
    DWORD written;
    char *p = line;

    if (LogFile == INVALID_HANDLE_VALUE) {
        return;
    }
    GetLocalTime(&now);
    p = PutNumber(p, now.wYear, 4);
    *p++ = '-';
    p = PutNumber(p, now.wMonth, 2);
    *p++ = '-';
    p = PutNumber(p, now.wDay, 2);
    *p++ = ' ';
    p = PutNumber(p, now.wHour, 2);
    *p++ = ':';
    p = PutNumber(p, now.wMinute, 2);
    *p++ = ':';
    p = PutNumber(p, now.wSecond, 2);
    *p++ = ' ';
    p = PutText(p, text);
    if (name1 != NULL) {
        *p++ = ' ';
        p = PutText(p, name1);
        *p++ = '=';
        p = PutNumber(p, value1, 1);
    }
    if (name2 != NULL) {
        *p++ = ' ';
        p = PutText(p, name2);
        *p++ = '=';
        p = PutNumber(p, value2, 1);
    }
    *p++ = '\r';
    *p++ = '\n';
    WriteFile(LogFile, line, (DWORD)(p - line), &written, NULL);
    FlushFileBuffers(LogFile);
}

/* ----------------------------------------------------------- shutdown */

static DWORD
EnableShutdownPrivilege(void)
{
    HANDLE token;
    TOKEN_PRIVILEGES privileges;
    DWORD error;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return GetLastError();
    }
    privileges.PrivilegeCount = 1;
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (!LookupPrivilegeValueW(NULL, L"SeShutdownPrivilege", &privileges.Privileges[0].Luid)) {
        error = GetLastError();
    } else {
        SetLastError(ERROR_SUCCESS);
        AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL);
        error = GetLastError();
    }
    CloseHandle(token);
    return error;
}

/*
 * A power off, now. From a service every signed-in session is "another
 * user's", so SHUTDOWN_FORCE_OTHERS is needed or the call fails with
 * ERROR_SHUTDOWN_USERS_LOGGED_ON whenever someone is signed in: open apps
 * are told the session is ending and closed, as with a power button set to
 * shut down. Windows itself still shuts down in order.
 */
static void
ShutDown(void)
{
    static WCHAR comment[] = SHUTDOWN_COMMENT;
    DWORD error = EnableShutdownPrivilege();

    if (error != ERROR_SUCCESS) {
        Log("shutdown privilege", "error", error, NULL, 0);
    }
    error = InitiateShutdownW(NULL, comment, 0, SHUTDOWN_POWEROFF | SHUTDOWN_FORCE_OTHERS,
                              SHUTDOWN_REASON);
    Log("InitiateShutdownW", "error", error, NULL, 0);
    if (error != ERROR_SUCCESS && error != ERROR_SHUTDOWN_IN_PROGRESS) {
        /* The older call, with the same meaning. */
        error = InitiateSystemShutdownExW(NULL, comment, 0, TRUE, FALSE, SHUTDOWN_REASON)
                ? ERROR_SUCCESS : GetLastError();
        Log("InitiateSystemShutdownExW", "error", error, NULL, 0);
    }
}

/* ------------------------------------------------------- notifications */

static DWORD CALLBACK
InterfaceCallback(HCMNOTIFICATION notify, PVOID context, CM_NOTIFY_ACTION action,
                  PCM_NOTIFY_EVENT_DATA data, DWORD size)
{
    (void)notify;
    (void)context;
    (void)data;
    (void)size;
    if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL) {
        SetEvent(RescanEvent);
    }
    return ERROR_SUCCESS;
}

static DWORD CALLBACK
HandleCallback(HCMNOTIFICATION notify, PVOID context, CM_NOTIFY_ACTION action,
               PCM_NOTIFY_EVENT_DATA data, DWORD size)
{
    (void)notify;
    (void)context;
    (void)data;
    (void)size;
    switch (action) {
    case CM_NOTIFY_ACTION_DEVICEQUERYREMOVE:
        /* A driver update or removal: our open handle must not veto it. */
        SetEvent(CloseEvent);
        WaitForSingleObject(ClosedEvent, CLOSE_WAIT_MS);
        break;
    case CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED:
        SetEvent(RescanEvent);
        break;
    case CM_NOTIFY_ACTION_DEVICEREMOVEPENDING:
    case CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE:
        SetEvent(GoneEvent);
        break;
    default:
        break;
    }
    return ERROR_SUCCESS;
}

/* ------------------------------------------------------------- device */

static void
CloseDevice(void)
{
    DWORD bytes;

    if (Device == INVALID_HANDLE_VALUE) {
        return;
    }
    if (Pending) {
        CancelIoEx(Device, &Overlapped);
        GetOverlappedResult(Device, &Overlapped, &bytes, TRUE);
        Pending = FALSE;
        ResetEvent(IoEvent);
    }
    CloseHandle(Device);
    Device = INVALID_HANDLE_VALUE;
}

/* Not from HandleCallback: CM_Unregister_Notification waits for it. */
static void
ForgetDevice(void)
{
    if (HandleNotify != NULL) {
        CM_Unregister_Notification(HandleNotify);
        HandleNotify = NULL;
    }
}

static void
WaitForHold(void)
{
    ResetEvent(IoEvent);
    Overlapped.Internal = 0;
    Overlapped.InternalHigh = 0;
    Overlapped.Offset = 0;
    Overlapped.OffsetHigh = 0;
    Overlapped.hEvent = IoEvent;
    if (DeviceIoControl(Device, IOCTL_PK_WAIT_HOLD, NULL, 0, &Hold, sizeof(Hold), NULL, &Overlapped) ||
        GetLastError() == ERROR_IO_PENDING) {
        Pending = TRUE;     /* completed at once or later: IoEvent is set either way */
        return;
    }
    Log("IOCTL_PK_WAIT_HOLD failed; waiting for the device to come again", "error", GetLastError(),
        NULL, 0);
    CloseDevice();
    ForgetDevice();
}

static void
OpenDevice(void)
{
    CM_NOTIFY_FILTER filter;
    ULONG length = 0;
    CONFIGRET cr;

    if (Device != INVALID_HANDLE_VALUE) {
        return;
    }
    ForgetDevice();
    cr = CM_Get_Device_Interface_List_SizeW(&length, (LPGUID)&HoldInterface, NULL,
                                            CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || length <= 1 || length > ARRAYSIZE(InterfaceList)) {
        Log("no power key hold interface yet", "cr", cr, "length", length);
        return;
    }
    cr = CM_Get_Device_Interface_ListW((LPGUID)&HoldInterface, NULL, InterfaceList,
                                       ARRAYSIZE(InterfaceList), CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    if (cr != CR_SUCCESS || InterfaceList[0] == L'\0') {
        Log("no power key hold interface yet", "cr", cr, NULL, 0);
        return;
    }
    Device = CreateFileW(InterfaceList, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (Device == INVALID_HANDLE_VALUE) {
        Log("cannot open the power key", "error", GetLastError(), NULL, 0);
        return;
    }
    ZeroMemory(&filter, sizeof(filter));
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
    filter.u.DeviceHandle.hTarget = Device;
    cr = CM_Register_Notification(&filter, NULL, HandleCallback, &HandleNotify);
    if (cr != CR_SUCCESS) {
        /* Without it a driver update would need a restart; still works. */
        HandleNotify = NULL;
        Log("no removal notification for the power key", "cr", cr, NULL, 0);
    }
    Log("waiting for a power key hold", NULL, 0, NULL, 0);
    WaitForHold();
}

static BOOL
HoldIsReal(DWORD bytes)
{
    return bytes == sizeof(Hold) && Hold.Size == sizeof(Hold) && Hold.Version == PK_HOLD_EVENT_VERSION &&
           Hold.HeldMs >= PK_HOLD_MIN_MS && Hold.HeldMs >= Hold.LongPressMs;
}

static DWORD
Run(void)
{
    HANDLE events[] = { StopEvent, IoEvent, CloseEvent, GoneEvent, RescanEvent };
    CM_NOTIFY_FILTER filter;
    CONFIGRET cr;
    DWORD bytes, result;

    ZeroMemory(&filter, sizeof(filter));
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
    filter.u.DeviceInterface.ClassGuid = HoldInterface;
    cr = CM_Register_Notification(&filter, NULL, InterfaceCallback, &InterfaceNotify);
    if (cr != CR_SUCCESS) {
        Log("CM_Register_Notification failed", "cr", cr, NULL, 0);
        return ERROR_NOT_SUPPORTED;
    }
    OpenDevice();

    for (;;) {
        result = WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE, INFINITE);
        switch (result) {
        case WAIT_OBJECT_0:
            CloseDevice();
            ForgetDevice();
            CM_Unregister_Notification(InterfaceNotify);
            return ERROR_SUCCESS;

        case WAIT_OBJECT_0 + 1:
            if (!Pending) {
                ResetEvent(IoEvent);
                break;
            }
            Pending = FALSE;
            if (!GetOverlappedResult(Device, &Overlapped, &bytes, FALSE)) {
                /* Cancelled (the device went) or failed: wait for it to come again. */
                Log("hold request ended", "error", GetLastError(), NULL, 0);
                CloseDevice();
                ForgetDevice();
                break;
            }
            if (HoldIsReal(bytes)) {
                Log("power key held: shutting down", "held_ms", Hold.HeldMs, "holds", Hold.Holds);
                ShutDown();
            } else {
                Log("ignored a hold report that does not add up", "bytes", bytes, "held_ms", Hold.HeldMs);
            }
            WaitForHold();
            break;

        case WAIT_OBJECT_0 + 2:
            Log("power key query-remove: closing", NULL, 0, NULL, 0);
            CloseDevice();
            SetEvent(ClosedEvent);
            break;

        case WAIT_OBJECT_0 + 3:
            CloseDevice();
            ForgetDevice();
            break;

        case WAIT_OBJECT_0 + 4:
            OpenDevice();
            break;

        default:
            return GetLastError();
        }
    }
}

/* ------------------------------------------------------------ service */

static void
ReportServiceState(DWORD state, DWORD error)
{
    SERVICE_STATUS status;

    ZeroMemory(&status, sizeof(status));
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    status.dwWin32ExitCode = error;
    if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING) {
        status.dwCheckPoint = 1;
        status.dwWaitHint = 3000;
    }
    SetServiceStatus(StatusHandle, &status);
}

static DWORD WINAPI
ServiceControl(DWORD control, DWORD event, LPVOID eventData, LPVOID context)
{
    (void)event;
    (void)eventData;
    (void)context;

    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        ReportServiceState(SERVICE_STOP_PENDING, ERROR_SUCCESS);
        SetEvent(StopEvent);
        return ERROR_SUCCESS;
    case SERVICE_CONTROL_INTERROGATE:
        return ERROR_SUCCESS;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static void WINAPI
ServiceMain(DWORD argc, LPWSTR *argv)
{
    DWORD error;

    (void)argc;
    (void)argv;

    StatusHandle = RegisterServiceCtrlHandlerExW(SERVICE_NAME, ServiceControl, NULL);
    if (StatusHandle == NULL) {
        return;
    }
    ReportServiceState(SERVICE_START_PENDING, ERROR_SUCCESS);
    OpenLog();
    Log("start, version 1.0.0.15", NULL, 0, NULL, 0);
    StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    RescanEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    CloseEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    ClosedEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    GoneEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    IoEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (StopEvent == NULL || RescanEvent == NULL || CloseEvent == NULL || ClosedEvent == NULL ||
        GoneEvent == NULL || IoEvent == NULL) {
        error = ERROR_NOT_ENOUGH_MEMORY;
    } else {
        ReportServiceState(SERVICE_RUNNING, ERROR_SUCCESS);
        error = Run();
    }
    Log("stop", "error", error, NULL, 0);
    /* The process keeps the event handles until it exits: a late callback may still set one. */
    if (LogFile != INVALID_HANDLE_VALUE) {
        CloseHandle(LogFile);
        LogFile = INVALID_HANDLE_VALUE;
    }
    ReportServiceState(SERVICE_STOPPED, error);
}

#ifdef VITA_SERVICE_NO_CRT
void
ServiceEntry(void)
#else
int
wmain(void)
#endif
{
    SERVICE_TABLE_ENTRYW table[] = {
        { SERVICE_NAME, ServiceMain },
        { NULL, NULL }
    };
    DWORD error = StartServiceCtrlDispatcherW(table) ? ERROR_SUCCESS : GetLastError();
#ifdef VITA_SERVICE_NO_CRT
    ExitProcess(error);
#else
    return (int)error;
#endif
}
