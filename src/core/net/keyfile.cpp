// Player key files (keyfile.h).
#include <windows.h>
#include <aclapi.h>
#include <dpapi.h>
#include <sddl.h>
#include <string.h>
#include <string>

#include "keyfile.h"
#include "monocypher.h"
#include "shared/hex.h"

#pragma comment(lib, "crypt32")
#pragma comment(lib, "advapi32")

namespace keyfile {

struct kind_text {
    const char *header, *purpose, *note;
    const wchar_t *title;
};
static const kind_text KINDS[] = {
    {"opentruck-key 2", "opentruck player key",
     "# opentruck player key: proves who you are to servers (roles, bans). It only works for this Windows account. To move or back it up: "
     "F2, Settings, Player key, Export key.", L"opentruck player key"},
    {"opentruck-device 1", "opentruck device key",
     "# opentruck device key: tells servers which PC this is, for staff. It only works for this Windows account and can't be moved. Without "
     "it a server's host has to allow this PC again.", L"opentruck device key"},
};
static DATA_BLOB purpose(kind what) {  // so another program's CryptUnprotectData call on our file needs to know what it is
    return {(DWORD)strlen(KINDS[what].purpose) + 1, (BYTE *)KINDS[what].purpose};
}

bool widen(const char *utf8, wchar_t *out, int size) {
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, out, size) > 0;
}
bool widen_path(const char *local, wchar_t *out, int size) { return MultiByteToWideChar(CP_ACP, 0, local, -1, out, size) > 0; }

void id_of(const uint8_t seed[32], char out[17]) {
    uint8_t copy[32], secret_key[64], public_key[32], hash[32];
    memcpy(copy, seed, sizeof copy);
    crypto_eddsa_key_pair(secret_key, public_key, copy);  // wipes copy
    crypto_wipe(secret_key, sizeof secret_key);
    crypto_blake2b(hash, sizeof hash, public_key, sizeof public_key);
    hex::encode(hash, 8, out);
}

static bool unprotect(const char *blob_hex, uint8_t seed[32], kind what) {
    size_t digits = strlen(blob_hex);
    if (!digits || digits % 2 || digits > 4000) return false;
    std::string blob(digits / 2, 0);
    if (!hex::decode_strict(blob_hex, blob.size(), (uint8_t *)&blob[0])) return false;
    DATA_BLOB in = {(DWORD)blob.size(), (BYTE *)&blob[0]}, extra = purpose(what), out = {};
    if (!CryptUnprotectData(&in, nullptr, &extra, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    bool ok = out.cbData == 32;
    if (ok) memcpy(seed, out.pbData, 32);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return ok;
}

result read(const wchar_t *path, uint8_t seed[32], bool *plain, char key_id[17], kind what) {
    if (plain) *plain = false;
    if (key_id) key_id[0] = 0;
    FILE *in = _wfopen(path, L"r");
    if (!in) return GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND ? MISSING : DAMAGED;
    char line[4200] = "", blob[4200] = "", id[17] = "";
    bool first = true, ours = false;
    result got = DAMAGED;
    while (fgets(line, sizeof line, in)) {
        line[strcspn(line, "\r\n")] = 0;
        if (first && what == PLAYER && strspn(line, "0123456789abcdefABCDEF") == 64 && strspn(line + 64, " \t") == strlen(line + 64) &&
            hex::decode_strict(line, 32, seed)) {
            if (plain) *plain = true;
            got = OK;
            break;
        }
        if (first) ours = !strcmp(line, KINDS[what].header);
        first = false;
        if (!ours) break;
        if (!strncmp(line, "dpapi ", 6)) memcpy(blob, line + 6, strlen(line + 6) + 1);
        else if (!strncmp(line, "id ", 3) && strlen(line + 3) == 16 && strspn(line + 3, "0123456789abcdef") == 16) memcpy(id, line + 3, 17);
    }
    fclose(in);
    SecureZeroMemory(line, sizeof line);
    if (ours && blob[0] && id[0]) {
        got = LOCKED;
        char opened[17];
        if (unprotect(blob, seed, what)) {
            id_of(seed, opened);
            got = strcmp(opened, id) ? DAMAGED : OK;
        }
        if (key_id) memcpy(key_id, id, 17);
    }
    if (got != OK) SecureZeroMemory(seed, 32);
    return got;
}

// Only this account, administrators and Windows itself, whatever the folder allows. Best effort: Wine may not do it.
static void close_to_others(const wchar_t *path) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return;
    BYTE user[256];
    DWORD got = 0;
    wchar_t *sid = nullptr;
    if (GetTokenInformation(token, TokenUser, user, sizeof user, &got) && ConvertSidToStringSidW(((TOKEN_USER *)user)->User.Sid, &sid)) {
        std::wstring rules = L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;" + std::wstring(sid) + L")";
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(rules.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
            SetFileSecurityW(path, DACL_SECURITY_INFORMATION, descriptor);
            LocalFree(descriptor);
        }
        LocalFree(sid);
    }
    CloseHandle(token);
}

bool write(const wchar_t *path, const uint8_t seed[32], kind what) {
    DATA_BLOB in = {32, (BYTE *)seed}, extra = purpose(what), out = {};
    if (!CryptProtectData(&in, KINDS[what].title, &extra, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    std::string blob(out.cbData * 2 + 1, 0);
    hex::encode(out.pbData, out.cbData, &blob[0]);
    LocalFree(out.pbData);
    char id[17];
    id_of(seed, id);
    std::wstring tmp = std::wstring(path) + L".tmp";
    FILE *file = _wfopen(tmp.c_str(), L"w");
    if (!file) return false;
    fprintf(file, "%s\ndpapi %s\nid %s\n%s\n", KINDS[what].header, blob.c_str(), id, KINDS[what].note);
    bool ok = !ferror(file) && !fflush(file);
    ok = fclose(file) == 0 && ok;
    uint8_t check[32];
    bool plain;
    ok = ok && read(tmp.c_str(), check, &plain, nullptr, what) == OK && !plain && !memcmp(check, seed, 32);
    SecureZeroMemory(check, sizeof check);
    if (ok) close_to_others(tmp.c_str());
    ok = ok && MoveFileExW(tmp.c_str(), path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

bool write_plain(FILE *out, const uint8_t seed[32]) {
    if (!out) return false;
    for (int i = 0; i < 32; i++) fprintf(out, "%02x", seed[i]);
    fprintf(out, "\n# opentruck player key: proves who you are to servers (roles, bans). Keep it private; don't share it.\n");
    bool ok = !ferror(out);
    return fclose(out) == 0 && ok;
}

}  // namespace keyfile
