// SPDX-License-Identifier: GPL-2.0-only
//
// File sharing over Wi-Fi (VitaControl 1.0.4): the SMB share "Games" that a
// PC copies games into. Every change the System page's "File sharing"
// section makes to Windows is in share.c.
//
// Switching on: the folder (C:\Games, or the root of a removable drive); the
// local account VitaShare (random password, in Users, hidden from the sign-in
// screen, password never expires, cannot be changed by the user); Modify on
// the folder for it (NTFS only); the Server service, Automatic and running;
// the share Games (VitaShare and Administrators, full control); VitaControl's
// own firewall rule (SHARE_RULE_NAME: inbound TCP 445 from the local subnet,
// Private networks only; Windows' File and Printer Sharing rules are left
// alone, as several of them cover Public networks too); a Public Wi-Fi network
// made Private. Switching off: the share and the firewall rule are deleted and
// the account disabled. The folder, its files, the password and the network
// category stay.
//
//   HKLM\SOFTWARE\VitaControl\Share     (Administrators and SYSTEM only)
//     Folder       REG_SZ     the folder chosen; absent = C:\Games
//     Password     REG_BINARY the password, DPAPI with machine scope
//     MadePrivate  REG_SZ     the network VitaControl set to Private
//
// The calls take seconds (the service, the permissions of a full card),
// so the page runs them on a worker thread with COM initialized. A function
// that changes something returns FALSE with a sentence for the page in
// result->error.
#pragma once

#include <windows.h>

#define SHARE_NAME L"Games"
#define SHARE_USER L"VitaShare"
#define SHARE_DEFAULT_FOLDER L"C:\\Games"
#define SHARE_RULE_NAME L"VitaControl file sharing (SMB, private network)"
#define SHARE_PASSWORD_LENGTH 16
#define SHARE_TEXT_MAX 240
#define SHARE_LABEL_MAX 40         // a folder choice's label, with the terminator (Item.choice)
#define SHARE_MAX_ADDRESSES 4
#define SHARE_MAX_DRIVES 8
#define SHARE_MAX_FOLDERS (SHARE_MAX_DRIVES + 2)

// The network categories, as INetwork has them.
enum { SHARE_NET_PUBLIC, SHARE_NET_PRIVATE, SHARE_NET_DOMAIN };

typedef struct {
    wchar_t root[4];               // "D:\"
    const wchar_t *kind;           // "SD card", "USB drive", "removable drive"
    ULONGLONG freeBytes;
} ShareDrive;

// What the page shows. ShareQuery fills it and changes nothing.
typedef struct {
    BOOL shared;                   // the share Games exists
    wchar_t sharePath[MAX_PATH];
    wchar_t folder[MAX_PATH];      // the share's folder, or the one chosen while off
    BOOL folderDrive;              // the folder's drive is there
    BOOL folderExists;
    ULONGLONG defaultFree;         // bytes free on C:
    int driveCount;                // removable drives with media, not C:
    ShareDrive drives[SHARE_MAX_DRIVES];
    BOOL account;                  // VitaShare exists
    BOOL accountEnabled;
    BOOL serverRunning;            // the Server service (LanmanServer)
    BOOL ruleMissing;              // shared, but the firewall rule is not there (FALSE if it cannot be told)
    wchar_t password[SHARE_PASSWORD_LENGTH + 1];   // "" when none is saved
    wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1];
    int addressCount;              // IPv4 of the adapters that are up
    wchar_t addresses[SHARE_MAX_ADDRESSES][16];
    BOOL connected;                // a network is connected
    BOOL wifi;                     // the network below is a Wi-Fi one
    wchar_t network[64];
    int category;                  // SHARE_NET_*
    BOOL madePrivate;              // VitaControl set this network to Private
} ShareInfo;

typedef struct {
    wchar_t error[SHARE_TEXT_MAX]; // what failed; "" when it worked
    wchar_t note[SHARE_TEXT_MAX];  // what the page should also say
    BOOL warn;                     // the note is a warning
} ShareResult;

typedef struct {
    wchar_t path[MAX_PATH];
    wchar_t label[SHARE_LABEL_MAX];   // "D:\ (SD card, 59 GB free)"
} ShareFolder;

// Reads the state. Needs COM on the calling thread.
void ShareQuery(ShareInfo *info);
// Switches sharing on with that folder; on a failure, what was done is undone.
BOOL ShareOn(const wchar_t *folder, ShareResult *result);
BOOL ShareOff(ShareResult *result);
// While on: shares another folder instead (the old one again if that fails).
BOOL ShareMove(const wchar_t *folder, ShareResult *result);
// A new password for VitaShare; the old one stays if this fails.
BOOL ShareNewPassword(ShareResult *result);
// While off: the folder to share next time. Only the setting.
BOOL ShareSetFolder(const wchar_t *folder);
// After ShareQuery: if the shared folder's drive has gone (a card taken out),
// switches sharing off, says so in result->note and queries again. TRUE if
// it did.
BOOL ShareCheck(ShareInfo *info, ShareResult *result);

// ---- The pieces, also for sharetest ----

// The registry key of the settings (sharetest uses a scratch key).
void ShareSetRegistry(HKEY hive, const wchar_t *path);
// 16 letters and digits from BCryptGenRandom, without 0 O 1 l I, with at
// least one capital, one small letter and one digit. length >= 17.
BOOL SharePasswordMake(wchar_t *password, int length);
extern const wchar_t SharePasswordAlphabet[];
BOOL SharePasswordSave(const wchar_t *password);
// FALSE when none is saved or it does not decrypt to a password.
BOOL SharePasswordLoad(wchar_t *password, int length);
// The folder choices: C:\Games, the root of each removable drive, and the
// current folder when it is neither ("E:\ (not present)"). *current is the
// current folder's index.
int ShareFolders(const ShareInfo *info, ShareFolder *out, int max, int *current);
// The shared folder's drive is gone.
BOOL ShareFolderGone(const ShareInfo *info);
// Something stops a PC from using the share while it is on; FALSE if not.
BOOL ShareProblem(const ShareInfo *info, wchar_t *text, int length);
// "59 GB", "4.7 GB", "800 MB".
void ShareSizeText(ULONGLONG bytes, wchar_t *text, int length);
// "Could not <what>: <Windows' message> (<code>)." into result->error.
BOOL ShareFail(ShareResult *result, const wchar_t *what, DWORD code);
// The share's security descriptor for that account SID: VitaShare and
// Administrators, full control (LocalFree it).
PSECURITY_DESCRIPTOR ShareSecurity(PSID account);
// The folder's permissions with Modify added for the account, inherited by
// subfolders and files; the old entries stay (LocalFree *acl).
DWORD ShareFolderAcl(PACL old, PSID account, PACL *acl);
// Builds the firewall rule as switching on adds it, without adding it, and
// reads it back into text: S_OK if every property is right, S_FALSE if not,
// a failure if the rule object cannot be made (sharetest).
HRESULT ShareFirewallRuleTest(wchar_t *text, int length);
// Grants the account Modify on the folder, inherited by what is in it.
// TRUE without doing anything on a drive without permissions (exFAT, FAT).
BOOL ShareGrantFolder(const wchar_t *folder, PSID account, ShareResult *result);
