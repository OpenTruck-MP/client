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

    FILE *in = fopen(file, "r");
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
