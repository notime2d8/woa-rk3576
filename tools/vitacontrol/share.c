// SPDX-License-Identifier: GPL-2.0-only
//
// File sharing over Wi-Fi: see share.h. Windows' own interfaces only
// (netapi32, advapi32, crypt32, iphlpapi, bcrypt, and the firewall's and the
// network list's COM objects), and nothing from the rest of VitaControl, so
// that sharetest can link this file alone.
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define UNICODE
#define _UNICODE
#include <winsock2.h>
#include <windows.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <lm.h>
#include <aclapi.h>
#include <sddl.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <winioctl.h>
#include <objbase.h>
#include <oleauto.h>
#include <netlistmgr.h>
#include <netfw.h>

#include "share.h"

#define VIEW KEY_WOW64_64KEY
#define USERS_SID L"S-1-5-32-545"
#define USERLIST L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon\\SpecialAccounts\\UserList"
// "Modify": read, write, run and delete (0x1301bf).
#define MODIFY (FILE_GENERIC_READ | FILE_GENERIC_WRITE | FILE_GENERIC_EXECUTE | DELETE)

static const GUID ClsidNetworkListManager = {0xdcb00c01, 0x570f, 0x4a9b, {0x8d, 0x69, 0x19, 0x9f, 0xdb, 0xa5, 0x72, 0x3b}};
static const GUID IidNetworkListManager = {0xdcb00000, 0x570f, 0x4a9b, {0x8d, 0x69, 0x19, 0x9f, 0xdb, 0xa5, 0x72, 0x3b}};
static const GUID ClsidNetFwPolicy2 = {0xe2b3c97f, 0x6ae1, 0x41ac, {0x81, 0x7a, 0xf6, 0xf9, 0x21, 0x66, 0xd7, 0xdd}};
static const GUID IidNetFwPolicy2 = {0x98325047, 0xc671, 0x4174, {0x8d, 0x81, 0xde, 0xfc, 0xd3, 0xf0, 0x31, 0x86}};
static const GUID ClsidNetFwRule = {0x2c5bc43e, 0x3369, 0x4c33, {0xab, 0x0c, 0xbe, 0x94, 0x69, 0x67, 0x7a, 0xf4}};
static const GUID IidNetFwRule = {0xaf230d27, 0xbaba, 0x4e42, {0xac, 0xed, 0xf5, 0x24, 0xf2, 0x2c, 0xfc, 0xe2}};

// Letters and digits without the look-alikes 0 O 1 l I.
const wchar_t SharePasswordAlphabet[] = L"ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";
#define ALPHABET_SIZE ((int)ARRAYSIZE(SharePasswordAlphabet) - 1)

static HKEY RegHive = HKEY_LOCAL_MACHINE;
static const wchar_t *RegPath = L"SOFTWARE\\VitaControl\\Share";

void ShareSetRegistry(HKEY hive, const wchar_t *path)
{
    RegHive = hive;
    RegPath = path;
}

// ---- Words for the page -------------------------------------------------------

static void Copy(wchar_t *to, const wchar_t *from, int length)
{
    lstrcpynW(to, from, length);
}

// A label of at most length - 1 characters; a longer one ends in "...".
static void Fit(wchar_t *to, const wchar_t *from, int length)
{
    if (lstrlenW(from) < length) {
        lstrcpyW(to, from);
        return;
    }
    lstrcpynW(to, from, length - 1);
    lstrcatW(to, L"\x2026");
}

BOOL ShareFail(ShareResult *result, const wchar_t *what, DWORD code)
{
    wchar_t message[200] = L"", text[1024];
    DWORD flags = FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    HMODULE netmsg = NULL;
    if (code >= NERR_BASE && code <= MAX_NERR) {
        // The network errors' words are in netmsg.dll.
        netmsg = LoadLibraryExW(L"netmsg.dll", NULL, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (netmsg != NULL) {
            flags = FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_IGNORE_INSERTS;
        }
    }
    if (code != 0 && FormatMessageW(flags, netmsg, code, 0, message, ARRAYSIZE(message), NULL)) {
        int length = lstrlenW(message);
        while (length > 0 && (message[length - 1] == L'\r' || message[length - 1] == L'\n' ||
                              message[length - 1] == L' ' || message[length - 1] == L'.')) {
            message[--length] = 0;
        }
    }
    if (netmsg != NULL) {
        FreeLibrary(netmsg);
    }
    if (message[0]) {
        wsprintfW(text, (code & 0x80000000u) ? L"Could not %s: %s (0x%08lX)." : L"Could not %s: %s (%lu).", what,
                  message, code);
    } else if (code != 0) {
        wsprintfW(text, (code & 0x80000000u) ? L"Could not %s (error 0x%08lX)." : L"Could not %s (error %lu).",
                  what, code);
    } else {
        wsprintfW(text, L"Could not %s.", what);
    }
    Copy(result->error, text, ARRAYSIZE(result->error));
    return FALSE;
}

// The first failure is the one the page shows.
static void Keep(ShareResult *result, const ShareResult *step)
{
    if (!result->error[0] && step->error[0]) {
        Copy(result->error, step->error, ARRAYSIZE(result->error));
    }
}

static void Note(ShareResult *result, BOOL warn, const wchar_t *text)
{
    int length = lstrlenW(result->note);
    if (length > 0 && length + 1 < (int)ARRAYSIZE(result->note)) {
        lstrcatW(result->note, L" ");
        ++length;
    }
    lstrcpynW(result->note + length, text, (int)ARRAYSIZE(result->note) - length);
    result->warn |= warn;
}

void ShareSizeText(ULONGLONG bytes, wchar_t *text, int length)
{
    const ULONGLONG gb = 1ull << 30, mb = 1ull << 20;
    wchar_t buffer[32];
    if (bytes >= 10 * gb) {
        wsprintfW(buffer, L"%I64u GB", bytes / gb);
    } else if (bytes >= gb) {
        ULONGLONG tenths = bytes * 10 / gb;
        wsprintfW(buffer, L"%I64u.%I64u GB", tenths / 10, tenths % 10);
    } else {
        wsprintfW(buffer, L"%I64u MB", bytes / mb);
    }
    Copy(text, buffer, length);
}

// ---- Settings -------------------------------------------------------------------

// The settings key, Administrators and SYSTEM only: the password is DPAPI
// with machine scope, which any program on the Vita could decrypt.
static HKEY StoreKey(void)
{
    HKEY key = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    SECURITY_ATTRIBUTES attributes = {sizeof(attributes), NULL, FALSE};
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;KA;;;BA)(A;OICI;KA;;;SY)", SDDL_REVISION_1,
                                                             &sd, NULL)) {
        attributes.lpSecurityDescriptor = sd;
    }
    LONG status = RegCreateKeyExW(RegHive, RegPath, 0, NULL, 0, KEY_READ | KEY_WRITE | WRITE_DAC | VIEW,
                                  sd ? &attributes : NULL, &key, NULL);
    if (status == ERROR_SUCCESS && sd != NULL) {
        // A key that was already there keeps what it inherited otherwise.
        RegSetKeySecurity(key, DACL_SECURITY_INFORMATION, sd);
    }
    LocalFree(sd);
    if (status != ERROR_SUCCESS) {
        SetLastError((DWORD)status);
        return NULL;
    }
    return key;
}

static BOOL SetValue(const wchar_t *name, DWORD type, const void *data, DWORD bytes)
{
    HKEY key = StoreKey();
    if (key == NULL) {
        return FALSE;
    }
    LONG status = RegSetValueExW(key, name, 0, type, (const BYTE *)data, bytes);
    RegCloseKey(key);
    SetLastError((DWORD)status);
    return status == ERROR_SUCCESS;
}

static BOOL SetString(const wchar_t *name, const wchar_t *value)
{
    return SetValue(name, REG_SZ, value, (DWORD)((lstrlenW(value) + 1) * sizeof(wchar_t)));
}

static BOOL GetString(const wchar_t *name, wchar_t *value, int length)
{
    DWORD bytes = (DWORD)(length * sizeof(wchar_t));
    value[0] = 0;
    if (RegGetValueW(RegHive, RegPath, name, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, NULL, value, &bytes) !=
        ERROR_SUCCESS) {
        value[0] = 0;
        return FALSE;
    }
    return TRUE;
}

BOOL ShareSetFolder(const wchar_t *folder)
{
    return SetString(L"Folder", folder);
}

// ---- The password -----------------------------------------------------------------

BOOL SharePasswordMake(wchar_t *password, int length)
{
    if (length < SHARE_PASSWORD_LENGTH + 1) {
        return FALSE;
    }
    for (int attempt = 0; attempt < 100; ++attempt) {
        BYTE random[64];
        int n = 0;
        if (!BCRYPT_SUCCESS(BCryptGenRandom(NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
            return FALSE;
        }
        // Bytes above the last whole multiple of the alphabet are dropped, so
        // every character is equally likely.
        for (int i = 0; i < (int)sizeof(random) && n < SHARE_PASSWORD_LENGTH; ++i) {
            if (random[i] < 256 / ALPHABET_SIZE * ALPHABET_SIZE) {
                password[n++] = SharePasswordAlphabet[random[i] % ALPHABET_SIZE];
            }
        }
        SecureZeroMemory(random, sizeof(random));
        password[n] = 0;
        // Windows' complexity rule, should a policy turn it on: a capital, a
        // small letter and a digit.
        BOOL upper = FALSE, lower = FALSE, digit = FALSE;
        for (int i = 0; i < n; ++i) {
            upper |= password[i] >= L'A' && password[i] <= L'Z';
            lower |= password[i] >= L'a' && password[i] <= L'z';
            digit |= password[i] >= L'0' && password[i] <= L'9';
        }
        if (n == SHARE_PASSWORD_LENGTH && upper && lower && digit) {
            return TRUE;
        }
    }
    SecureZeroMemory(password, length * sizeof(wchar_t));
    return FALSE;
}

BOOL SharePasswordSave(const wchar_t *password)
{
    DATA_BLOB in = {(DWORD)(lstrlenW(password) * sizeof(wchar_t)), (BYTE *)password}, out = {0, NULL};
    if (!CryptProtectData(&in, L"VitaControl file sharing", NULL, NULL, NULL,
                          CRYPTPROTECT_LOCAL_MACHINE | CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return FALSE;
    }
    BOOL ok = SetValue(L"Password", REG_BINARY, out.pbData, out.cbData);
    DWORD error = GetLastError();
    LocalFree(out.pbData);
    SetLastError(error);
    return ok;
}

BOOL SharePasswordLoad(wchar_t *password, int length)
{
    BYTE blob[2048];
    DWORD bytes = sizeof(blob);
    DATA_BLOB in, out = {0, NULL};
    BOOL ok = FALSE;
    password[0] = 0;
    if (RegGetValueW(RegHive, RegPath, L"Password", RRF_RT_REG_BINARY | RRF_SUBKEY_WOW6464KEY, NULL, blob, &bytes) !=
        ERROR_SUCCESS) {
        return FALSE;
    }
    in.cbData = bytes;
    in.pbData = blob;
    if (!CryptUnprotectData(&in, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return FALSE;
    }
    int count = (int)(out.cbData / sizeof(wchar_t));
    if (out.cbData == SHARE_PASSWORD_LENGTH * sizeof(wchar_t) && count < length) {
        const wchar_t *text = (const wchar_t *)out.pbData;
        ok = TRUE;
        for (int i = 0; i < count; ++i) {
            BOOL known = FALSE;
            for (int k = 0; k < ALPHABET_SIZE; ++k) {
                known |= text[i] == SharePasswordAlphabet[k];
            }
            ok &= known;
            password[i] = text[i];
        }
        password[count] = 0;
        if (!ok) {
            SecureZeroMemory(password, length * sizeof(wchar_t));
        }
    }
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return ok;
}

// ---- Folders and drives -------------------------------------------------------------

// "D:\" for a folder on a drive letter.
static BOOL RootOf(const wchar_t *folder, wchar_t root[4])
{
    wchar_t letter = folder[0] & ~0x20;
    if (letter < L'A' || letter > L'Z' || folder[1] != L':' || folder[2] != L'\\') {
        return FALSE;
    }
    root[0] = letter;
    root[1] = L':';
    root[2] = L'\\';
    root[3] = 0;
    return TRUE;
}

static BOOL RootPresent(const wchar_t *root)
{
    DWORD attributes = GetFileAttributesW(root);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

// The storage bus of a volume (STORAGE_BUS_TYPE), or -1.
static int BusType(const wchar_t *root)
{
    wchar_t device[8] = L"\\\\.\\X:";
    union {
        STORAGE_DEVICE_DESCRIPTOR descriptor;
        BYTE bytes[1024];
    } buffer;
    STORAGE_PROPERTY_QUERY query = {StorageDeviceProperty, PropertyStandardQuery, {0}};
    DWORD got = 0;
    int bus = -1;
    device[4] = root[0];
    HANDLE volume = CreateFileW(device, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (volume == INVALID_HANDLE_VALUE) {
        return -1;
    }
    if (DeviceIoControl(volume, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &buffer, sizeof(buffer), &got,
                        NULL) &&
        got >= sizeof(buffer.descriptor)) {
        bus = buffer.descriptor.BusType;
    }
    CloseHandle(volume);
    return bus;
}

// Removable drives with media, and fixed ones on an SD, MMC or USB bus (a
// card may be reported either way), never the Windows drive.
static int ListDrives(ShareDrive *drives, int max)
{
    wchar_t windows[MAX_PATH] = L"C:\\";
    DWORD mask = GetLogicalDrives();
    int count = 0;
    GetSystemWindowsDirectoryW(windows, MAX_PATH);
    for (int i = 2; i < 26 && count < max; ++i) {
        wchar_t root[4] = {(wchar_t)(L'A' + i), L':', L'\\', 0};
        ULARGE_INTEGER space;
        if (!(mask & (1u << i)) || (windows[0] & ~0x20) == root[0]) {
            continue;
        }
        UINT type = GetDriveTypeW(root);
        if (type != DRIVE_REMOVABLE && type != DRIVE_FIXED) {
            continue;
        }
        int bus = BusType(root);
        BOOL card = bus == BusTypeSd || bus == BusTypeMmc;
        if (type == DRIVE_FIXED && !card && bus != BusTypeUsb) {
            continue;
        }
        if (!GetDiskFreeSpaceExW(root, &space, NULL, NULL)) {
            continue;              // a slot without a card
        }
        ShareDrive *drive = &drives[count++];
        lstrcpyW(drive->root, root);
        drive->kind = card ? L"SD card" : bus == BusTypeUsb ? L"USB drive" : L"removable drive";
        drive->freeBytes = space.QuadPart;
    }
    return count;
}

int ShareFolders(const ShareInfo *info, ShareFolder *out, int max, int *current)
{
    wchar_t size[32], text[MAX_PATH + 64];
    int count = 0, found = -1;
    if (max < 1) {
        return 0;
    }
    lstrcpyW(out[0].path, SHARE_DEFAULT_FOLDER);
    if (info->defaultFree) {
        ShareSizeText(info->defaultFree, size, ARRAYSIZE(size));
        wsprintfW(text, L"%s (%s free)", SHARE_DEFAULT_FOLDER, size);
    } else {
        lstrcpyW(text, SHARE_DEFAULT_FOLDER);
    }
    Fit(out[0].label, text, ARRAYSIZE(out[0].label));
    count = 1;
    for (int i = 0; i < info->driveCount && count < max; ++i) {
        const ShareDrive *drive = &info->drives[i];
        ShareSizeText(drive->freeBytes, size, ARRAYSIZE(size));
        lstrcpyW(out[count].path, drive->root);
        wsprintfW(text, L"%s (%s, %s free)", drive->root, drive->kind, size);
        Fit(out[count].label, text, ARRAYSIZE(out[count].label));
        ++count;
    }
    for (int i = 0; i < count; ++i) {
        if (lstrcmpiW(out[i].path, info->folder) == 0) {
            found = i;
        }
    }
    // The current folder when it is none of these: a card that is out, or a
    // folder set by hand. Shown as it is, so it is never changed unseen.
    if (found < 0 && info->folder[0] && count < max) {
        Copy(out[count].path, info->folder, ARRAYSIZE(out[count].path));
        if (info->folderDrive) {
            lstrcpynW(text, info->folder, MAX_PATH);
        } else {
            wsprintfW(text, L"%s (not present)", info->folder);
        }
        Fit(out[count].label, text, ARRAYSIZE(out[count].label));
        found = count++;
    }
    *current = found < 0 ? 0 : found;
    return count;
}

BOOL ShareFolderGone(const ShareInfo *info)
{
    return info->shared && !info->folderDrive;
}

BOOL ShareProblem(const ShareInfo *info, wchar_t *text, int length)
{
    wchar_t buffer[MAX_PATH + 96];
    if (!info->shared) {
        return FALSE;
    }
    if (!info->account || !info->accountEnabled) {
        lstrcpyW(buffer, L"The account VitaShare is missing or switched off. Switch sharing off and on again to "
                         L"repair it.");
    } else if (!info->serverRunning) {
        lstrcpyW(buffer, L"Windows' Server service is not running. Switch sharing off and on again to start it.");
    } else if (info->ruleMissing) {
        lstrcpyW(buffer, L"The firewall rule for sharing is missing. Switch sharing off and on again to make it.");
    } else if (!info->folderExists) {
        wsprintfW(buffer, L"%s is missing. Switch sharing off and on again to make it.", info->folder);
    } else if (!info->password[0]) {
        lstrcpyW(buffer, L"The saved password could not be read. Choose New password below.");
    } else {
        return FALSE;
    }
    Copy(text, buffer, length);
    return TRUE;
}

static BOOL EnsureFolder(const wchar_t *folder, ShareResult *result)
{
    wchar_t root[4], what[MAX_PATH + 40];
    if (!RootOf(folder, root)) {
        wsprintfW(what, L"share %s: it is not a folder on a drive", folder);
        return ShareFail(result, what, 0);
    }
    if (!RootPresent(root)) {
        wsprintfW(what, L"use %s: the drive is not there", root);
        return ShareFail(result, what, 0);
    }
    if (folder[3] == 0) {
        return TRUE;               // the root of a drive
    }
    DWORD attributes = GetFileAttributesW(folder);
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return TRUE;
    }
    if (!CreateDirectoryW(folder, NULL)) {
        wsprintfW(what, L"make the folder %s", folder);
        return ShareFail(result, what, GetLastError());
    }
    return TRUE;
}

DWORD ShareFolderAcl(PACL old, PSID account, PACL *acl)
{
    EXPLICIT_ACCESS_W access = {0};
    access.grfAccessPermissions = MODIFY;
    access.grfAccessMode = GRANT_ACCESS;
    access.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = (LPWSTR)account;
    return SetEntriesInAclW(1, &access, old, acl);
}

BOOL ShareGrantFolder(const wchar_t *folder, PSID account, ShareResult *result)
{
    wchar_t root[4], what[MAX_PATH + 40];
    DWORD flags = 0;
    PACL old = NULL, acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!RootOf(folder, root) || !GetVolumeInformationW(root, NULL, 0, NULL, NULL, &flags, NULL, 0)) {
        wsprintfW(what, L"read the drive of %s", folder);
        return ShareFail(result, what, GetLastError());
    }
    if (!(flags & FS_PERSISTENT_ACLS)) {
        return TRUE;               // exFAT or FAT: no permissions; the share's own decide
    }
    DWORD status = GetNamedSecurityInfoW(folder, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &old, NULL,
                                         &sd);
    if (status == ERROR_SUCCESS) {
        status = ShareFolderAcl(old, account, &acl);
    }
    if (status == ERROR_SUCCESS) {
        // Windows passes the new entry on to everything already in the
        // folder: slow on a full card, which is why this runs on a worker.
        status = SetNamedSecurityInfoW((LPWSTR)folder, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, acl,
                                       NULL);
    }
    LocalFree(acl);
    LocalFree(sd);
    if (status != ERROR_SUCCESS) {
        wsprintfW(what, L"give VitaShare access to %s", folder);
        return ShareFail(result, what, status);
    }
    return TRUE;
}

// ---- The account ----------------------------------------------------------------

#define ACCOUNT_FLAGS (UF_SCRIPT | UF_NORMAL_ACCOUNT | UF_DONT_EXPIRE_PASSWD | UF_PASSWD_CANT_CHANGE)

static BOOL JoinUsers(PSID account, ShareResult *result)
{
    PSID users = NULL;
    wchar_t name[GNLEN + 1], domain[DNLEN + 1];
    DWORD nameLength = ARRAYSIZE(name), domainLength = ARRAYSIZE(domain);
    SID_NAME_USE use;
    // By its SID: the group's name depends on the Windows language.
    if (!ConvertStringSidToSidW(USERS_SID, &users) ||
        !LookupAccountSidW(NULL, users, name, &nameLength, domain, &domainLength, &use)) {
        DWORD error = GetLastError();
        LocalFree(users);
        return ShareFail(result, L"find the Users group", error);
    }
    LocalFree(users);
    LOCALGROUP_MEMBERS_INFO_0 member = {account};
    NET_API_STATUS status = NetLocalGroupAddMembers(NULL, name, 0, (BYTE *)&member, 1);
    if (status != NERR_Success && status != ERROR_MEMBER_IN_ALIAS) {
        return ShareFail(result, L"add VitaShare to the Users group", status);
    }
    return TRUE;
}

static PSID AccountSid(ShareResult *result)
{
    USER_INFO_23 *user = NULL;
    NET_API_STATUS status = NetUserGetInfo(NULL, SHARE_USER, 23, (BYTE **)&user);
    if (status != NERR_Success) {
        ShareFail(result, L"find the account VitaShare", status);
        return NULL;
    }
    DWORD length = GetLengthSid(user->usri23_user_sid);
    PSID sid = LocalAlloc(LPTR, length);
    if (sid != NULL && !CopySid(length, sid, user->usri23_user_sid)) {
        LocalFree(sid);
        sid = NULL;
    }
    NetApiBufferFree(user);
    if (sid == NULL) {
        ShareFail(result, L"read the account VitaShare", GetLastError());
    }
    return sid;
}

// VitaShare with this password, switched on, in Users, hidden from the
// sign-in screen.
static BOOL EnsureAccount(const wchar_t *password, ShareResult *result)
{
    USER_INFO_1 *user = NULL;
    NET_API_STATUS status = NetUserGetInfo(NULL, SHARE_USER, 1, (BYTE **)&user);
    if (status == NERR_UserNotFound) {
        USER_INFO_1 add = {0};
        add.usri1_name = (LPWSTR)SHARE_USER;
        add.usri1_password = (LPWSTR)password;
        add.usri1_priv = USER_PRIV_USER;
        add.usri1_comment = (LPWSTR)L"File sharing over Wi-Fi (VitaControl)";
        add.usri1_flags = ACCOUNT_FLAGS;
        status = NetUserAdd(NULL, 1, (BYTE *)&add, NULL);
        if (status != NERR_Success) {
            return ShareFail(result, L"make the account VitaShare", status);
        }
    } else if (status == NERR_Success) {
        USER_INFO_1003 secret = {(LPWSTR)password};
        USER_INFO_1008 flags = {(user->usri1_flags & ~(UF_ACCOUNTDISABLE | UF_LOCKOUT)) | ACCOUNT_FLAGS};
        NetApiBufferFree(user);
        status = NetUserSetInfo(NULL, SHARE_USER, 1003, (BYTE *)&secret, NULL);
        // A history conflict means it has this password already.
        if (status != NERR_Success && status != NERR_PasswordHistConflict) {
            return ShareFail(result, L"set the password of VitaShare", status);
        }
        status = NetUserSetInfo(NULL, SHARE_USER, 1008, (BYTE *)&flags, NULL);
        if (status != NERR_Success) {
            return ShareFail(result, L"switch on the account VitaShare", status);
        }
    } else {
        return ShareFail(result, L"look up the account VitaShare", status);
    }
    PSID sid = AccountSid(result);
    BOOL ok = sid != NULL && JoinUsers(sid, result);
    LocalFree(sid);
    if (ok) {
        DWORD hidden = 0;
        LONG status2 = RegSetKeyValueW(HKEY_LOCAL_MACHINE, USERLIST, SHARE_USER, REG_DWORD, &hidden, sizeof(hidden));
        if (status2 != ERROR_SUCCESS) {
            ok = ShareFail(result, L"hide VitaShare from the sign-in screen", (DWORD)status2);
        }
    }
    return ok;
}

// ---- The share and the Server service ---------------------------------------------

PSECURITY_DESCRIPTOR ShareSecurity(PSID account)
{
    wchar_t *sid = NULL, sddl[256];
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertSidToStringSidW(account, &sid)) {
        return NULL;
    }
    // Full control for VitaShare and Administrators; not Everyone.
    wsprintfW(sddl, L"D:(A;;FA;;;%s)(A;;FA;;;BA)", sid);
    LocalFree(sid);
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL)) {
        return NULL;
    }
    return sd;
}

static BOOL MakeShare(const wchar_t *folder, PSID account, ShareResult *result)
{
    wchar_t old[MAX_PATH] = L"", what[MAX_PATH + 40];
    SHARE_INFO_2 *existing = NULL;
    SHARE_INFO_502 info = {0};
    DWORD parameter = 0;
    PSECURITY_DESCRIPTOR sd = ShareSecurity(account);
    if (sd == NULL) {
        return ShareFail(result, L"make the share's permissions", GetLastError());
    }
    // One of that name already (on another folder, or with other
    // permissions): replaced, and put back if the new one fails.
    if (NetShareGetInfo(NULL, (LPWSTR)SHARE_NAME, 2, (BYTE **)&existing) == NERR_Success) {
        Copy(old, existing->shi2_path, ARRAYSIZE(old));
        NetApiBufferFree(existing);
        NetShareDel(NULL, (LPWSTR)SHARE_NAME, 0);
    }
    info.shi502_netname = (LPWSTR)SHARE_NAME;
    info.shi502_type = STYPE_DISKTREE;
    info.shi502_remark = (LPWSTR)L"Games for the Vita (VitaControl)";
    info.shi502_max_uses = (DWORD)-1;
    info.shi502_path = (LPWSTR)folder;
    info.shi502_security_descriptor = sd;
    NET_API_STATUS status = NetShareAdd(NULL, 502, (BYTE *)&info, &parameter);
    if (status != NERR_Success && old[0]) {
        info.shi502_path = old;
        NetShareAdd(NULL, 502, (BYTE *)&info, &parameter);
    }
    LocalFree(sd);
    if (status != NERR_Success) {
        wsprintfW(what, L"share %s as Games", folder);
        return ShareFail(result, what, status);
    }
    return TRUE;
}

static BOOL ServerRunning(void)
{
    SERVICE_STATUS_PROCESS status = {0};
    DWORD bytes;
    BOOL running = FALSE;
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE service = manager ? OpenServiceW(manager, L"LanmanServer", SERVICE_QUERY_STATUS) : NULL;
    if (service != NULL && QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, (BYTE *)&status, sizeof(status),
                                                &bytes)) {
        running = status.dwCurrentState == SERVICE_RUNNING;
    }
    if (service) CloseServiceHandle(service);
    if (manager) CloseServiceHandle(manager);
    return running;
}

// The Server service, which serves the share: Automatic, so the share is
// there after a restart, and running.
static BOOL StartServer(ShareResult *result)
{
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE service = manager ? OpenServiceW(manager, L"LanmanServer", SERVICE_QUERY_CONFIG |
                                               SERVICE_CHANGE_CONFIG | SERVICE_QUERY_STATUS | SERVICE_START) : NULL;
    QUERY_SERVICE_CONFIGW *config = HeapAlloc(GetProcessHeap(), 0, 8192);
    SERVICE_STATUS_PROCESS status = {0};
    DWORD bytes, error = 0;
    BOOL ok = FALSE;
    if (service == NULL || config == NULL) {
        error = GetLastError();
        ShareFail(result, L"open the Server service", error);
        goto done;
    }
    if (QueryServiceConfigW(service, config, 8192, &bytes) && config->dwStartType != SERVICE_AUTO_START &&
        !ChangeServiceConfigW(service, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE, NULL, NULL, NULL,
                              NULL, NULL, NULL, NULL)) {
        ShareFail(result, L"set the Server service to start automatically", GetLastError());
        goto done;
    }
    if (!StartServiceW(service, 0, NULL) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
        ShareFail(result, L"start the Server service", GetLastError());
        goto done;
    }
    for (int i = 0; i < 120; ++i) {
        if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, (BYTE *)&status, sizeof(status), &bytes)) {
            break;
        }
        if (status.dwCurrentState == SERVICE_RUNNING) {
            ok = TRUE;
            break;
        }
        if (status.dwCurrentState == SERVICE_STOPPED && i > 0) {
            break;
        }
        Sleep(250);
    }
    if (!ok) {
        ShareFail(result, L"start the Server service: it did not come up within 30 seconds",
                  status.dwWin32ExitCode != ERROR_SUCCESS ? status.dwWin32ExitCode : 0);
    }
done:
    HeapFree(GetProcessHeap(), 0, config);
    if (service) CloseServiceHandle(service);
    if (manager) CloseServiceHandle(manager);
    return ok;
}

// ---- The firewall -------------------------------------------------------------------
// VitaControl's own inbound rule, not Windows' File and Printer Sharing rules:
// several of those cover Private and Public networks in one rule. SMB is
// served by the kernel, so the rule has no program: TCP 445, from the local
// subnet, on Private networks only.

static HRESULT FirewallRules(INetFwPolicy2 **policy, INetFwRules **rules)
{
    *rules = NULL;
    HRESULT hr = CoCreateInstance(&ClsidNetFwPolicy2, NULL, CLSCTX_INPROC_SERVER, &IidNetFwPolicy2, (void **)policy);
    if (SUCCEEDED(hr)) {
        hr = INetFwPolicy2_get_Rules(*policy, rules);
        if (FAILED(hr)) {
            INetFwPolicy2_Release(*policy);
            *policy = NULL;
        }
    }
    return hr;
}

static HRESULT PutText(INetFwRule *rule, HRESULT (STDMETHODCALLTYPE *put)(INetFwRule *, BSTR), const wchar_t *text)
{
    BSTR value = SysAllocString(text);
    HRESULT hr = value ? put(rule, value) : E_OUTOFMEMORY;
    SysFreeString(value);
    return hr;
}

// A new rule object with every property set; not added to the firewall.
static HRESULT RuleMake(INetFwRule **out)
{
    INetFwRule *rule = NULL;
    HRESULT hr = CoCreateInstance(&ClsidNetFwRule, NULL, CLSCTX_INPROC_SERVER, &IidNetFwRule, (void **)&rule);
    if (FAILED(hr)) {
        return hr;
    }
    const INetFwRuleVtbl *v = rule->lpVtbl;
    // The protocol before the port: a port needs TCP or UDP.
    if (SUCCEEDED(hr)) hr = PutText(rule, v->put_Name, SHARE_RULE_NAME);
    if (SUCCEEDED(hr)) hr = PutText(rule, v->put_Description, L"Lets PCs on a Private network open the Vita's Games "
                                                             L"share. Made and removed by VitaControl.");
    if (SUCCEEDED(hr)) hr = PutText(rule, v->put_Grouping, L"VitaControl");
    if (SUCCEEDED(hr)) hr = INetFwRule_put_Protocol(rule, NET_FW_IP_PROTOCOL_TCP);
    if (SUCCEEDED(hr)) hr = PutText(rule, v->put_LocalPorts, L"445");
    if (SUCCEEDED(hr)) hr = PutText(rule, v->put_RemoteAddresses, L"LocalSubnet");
    if (SUCCEEDED(hr)) hr = INetFwRule_put_Direction(rule, NET_FW_RULE_DIR_IN);
    if (SUCCEEDED(hr)) hr = INetFwRule_put_Action(rule, NET_FW_ACTION_ALLOW);
    if (SUCCEEDED(hr)) hr = INetFwRule_put_Profiles(rule, NET_FW_PROFILE2_PRIVATE);
    if (SUCCEEDED(hr)) hr = INetFwRule_put_Enabled(rule, VARIANT_TRUE);
    if (FAILED(hr)) {
        INetFwRule_Release(rule);
        return hr;
    }
    *out = rule;
    return S_OK;
}

static void TakeText(BSTR value, wchar_t *text, int length)
{
    Copy(text, value ? value : L"", length);
    SysFreeString(value);
}

// The rule as it is: TRUE when every property is what RuleMake sets. text
// says what it holds, for the page and for sharetest.
static BOOL RuleRight(INetFwRule *rule, wchar_t *text, int length)
{
    BSTR value;
    wchar_t name[96] = L"", ports[32] = L"", remote[64] = L"", program[MAX_PATH] = L"", buffer[1024];
    LONG protocol = 0, profiles = 0;
    NET_FW_RULE_DIRECTION direction = 0;
    NET_FW_ACTION action = 0;
    VARIANT_BOOL enabled = VARIANT_FALSE;
    if (SUCCEEDED(INetFwRule_get_Name(rule, &value))) TakeText(value, name, ARRAYSIZE(name));
    if (SUCCEEDED(INetFwRule_get_LocalPorts(rule, &value))) TakeText(value, ports, ARRAYSIZE(ports));
    if (SUCCEEDED(INetFwRule_get_RemoteAddresses(rule, &value))) TakeText(value, remote, ARRAYSIZE(remote));
    if (SUCCEEDED(INetFwRule_get_ApplicationName(rule, &value))) TakeText(value, program, ARRAYSIZE(program));
    INetFwRule_get_Protocol(rule, &protocol);
    INetFwRule_get_Direction(rule, &direction);
    INetFwRule_get_Action(rule, &action);
    INetFwRule_get_Profiles(rule, &profiles);
    INetFwRule_get_Enabled(rule, &enabled);
    wsprintfW(buffer, L"\"%s\", protocol %ld, port %s, %s, %s, profiles 0x%lx, from %s, program \"%s\", %s", name,
              protocol, ports[0] ? ports : L"(none)", direction == NET_FW_RULE_DIR_IN ? L"in" : L"out",
              action == NET_FW_ACTION_ALLOW ? L"allow" : L"block", profiles, remote[0] ? remote : L"(any)", program,
              enabled ? L"enabled" : L"disabled");
    Copy(text, buffer, length);
    return lstrcmpW(name, SHARE_RULE_NAME) == 0 && protocol == NET_FW_IP_PROTOCOL_TCP && lstrcmpW(ports, L"445") == 0 &&
           direction == NET_FW_RULE_DIR_IN && action == NET_FW_ACTION_ALLOW && profiles == NET_FW_PROFILE2_PRIVATE &&
           lstrcmpiW(remote, L"LocalSubnet") == 0 && program[0] == 0 && enabled != VARIANT_FALSE;
}

HRESULT ShareFirewallRuleTest(wchar_t *text, int length)
{
    INetFwRule *rule = NULL;
    text[0] = 0;
    HRESULT hr = RuleMake(&rule);
    if (FAILED(hr)) {
        return hr;
    }
    BOOL right = RuleRight(rule, text, length);
    INetFwRule_Release(rule);
    return right ? S_OK : S_FALSE;
}

// Every rule of that name (a copy left by an earlier run, or made by hand).
static void RuleRemove(INetFwRules *rules)
{
    BSTR name = SysAllocString(SHARE_RULE_NAME);
    for (int i = 0; name != NULL && i < 32; ++i) {
        INetFwRule *rule = NULL;
        if (FAILED(INetFwRules_Item(rules, name, &rule))) {
            break;
        }
        INetFwRule_Release(rule);
        if (FAILED(INetFwRules_Remove(rules, name))) {
            break;
        }
    }
    SysFreeString(name);
}

// 1 the rule is there, 0 it is not, -1 the firewall cannot tell.
static int RuleThere(INetFwRules *rules, INetFwRule **found)
{
    BSTR name = SysAllocString(SHARE_RULE_NAME);
    INetFwRule *rule = NULL;
    HRESULT hr = name ? INetFwRules_Item(rules, name, &rule) : E_OUTOFMEMORY;
    SysFreeString(name);
    if (SUCCEEDED(hr) && rule != NULL) {
        if (found) *found = rule; else INetFwRule_Release(rule);
        return 1;
    }
    return hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ? 0 : -1;
}

static BOOL FirewallOn(ShareResult *result)
{
    INetFwPolicy2 *policy = NULL;
    INetFwRules *rules = NULL;
    INetFwRule *rule = NULL;
    wchar_t text[400], message[1024];
    HRESULT hr = FirewallRules(&policy, &rules);
    if (FAILED(hr)) {
        return ShareFail(result, L"open the firewall's rules", (DWORD)hr);
    }
    RuleRemove(rules);
    BOOL ok = FALSE;
    hr = RuleMake(&rule);
    if (FAILED(hr)) {
        ShareFail(result, L"make the firewall rule for sharing", (DWORD)hr);
    } else {
        hr = INetFwRules_Add(rules, rule);
        INetFwRule_Release(rule);
        rule = NULL;
        if (FAILED(hr)) {
            ShareFail(result, L"add the firewall rule for sharing", (DWORD)hr);
        } else if (RuleThere(rules, &rule) != 1) {
            ShareFail(result, L"find the firewall rule for sharing after adding it", 0);
        } else if (!RuleRight(rule, text, ARRAYSIZE(text))) {
            wsprintfW(message, L"The firewall rule for sharing is not as it should be: %s.", text);
            Copy(result->error, message, ARRAYSIZE(result->error));
        } else {
            ok = TRUE;
        }
    }
    if (rule) INetFwRule_Release(rule);
    INetFwRules_Release(rules);
    INetFwPolicy2_Release(policy);
    return ok;
}

static BOOL FirewallOff(ShareResult *result)
{
    INetFwPolicy2 *policy = NULL;
    INetFwRules *rules = NULL;
    HRESULT hr = FirewallRules(&policy, &rules);
    if (FAILED(hr)) {
        return ShareFail(result, L"open the firewall's rules", (DWORD)hr);
    }
    RuleRemove(rules);
    BOOL ok = RuleThere(rules, NULL) != 1;
    if (!ok) {
        ShareFail(result, L"remove the firewall rule for sharing", 0);
    }
    INetFwRules_Release(rules);
    INetFwPolicy2_Release(policy);
    return ok;
}

// ---- Addresses and the network --------------------------------------------------------

static IP_ADAPTER_ADDRESSES *Adapters(void)
{
    ULONG size = 32768;
    for (int attempt = 0; attempt < 3; ++attempt) {
        IP_ADAPTER_ADDRESSES *list = HeapAlloc(GetProcessHeap(), 0, size);
        if (list == NULL) {
            return NULL;
        }
        ULONG status = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                            GAA_FLAG_SKIP_DNS_SERVER, NULL, list, &size);
        if (status == ERROR_SUCCESS) {
            return list;
        }
        HeapFree(GetProcessHeap(), 0, list);
        if (status != ERROR_BUFFER_OVERFLOW) {
            return NULL;
        }
    }
    return NULL;
}

static void ListAddresses(const IP_ADAPTER_ADDRESSES *adapters, ShareInfo *info)
{
    for (const IP_ADAPTER_ADDRESSES *adapter = adapters; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
            adapter->IfType == IF_TYPE_TUNNEL) {
            continue;
        }
        for (const IP_ADAPTER_UNICAST_ADDRESS *address = adapter->FirstUnicastAddress; address;
             address = address->Next) {
            const SOCKADDR *socket = address->Address.lpSockaddr;
            if (socket == NULL || socket->sa_family != AF_INET || info->addressCount >= SHARE_MAX_ADDRESSES) {
                continue;
            }
            const BYTE *b = (const BYTE *)&((const SOCKADDR_IN *)socket)->sin_addr;
            wsprintfW(info->addresses[info->addressCount++], L"%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        }
    }
}

// The adapter of a network connection is a Wi-Fi one.
static BOOL IsWifi(const IP_ADAPTER_ADDRESSES *adapters, const GUID *id)
{
    wchar_t text[40];
    if (!StringFromGUID2(id, text, ARRAYSIZE(text))) {
        return FALSE;
    }
    for (const IP_ADAPTER_ADDRESSES *adapter = adapters; adapter; adapter = adapter->Next) {
        const char *name = adapter->AdapterName;
        int i = 0;
        while (name[i] && text[i] && ((name[i] ^ text[i]) & ~0x20) == 0) {
            ++i;
        }
        if (name[i] == 0 && text[i] == 0) {
            return adapter->IfType == IF_TYPE_IEEE80211;
        }
    }
    return FALSE;
}

// The connected network: the Wi-Fi one if there is one, else the first.
static INetwork *FindNetwork(INetworkListManager *manager, const IP_ADAPTER_ADDRESSES *adapters, BOOL *wifi)
{
    IEnumNetworks *networks = NULL;
    INetwork *network = NULL, *chosen = NULL;
    ULONG fetched = 0;
    *wifi = FALSE;
    if (FAILED(INetworkListManager_GetNetworks(manager, NLM_ENUM_NETWORK_CONNECTED, &networks))) {
        return NULL;
    }
    while (!*wifi && IEnumNetworks_Next(networks, 1, &network, &fetched) == S_OK && fetched == 1) {
        IEnumNetworkConnections *connections = NULL;
        INetworkConnection *connection = NULL;
        BOOL isWifi = FALSE;
        if (SUCCEEDED(INetwork_GetNetworkConnections(network, &connections))) {
            while (!isWifi && IEnumNetworkConnections_Next(connections, 1, &connection, &fetched) == S_OK &&
                   fetched == 1) {
                GUID id;
                if (SUCCEEDED(INetworkConnection_GetAdapterId(connection, &id))) {
                    isWifi = IsWifi(adapters, &id);
                }
                INetworkConnection_Release(connection);
            }
            IEnumNetworkConnections_Release(connections);
        }
        if (chosen == NULL || isWifi) {
            if (chosen) INetwork_Release(chosen);
            chosen = network;
            *wifi = isWifi;
        } else {
            INetwork_Release(network);
        }
    }
    IEnumNetworks_Release(networks);
    return chosen;
}

static INetworkListManager *NetworkList(void)
{
    INetworkListManager *manager = NULL;
    if (FAILED(CoCreateInstance(&ClsidNetworkListManager, NULL, CLSCTX_ALL, &IidNetworkListManager,
                                (void **)&manager))) {
        return NULL;
    }
    return manager;
}

static void NetworkName(INetwork *network, wchar_t *name, int length)
{
    BSTR text = NULL;
    name[0] = 0;
    if (SUCCEEDED(INetwork_GetName(network, &text)) && text != NULL) {
        Copy(name, text, length);
    }
    SysFreeString(text);
}

// A Public Wi-Fi network made Private, so that a PC on it can reach the
// share: the firewall rule is for Private networks. Domain ones are left.
// If the network is still Public afterwards, one line says so.
static void NetworkPrivate(ShareResult *result)
{
    IP_ADAPTER_ADDRESSES *adapters = Adapters();
    INetworkListManager *manager = NetworkList();
    BOOL wifi = FALSE;
    INetwork *network = manager ? FindNetwork(manager, adapters, &wifi) : NULL;
    NLM_NETWORK_CATEGORY category;
    if (network && SUCCEEDED(INetwork_GetCategory(network, &category)) && category == NLM_NETWORK_CATEGORY_PUBLIC) {
        wchar_t name[64], text[SHARE_TEXT_MAX];
        HRESULT hr = S_FALSE;
        NetworkName(network, name, ARRAYSIZE(name));
        if (wifi) {
            hr = INetwork_SetCategory(network, NLM_NETWORK_CATEGORY_PRIVATE);
            if (SUCCEEDED(hr)) {
                SetString(L"MadePrivate", name);
            }
        }
        if (SUCCEEDED(INetwork_GetCategory(network, &category)) && category != NLM_NETWORK_CATEGORY_PUBLIC) {
            wsprintfW(text, L"The Wi-Fi network %s was Public. It is Private now, so PCs on it can reach the Vita.",
                      name);
            Note(result, FALSE, text);
        } else if (FAILED(hr)) {
            wsprintfW(text, L"The network %s is still Public (error 0x%08lX), so PCs cannot reach the Vita.", name,
                      (DWORD)hr);
            Note(result, TRUE, text);
        } else {
            wsprintfW(text, L"The network %s is still Public, so PCs cannot reach the Vita.", name);
            Note(result, TRUE, text);
        }
    }
    if (network) INetwork_Release(network);
    if (manager) INetworkListManager_Release(manager);
    HeapFree(GetProcessHeap(), 0, adapters);
}

// ---- The state ------------------------------------------------------------------------

void ShareQuery(ShareInfo *info)
{
    SHARE_INFO_2 *share = NULL;
    USER_INFO_1 *user = NULL;
    wchar_t root[4], made[64];
    ULARGE_INTEGER space;
    DWORD length, mode = 0;
    ZeroMemory(info, sizeof(*info));
    // No "insert a disk" box for a card slot without a card.
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &mode);

    if (NetShareGetInfo(NULL, (LPWSTR)SHARE_NAME, 2, (BYTE **)&share) == NERR_Success) {
        info->shared = TRUE;
        Copy(info->sharePath, share->shi2_path, ARRAYSIZE(info->sharePath));
        NetApiBufferFree(share);
    }
    if (info->shared) {
        lstrcpyW(info->folder, info->sharePath);
    } else if (!GetString(L"Folder", info->folder, ARRAYSIZE(info->folder)) || !info->folder[0]) {
        lstrcpyW(info->folder, SHARE_DEFAULT_FOLDER);
    }
    // A path without a drive letter (a share made by hand) is never taken
    // for a card that was taken out.
    if (!RootOf(info->folder, root) || RootPresent(root)) {
        DWORD attributes = GetFileAttributesW(info->folder);
        info->folderDrive = TRUE;
        info->folderExists = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    }
    if (GetDiskFreeSpaceExW(L"C:\\", &space, NULL, NULL)) {
        info->defaultFree = space.QuadPart;
    }
    info->driveCount = ListDrives(info->drives, SHARE_MAX_DRIVES);

    if (NetUserGetInfo(NULL, SHARE_USER, 1, (BYTE **)&user) == NERR_Success) {
        info->account = TRUE;
        info->accountEnabled = !(user->usri1_flags & UF_ACCOUNTDISABLE);
        NetApiBufferFree(user);
    }
    info->serverRunning = ServerRunning();
    if (info->shared) {
        INetFwPolicy2 *policy = NULL;
        INetFwRules *rules = NULL;
        if (SUCCEEDED(FirewallRules(&policy, &rules))) {
            info->ruleMissing = RuleThere(rules, NULL) == 0;
            INetFwRules_Release(rules);
            INetFwPolicy2_Release(policy);
        }
    }
    SharePasswordLoad(info->password, ARRAYSIZE(info->password));
    length = ARRAYSIZE(info->computer);
    if (!GetComputerNameW(info->computer, &length)) {
        info->computer[0] = 0;
    }

    IP_ADAPTER_ADDRESSES *adapters = Adapters();
    ListAddresses(adapters, info);
    INetworkListManager *manager = NetworkList();
    INetwork *network = manager ? FindNetwork(manager, adapters, &info->wifi) : NULL;
    NLM_NETWORK_CATEGORY category = NLM_NETWORK_CATEGORY_PUBLIC;
    if (network != NULL) {
        info->connected = TRUE;
        NetworkName(network, info->network, ARRAYSIZE(info->network));
        INetwork_GetCategory(network, &category);
        info->category = category == NLM_NETWORK_CATEGORY_PRIVATE ? SHARE_NET_PRIVATE
                         : category == NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED ? SHARE_NET_DOMAIN : SHARE_NET_PUBLIC;
        info->madePrivate = info->category == SHARE_NET_PRIVATE && GetString(L"MadePrivate", made, ARRAYSIZE(made)) &&
                            lstrcmpW(made, info->network) == 0;
        INetwork_Release(network);
    }
    if (manager) INetworkListManager_Release(manager);
    HeapFree(GetProcessHeap(), 0, adapters);
    SetThreadErrorMode(mode, NULL);
}

BOOL ShareOn(const wchar_t *folder, ShareResult *result)
{
    wchar_t password[SHARE_PASSWORD_LENGTH + 1];
    PSID sid = NULL;
    ZeroMemory(result, sizeof(*result));
    if (!EnsureFolder(folder, result)) {
        return FALSE;
    }
    // The saved password again, so a PC that kept it still gets in.
    if (!SharePasswordLoad(password, ARRAYSIZE(password))) {
        if (!SharePasswordMake(password, ARRAYSIZE(password))) {
            return ShareFail(result, L"make a password", GetLastError());
        }
        if (!SharePasswordSave(password)) {
            SecureZeroMemory(password, sizeof(password));
            return ShareFail(result, L"save the password", GetLastError());
        }
    }
    BOOL ok = EnsureAccount(password, result) && (sid = AccountSid(result)) != NULL &&
              ShareGrantFolder(folder, sid, result) && StartServer(result) && MakeShare(folder, sid, result) &&
              FirewallOn(result);
    SecureZeroMemory(password, sizeof(password));
    LocalFree(sid);
    if (!ok) {
        // Nothing half-done: the page shows sharing off, with the reason.
        ShareResult undo;
        ShareOff(&undo);
        return FALSE;
    }
    SetString(L"Folder", folder);
    NetworkPrivate(result);
    return TRUE;
}

BOOL ShareOff(ShareResult *result)
{
    ShareResult step = {0};
    USER_INFO_1 *user = NULL;
    ZeroMemory(result, sizeof(*result));
    NET_API_STATUS status = NetShareDel(NULL, (LPWSTR)SHARE_NAME, 0);
    if (status != NERR_Success && status != NERR_NetNameNotFound) {
        ShareFail(result, L"remove the share Games", status);
    }
    // Switched off, not deleted: the same password works when it is back on.
    status = NetUserGetInfo(NULL, SHARE_USER, 1, (BYTE **)&user);
    if (status == NERR_Success) {
        USER_INFO_1008 flags = {user->usri1_flags | UF_ACCOUNTDISABLE};
        NetApiBufferFree(user);
        status = NetUserSetInfo(NULL, SHARE_USER, 1008, (BYTE *)&flags, NULL);
        if (status != NERR_Success) {
            ShareFail(&step, L"switch off the account VitaShare", status);
            Keep(result, &step);
        }
    } else if (status != NERR_UserNotFound) {
        ShareFail(&step, L"look up the account VitaShare", status);
        Keep(result, &step);
    }
    ZeroMemory(&step, sizeof(step));
    FirewallOff(&step);
    Keep(result, &step);
    return result->error[0] == 0;
}

BOOL ShareMove(const wchar_t *folder, ShareResult *result)
{
    PSID sid = NULL;
    ZeroMemory(result, sizeof(*result));
    BOOL ok = EnsureFolder(folder, result) && (sid = AccountSid(result)) != NULL &&
              ShareGrantFolder(folder, sid, result) && MakeShare(folder, sid, result);
    LocalFree(sid);
    if (ok) {
        SetString(L"Folder", folder);
    }
    return ok;
}

BOOL ShareNewPassword(ShareResult *result)
{
    wchar_t old[SHARE_PASSWORD_LENGTH + 1] = L"", password[SHARE_PASSWORD_LENGTH + 1];
    ZeroMemory(result, sizeof(*result));
    BOOL hadOld = SharePasswordLoad(old, ARRAYSIZE(old));
    if (!SharePasswordMake(password, ARRAYSIZE(password))) {
        return ShareFail(result, L"make a password", GetLastError());
    }
    USER_INFO_1003 secret = {password};
    NET_API_STATUS status = NetUserSetInfo(NULL, SHARE_USER, 1003, (BYTE *)&secret, NULL);
    BOOL ok = status == NERR_Success;
    if (!ok) {
        ShareFail(result, L"give VitaShare a new password", status);
    } else if (!SharePasswordSave(password)) {
        ok = ShareFail(result, L"save the new password", GetLastError());
        if (hadOld) {
            // The account keeps the password that is saved.
            secret.usri1003_password = old;
            NetUserSetInfo(NULL, SHARE_USER, 1003, (BYTE *)&secret, NULL);
        }
    }
    SecureZeroMemory(old, sizeof(old));
    SecureZeroMemory(password, sizeof(password));
    return ok;
}

BOOL ShareCheck(ShareInfo *info, ShareResult *result)
{
    wchar_t gone[MAX_PATH], text[MAX_PATH + 200];
    ShareResult off;
    if (!ShareFolderGone(info)) {
        return FALSE;
    }
    Copy(gone, info->sharePath, ARRAYSIZE(gone));
    ShareOff(&off);
    ShareQuery(info);
    ZeroMemory(result, sizeof(*result));
    wsprintfW(text, L"%s is not there any more (card taken out?), so sharing was switched off. Put it back and "
                    L"switch sharing on, or choose another folder.", gone);
    Note(result, TRUE, text);
    Copy(result->error, off.error, ARRAYSIZE(result->error));
    return TRUE;
}
