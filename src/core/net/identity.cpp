// Player key export, import and account link (identity.h). The secret itself never goes to the log, the console or the clipboard.
#define _CRT_RAND_S  // rand_s for the link's nonce
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <string>

#include "monocypher.h"

#include "identity.h"
#include "keyfile.h"
#include "net.h"
#include "recovery_key.h"
#include "secure_session.h"
#include "server_password.h"
#include "shared/hex.h"

namespace identity {

static const ot_host *g_host;
static SRWLOCK g_lock = SRWLOCK_INIT;
static key_status g_status;
static char g_site[200] = "https://client.opentruck.xyz";

static void set_status(bool failed, const char *fmt, ...) {
    key_status next = {};
    if (!net::my_key_id(next.key_id)) next.key_id[0] = 0;
    va_list args;
    va_start(args, fmt);
    vsnprintf(next.text, sizeof next.text, fmt, args);
    va_end(args);
    next.failed = failed;
    AcquireSRWLockExclusive(&g_lock);
    g_status = next;
    ReleaseSRWLockExclusive(&g_lock);
    if (next.text[0]) g_host->log("[key] %s", next.text);
}
void status(key_status *out) {
    AcquireSRWLockShared(&g_lock);
    *out = g_status;
    ReleaseSRWLockShared(&g_lock);
}
static void key_path(char *out, size_t size) { snprintf(out, size, "%sidentity.key", g_host->data_dir); }
static bool key_file(wchar_t *out, int size) {
    char path[300];
    key_path(path, sizeof path);
    return keyfile::widen_path(path, out, size);
}
// Keys that import_key kept were plain files too.
static void protect_kept_keys() {
    wchar_t dir[300], path[600];
    if (!keyfile::widen_path(g_host->data_dir, dir, 300)) return;
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW((std::wstring(dir) + L"identity-*.key").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        uint8_t seed[32];
        bool plain;
        swprintf(path, 600, L"%s%s", dir, found.cFileName);
        if (keyfile::read(path, seed, &plain) == keyfile::OK && plain) keyfile::write(path, seed);
        SecureZeroMemory(seed, sizeof seed);
    } while (FindNextFileW(search, &found));
    FindClose(search);
}

void init(const ot_host *host) {
    g_host = host;
    char path[300];
    key_path(path, sizeof path);
    net::load_identity(path);
    snprintf(path, sizeof path, "%sknown_servers.txt", g_host->data_dir);
    secure_session::load_known(path);
    snprintf(path, sizeof path, "%sserver_passwords.txt", g_host->data_dir);
    server_password::load(path);
    protect_kept_keys();
    recovery_key::init(host);
    switch (net::last_identity_note()) {
    case net::IN_PROTECTED:
        set_status(false, "Your key now only works on this Windows account. Export it once, in case you reinstall Windows");
        break;
    case net::IN_LOCKED: set_status(true, "Windows can't open your player key. Import the key you exported"); break;
    case net::IN_DAMAGED: set_status(true, "Your player key is damaged. Import the key you exported"); break;
    default: set_status(false, "%s", ""); break;
    }
}

bool export_key(const char *folder) {
    char key_id[17];
    wchar_t path[300];
    uint8_t seed[32];
    if (!net::my_key_id(key_id) || !key_file(path, 300) || keyfile::read(path, seed) != keyfile::OK) {
        set_status(true, "No player key to export");
        return false;
    }
    wchar_t dir[MAX_PATH], file[MAX_PATH + 48];
    bool ok = folder ? keyfile::widen(folder, dir, MAX_PATH) : SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, SHGFP_TYPE_CURRENT, dir) == S_OK;
    if (ok) {
        swprintf(file, sizeof file / sizeof file[0], L"%s\\opentruck-key-%hs.txt", dir, key_id);
        ok = keyfile::write_plain(_wfopen(file, L"w"), seed);
    }
    SecureZeroMemory(seed, sizeof seed);
    if (ok) set_status(false, "Saved as opentruck-key-%s.txt in your Documents folder", key_id);
    else set_status(true, "Can't write to your Documents folder");
    return ok;
}

// `seed` is our key from now on (it gets wiped). The one we had is kept next to it.
static bool replace_key(uint8_t seed[32], char old_id[17], char new_id[17]) {
    char path[300];
    wchar_t file[300];
    old_id[0] = new_id[0] = 0;
    key_path(path, sizeof path);
    bool ok = key_file(file, 300);
    if (ok && GetFileAttributesW(file) != INVALID_FILE_ATTRIBUTES) {  // never lose the key we had
        char kept[340];
        if (net::my_key_id(old_id)) {
            snprintf(kept, sizeof kept, "%sidentity-%s.key", g_host->data_dir, old_id);
            ok = CopyFileA(path, kept, FALSE) != 0;
        } else {  // Windows can't open it now, maybe it can later
            int n = 1;
            do snprintf(kept, sizeof kept, "%sidentity-unread-%d.key", g_host->data_dir, n);
            while (!(ok = CopyFileA(path, kept, TRUE) != 0) && GetLastError() == ERROR_FILE_EXISTS && ++n < 100);
        }
    }
    ok = ok && keyfile::write(file, seed);
    SecureZeroMemory(seed, 32);
    if (!ok) {
        set_status(true, "Can't replace the player key, nothing changed");
        return false;
    }
    ok = net::load_identity(path) && net::my_key_id(new_id);
    recovery_key::reload();
    if (!ok) set_status(true, "The new key didn't load, restart the game");
    return ok;
}
bool new_key() {
    uint8_t seed[32];
    char old_id[17], new_id[17];
    for (int i = 0; i < 32; i += 4) {
        unsigned random;
        if (rand_s(&random)) return false;
        memcpy(seed + i, &random, 4);
    }
    if (!replace_key(seed, old_id, new_id)) return false;
    set_status(false, "%s", "");
    return true;
}
bool import_key(const char *given) {
    char path[300], old_id[17], new_id[17];
    while (*given == ' ' || *given == '"') given++;
    size_t len = strlen(given);
    while (len && (given[len - 1] == ' ' || given[len - 1] == '"')) len--;
    wchar_t file[300];
    uint8_t seed[32];
    if (!len || len >= sizeof path) {
        set_status(true, "Give the path of a key file");
        return false;
    }
    memcpy(path, given, len);
    path[len] = 0;
    keyfile::result got = keyfile::widen(path, file, 300) ? keyfile::read(file, seed) : keyfile::MISSING;
    if (got != keyfile::OK) {
        set_status(true, got == keyfile::MISSING  ? "Can't open that file"
                         : got == keyfile::LOCKED ? "That key only works on the Windows account it was made on"
                                                  : "That file has no player key in it");
        return false;
    }
    if (!replace_key(seed, old_id, new_id)) return false;
    if (!strcmp(old_id, new_id)) {
        set_status(false, "That's the key you already use");
    } else {
        set_status(false, "Now using key %s, from the next time you join", new_id);
    }
    return true;
}

void set_site(const char *url) {
    snprintf(g_site, sizeof g_site, "%s", url && url[0] ? url : "https://client.opentruck.xyz");
    for (size_t len = strlen(g_site); len && g_site[len - 1] == '/'; len--) g_site[len - 1] = 0;
}
bool link_account(bool open_browser) {
    if (strncmp(g_site, "https://", 8) && strncmp(g_site, "http://localhost:", 17)) {  // it goes to ShellExecute
        set_status(true, "account_url in config.ini has to start with https://");
        return false;
    }
    uint8_t nonce[16], public_key[32], signature[64], hash[32];
    for (int i = 0; i < 16; i += 4) {
        unsigned random;
        if (rand_s(&random)) {
            set_status(true, "No random source for the link");
            return false;
        }
        memcpy(nonce + i, &random, 4);
    }
    char nonce_hex[33], key_hex[65], signature_hex[129], text[320], link[512];
    hex::encode(nonce, 16, nonce_hex);
    long long now = (long long)time(nullptr);
    snprintf(text, sizeof text, "opentruck-link-v1\n%s\n%lld\n%s", g_site, now, nonce_hex);
    if (!net::sign_text(text, public_key, signature)) {
        set_status(true, "No player key to link");
        return false;
    }
    hex::encode(public_key, 32, key_hex);
    hex::encode(signature, 64, signature_hex);
    snprintf(link, sizeof link, "%s/account/key?k=%s&t=%lld&n=%s&s=%s", g_site, key_hex, now, nonce_hex, signature_hex);
    snprintf(text, sizeof text, "opentruck-link-code\n%s", nonce_hex);
    crypto_blake2b(hash, sizeof hash, (const uint8_t *)text, strlen(text));
    uint32_t number;
    memcpy(&number, hash, 4);

    bool opened = open_browser && (INT_PTR)ShellExecuteA(nullptr, "open", link, nullptr, nullptr, SW_SHOWNORMAL) > 32;
    if (opened || !open_browser) set_status(false, "Finish in your browser within 15 minutes");
    else set_status(true, "Couldn't open your browser. Press Copy link and open it yourself");
    AcquireSRWLockExclusive(&g_lock);  // set_status cleared these: any other result means the link is old
    snprintf(g_status.link_code, sizeof g_status.link_code, "%04u", number % 10000);
    snprintf(g_status.link, sizeof g_status.link, "%s", link);
    ReleaseSRWLockExclusive(&g_lock);
    return opened || !open_browser;
}

void command(const char *args) {
    while (*args == ' ') args++;
    char key_id[17];
    if (!strcmp(args, "export")) export_key();
    else if (!strncmp(args, "import ", 7)) import_key(args + 7);
    else if (!strcmp(args, "link")) link_account();
    else if (!strncmp(args, "recovery", 8)) recovery_key::command(args + 8);
    else if (*args) g_host->log("[key] usage: key | key export | key import <file> | key link | key recovery");
    else g_host->log("[key] player key %s", net::my_key_id(key_id) ? key_id : "none");
}

}  // namespace identity
