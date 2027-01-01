// Our side of the secure login (shared/secure.h, PROTOCOL.md "Secure login") and the servers we know by their key. net.cpp owns the
// socket and asks this file what to send and what to believe. Game thread.
#pragma once
#include <stdint.h>

#include "shared/otp.h"

namespace secure_session {

enum trouble : uint8_t {
    NONE,
    OTHER_KEY,  // the server at this address showed another key than the last times
    OLD_LOGIN,  // it only offers the old login now, but did the secure one before
    OLD_SERVER, // it only offers the old login, and the player wasn't asked about it yet
};

void load_known(const char *path);  // known_servers.txt, without one they are only remembered until the core unloads
void begin(const char *host, uint16_t port);  // connect(): another server
void restart();                     // log in again from the start, with new session keys
bool known();                       // we have a key for this server
bool old_login_ok();                // the player said yes to the old login on this server, and it never did the secure one

int join_tail(uint8_t *out);        // the secure_join for a JOIN. 0 = no random source
// Remember the JOIN body as we sent it (both sides sign it).
void joined_with(const uint8_t *body, int body_len);
void on_retry(const uint8_t *body, int body_len);
// SECURE_HELLO: true = *auth is the SECURE_AUTH body to send.
bool on_hello(const uint8_t *body, int body_len, const uint8_t secret_key[64], const uint8_t public_key[32], const uint8_t **auth, int *auth_len);
// The server has a password and we know one: its key takes a moment, then this is true once, like on_hello.
bool password_ready(const uint8_t secret_key[64], const uint8_t public_key[32], const uint8_t **auth, int *auth_len);
bool password_trouble();            // it asks for a kind of key we don't make, or this PC has no memory for it
void password_worked();             // we're in: remember it, if the player wants that
const uint8_t *auth(int *len);      // to send it again, null = we aren't that far
void on_old_welcome();              // a WELCOME without a seal although not old_login_ok(): ignored, but the player may have to say something

// The length without the seal, 0 = not from our server (or half of a SPLIT, *half). `packet` holds MAX_PACKET.
int open(uint8_t *packet, int len, bool *half);
bool sealed();                      // everything goes through seal() now
bool encrypted();                   // and is encrypted. Servers from before that only protect packets against changes
// Calls send(packet, len) once, or twice when it needs a SPLIT.
void seal(const uint8_t *packet, int len, uint32_t *send_seq, void (*send)(const uint8_t *packet, int len));

trouble problem();                  // since begin()
void trust();                       // the player says it's fine: take the new key, or the old login
bool prove_device(const uint8_t secret[32], otp::device_body *out);  // DEVICE for this session (shared/device.h). false = not sealed
void server_id(char out[33]);       // the key of the server we're on, for people to compare. "" = none

}  // namespace secure_session
