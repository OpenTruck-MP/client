// Update manifest, hashing and HTTP (otupd.h, docs/16).
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "otupd.h"
#include "shared/hex.h"
#include "monocypher.h"

#ifndef OT_UPDATE_PUBKEY
#define OT_UPDATE_PUBKEY ""  // set by CMake from client/update_pubkey.txt; empty = no updates
#endif

namespace otupd {

void cancel::abort() {
    AcquireSRWLockExclusive(&lock);
    stop = 1;
    if (session) {
        WinHttpCloseHandle(session);
        session = nullptr;
    }
    ReleaseSRWLockExclusive(&lock);
}

static bool release_key(uint8_t public_key[32]) {
    return strlen(OT_UPDATE_PUBKEY) == 64 && hex::decode_strict(OT_UPDATE_PUBKEY, 32, public_key);
}
bool have_release_key() {
    uint8_t public_key[32];
    return release_key(public_key);
}

void sha256(const void *data, size_t len, uint8_t out[32]) {
    BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, (PUCHAR)data, (ULONG)len, out, 32);
}

bool matches(const std::string &data, const file &expected) {
    if (data.size() != expected.size) return false;
    uint8_t hash[32];
    sha256(data.data(), data.size(), hash);
    return !memcmp(hash, expected.sha256, 32);
}

bool read_file(const char *path, std::string *out) {
    FILE *in = fopen(path, "rb");
    if (!in) return false;
    out->clear();
    char buf[65536];
    size_t got;
    while ((got = fread(buf, 1, sizeof buf, in)) > 0) out->append(buf, got);
    fclose(in);
    return true;
}

bool write_file(const char *path, const std::string &data) {
    char part[MAX_PATH + 8];
    snprintf(part, sizeof part, "%s.part", path);
    FILE *out = fopen(part, "wb");
    if (!out) return false;
    bool ok = fwrite(data.data(), 1, data.size(), out) == data.size();
    ok = fclose(out) == 0 && ok;
    if (ok && MoveFileExA(part, path, MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileA(part);
    return false;
}

// One WinHTTP request. Shared by http_get (updates) and http_send (log uploads, docs/17).
bool http_send(const char *method, const std::string &url, const std::string &headers, const std::string &body, size_t max,
               int *status_out, std::string *out, char *err, size_t err_size, cancel *cancel_token, std::string *reply_headers,
               const http_options *options) {
    wchar_t url_w[1024], host[256], path[1024], method_w[16], headers_w[4096];
    *status_out = 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, url_w, 1024)) {
        snprintf(err, err_size, "URL too long");
        return false;
    }
    if (!MultiByteToWideChar(CP_UTF8, 0, method, -1, method_w, 16)) {
        snprintf(err, err_size, "bad method");
        return false;
    }
    if (!MultiByteToWideChar(CP_UTF8, 0, headers.c_str(), -1, headers_w, 4096)) {
        snprintf(err, err_size, "headers too long");
        return false;
    }
    URL_COMPONENTS parts = {sizeof parts};
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 1024;
    if (!WinHttpCrackUrl(url_w, 0, 0, &parts)) {
        snprintf(err, err_size, "bad URL");
        return false;
    }
    HINTERNET session = WinHttpOpen(options ? options->agent : L"opentruck-update/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        snprintf(err, err_size, "WinHTTP unavailable (%lu)", GetLastError());
        return false;
    }
    if (options) WinHttpSetTimeouts(session, options->resolve_ms, options->connect_ms, options->send_ms, options->receive_ms);
    else WinHttpSetTimeouts(session, 10000, 10000, body.empty() ? 10000 : 60000, 20000);  // an upload of a few MB may need longer
    if (cancel_token) {
        AcquireSRWLockExclusive(&cancel_token->lock);
        bool stopped = cancel_token->stop != 0;
        if (!stopped) cancel_token->session = session;
        ReleaseSRWLockExclusive(&cancel_token->lock);
        if (stopped) {
            WinHttpCloseHandle(session);
            snprintf(err, err_size, "stopped");
            return false;
        }
    }
    out->clear();
    bool ok = false;
    HINTERNET connection = WinHttpConnect(session, host, parts.nPort, 0);
    HINTERNET request = connection ? WinHttpOpenRequest(connection, method_w, path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                        parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                                   : nullptr;
    DWORD status = 0, status_size = sizeof status;
    if (!request ||
        !WinHttpSendRequest(request, headers_w[0] ? headers_w : WINHTTP_NO_ADDITIONAL_HEADERS, headers_w[0] ? (DWORD)-1L : 0,
                            body.empty() ? WINHTTP_NO_REQUEST_DATA : (void *)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0) ||
        !WinHttpReceiveResponse(request, nullptr)) {
        snprintf(err, err_size, "can't reach the server (error %lu)", GetLastError());
    } else if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &status_size,
                                    nullptr)) {
        snprintf(err, err_size, "no HTTP status (%lu)", GetLastError());
    } else {
        *status_out = (int)status;
        if (reply_headers) {  // all of them, "Name: value\r\n" lines (UTF-8)
            reply_headers->clear();
            DWORD headers_size = 0;
            WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &headers_size,
                                WINHTTP_NO_HEADER_INDEX);
            if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && headers_size) {
                std::wstring wide(headers_size / sizeof(wchar_t) + 1, L'\0');
                if (WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, &wide[0], &headers_size,
                                        WINHTTP_NO_HEADER_INDEX)) {
                    int utf8_size = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
                    if (utf8_size > 1) {
                        reply_headers->resize(utf8_size);
                        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, &(*reply_headers)[0], utf8_size, nullptr, nullptr);
                        reply_headers->resize(utf8_size - 1);
                    }
                }
            }
        }
        for (ok = true;;) {
            DWORD available = 0, got = 0;
            if (!WinHttpQueryDataAvailable(request, &available)) {
                snprintf(err, err_size, "download failed (%lu)", GetLastError());
                ok = false;
                break;
            }
            if (!available) break;
            if (out->size() + available > max) {
                snprintf(err, err_size, "download too big");
                ok = false;
                break;
            }
            size_t old_size = out->size();
            out->resize(old_size + available);
            if (!WinHttpReadData(request, &(*out)[old_size], available, &got)) {
                snprintf(err, err_size, "download failed (%lu)", GetLastError());
                ok = false;
                break;
            }
            out->resize(old_size + got);
        }
    }
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    if (cancel_token) {
        AcquireSRWLockExclusive(&cancel_token->lock);
        if (cancel_token->session == session) {  // else abort() closed it already
            WinHttpCloseHandle(session);
            cancel_token->session = nullptr;
        }
        ReleaseSRWLockExclusive(&cancel_token->lock);
    } else {
        WinHttpCloseHandle(session);
    }
    return ok;
}

bool http_get(const std::string &url, size_t max, std::string *out, char *err, size_t err_size, cancel *cancel_token) {
    int status;
    if (!http_send("GET", url, "", "", max, &status, out, err, err_size, cancel_token)) {
        if (!strncmp(err, "can't reach the server", 22)) {  // keep the updater's wording
            std::string original = err;
            snprintf(err, err_size, "can't reach the update server%s", original.c_str() + 22);
        }
        return false;
    }
    if (status != 200) {
        snprintf(err, err_size, "the update server answered HTTP %d", status);
        out->clear();
        return false;
    }
    return true;
}

static bool relative_path_ok(const char *path) {  // a plain relative path: no scheme, no "..", no leading '/'
    if (!*path || *path == '/' || strstr(path, "..")) return false;
    for (; *path; path++)
        if (!isalnum((unsigned char)*path) && !strchr("._-/+", *path)) return false;
    return true;
}

bool parse(const std::string &text, manifest *out, char *err, size_t err_size) {
    size_t sig_at = text.compare(0, 4, "sig ") ? text.find("\nsig ") : std::string::npos;
    if (sig_at == std::string::npos) {
        snprintf(err, err_size, "no signature");
        return false;
    }
    sig_at++;  // the signed part ends with the newline before "sig "
    uint8_t public_key[32], signature[64];
    if (!release_key(public_key)) {
        snprintf(err, err_size, "no release key built in");
        return false;
    }
    if (text.size() < sig_at + 4 + 128 || !hex::decode_strict(text.c_str() + sig_at + 4, 64, signature)) {
        snprintf(err, err_size, "bad signature line");
        return false;
    }
    if (crypto_eddsa_check(signature, public_key, (const uint8_t *)text.data(), sig_at)) {
        snprintf(err, err_size, "signature doesn't match the release key");
        return false;
    }

    memset(out->build, 0, sizeof out->build);
    out->api = -1;
    out->files.clear();
    std::string body = text.substr(0, sig_at);
    bool header = false;
    for (size_t at = 0; at < body.size();) {
        size_t line_end = body.find('\n', at);
        if (line_end == std::string::npos) line_end = body.size();
        std::string line_text = body.substr(at, line_end - at);
        at = line_end + 1;
        if (!line_text.empty() && line_text.back() == '\r') line_text.pop_back();
        if (line_text.empty() || line_text[0] == '#') continue;
        const char *line = line_text.c_str();
        if (!header) {
            if (strcmp(line, "opentruck-manifest 1")) {
                snprintf(err, err_size, "unknown manifest format");
                return false;
            }
            header = true;
        } else if (!strncmp(line, "build ", 6)) {
            snprintf(out->build, sizeof out->build, "%s", line + 6);
        } else if (!strncmp(line, "api ", 4)) {
            out->api = atoi(line + 4);
        } else if (!strncmp(line, "file ", 5)) {
            file entry = {};
            char sha_hex[80];
            unsigned long long size;
            if (sscanf(line + 5, "%31s %79s %llu %255s", entry.name, sha_hex, &size, entry.path) != 4 || strlen(sha_hex) != 64 ||
                !hex::decode_strict(sha_hex, 32, entry.sha256) || !size || size > MAX_FILE || !relative_path_ok(entry.path) ||
                (strcmp(entry.name, "opentruck.dll") && strcmp(entry.name, "opentruck_core.dll"))) {
                snprintf(err, err_size, "bad file line '%.60s'", line);
                return false;
            }
            entry.size = size;
            out->files.push_back(entry);
        }  // other keys: ignored (newer manifests)
    }
    if (!header || !out->build[0] || out->api < 0 || out->files.empty()) {
        snprintf(err, err_size, "manifest is missing build/api/file");
        return false;
    }
    return true;
}

bool download(const std::string &base_url, const file &entry, std::string *out, char *err, size_t err_size, cancel *cancel_token) {
    if (!http_get(base_url + entry.path, MAX_FILE, out, err, err_size, cancel_token)) return false;
    if (!matches(*out, entry)) {
        snprintf(err, err_size, "%s doesn't match the manifest", entry.name);
        return false;
    }
    return true;
}

void remove_staged(const char *data_dir) {
    std::string dir = std::string(data_dir) + "update\\";
    DeleteFileA((dir + "opentruck_core.dll").c_str());
    DeleteFileA((dir + "manifest.txt").c_str());
}

staged_result install_staged(const char *data_dir, int api, const char *release_core, char *text, size_t text_size) {
    std::string dir = std::string(data_dir) + "update\\", staged = dir + "opentruck_core.dll";
    std::string core = std::string(data_dir) + "core\\opentruck_core.dll", data, manifest_text;
    if (GetFileAttributesA(staged.c_str()) == INVALID_FILE_ATTRIBUTES) return STAGED_NONE;
    if (!read_file(staged.c_str(), &data)) {
        snprintf(text, text_size, "can't read the downloaded core");
        return STAGED_FAILED;
    }
    char reason[200] = "";
    bool ok = false;
    std::string build;
    if (read_file((dir + "manifest.txt").c_str(), &manifest_text)) {
        manifest release;
        if (parse(manifest_text, &release, reason, sizeof reason)) {
            if (release.api != api) {
                snprintf(reason, sizeof reason, "it needs plugin API %d, this is %d", release.api, api);
            } else {
                for (const file &entry : release.files)
                    if (!strcmp(entry.name, "opentruck_core.dll") && matches(data, entry)) ok = true;
                if (ok) build = release.build;
                else snprintf(reason, sizeof reason, "it doesn't match its manifest");
            }
        }
    } else {
        uint8_t want[32], got[32];
        sha256(data.data(), data.size(), got);
        ok = strlen(release_core) == 64 && hex::decode_strict(release_core, 32, want) && !memcmp(want, got, 32);
        if (ok) build = "of this plugin";
        else snprintf(reason, sizeof reason, "no manifest, and it isn't this plugin's core");
    }
    if (!ok) {
        remove_staged(data_dir);
        snprintf(text, text_size, "threw away the downloaded core: %s", reason);
        return STAGED_REJECTED;
    }
    if (!MoveFileExA(staged.c_str(), core.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        snprintf(text, text_size, "can't install the downloaded core (%lu)", GetLastError());
        return STAGED_FAILED;
    }
    remove_staged(data_dir);
    snprintf(text, text_size, "installed the downloaded core (build %s)", build.c_str());
    return STAGED_INSTALLED;
}

}  // namespace otupd
