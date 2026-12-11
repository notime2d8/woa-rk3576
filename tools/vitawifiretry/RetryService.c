// SPDX-License-Identifier: BSD-2-Clause-Patent

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsvc.h>
#include <cfg.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <string.h>

#define SERVICE_NAME L"VitaWiFiRetry"
#define FIRST_RETRY_MS 180000ULL
#define LAST_RETRY_MS 300000ULL
#define DEVICE_NOT_READY 0xc00000a3UL

static WCHAR DeviceId[] = L"PCI\\VEN_10EC&DEV_B852&SUBSYS_B85210EC&REV_00\\4&afa0b5f&0&0000";
static const char Parameters[] = "SYSTEM\\CurrentControlSet\\Services\\rtw89win\\Parameters";
static SERVICE_STATUS_HANDLE StatusHandle;
static HANDLE StopEvent;
static HANDLE LogFile = INVALID_HANDLE_VALUE;

static void Log(const char *message)
{
    DWORD written;

    if (LogFile != INVALID_HANDLE_VALUE) {
        WriteFile(LogFile, message, (DWORD)strlen(message), &written, NULL);
        FlushFileBuffers(LogFile);
    }
}

static BOOL RegistryGuardAllowsRetry(void)
{
    static char savedLog[65537];
    static const char signature[] = "guard: registry still not writable";
    DWORD running;
    DWORD attempts;
    DWORD size = sizeof(running);

    if (RegGetValueA(HKEY_LOCAL_MACHINE, Parameters, "ArmRunning", RRF_RT_REG_DWORD,
                     NULL, &running, &size) != ERROR_SUCCESS || running != 0) {
        return FALSE;
    }
    size = sizeof(attempts);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, Parameters, "BootAttempts", RRF_RT_REG_DWORD,
                     NULL, &attempts, &size) != ERROR_SUCCESS || attempts >= 2) {
        return FALSE;
    }
    size = sizeof(savedLog) - 1;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, Parameters, "SavedLog", RRF_RT_REG_BINARY,
                     NULL, savedLog, &size) != ERROR_SUCCESS) {
        return FALSE;
    }
    for (DWORD offset = 0; offset + sizeof(signature) - 1 <= size; ++offset) {
        DWORD index = 0;

        while (index < sizeof(signature) - 1 && savedLog[offset + index] == signature[index]) {
            ++index;
        }
        if (index == sizeof(signature) - 1) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL GetDeviceState(ULONG *status, ULONG *problem, DWORD *problemStatus)
{
    DEVINST device;
    DEVPROPTYPE type;
    ULONG size = sizeof(*problemStatus);

    if (CM_Locate_DevNodeW(&device, DeviceId, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
        CM_Get_DevNode_Status(status, problem, device, 0) != CR_SUCCESS) {
        return FALSE;
    }
    if ((*status & DN_HAS_PROBLEM) == 0) {
        *problemStatus = 0;
        return TRUE;
    }
    return CM_Get_DevNode_PropertyW(device, &DEVPKEY_Device_ProblemStatus, &type,
                                   (PBYTE)problemStatus, &size, 0) == CR_SUCCESS &&
           type == DEVPROP_TYPE_NTSTATUS && size == sizeof(*problemStatus);
}

static void RestartAdapter(void)
{
    static WCHAR application[MAX_PATH];
    static WCHAR command[MAX_PATH + 160];
    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION child;
    DWORD length = GetSystemDirectoryW(application, ARRAYSIZE(application));
    DWORD exitCode;
    HANDLE handles[2];

    if (length == 0 || length + ARRAYSIZE(L"\\pnputil.exe") > ARRAYSIZE(application)) {
        Log("Cannot locate PnPUtil.\r\n");
        return;
    }
    lstrcatW(application, L"\\pnputil.exe");
    lstrcpyW(command, L"\"");
    lstrcatW(command, application);
    lstrcatW(command, L"\" /restart-device \"");
    lstrcatW(command, DeviceId);
    lstrcatW(command, L"\"");

    startup.cb = sizeof(startup);
    Log("Retrying only RTL8852BE after its registry timeout.\r\n");
    if (!CreateProcessW(application, command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, NULL, &startup, &child)) {
        Log("PnPUtil could not start.\r\n");
        return;
    }
    CloseHandle(child.hThread);
    handles[0] = StopEvent;
    handles[1] = child.hProcess;
    if (WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, 90000) == WAIT_OBJECT_0 + 1 &&
        GetExitCodeProcess(child.hProcess, &exitCode) && exitCode == 0) {
        ULONG status;
        ULONG problem;
        DWORD problemStatus;

        Log("PnPUtil completed.\r\n");
        if (GetDeviceState(&status, &problem, &problemStatus) &&
            (status & (DN_STARTED | DN_HAS_PROBLEM)) == DN_STARTED) {
            Log("The Wi-Fi device is started.\r\n");
        }
    } else {
        Log("PnPUtil did not complete successfully.\r\n");
    }
    CloseHandle(child.hProcess);
}

static void RunRetry(void)
{
    ULONGLONG now = GetTickCount64();

    if (now < FIRST_RETRY_MS &&
        WaitForSingleObject(StopEvent, (DWORD)(FIRST_RETRY_MS - now)) != WAIT_TIMEOUT) {
        return;
    }
    while (GetTickCount64() < LAST_RETRY_MS) {
        ULONG status;
        ULONG problem;
        DWORD problemStatus;

        if (GetDeviceState(&status, &problem, &problemStatus)) {
            if ((status & (DN_STARTED | DN_HAS_PROBLEM)) == DN_STARTED) {
                Log("The Wi-Fi device already started.\r\n");
                return;
            }
            if ((status & DN_HAS_PROBLEM) && problem == CM_PROB_FAILED_START &&
                problemStatus == DEVICE_NOT_READY && RegistryGuardAllowsRetry() &&
                GetTickCount64() < LAST_RETRY_MS) {
                RestartAdapter();
                return;
            }
        }
        now = GetTickCount64();
        if (now >= LAST_RETRY_MS) {
            break;
        }
        DWORD remaining = (DWORD)(LAST_RETRY_MS - now);
        DWORD delay = remaining < 5000 ? remaining : 5000;
        if (WaitForSingleObject(StopEvent, delay) != WAIT_TIMEOUT) {
            break;
        }
    }
    Log("No matching registry-timeout failure.\r\n");
}

static void ReportStatus(DWORD state, DWORD error)
{
    SERVICE_STATUS status = {0};

    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    status.dwWin32ExitCode = error;
    SetServiceStatus(StatusHandle, &status);
}

static DWORD WINAPI ServiceControl(DWORD control, DWORD event, LPVOID data, LPVOID context)
{
    (void)event;
    (void)data;
    (void)context;

    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        SetEvent(StopEvent);
        return ERROR_SUCCESS;
    }
    return control == SERVICE_CONTROL_INTERROGATE ? ERROR_SUCCESS : ERROR_CALL_NOT_IMPLEMENTED;
}

static void WINAPI ServiceMain(DWORD argc, LPWSTR *argv)
{
    static WCHAR path[MAX_PATH];
    UINT length;

    (void)argc;
    (void)argv;
    StatusHandle = RegisterServiceCtrlHandlerExW(SERVICE_NAME, ServiceControl, NULL);
    if (StatusHandle == NULL) {
        return;
    }
    StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (StopEvent == NULL) {
        ReportStatus(SERVICE_STOPPED, GetLastError());
        return;
    }
    length = GetWindowsDirectoryW(path, ARRAYSIZE(path));
    if (length != 0 && length + ARRAYSIZE(L"\\VitaWiFiAutoRetry.log") <= ARRAYSIZE(path)) {
        lstrcatW(path, L"\\VitaWiFiAutoRetry.log");
        LogFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    ReportStatus(SERVICE_RUNNING, ERROR_SUCCESS);
    RunRetry();
    ReportStatus(SERVICE_STOPPED, ERROR_SUCCESS);
    if (LogFile != INVALID_HANDLE_VALUE) {
        CloseHandle(LogFile);
    }
    CloseHandle(StopEvent);
}

void ServiceEntry(void)
{
    static WCHAR serviceName[] = SERVICE_NAME;
    SERVICE_TABLE_ENTRYW table[] = {{serviceName, ServiceMain}, {NULL, NULL}};
    BOOL ok = StartServiceCtrlDispatcherW(table);

    ExitProcess(ok ? ERROR_SUCCESS : GetLastError());
}
