// SPDX-License-Identifier: BSD-2-Clause-Patent

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsvc.h>

#include "../../include/VitaUsbPort.h"

#define SERVICE_NAME L"VitaUsbCPower"
#define LOG_NAME L"\\VitaUsbCPower.log"
#define PORT_GUID L"{3cd950e1-0d53-49d8-ab2c-e8614b1579cf}"
#define POLL_INTERVAL_MS 250U
// Each poll is a firmware call that runs several I2C transfers, so poll
// only as fast as the port's state needs.
#define POLL_IDLE_MS 500U       // nothing attached: the firmware is looking for a device
#define POLL_CHARGING_MS 1000U  // a charger is attached
#define POLL_ABSENT_MS 2000U    // the firmware has no port to report
#define LOG_INTERVAL_MS 15000U
#define ACTIVE_CONTROLS (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_POWEREVENT)

static SERVICE_STATUS_HANDLE StatusHandle;
static HANDLE StopEvent;
static HANDLE WakeEvent;
static volatile LONG Awake = TRUE;
static HANDLE LogFile = INVALID_HANDLE_VALUE;

static DWORD EnableFirmwarePrivilege(void)
{
    HANDLE token;
    TOKEN_PRIVILEGES privileges;
    DWORD error;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return GetLastError();
    }

    privileges.PrivilegeCount = 1;
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (!LookupPrivilegeValueW(NULL, L"SeSystemEnvironmentPrivilege", &privileges.Privileges[0].Luid)) {
        error = GetLastError();
    } else {
        SetLastError(ERROR_SUCCESS);
        AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL);
        error = GetLastError();
    }

    CloseHandle(token);
    return error;
}

static void OpenLog(void)
{
    static WCHAR path[MAX_PATH];
    UINT length = GetWindowsDirectoryW(path, ARRAYSIZE(path));
    static const WCHAR suffix[] = LOG_NAME;

    if (length == 0 || length + ARRAYSIZE(suffix) > ARRAYSIZE(path)) {
        return;
    }

    for (UINT i = 0; i < ARRAYSIZE(suffix); ++i) {
        path[length + i] = suffix[i];
    }

    // A new log on each boot preserves only the run being diagnosed.
    LogFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

static void LogStatus(const char *operation, DWORD error, const VITA_USB_PORT_STATUS *sample)
{
    static char line[160];
    static const char digits[] = "0123456789abcdef";
    const char *labels[] = { " ms=", " error=", " version=", " state=", " reason=", " cc=", " refreshes=" };
    DWORD fields[] = { GetTickCount(), error, sample->Version, sample->State,
                       sample->Reason, sample->BootCc, sample->Refreshes };
    DWORD offset = 0;
    DWORD written;

    if (LogFile == INVALID_HANDLE_VALUE) {
        return;
    }

    while (*operation != '\0') {
        line[offset++] = *operation++;
    }
    for (UINT i = 0; i < ARRAYSIZE(fields); ++i) {
        for (const char *label = labels[i]; *label != '\0'; ++label) {
            line[offset++] = *label;
        }
        for (int shift = 28; shift >= 0; shift -= 4) {
            line[offset++] = digits[(fields[i] >> shift) & 15];
        }
    }

    line[offset++] = '\r';
    line[offset++] = '\n';
    WriteFile(LogFile, line, offset, &written, NULL);
    FlushFileBuffers(LogFile);
}

static DWORD ReadPort(LPCWSTR name, VITA_USB_PORT_STATUS *sample)
{
    DWORD length = GetFirmwareEnvironmentVariableW(name, PORT_GUID, sample, sizeof(*sample));
    if (length == 0) {
        return GetLastError();
    }
    if (length != sizeof(*sample) || sample->Version != VITA_USB_PORT_VERSION) {
        return ERROR_REVISION_MISMATCH;
    }
    return ERROR_SUCCESS;
}

static void ReportServiceState(DWORD state, DWORD error)
{
    SERVICE_STATUS status = {0};

    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwControlsAccepted = state == SERVICE_RUNNING ? ACTIVE_CONTROLS : 0;
    status.dwWin32ExitCode = error;
    if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING) {
        status.dwCheckPoint = 1;
        status.dwWaitHint = 3000;
    }
    SetServiceStatus(StatusHandle, &status);
}

static DWORD WINAPI ServiceControl(DWORD control, DWORD event, LPVOID eventData, LPVOID context)
{
    (void)eventData;
    (void)context;

    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        ReportServiceState(SERVICE_STOP_PENDING, ERROR_SUCCESS);
        SetEvent(StopEvent);
        return ERROR_SUCCESS;

    case SERVICE_CONTROL_POWEREVENT:
        if (event == PBT_APMSUSPEND || event == PBT_APMRESUMEAUTOMATIC) {
            InterlockedExchange(&Awake, event == PBT_APMRESUMEAUTOMATIC);
            SetEvent(WakeEvent);
        }
        return ERROR_SUCCESS;

    case SERVICE_CONTROL_INTERROGATE:
        return ERROR_SUCCESS;

    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static void StopSourcing(void)
{
    VITA_USB_PORT_STATUS sample = {0};
    DWORD error = ReadPort(VITA_USB_PORT_STOP_NAME, &sample);

    LogStatus("stop", error, &sample);
}

// Qualifying, verifying and sourcing VBUS keep the fast rate: the firmware
// advances and checks those states only when it is polled.
static DWORD PollInterval(DWORD error, const VITA_USB_PORT_STATUS *sample)
{
    if (error != ERROR_SUCCESS || sample->State == VITA_USB_PORT_UNAVAILABLE) {
        return POLL_ABSENT_MS;
    }
    if (sample->State == VITA_USB_PORT_SINK && sample->Reason == VITA_USB_PORT_EXTERNAL_VBUS) {
        return POLL_CHARGING_MS;
    }
    if (sample->State == VITA_USB_PORT_SINK || sample->State == VITA_USB_PORT_WAIT_RD) {
        return POLL_IDLE_MS;
    }
    return POLL_INTERVAL_MS;
}

static DWORD PollPort(void)
{
    HANDLE events[] = { StopEvent, WakeEvent };
    DWORD lastLog = 0;
    DWORD lastError = ERROR_UNIDENTIFIED_ERROR;
    DWORD lastState = VITA_USB_PORT_UNAVAILABLE;
    DWORD interval = POLL_INTERVAL_MS;
    BOOLEAN polling = FALSE;

    for (;;) {
        BOOL awake = InterlockedCompareExchange(&Awake, 0, 0) != 0;
        if (awake) {
            VITA_USB_PORT_STATUS sample = {0};
            DWORD error = ReadPort(VITA_USB_PORT_VARIABLE_NAME, &sample);
            interval = PollInterval(error, &sample);
            DWORD now = GetTickCount();
            BOOL sourcing = sample.State == VITA_USB_PORT_SOURCE;
            BOOL wasSourcing = lastState == VITA_USB_PORT_SOURCE;

            if (!polling || now - lastLog >= LOG_INTERVAL_MS ||
                ((error != lastError || sourcing != wasSourcing) && now - lastLog >= 1000)) {
                LogStatus("poll", error, &sample);
                lastLog = now;
                lastError = error;
                lastState = sample.State;
            }
            polling = TRUE;
        } else if (polling) {
            StopSourcing();
            polling = FALSE;
        }

        DWORD result = WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE,
                                              awake ? interval : INFINITE);
        if (result == WAIT_OBJECT_0 || result == WAIT_FAILED) {
            DWORD error = result == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
            if (polling) {
                StopSourcing();
            }
            return error;
        }
    }
}

static void WINAPI ServiceMain(DWORD argc, LPWSTR *argv)
{
    (void)argc;
    (void)argv;

    StatusHandle = RegisterServiceCtrlHandlerExW(SERVICE_NAME, ServiceControl, NULL);
    if (StatusHandle == NULL) {
        return;
    }

    ReportServiceState(SERVICE_START_PENDING, ERROR_SUCCESS);
    OpenLog();
    DWORD error = EnableFirmwarePrivilege();
    VITA_USB_PORT_STATUS sample = {0};
    LogStatus("start", error, &sample);
    if (error == ERROR_SUCCESS) {
        StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        WakeEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (StopEvent == NULL || WakeEvent == NULL) {
            error = ERROR_NOT_ENOUGH_MEMORY;
        } else {
            ReportServiceState(SERVICE_RUNNING, ERROR_SUCCESS);
            error = PollPort();
        }
    }

    // The process owns the event handles until exit so an in-flight SCM
    // control callback cannot signal a closed handle.
    if (LogFile != INVALID_HANDLE_VALUE) {
        CloseHandle(LogFile);
    }
    ReportServiceState(SERVICE_STOPPED, error);
}

#ifdef VITA_SERVICE_NO_CRT
void ServiceEntry(void)
#else
int wmain(void)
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
