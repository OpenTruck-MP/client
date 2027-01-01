// A bad server with the secure login that passes on the challenge of another server: the client may not sign it, or the bad one could be us
// there. Offline, it is the server itself: build\client\<Config>\relay_selftest.exe <empty scratch dir>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdarg.h>
#include <stdio.h>
#include <string>

#include "../src/core/net/net.h"
#include "shared/secure.h"

static int fails;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fails += !ok;
}
static void quiet(const char *, ...) {}
static SOCKET g_socket;
static sockaddr_in g_client;
static uint32_t g_seq;
static void answer(uint8_t type, const void *body, int len, secure::session *session) {
    uint8_t packet[otp::MAX_PACKET];
    int at = otp::write_header(packet, type, ++g_seq, 1);
    memcpy(packet + at, body, (size_t)len);
    len += at;
    if (session) len = secure::seal(*session, packet, len);
    sendto(g_socket, (const char *)packet, len, 0, (sockaddr *)&g_client, sizeof g_client);
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    net::set_log(quiet);
    if (!net::load_identity((std::string(argv[1]) + "\\identity.key").c_str())) return 2;
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    g_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in here = {};
    here.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &here.sin_addr);
    int size = sizeof here;
    u_long on = 1;
    if (bind(g_socket, (sockaddr *)&here, sizeof here) || getsockname(g_socket, (sockaddr *)&here, &size)) return 2;
    ioctlsocket(g_socket, FIONBIO, &on);

    uint8_t seed[32], secret_key[64], public_key[32], session_secret[32], challenge[otp::AUTH_CHALLENGE_SIZE];
    memset(seed, 7, sizeof seed);
    memset(session_secret, 9, sizeof session_secret);
    memset(challenge, 5, sizeof challenge);  // "another server's"
    crypto_eddsa_key_pair(secret_key, public_key, seed);
    uint8_t master[secure::HASH], both[secure::HASH];
    secure::session session;
    bool in = false, signed_it = false, got_hello = false;
    auto now = [] { return GetTickCount64() / 1000.0; };
    if (!net::connect("127.0.0.1", ntohs(here.sin_port), "anna", 0, now())) return 2;
    for (double end = now() + 3, next = 0; now() < end; Sleep(5)) {
        net::poll(now());
        uint8_t packet[2048];
        int from_len = sizeof g_client, len;
        while ((len = recvfrom(g_socket, (char *)packet, sizeof packet, 0, (sockaddr *)&g_client, &from_len)) > 0) {
            const uint8_t *body = packet + otp::HEADER_SIZE;
            int body_len = len - otp::HEADER_SIZE;
            if (packet[3] == otp::JOIN && !got_hello) {
                int at = body_len - (int)sizeof(otp::secure_join);
                otp::secure_join join;
                otp::secure_hello_body hello = {};
                memcpy(&join, body + at, sizeof join);
                crypto_x25519_public_key(hello.session_key, session_secret);
                memcpy(hello.server_key, public_key, 32);
                secure::transcript(body, body_len, at + (int)offsetof(otp::secure_join, cookie), (uint8_t *)&hello + secure::HELLO_SIGNED,
                                   (int)sizeof hello - secure::HELLO_SIGNED, both);
                secure::shared_secret(session_secret, join.session_key, hello.session_key, true, both, master);
                secure::sign_hello(secret_key, both, hello.sig);
                answer(otp::SECURE_HELLO, &hello, sizeof hello, nullptr);
                got_hello = true;
            } else if (packet[3] == otp::SECURE_AUTH && !in) {
                otp::secure_identity identity;
                in = secure::open_auth(master, both, body, body_len, &identity);
                secure::start(master, both, body, body_len, true, false, &session);  // like a server from before the encryption
                uint8_t welcome[] = {20, 0, 0x88, 0x13, 32};
                answer(otp::WELCOME, welcome, sizeof welcome, &session);
            } else if (packet[3] == otp::AUTH_PROOF) {
                signed_it = true;
            }
        }
        if (in && now() >= next) {  // both ways: with a seal, and as anybody on the way could send it
            next = now() + 0.3;
            answer(otp::AUTH_CHALLENGE, challenge, sizeof challenge, &session);
            answer(otp::AUTH_CHALLENGE, challenge, sizeof challenge, nullptr);
        }
    }
    check(in && net::my_id() == 1, "the client is in with the secure login");
    check(!signed_it, "it doesn't sign the challenge of another server there");
    net::disconnect(false);
    return fails;
}
