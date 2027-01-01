// The secure login on our side (secure_session.h).
#define _CRT_RAND_S
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <algorithm>
#include <string>
#include <vector>

#include "monocypher.h"
#include "secure_session.h"
#include "server_password.h"
#include "shared/device.h"
#include "shared/hex.h"
#include "shared/password.h"
#include "shared/secure.h"

namespace secure_session {

struct known_server {
    std::string address;  // host:port as the player joins it, lower case
    uint8_t key[32];
};
static std::string g_path;
static std::vector<known_server> g_known;
static std::vector<std::string> g_old;  // addresses where the player is fine with the old login
static std::string g_address;

static bool g_have_keys, g_have_master, g_sealed, g_encrypt;  // g_encrypt: the server's hello says so
static uint8_t g_secret[32], g_public[32], g_cookie[otp::COOKIE_SIZE];
static uint8_t g_join[otp::MAX_PACKET];
static int g_join_len;
static uint8_t g_auth[secure::AUTH_SIZE], g_server_key[32], g_other_key[32];
static bool g_have_server_key;
static secure::session g_session;
static secure::joiner g_joiner;
static uint32_t g_split_id;
static trouble g_problem;
// Between SECURE_HELLO and our SECURE_AUTH, while the key for the password is made
static server_password::slow_key g_password_key;
static uint8_t g_pending_master[secure::HASH], g_pending_both[secure::HASH];
static bool g_password_trouble;

static known_server *find(const std::string &address) {
    for (auto &server : g_known)
        if (server.address == address) return &server;
    return nullptr;
}
static bool in_old(const std::string &address) { return std::find(g_old.begin(), g_old.end(), address) != g_old.end(); }
void load_known(const char *path) {
    g_path = path;
    g_known.clear();
    g_old.clear();
    FILE *in = fopen(path, "r");
    if (!in) return;
    char line[256], address[128], digits[80];
    while (fgets(line, sizeof line, in)) {
        known_server server;
        if (line[0] == '#' || sscanf(line, "%127s %79s", address, digits) != 2) continue;
        if (!strcmp(digits, "old") && !in_old(address)) g_old.push_back(address);
        if (strlen(digits) != 64 || !hex::decode(digits, 32, server.key) || find(address)) continue;
        server.address = address;
        g_known.push_back(server);
    }
    fclose(in);
}
static void save_known() {
    if (g_path.empty()) return;
    std::string next = g_path + ".new";
    FILE *out = fopen(next.c_str(), "w");
    if (!out) return;
    fprintf(out, "# The servers you joined and their keys, so opentruck notices when another one takes their place.\n"
                 "# old = an old server without a key, and you said that's fine.\n");
    for (auto &server : g_known) {
        char digits[65];
        hex::encode(server.key, 32, digits);
        fprintf(out, "%s %s\n", server.address.c_str(), digits);
    }
    for (auto &address : g_old)
        if (!find(address)) fprintf(out, "%s old\n", address.c_str());
    bool ok = !ferror(out);
    ok = !fclose(out) && ok;
    if (ok) MoveFileExA(next.c_str(), g_path.c_str(), MOVEFILE_REPLACE_EXISTING);
    else DeleteFileA(next.c_str());
}
static void remember(const uint8_t key[32]) {
    known_server *server = find(g_address);
    if (server && !memcmp(server->key, key, 32)) return;
    if (!server) {
        g_known.push_back({g_address, {}});
        server = &g_known.back();
    }
    memcpy(server->key, key, 32);
    g_old.erase(std::remove(g_old.begin(), g_old.end(), g_address), g_old.end());  // from now on only the secure login
    save_known();
}
bool known() { return find(g_address) != nullptr; }
bool old_login_ok() { return !g_sealed && !known() && in_old(g_address); }

void restart() {
    crypto_wipe(g_secret, sizeof g_secret);
    crypto_wipe(&g_session, sizeof g_session);
    crypto_wipe(g_pending_master, sizeof g_pending_master);
    g_password_key.cancel();
    g_password_trouble = false;
    g_session = secure::session();
    g_joiner = secure::joiner();
    memset(g_cookie, 0, sizeof g_cookie);
    g_have_keys = g_have_master = g_sealed = g_have_server_key = false;
    g_join_len = 0;
}
void begin(const char *host, uint16_t port) {
    restart();
    g_problem = NONE;
    g_address = server_password::address_of(host, port);
}

int join_tail(uint8_t *out) {
    if (!g_have_keys) {
        for (int i = 0; i < 32; i += 4) {
            unsigned random;
            if (rand_s(&random)) return 0;
            memcpy(g_secret + i, &random, 4);
        }
        crypto_x25519_public_key(g_public, g_secret);
        g_have_keys = true;
    }
    otp::secure_join join;
    memcpy(join.session_key, g_public, sizeof join.session_key);
    memcpy(join.cookie, g_cookie, sizeof join.cookie);
    memcpy(out, &join, sizeof join);
    return (int)sizeof join;
}
void joined_with(const uint8_t *body, int body_len) {
    memcpy(g_join, body, (size_t)body_len);
    g_join_len = body_len;
}
void on_retry(const uint8_t *body, int body_len) {
    if (body_len >= otp::COOKIE_SIZE) memcpy(g_cookie, body, otp::COOKIE_SIZE);
}
static uint8_t g_both[secure::HASH];  // the transcript of the session we're in
// Everything for SECURE_AUTH is there. proof: of the password, zeros = none
static void finish(const uint8_t master[secure::HASH], const uint8_t both[secure::HASH], const uint8_t proof[otp::AUTH_PASSWORD_SIZE],
                   const uint8_t secret_key[64], const uint8_t public_key[32], const uint8_t **auth_out, int *auth_len) {
    secure::make_auth(master, both, secret_key, public_key, proof, g_auth);
    secure::start(master, both, g_auth, sizeof g_auth, false, g_encrypt, &g_session);
    crypto_wipe(g_secret, sizeof g_secret);
    memcpy(g_both, both, sizeof g_both);
    g_have_master = g_have_server_key = true;
    *auth_out = auth(auth_len);
}
bool on_hello(const uint8_t *body, int body_len, const uint8_t secret_key[64], const uint8_t public_key[32], const uint8_t **auth_out, int *auth_len) {
    if (g_have_master) {  // our answer got lost. Always the same one: its key may only be used once
        *auth_out = auth(auth_len);
        return !g_sealed;
    }
    if (g_password_key.running() || g_password_trouble) return false;
    otp::secure_hello_body hello;
    if (!g_have_keys || !g_join_len || body_len < (int)sizeof hello) return false;
    memcpy(&hello, body, sizeof hello);
    uint8_t both[secure::HASH], master[secure::HASH], no_password[otp::AUTH_PASSWORD_SIZE] = {};
    int cookie_at = g_join_len - (int)sizeof(otp::secure_join) + (int)offsetof(otp::secure_join, cookie);
    if (!secure::transcript(g_join, g_join_len, cookie_at, body + secure::HELLO_SIGNED, body_len - secure::HELLO_SIGNED, both) ||
        !secure::hello_ok(hello.server_key, both, hello.sig))
        return false;
    if (known_server *server = find(g_address))
        if (memcmp(server->key, hello.server_key, 32)) {
            memcpy(g_other_key, hello.server_key, 32);
            g_problem = OTHER_KEY;
            return false;
        }
    bool ok = secure::shared_secret(g_secret, g_public, hello.session_key, false, both, master);
    std::string text;
    if (ok) memcpy(g_server_key, hello.server_key, 32);
    g_encrypt = secure::hello_encrypts(body, body_len);
    if (ok && hello.password_kb && server_password::get(g_address, &text)) {
        // This server can try out passwords on our proof, so nothing faster than MIN_KB. And nothing the game has no memory for
        ok = hello.password_kb >= password::MIN_KB && hello.password_kb <= password::MAX_KB && hello.password_passes &&
             hello.password_passes <= password::MAX_PASSES && g_password_key.start(text, hello.password_salt, hello.password_kb, hello.password_passes);
        crypto_wipe(&text[0], text.size());
        g_password_trouble = !ok;
        memcpy(g_pending_master, master, sizeof g_pending_master);
        memcpy(g_pending_both, both, sizeof g_pending_both);
        ok = false;
    } else if (ok) {  // no password, or we have none. Who is already in there gets back without it, others are told
        finish(master, both, no_password, secret_key, public_key, auth_out, auth_len);
    }
    crypto_wipe(master, sizeof master);
    return ok;
}
bool password_ready(const uint8_t secret_key[64], const uint8_t public_key[32], const uint8_t **auth_out, int *auth_len) {
    uint8_t key[password::KEY_SIZE], proof[otp::AUTH_PASSWORD_SIZE];
    bool ok;
    if (!g_password_key.poll(key, &ok)) return false;
    g_password_trouble = !ok;
    if (ok) {
        password::make_proof(key, g_pending_both, public_key, proof);
        finish(g_pending_master, g_pending_both, proof, secret_key, public_key, auth_out, auth_len);
    }
    crypto_wipe(key, sizeof key);
    crypto_wipe(proof, sizeof proof);
    crypto_wipe(g_pending_master, sizeof g_pending_master);
    return ok;
}
bool password_trouble() { return g_password_trouble; }
void password_worked() { server_password::worked(g_address); }
const uint8_t *auth(int *len) {
    *len = (int)sizeof g_auth;
    return g_have_master ? g_auth : nullptr;
}
void on_old_welcome() { g_problem = known() ? OLD_LOGIN : OLD_SERVER; }

int open(uint8_t *packet, int len, bool *half) {
    *half = false;
    if (!g_have_master) return 0;
    len = secure::open(g_session, packet, len);
    if (!len) return 0;
    if (!g_sealed) {  // it could only make this with the login we sent, so now we know it's the one with that key
        g_sealed = true;
        g_problem = NONE;
        remember(g_server_key);
    }
    otp::header header;
    memcpy(&header, packet, sizeof header);
    if (header.type != otp::SPLIT) return len;
    len = g_joiner.add(packet + otp::HEADER_SIZE, len - otp::HEADER_SIZE, packet);
    *half = !len;
    return len;
}
bool sealed() { return g_sealed; }
bool encrypted() { return g_sealed && g_session.encrypted; }
void seal(const uint8_t *packet, int len, uint32_t *send_seq, void (*send)(const uint8_t *packet, int len)) {
    uint8_t parts[otp::MAX_SPLIT][otp::MAX_PACKET];
    int sizes[otp::MAX_SPLIT] = {len}, count = 1;
    if (len + otp::SEAL_SIZE <= otp::MAX_PACKET) {
        memcpy(parts[0], packet, (size_t)len);
    } else {
        count = secure::split(packet, len, ++g_split_id, *send_seq + 1, parts, sizes);
        *send_seq += (uint32_t)count;
    }
    for (int i = 0; i < count; i++)
        if (int size = secure::seal(g_session, parts[i], sizes[i])) send(parts[i], size);
}

trouble problem() { return g_problem; }
void trust() {
    if (g_problem == OTHER_KEY) {
        remember(g_other_key);
    } else if (g_problem == OLD_LOGIN || g_problem == OLD_SERVER) {
        for (size_t i = g_known.size(); i-- > 0;)
            if (g_known[i].address == g_address) g_known.erase(g_known.begin() + i);
        if (!in_old(g_address)) g_old.push_back(g_address);
        save_known();
    }
    g_problem = NONE;
}
bool prove_device(const uint8_t secret[32], otp::device_body *out) {
    if (g_sealed && g_have_server_key) device::prove(secret, g_server_key, g_both, out);
    return g_sealed && g_have_server_key;
}
void server_id(char out[33]) {
    out[0] = 0;
    if (!g_sealed || !g_have_server_key) return;
    uint8_t hash[32];
    crypto_blake2b(hash, sizeof hash, g_server_key, sizeof g_server_key);
    hex::encode(hash, 16, out);
}

}  // namespace secure_session
