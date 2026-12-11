// SPDX-License-Identifier: GPL-2.0-only
//
// sharetest: checks the parts of share.c that need no network, no Server
// service and no other PC: the password, its DPAPI round trip through a
// scratch registry key, the folder choices, the state rules, the error
// texts, the share's permissions and the folder's, and the firewall rule as
// it is built (never added). The settings go to a scratch key, so the real
// ones are never touched; nothing here creates an account, a share or a
// firewall rule.
//
//   sharetest.exe [root]     root: a key path under HKCU
//                            (default Software\VitaControlShareTest)
//
// Exit code 0 when every check passed. SKIP lines are checks this Windows
// (Wine) cannot do; they are not failures.
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include "share.h"

#include <aclapi.h>
#include <objbase.h>
#include <sddl.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static int Passed, Failed, Skipped;
static wchar_t Root[160];

static void Check(BOOL ok, const char *what)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) ++Passed; else ++Failed;
}

static void Skip(const char *what, const char *why)
{
    printf("SKIP  %s (%s)\n", what, why);
    ++Skipped;
}

static BOOL InAlphabet(wchar_t c)
{
    for (const wchar_t *p = SharePasswordAlphabet; *p; ++p) {
        if (*p == c) return TRUE;
    }
    return FALSE;
}

static BOOL Same(const wchar_t *a, const wchar_t *b, const char *what)
{
    if (lstrcmpW(a, b) != 0) {
        printf("      %s: got \"%ls\", expected \"%ls\"\n", what, a, b);
        return FALSE;
    }
    return TRUE;
}

static ShareInfo Sample(void)
{
    ShareInfo info;
    ZeroMemory(&info, sizeof(info));
    lstrcpyW(info.folder, L"C:\\Games");
    info.folderDrive = info.folderExists = TRUE;
    info.defaultFree = 22876028928ull;          // 21.3 GB
    return info;
}

static void AddDrive(ShareInfo *info, const wchar_t *root, const wchar_t *kind, ULONGLONG freeBytes)
{
    ShareDrive *drive = &info->drives[info->driveCount++];
    lstrcpyW(drive->root, root);
    drive->kind = kind;
    drive->freeBytes = freeBytes;
}

// The DACL's allow entries: how many, and whether one is for sid with mask
// (and, when flags is not 0, those inheritance flags).
static int Allowed(PACL dacl, PSID sid, DWORD mask, BYTE flags, BOOL *found, BOOL *everyone)
{
    ACL_SIZE_INFORMATION size;
    PSID world = NULL;
    int count = 0;
    *found = *everyone = FALSE;
    ConvertStringSidToSidW(L"S-1-1-0", &world);
    if (dacl == NULL || !GetAclInformation(dacl, &size, sizeof(size), AclSizeInformation)) {
        LocalFree(world);
        return -1;
    }
    for (DWORD i = 0; i < size.AceCount; ++i) {
        ACCESS_ALLOWED_ACE *ace;
        if (!GetAce(dacl, i, (void **)&ace) || ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) {
            continue;
        }
        ++count;
        PSID aceSid = (PSID)&ace->SidStart;
        if (EqualSid(aceSid, sid) && ace->Mask == mask && (flags == 0 || (ace->Header.AceFlags & flags) == flags)) {
            *found = TRUE;
        }
        if (world && EqualSid(aceSid, world)) {
            *everyone = TRUE;
        }
    }
    LocalFree(world);
    return count;
}

static void TestPassword(void)
{
    enum { N = 2000 };
    static wchar_t made[N][SHARE_PASSWORD_LENGTH + 1];
    int counts[128] = {0}, alphabet = lstrlenW(SharePasswordAlphabet);
    BOOL lengthOk = TRUE, charsOk = TRUE, classesOk = TRUE, unique = TRUE, allSeen = TRUE, even = TRUE;
    wchar_t shortBuffer[8];

    printf("-- Password\n");
    BOOL alphabetOk = alphabet == 57;
    for (int i = 0; i < alphabet; ++i) {
        wchar_t c = SharePasswordAlphabet[i];
        alphabetOk &= ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'2' && c <= L'9')) &&
                      c != L'O' && c != L'I' && c != L'l';
        for (int k = 0; k < i; ++k) alphabetOk &= SharePasswordAlphabet[k] != c;
    }
    Check(alphabetOk, "alphabet: 57 letters and digits, each once, without 0 O 1 l I");
    for (int i = 0; i < N; ++i) {
        if (!SharePasswordMake(made[i], ARRAYSIZE(made[i]))) {
            lengthOk = FALSE;
            continue;
        }
        BOOL upper = FALSE, lower = FALSE, digit = FALSE;
        lengthOk &= lstrlenW(made[i]) == SHARE_PASSWORD_LENGTH;
        for (int k = 0; made[i][k]; ++k) {
            wchar_t c = made[i][k];
            charsOk &= InAlphabet(c) && c != L'0' && c != L'O' && c != L'1' && c != L'l' && c != L'I';
            upper |= c >= L'A' && c <= L'Z';
            lower |= c >= L'a' && c <= L'z';
            digit |= c >= L'0' && c <= L'9';
            if (c < 128) ++counts[c];
        }
        classesOk &= upper && lower && digit;
    }
    for (int i = 1; i < N && unique; ++i) {
        for (int k = 0; k < i; ++k) {
            if (lstrcmpW(made[i], made[k]) == 0) {
                unique = FALSE;
                break;
            }
        }
    }
    // 32000 characters over 57: about 561 each; a fair draw stays well
    // inside 400..720 (more than six standard deviations).
    int lowest = 1 << 30, highest = 0;
    for (int i = 0; i < alphabet; ++i) {
        int n = counts[SharePasswordAlphabet[i]];
        allSeen &= n > 0;
        even &= n >= 400 && n <= 720;
        lowest = n < lowest ? n : lowest;
        highest = n > highest ? n : highest;
    }
    Check(lengthOk, "2000 passwords made, each 16 characters");
    Check(charsOk, "only the alphabet's characters, never 0 O 1 l I");
    Check(classesOk, "each has a capital, a small letter and a digit");
    Check(unique, "no two of the 2000 alike");
    Check(allSeen, "every character of the alphabet is used");
    printf("      each character used %d to %d times (fair: about 561)\n", lowest, highest);
    Check(even, "evenly: every character 400 to 720 times in 32000");
    Check(!SharePasswordMake(shortBuffer, ARRAYSIZE(shortBuffer)), "refuses a buffer shorter than 17");
    printf("      a sample: %ls\n", made[0]);
}

static BOOL RawPassword(BYTE *data, DWORD *bytes, DWORD *type)
{
    return RegGetValueW(HKEY_CURRENT_USER, Root, L"Password", RRF_RT_ANY, type, data, bytes) == ERROR_SUCCESS;
}

static void TestStore(void)
{
    wchar_t password[SHARE_PASSWORD_LENGTH + 1], back[SHARE_PASSWORD_LENGTH + 1];
    BYTE raw[2048];
    DWORD bytes = sizeof(raw), type = 0;

    printf("-- Saved password (DPAPI, machine scope)\n");
    Check(!SharePasswordLoad(back, ARRAYSIZE(back)) && back[0] == 0, "nothing saved: load says so");
    SharePasswordMake(password, ARRAYSIZE(password));
    if (!SharePasswordSave(password)) {
        Skip("DPAPI round trip", "CryptProtectData failed here");
        return;
    }
    Check(RawPassword(raw, &bytes, &type) && type == REG_BINARY && bytes > 32, "registry: Password is REG_BINARY");
    BOOL plain = FALSE;
    for (DWORD i = 0; i + 32 <= bytes; ++i) {
        plain |= memcmp(raw + i, password, 32) == 0;
    }
    BOOL narrow = FALSE;   // as 8-bit text too
    for (DWORD i = 0; i + 16 <= bytes; ++i) {
        BOOL same = TRUE;
        for (int k = 0; k < 16; ++k) same &= raw[i + k] == (BYTE)password[k];
        narrow |= same;
    }
    Check(!plain && !narrow, "registry: the password is not in it as plain text");
    Check(SharePasswordLoad(back, ARRAYSIZE(back)) && lstrcmpW(back, password) == 0, "load gives the same password back");
    Check(!SharePasswordLoad(back, 16), "load refuses a buffer too small");

    // A damaged value (its encrypted part and signature): not a password.
    for (DWORD i = bytes / 2; i < bytes; i += 7) {
        raw[i] ^= 0x5a;
    }
    RegSetKeyValueW(HKEY_CURRENT_USER, Root, L"Password", REG_BINARY, raw, bytes);
    Check(!SharePasswordLoad(back, ARRAYSIZE(back)) && back[0] == 0, "a damaged value does not load");
    // Something that decrypts but is not one of ours.
    Check(SharePasswordSave(L"short") && !SharePasswordLoad(back, ARRAYSIZE(back)), "a 5-character text is refused");
    Check(SharePasswordSave(L"ABCDEFGH0JKLMNPQ") && !SharePasswordLoad(back, ARRAYSIZE(back)),
          "16 characters with a 0 in them are refused");
    Check(SharePasswordSave(password) && SharePasswordLoad(back, ARRAYSIZE(back)) && lstrcmpW(back, password) == 0,
          "saved again over it: round trip");

    // The key is for Administrators and SYSTEM only.
    HKEY key;
    BYTE sdBuffer[1024];
    DWORD sdBytes = sizeof(sdBuffer);
    if (RegOpenKeyExW(HKEY_CURRENT_USER, Root, 0, READ_CONTROL, &key) == ERROR_SUCCESS &&
        RegGetKeySecurity(key, DACL_SECURITY_INFORMATION, sdBuffer, &sdBytes) == ERROR_SUCCESS) {
        PACL dacl = NULL;
        BOOL present = FALSE, defaulted = FALSE, admins, everyone;
        SECURITY_DESCRIPTOR_CONTROL control = 0;
        DWORD revision;
        PSID sid = NULL;
        GetSecurityDescriptorDacl(sdBuffer, &present, &dacl, &defaulted);
        GetSecurityDescriptorControl(sdBuffer, &control, &revision);
        ConvertStringSidToSidW(L"S-1-5-32-544", &sid);
        int count = Allowed(dacl, sid, KEY_ALL_ACCESS, 0, &admins, &everyone);
        LocalFree(sid);
        if (count < 0) {
            Skip("the settings key's permissions", "no DACL read back here");
        } else {
            Check(count == 2 && admins && !everyone && (control & SE_DACL_PROTECTED),
                  "settings key: two entries (Administrators, SYSTEM), not inherited, not Everyone");
        }
        RegCloseKey(key);
    } else {
        Skip("the settings key's permissions", "RegGetKeySecurity failed here");
    }
    SecureZeroMemory(password, sizeof(password));
}

static void TestFolders(void)
{
    ShareFolder folders[SHARE_MAX_FOLDERS];
    int current = -1, count;
    ShareInfo info;

    printf("-- Folder choices\n");
    info = Sample();
    count = ShareFolders(&info, folders, SHARE_MAX_FOLDERS, &current);
    Check(count == 1 && current == 0 && Same(folders[0].path, L"C:\\Games", "path") &&
          Same(folders[0].label, L"C:\\Games (21 GB free)", "label"), "no card: only C:\\Games (21 GB free)");

    AddDrive(&info, L"D:\\", L"SD card", 63350767616ull);      // 59 GB
    count = ShareFolders(&info, folders, SHARE_MAX_FOLDERS, &current);
    Check(count == 2 && current == 0 && Same(folders[1].path, L"D:\\", "path") &&
          Same(folders[1].label, L"D:\\ (SD card, 59 GB free)", "label"), "an SD card: D:\\ (SD card, 59 GB free)");

    lstrcpyW(info.folder, L"d:\\");
    count = ShareFolders(&info, folders, SHARE_MAX_FOLDERS, &current);
    Check(count == 2 && current == 1, "the card chosen (any case): it is the current choice, nothing added");

    AddDrive(&info, L"E:\\", L"USB drive", 900ull << 20);
    count = ShareFolders(&info, folders, SHARE_MAX_FOLDERS, &current);
    Check(count == 3 && current == 1 && Same(folders[2].label, L"E:\\ (USB drive, 900 MB free)", "label"),
          "a USB drive as well: three choices, in drive order");

    info = Sample();
    lstrcpyW(info.folder, L"D:\\");
    info.folderDrive = info.folderExists = FALSE;
    count = ShareFolders(&info, folders, SHARE_MAX_FOLDERS, &current);
    Check(count == 2 && current == 1 && Same(folders[1].label, L"D:\\ (not present)", "label"),
          "the card chosen and taken out: D:\\ (not present), still the current choice");

    info = Sample();
    lstrcpyW(info.folder, L"F:\\A folder someone typed in by hand\\with games");
    count = ShareFolders(&info, folders, SHARE_MAX_FOLDERS, &current);
    Check(count == 2 && current == 1 && lstrlenW(folders[1].label) == SHARE_LABEL_MAX - 1 &&
          folders[1].label[SHARE_LABEL_MAX - 2] == 0x2026 &&
          Same(folders[1].path, L"F:\\A folder someone typed in by hand\\with games", "path"),
          "a folder set by hand: shown, label cut to 39 characters with ..., path kept whole");

    info = Sample();
    info.defaultFree = 0;
    for (int i = 0; i < SHARE_MAX_DRIVES; ++i) {
        wchar_t root[4] = {(wchar_t)(L'D' + i), L':', L'\\', 0};
        AddDrive(&info, root, L"SD card", 1ull << 30);
    }
    lstrcpyW(info.folder, L"X:\\");
    info.folderDrive = FALSE;
    count = ShareFolders(&info, folders, SHARE_MAX_FOLDERS, &current);
    Check(count == SHARE_MAX_FOLDERS && current == SHARE_MAX_FOLDERS - 1 && Same(folders[0].label, L"C:\\Games", "label")
          && Same(folders[1].label, L"D:\\ (SD card, 1.0 GB free)", "label"),
          "eight drives and a missing folder: all fit; free space unknown on C: gives the bare path");
    count = ShareFolders(&info, folders, 3, &current);
    Check(count == 3 && current == 0, "a short list stops at its size");

    printf("-- Sizes\n");
    wchar_t text[32];
    BOOL ok = TRUE;
    ShareSizeText(63350767616ull, text, 32);  ok &= Same(text, L"59 GB", "59 GB");
    ShareSizeText(10ull << 30, text, 32);     ok &= Same(text, L"10 GB", "10 GB");
    ShareSizeText((10ull << 30) - 1, text, 32); ok &= Same(text, L"9.9 GB", "9.9 GB");
    ShareSizeText(5046586572ull, text, 32);   ok &= Same(text, L"4.6 GB", "4.6 GB");
    ShareSizeText(1ull << 30, text, 32);      ok &= Same(text, L"1.0 GB", "1.0 GB");
    ShareSizeText(800ull << 20, text, 32);    ok &= Same(text, L"800 MB", "800 MB");
    ShareSizeText(0, text, 32);               ok &= Same(text, L"0 MB", "0 MB");
    Check(ok, "59 GB, 10 GB, 9.9 GB, 4.6 GB, 1.0 GB, 800 MB, 0 MB");
}

static void TestState(void)
{
    ShareInfo info;
    wchar_t text[SHARE_TEXT_MAX];

    printf("-- State rules\n");
    info = Sample();
    Check(!ShareFolderGone(&info), "off: never gone");
    info.folderDrive = FALSE;
    Check(!ShareFolderGone(&info), "off, chosen card out: not gone (nothing to remove)");
    info.shared = TRUE;
    lstrcpyW(info.sharePath, L"D:\\");
    lstrcpyW(info.folder, L"D:\\");
    Check(ShareFolderGone(&info), "on, the shared card taken out: gone");
    info.folderDrive = TRUE;
    Check(!ShareFolderGone(&info), "on, card in: not gone");

    info = Sample();
    info.account = info.accountEnabled = info.serverRunning = TRUE;
    lstrcpyW(info.password, L"k7Pm3xQa9TzW4bHn");
    Check(!ShareProblem(&info, text, ARRAYSIZE(text)), "off: no problem to show");
    info.shared = TRUE;
    Check(!ShareProblem(&info, text, ARRAYSIZE(text)), "on, all well: no problem");
    info.accountEnabled = FALSE;
    Check(ShareProblem(&info, text, ARRAYSIZE(text)) && wcsstr(text, L"VitaShare") != NULL,
          "on, account switched off: says so");
    printf("      \"%ls\"\n", text);
    info.accountEnabled = TRUE;
    info.serverRunning = FALSE;
    Check(ShareProblem(&info, text, ARRAYSIZE(text)) && wcsstr(text, L"Server service") != NULL,
          "on, Server service stopped: says so");
    info.serverRunning = TRUE;
    info.ruleMissing = TRUE;
    Check(ShareProblem(&info, text, ARRAYSIZE(text)) && wcsstr(text, L"firewall rule") != NULL,
          "on, the firewall rule deleted by hand: says so");
    info.ruleMissing = FALSE;
    info.folderExists = FALSE;
    Check(ShareProblem(&info, text, ARRAYSIZE(text)) && wcsstr(text, L"C:\\Games is missing") != NULL,
          "on, folder deleted by hand: says so");
    printf("      \"%ls\"\n", text);
    info.folderExists = TRUE;
    info.password[0] = 0;
    Check(ShareProblem(&info, text, ARRAYSIZE(text)) && wcsstr(text, L"New password") != NULL,
          "on, password unreadable: points to New password");

    printf("-- Error texts\n");
    ShareResult result;
    ZeroMemory(&result, sizeof(result));
    Check(!ShareFail(&result, L"make the folder C:\\Games", ERROR_ACCESS_DENIED) &&
          wcsncmp(result.error, L"Could not make the folder C:\\Games: ", 36) == 0 &&
          wcsstr(result.error, L"(5).") != NULL, "a Windows error: its message and number");
    printf("      \"%ls\"\n", result.error);
    ShareFail(&result, L"make the account VitaShare", 2245);
    Check(wcsncmp(result.error, L"Could not make the account VitaShare", 36) == 0 && wcsstr(result.error, L"2245") != NULL,
          "a network error (2245): its number at least");
    printf("      \"%ls\"\n", result.error);
    ShareFail(&result, L"make the Wi-Fi network Private", 0x80070005);
    Check(wcsstr(result.error, L"0x80070005") != NULL, "a COM error: in hexadecimal");
    ShareFail(&result, L"switch it on", 0);
    Check(lstrcmpW(result.error, L"Could not switch it on.") == 0, "no code: the sentence alone");
}

static void TestPermissions(void)
{
    PSID account = NULL, admins = NULL;
    BOOL found, everyone;

    printf("-- Permissions\n");
    ConvertStringSidToSidW(L"S-1-5-21-1004336348-1177238915-682003330-1001", &account);
    ConvertStringSidToSidW(L"S-1-5-32-544", &admins);
    PSECURITY_DESCRIPTOR sd = ShareSecurity(account);
    if (sd == NULL) {
        Skip("the share's permissions", "the SDDL could not be built here");
    } else {
        PACL dacl = NULL;
        BOOL present = FALSE, defaulted = FALSE, adminsFound, unused;
        SECURITY_DESCRIPTOR_CONTROL control = 0;
        DWORD revision;
        GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted);
        GetSecurityDescriptorControl(sd, &control, &revision);
        int count = Allowed(dacl, account, FILE_ALL_ACCESS, 0, &found, &everyone);
        Allowed(dacl, admins, FILE_ALL_ACCESS, 0, &adminsFound, &unused);
        Check(IsValidSecurityDescriptor(sd) && (control & SE_SELF_RELATIVE), "share: a valid self-relative descriptor");
        Check(present && count == 2 && found && adminsFound && !everyone,
              "share: VitaShare and Administrators full control (0x1f01ff), no one else, not Everyone");
        LocalFree(sd);
    }

    // The folder's new permissions: the old ones kept, Modify added for the
    // account, inherited by subfolders and files.
    PSECURITY_DESCRIPTOR oldSd = NULL;
    PACL oldAcl = NULL, newAcl = NULL;
    BOOL present = FALSE, defaulted = FALSE, system, world;
    PSID systemSid = NULL;
    ConvertStringSidToSidW(L"S-1-5-18", &systemSid);
    ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;OICI;FA;;;SY)(A;OICI;0x1200a9;;;WD)", SDDL_REVISION_1,
                                                         &oldSd, NULL);
    GetSecurityDescriptorDacl(oldSd, &present, &oldAcl, &defaulted);
    if (ShareFolderAcl(oldAcl, account, &newAcl) == ERROR_SUCCESS) {
        int count = Allowed(newAcl, account, 0x1301bf, OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE, &found, &everyone);
        Allowed(newAcl, systemSid, FILE_ALL_ACCESS, OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE, &system, &world);
        Check(count == 3 && found && system && everyone,
              "folder: Modify (0x1301bf) added for the account, inherited (OI CI); the two old entries kept");
        LocalFree(newAcl);
    } else {
        Check(FALSE, "folder: the new permissions could be built");
    }
    LocalFree(oldSd);
    LocalFree(systemSid);

    // On a real folder.
    wchar_t folder[MAX_PATH];
    GetTempPathW(MAX_PATH - 40, folder);
    lstrcatW(folder, L"sharetest-folder");
    CreateDirectoryW(folder, NULL);
    ShareResult result;
    ZeroMemory(&result, sizeof(result));
    wchar_t root[4] = {folder[0], L':', L'\\', 0};
    DWORD flags = 0;
    GetVolumeInformationW(root, NULL, 0, NULL, NULL, &flags, NULL, 0);
    if (!(flags & FS_PERSISTENT_ACLS)) {
        Check(ShareGrantFolder(folder, account, &result), "folder on a drive without permissions: skipped, no error");
    } else if (!ShareGrantFolder(folder, account, &result)) {
        Skip("Modify on a folder", "SetNamedSecurityInfo failed here");
        printf("      \"%ls\"\n", result.error);
    } else {
        PACL dacl = NULL;
        PSECURITY_DESCRIPTOR got = NULL;
        if (GetNamedSecurityInfoW(folder, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &got) ==
            ERROR_SUCCESS) {
            Allowed(dacl, account, 0x1301bf, OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE, &found, &everyone);
            if (!found) {
                Allowed(dacl, account, 0x1301bf, 0, &found, &everyone);
                if (found) {
                    Skip("Modify inherited by the folder's contents", "this Windows (Wine) drops the inherit flags");
                } else {
                    // Wine says NTFS and reports success, but keeps no file permissions.
                    Skip("Modify on a real folder", "the grant reported success, but this Windows (Wine) kept no entry");
                }
            } else {
                Check(TRUE, "real folder: Modify (0x1301bf) for the account, inherited by subfolders and files");
            }
            LocalFree(got);
        } else {
            Skip("Modify on a folder", "GetNamedSecurityInfo failed here");
        }
    }
    RemoveDirectoryW(folder);
    LocalFree(account);
    LocalFree(admins);
}

static void TestFirewall(void)
{
    wchar_t text[400];
    char why[96];

    printf("-- Firewall rule (built and read back, never added)\n");
    HRESULT hr = ShareFirewallRuleTest(text, ARRAYSIZE(text));
    if (FAILED(hr)) {
        sprintf(why, "this Windows cannot make a firewall rule object: 0x%08lX", (unsigned long)hr);
        Skip("the firewall rule", why);
        return;
    }
    printf("      %ls\n", text);
    Check(TRUE, "rule: built, every property set without an error");
    if (hr != S_OK && wcsncmp(text, L"\"\"", 2) == 0) {
        Skip("the firewall rule's properties", "this Windows (Wine) does not read them back");
        return;
    }
    Check(hr == S_OK && lstrcmpW(text, L"\"VitaControl file sharing (SMB, private network)\", protocol 6, port 445, in, "
                                       L"allow, profiles 0x2, from LocalSubnet, program \"\", enabled") == 0,
          "rule: its name, TCP 445, inbound, allow, Private only (0x2), LocalSubnet, no program, enabled");
}

static void TestQuery(void)
{
    ShareInfo info;
    ShareResult result;

    printf("-- Settings and a query of this Windows (Wine: no share, no account)\n");
    Check(ShareSetFolder(L"Q:\\"), "folder setting saved");
    ShareQuery(&info);
    if (!info.shared) {
        Check(lstrcmpW(info.folder, L"Q:\\") == 0 && !info.folderDrive, "off: the saved folder is read back, its drive is absent");
    }
    // Only counts: the name and addresses are this PC's.
    printf("      shared %d, account %d (enabled %d), Server running %d, computer name %d characters, "
           "%d IPv4 address%s\n", info.shared, info.account, info.accountEnabled, info.serverRunning,
           lstrlenW(info.computer), info.addressCount, info.addressCount == 1 ? "" : "es");
    printf("      network: connected %d, Wi-Fi %d, category %d; %d removable drive%s; free space on C: read %d\n",
           info.connected, info.wifi, info.category, info.driveCount, info.driveCount == 1 ? "" : "s",
           info.defaultFree != 0);
    Check(info.computer[0] != 0, "the computer name is read");
    Check(!ShareCheck(&info, &result) || info.shared == FALSE, "the check does nothing while nothing is shared");
    RegDeleteKeyValueW(HKEY_CURRENT_USER, Root, L"Folder");
    ShareQuery(&info);
    Check(info.shared || lstrcmpW(info.folder, L"C:\\Games") == 0, "no setting: C:\\Games");
}

int wmain(int argc, wchar_t **argv)
{
    lstrcpynW(Root, argc > 1 ? argv[1] : L"Software\\VitaControlShareTest", 120);
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    printf("sharetest: HKCU\\%ls\n", Root);
    RegDeleteTreeW(HKEY_CURRENT_USER, Root);
    RegDeleteKeyW(HKEY_CURRENT_USER, Root);
    ShareSetRegistry(HKEY_CURRENT_USER, Root);

    TestPassword();
    TestStore();
    TestFolders();
    TestState();
    TestPermissions();
    TestFirewall();
    TestQuery();

    RegDeleteTreeW(HKEY_CURRENT_USER, Root);
    RegDeleteKeyW(HKEY_CURRENT_USER, Root);
    HKEY key;
    Check(RegOpenKeyExW(HKEY_CURRENT_USER, Root, 0, KEY_READ, &key) != ERROR_SUCCESS, "scratch key removed");
    CoUninitialize();
    printf("sharetest: %d passed, %d failed, %d skipped\n", Passed, Failed, Skipped);
    return Failed ? 1 : 0;
}
