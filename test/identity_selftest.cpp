// Offline test of player key export and import (net/identity.cpp): identity_selftest <empty scratch dir> [site].
// Prints the account link and its code last, for a test against the site. Exit code = failures.
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "../src/core/net/identity.h"
#include "../src/core/net/net.h"

static int g_failed;
static char g_log[20000];
static void log_line(const char *fmt, ...) {
    size_t used = strlen(g_log);
    va_list args;
    va_start(args, fmt);
    vsnprintf(g_log + used, sizeof g_log - used, fmt, args);
    va_end(args);
}
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    g_failed += !ok;
}
static bool exists(const char *path) { return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES; }

static bool slurp(const char *path, char *out) {  // out: 5000
    FILE *in = fopen(path, "r");
    if (!in) return false;
    out[fread(out, 1, 4999, in)] = 0;
    fclose(in);
    return true;
}
static void spit(const char *path, const char *text) {
    if (FILE *out = fopen(path, "w")) {
        fputs(text, out);
        fclose(out);
    }
}
static bool only_us(const char *path) {  // 3 entries, none inherited
    BYTE buffer[2048];
    DWORD needed;
    BOOL present, defaulted;
    PACL list = nullptr;
    SECURITY_DESCRIPTOR_CONTROL control;
    DWORD revision;
    return GetFileSecurityA(path, DACL_SECURITY_INFORMATION, buffer, sizeof buffer, &needed) &&
           GetSecurityDescriptorDacl(buffer, &present, &list, &defaulted) && present && list && list->AceCount == 3 &&
           GetSecurityDescriptorControl(buffer, &control, &revision) && (control & SE_DACL_PROTECTED);
}

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    char pc1[300], pc2[300], file[400], quoted[410], kept[400], first[17], second[17], now[17], secret[80] = {};
    snprintf(pc1, sizeof pc1, "%s\\pc1\\", argv[1]);
    snprintf(pc2, sizeof pc2, "%s\\pc2\\", argv[1]);
    CreateDirectoryA(pc1, nullptr);
    CreateDirectoryA(pc2, nullptr);
    net::set_log(log_line);
    ot_host host1 = {sizeof host1, OT_API_VERSION, log_line, pc1}, host2 = {sizeof host2, OT_API_VERSION, log_line, pc2};

    identity::init(&host1);
    check(net::my_key_id(first), "PC 1 makes a key");
    check(identity::export_key(argv[1]), "export");
    snprintf(file, sizeof file, "%s\\opentruck-key-%s.txt", argv[1], first);
    check(exists(file), "the file is named after the key id");

    identity::init(&host2);
    check(net::my_key_id(second) && strcmp(first, second), "PC 2 makes its own key");
    snprintf(quoted, sizeof quoted, "\"%s\"", file);
    check(identity::import_key(quoted) && net::my_key_id(now) && !strcmp(now, first), "import, path in quotes: PC 2 has PC 1's key");
    snprintf(kept, sizeof kept, "%sidentity-%s.key", pc2, second);
    check(exists(kept), "the replaced key is kept");
    identity::init(&host2);
    check(net::my_key_id(now) && !strcmp(now, first), "still that key after a restart");
    check(identity::import_key(kept) && net::my_key_id(now) && !strcmp(now, second), "the kept key can be imported again");
    check(identity::import_key(kept) && net::my_key_id(now) && !strcmp(now, second), "importing the same key changes nothing");
    check(exists(kept), "and doesn't delete the file it came from");

    snprintf(kept, sizeof kept, "%s\\bad.txt", argv[1]);
    FILE *out = fopen(kept, "w");
    fprintf(out, "0123 not a key\n");
    fclose(out);
    check(!identity::import_key(kept) && net::my_key_id(now) && !strcmp(now, second), "a file without a key is refused");
    check(!identity::import_key("C:\\nope\\nope.txt") && !identity::import_key("\"\""), "a missing file is refused");
    identity::key_status status;
    identity::status(&status);
    check(status.failed && !strcmp(status.key_id, second), "status has the error and the current key");

    // protected files (keyfile.h)
    char folder3[300], own[330], backup[330], text[5000], tmp[340];
    snprintf(folder3, sizeof folder3, "%s\\pc3\\", argv[1]);
    CreateDirectoryA(folder3, nullptr);
    snprintf(own, sizeof own, "%sidentity.key", folder3);
    snprintf(backup, sizeof backup, "%sidentity-%s.key", folder3, second);
    snprintf(tmp, sizeof tmp, "%s.tmp", own);
    ot_host host3 = {sizeof host3, OT_API_VERSION, log_line, folder3};
    char exported[80] = {};
    FILE *in = fopen(file, "r");
    if (in) {
        if (!fgets(exported, sizeof exported, in)) exported[0] = 0;
        fclose(in);
    }
    exported[strcspn(exported, "\n")] = 0;
    check(CopyFileA(file, own, FALSE) && CopyFileA(file, backup, FALSE), "PC 3 has the plain files of an older version");
    identity::init(&host3);
    identity::status(&status);
    check(net::my_key_id(now) && !strcmp(now, first), "same key after the move to a protected file");
    check(status.text[0] && !status.failed, "it says to export the key once");
    check(slurp(own, text) && !strstr(text, exported) && strstr(text, "dpapi ") && strstr(text, first), "the file doesn't hold the secret");
    check(slurp(backup, text) && !strstr(text, exported) && strstr(text, "dpapi "), "nor does the kept one");
    check(!exists(tmp), "no temporary file is left");
    unsigned byte;
    check(sscanf(text, "%2x", &byte) != 1, "older cores read it as damaged, so they don't replace it");
    identity::init(&host3);
    identity::status(&status);
    check(net::my_key_id(now) && !strcmp(now, first) && !status.text[0], "and again after a restart, without the message");
    check(only_us(own), "only this account, administrators and Windows may open it");

    slurp(own, text);  // someone else's: DPAPI refuses a changed blob the same way as one from another account
    char *blob = strstr(text, "dpapi ") + 6;
    blob[200] = blob[200] == '0' ? '1' : '0';
    spit(own, text);
    identity::init(&host3);
    identity::status(&status);
    check(!net::my_key_id(now) && status.failed, "a key Windows can't open: no key, and it says so");
    char after[5000];
    check(slurp(own, after) && !strcmp(text, after), "and the file is left alone");
    check(identity::import_key(file) && net::my_key_id(now) && !strcmp(now, first), "importing the exported one fixes it");
    snprintf(kept, sizeof kept, "%sidentity-unread-1.key", folder3);
    check(slurp(kept, after) && !strcmp(text, after), "the unreadable one is kept");
    spit(own, "opentruck-key 2\ndpapi 00\n");
    identity::init(&host3);
    check(!net::my_key_id(now) && slurp(own, after) && strlen(after) == 25, "a cut file: no key, left alone");
    HANDLE busy = nullptr;
    CopyFileA(file, own, FALSE);
    busy = CreateFileA(own, GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    identity::init(&host3);
    check(!net::my_key_id(now), "a file in use isn't taken for a missing one");
    CloseHandle(busy);
    identity::init(&host3);
    check(net::my_key_id(now) && !strcmp(now, first), "and it works again afterwards");
    identity::init(&host2);

    in = fopen(file, "r");
    if (in) {
        if (!fgets(secret, sizeof secret, in)) secret[0] = 0;
        fclose(in);
    }
    secret[strcspn(secret, "\n")] = 0;
    check(strlen(secret) == 64 && !strstr(g_log, secret), "the secret is never logged");
    if (argc > 2) identity::set_site(argv[2]);
    bool linked = identity::link_account(false);
    identity::status(&status);
    check(linked && strlen(status.link_code) == 4 && strstr(status.link, "/account/key?k="), "account link");
    check(!strstr(g_log, status.link) && !strstr(g_log, "&s="), "the link is never logged");
    identity::set_site("calc.exe");
    check(!identity::link_account(true), "only https is opened");
    printf("link %s\ncode %s\nkey %s\n", status.link, status.link_code, status.key_id);
    printf("%d failed\n", g_failed);
    return g_failed;
}
