// Passwords for servers (docs/04 "Server password"): what the player typed, and what this PC remembers in server_passwords.txt. That
// file is protected with DPAPI like the player key. A password is never logged and never goes through the command queue, which is.
// Any thread.
#pragma once
#include <stdint.h>
#include <memory>
#include <string>

#include "shared/otp.h"

namespace server_password {

std::string address_of(const char *host, uint16_t port);  // srv::address in lower case
void load(const char *path);  // without a file they are only remembered until the core unloads
// Used by the next login to this server. keep: goes into the file once the server took it.
void set(const std::string &address, const std::string &text, bool keep);
bool get(const std::string &address, std::string *text);
void worked(const std::string &address);
void forget(const std::string &address);

// Argon2id takes a moment (64 MB), so it has a thread. Dropping it early is fine.
class slow_key {
public:
    bool start(const std::string &text, const uint8_t salt[otp::AUTH_SALT_SIZE], uint32_t kb, uint32_t passes);
    void cancel() { shared_.reset(); }
    bool running() const { return shared_ != nullptr; }
    bool poll(uint8_t key[32], bool *ok);  // true once, when it's done. *ok false = not enough memory
    struct state;
private:
    std::shared_ptr<state> shared_;
};

}  // namespace server_password
