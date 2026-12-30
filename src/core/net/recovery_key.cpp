// Making and using the recovery code (recovery_key.h).
#define _CRT_RAND_S
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "identity.h"
#include "net.h"
#include "recovery_key.h"
#include "shared/hex.h"
#include "shared/recovery.h"

namespace recovery_key {

static const ot_host *g_host;
static SRWLOCK g_lock = SRWLOCK_INIT;  // g_info and g_typed
static info g_info;
static char g_typed[96];
static otp::recovery_set_body g_said;
static bool g_have;

static void set_status(bool failed, const char *fmt, ...) {
    char text[sizeof g_info.text];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    AcquireSRWLockExclusive(&g_lock);
    memcpy(g_info.text, text, sizeof text);
    g_info.failed = failed;
    ReleaseSRWLockExclusive(&g_lock);
    if (text[0]) g_host->log("[key] %s", text);
}
void status(info *out) {
    AcquireSRWLockShared(&g_lock);
    *out = g_info;
    ReleaseSRWLockShared(&g_lock);
}
static void file_path(char *out, size_t size) { snprintf(out, size, "%srecovery.txt", g_host->data_dir); }

static bool load(otp::recovery_set_body *out) {
    char path[300], line[256] = "", key[80], sig[160];
    unsigned long long made;
    file_path(path, sizeof path);
    FILE *in = fopen(path, "r");
    if (!in) return false;
    bool ok = fgets(line, sizeof line, in) != nullptr;
    fclose(in);
    if (!ok || sscanf(line, "opentruck-recovery %79s %llu %159s", key, &made, sig) != 3) return false;
    out->made = made;
    return strlen(key) == 64 && strlen(sig) == 128 && hex::decode(key, 32, out->recovery_key) && hex::decode(sig, 64, out->sig);
}
static bool save(const otp::recovery_set_body &said) {
    char path[300], next[310], key[65], sig[129];
    file_path(path, sizeof path);
    snprintf(next, sizeof next, "%s.new", path);
    hex::encode(said.recovery_key, 32, key);
    hex::encode(said.sig, 64, sig);
    FILE *out = fopen(next, "w");
    if (!out) return false;
    fprintf(out, "opentruck-recovery %s %llu %s\nServers learn your recovery key from this. The code to use it isn't in here, only on your paper.\n",
            key, (unsigned long long)said.made, sig);
    bool ok = !ferror(out);
    ok = !fclose(out) && ok && MoveFileExA(next, path, MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileA(next);
    return ok;
}
void reload() {
    if (!g_host) return;
    uint8_t player_key[32];
    g_have = net::my_public_key(player_key) && load(&g_said) && recovery::good(g_said, player_key);
    net::set_recovery(g_have ? &g_said : nullptr);
    char since[16] = "";
    time_t made = (time_t)g_said.made;
    tm local;
    if (g_have && !localtime_s(&local, &made)) strftime(since, sizeof since, "%Y-%m-%d", &local);
    AcquireSRWLockExclusive(&g_lock);
    g_info.have = g_have;
    memcpy(g_info.since, since, sizeof since);
    ReleaseSRWLockExclusive(&g_lock);
}
void init(const ot_host *host) {
    g_host = host;
    reload();
}

static bool vouch(const uint8_t code[recovery::CODE_BYTES]) {  // for the key we use now
    uint8_t player_key[32];
    if (!net::my_public_key(player_key)) {
        set_status(true, "You have no player key");
        return false;
    }
    otp::recovery_set_body said, before;
    uint64_t made = (uint64_t)time(nullptr);
    if (load(&before) && before.made >= made) made = before.made + 1;  // servers only take a newer one
    recovery::vouch(code, player_key, made, &said);
    if (!save(said)) {
        set_status(true, "Can't save it, nothing changed");
        return false;
    }
    reload();
    return g_have;
}
void make() {
    uint8_t code[recovery::CODE_BYTES];
    for (int i = 0; i < recovery::CODE_BYTES; i += 4) {
        unsigned random;
        if (rand_s(&random)) {
            set_status(true, "No random source for a code");
            return;
        }
        memcpy(code + i, &random, 4);
    }
    if (vouch(code)) {
        AcquireSRWLockExclusive(&g_lock);
        recovery::code_text(code, g_info.code);
        ReleaseSRWLockExclusive(&g_lock);
        set_status(false, "Made a recovery code. Write it down now, it's only shown once");
    }
    crypto_wipe(code, sizeof code);
}
void hide() {
    AcquireSRWLockExclusive(&g_lock);
    crypto_wipe(g_info.code, sizeof g_info.code);
    ReleaseSRWLockExclusive(&g_lock);
    set_status(false, "%s", "");
}

void type(const char *code) {
    AcquireSRWLockExclusive(&g_lock);
    snprintf(g_typed, sizeof g_typed, "%s", code);
    ReleaseSRWLockExclusive(&g_lock);
}
void use() {
    char typed[sizeof g_typed];
    AcquireSRWLockExclusive(&g_lock);
    memcpy(typed, g_typed, sizeof typed);
    crypto_wipe(g_typed, sizeof g_typed);
    ReleaseSRWLockExclusive(&g_lock);
    uint8_t code[recovery::CODE_BYTES], player_key[32];
    bool ok = recovery::code_read(typed, code);
    crypto_wipe(typed, sizeof typed);
    if (!ok) {
        set_status(true, "That code isn't right, check it for a typo");
        return;
    }
    otp::recovery_set_body test;
    bool new_key = false;
    if (g_have && net::my_public_key(player_key)) {
        recovery::vouch(code, player_key, 0, &test);
        new_key = !memcmp(test.recovery_key, g_said.recovery_key, sizeof test.recovery_key);
    }
    if (new_key && !identity::new_key()) {
        set_status(true, "Can't make a new player key, nothing changed");
    } else if (vouch(code)) {
        char key_id[17] = "";
        net::my_key_id(key_id);
        set_status(false, new_key ? "You have a new player key, %s. Each server gives it your account when you join, and the old key stops working there"
                                  : "Each server gives your account to this key, %s, when you join", key_id);
        net::rejoin();
    }
    crypto_wipe(code, sizeof code);
}

void command(const char *args) {
    while (*args == ' ') args++;
    if (!strcmp(args, "make")) make();
    else if (!strcmp(args, "use")) use();
    else if (!strcmp(args, "hide")) hide();
    else g_host->log("[key] recovery code: %s. Make or use one in F2, Settings", g_have ? g_info.since : "none");
}

}  // namespace recovery_key
