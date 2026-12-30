// Update manifest, hashing and HTTP shared by the in-game updater (core/update.cpp) and the setup exe (setup/setup.cpp).
// Format and rules: docs/16-updates.md. The release public key comes from OT_UPDATE_PUBKEY, set by CMake from
// client/update_pubkey.txt on every target that compiles otupd.cpp.
#pragma once
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <string>
#include <vector>

namespace otupd {

// Our update host (server/web/server.ts, docs/17): used when config.ini has no update_url line.
#define OT_DEFAULT_UPDATE_URL "https://client.opentruck.xyz/"

const size_t MAX_MANIFEST = 64 << 10, MAX_FILE = 64 << 20;

struct file {
    char name[32];   // opentruck.dll | opentruck_core.dll
    uint8_t sha256[32];
    uint64_t size;
    char path[256];  // relative to the update URL
};
struct manifest {
    char build[96];
    int api;
    uint64_t serial;  // Unix time of signing, only ever goes up; 0 = signed before serials existed
    std::vector<file> files;
};

// Aborts a running http_get/http_send from another thread: abort() closes the WinHTTP session. It stays stopped (later
// requests fail with "stopped") until stop is set back to 0.
struct cancel {
    SRWLOCK lock = SRWLOCK_INIT;
    void *session = nullptr;     // HINTERNET
    volatile long stop = 0;
    void abort();
};

bool have_release_key();
void sha256(const void *data, size_t len, uint8_t out[32]);
bool matches(const std::string &data, const file &expected);  // size + SHA-256
bool read_file(const char *path, std::string *out);
bool write_file(const char *path, const std::string &data);  // via <path>.part, so a half-written file is never in place
// GET over http(s), status 200 only, at most `max` bytes.
bool http_get(const std::string &url, size_t max, std::string *out, char *err, size_t err_size, cancel *cancel_token = nullptr);
// User agent and WinHTTP timeouts (ms) of a request: the server browser's list download has its own.
struct http_options {
    const wchar_t *agent;
    int resolve_ms, connect_ms, send_ms, receive_ms;
};
// Any method with an optional body (log uploads, docs/17). `headers`: extra "Name: value\r\n" lines (ASCII). True when the
// server answered, whatever the status (*status = it, *out = the reply body, at most `max` bytes); false with *err when it
// couldn't be reached or the transfer failed. reply_headers: the reply's headers, "Name: value\r\n" lines. options: null =
// the updater's ("opentruck-update/1", 10 s, 60 s to send a body, 20 s to receive).
bool http_send(const char *method, const std::string &url, const std::string &headers, const std::string &body, size_t max,
               int *status, std::string *out, char *err, size_t err_size, cancel *cancel_token = nullptr,
               std::string *reply_headers = nullptr, const http_options *options = nullptr);
// Checks the signature against the built-in release key, then parses. False with *err set.
bool parse(const std::string &text, manifest *out, char *err, size_t err_size);
// Downgrade protection. An old manifest still has a good signature, so whoever controls the site or the connection could send
// one again. Refused: a serial below this build's commit time or below the highest one seen on this PC (<data>\update\serial).
// To go back to an older build, sign its files again with a new serial (docs/16).
bool too_old(const char *data_dir, const manifest &release);
void remember_serial(const char *data_dir, const manifest &release);
// Downloads <base_url><entry.path> and checks it against the manifest entry.
bool download(const std::string &base_url, const file &entry, std::string *out, char *err, size_t err_size,
              cancel *cancel_token = nullptr);

// Puts a core that the updater left in <data>\update\ in place, for the plugin before it loads any core (host.cpp). It must
// match the signed manifest saved next to it (which must not be too_old) or, when an older updater staged it without one, release_core: the SHA-256 (hex)
// of the core built together with this plugin. A core that matches neither is deleted; the updater downloads it again.
enum staged_result { STAGED_NONE, STAGED_INSTALLED, STAGED_REJECTED, STAGED_FAILED };
staged_result install_staged(const char *data_dir, int api, const char *release_core, char *text, size_t text_size);
void remove_staged(const char *data_dir);  // the staged core and its manifest
// The same for core\opentruck_core.next.dll, a core for a newer plugin API. It always comes with its plugin, so only
// release_core is accepted.
staged_result install_next(const char *data_dir, const char *release_core, char *text, size_t text_size);

}  // namespace otupd
