// Community server browser: list download, favourites, INFO_REQ pings. See servers.h. Everything here runs on its own worker
// thread except the small request functions (any thread) and read() (render thread).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "servers.h"
#include "../net/server_password.h"
#include "../net/srv.h"
#include "../../common/otupd.h"

namespace servers {

static const ot_host *g_host;
static ui_shared<snapshot> g_published;
static snapshot g_current;  // worker-owned; published whole
static HANDLE g_thread, g_wake;
static volatile LONG g_stop;
static volatile LONG64 g_viewed_at;

// requests from other threads
static SRWLOCK g_request_lock = SRWLOCK_INIT;
static bool g_request_reload, g_request_ping;
struct favorite_op {
    bool add;
    char host[64];
    uint16_t port;
};
static favorite_op g_favorite_ops[8];
static int g_favorite_op_count;

static otupd::cancel g_http_cancel;  // stop() aborts a list download in progress through it

unsigned read(snapshot *out) { return g_published.read(out); }
unsigned seq() { return g_published.seq(); }
bool joinable(const entry &server) {
    return server.state == Q_ONLINE && server.proto == otp::VERSION && server.info.game == games::running().id && server.players < server.max_players;
}
bool needs_password(const entry &server) {
    return (server.info.flags & otp::IF_PASSWORD) && !server_password::get(server_password::address_of(server.host, server.port), nullptr);
}
bool matches(const filter &wanted, const entry &server) {
    if (wanted.mode && server.info.mode != wanted.mode) return false;
    if (wanted.with_players && !(server.state == Q_ONLINE && server.players)) return false;
    if (wanted.can_join && (!joinable(server) || needs_password(server))) return false;
    if (!wanted.text[0]) return true;
    for (const char *where : {server.name, server.live_name, server.desc, server.info.desc, server.region, server.host})
        if (filter::holds(where, wanted.text)) return true;
    return false;
}
void viewed() { InterlockedExchange64(&g_viewed_at, (LONG64)GetTickCount64()); }

void refresh(bool reload_list) {
    AcquireSRWLockExclusive(&g_request_lock);
    g_request_ping = true;
    g_request_reload |= reload_list;
    ReleaseSRWLockExclusive(&g_request_lock);
    if (g_wake) SetEvent(g_wake);
}

static void favorite_request(bool add, const char *host, uint16_t port) {
    AcquireSRWLockExclusive(&g_request_lock);
    if (g_favorite_op_count < 8) {
        favorite_op &op = g_favorite_ops[g_favorite_op_count++];
        op.add = add;
        snprintf(op.host, sizeof op.host, "%s", host);
        op.port = port;
    }
    ReleaseSRWLockExclusive(&g_request_lock);
    if (g_wake) SetEvent(g_wake);
}
void add_favorite(const char *host, uint16_t port) { favorite_request(true, host, port); }
void remove_favorite(const char *host, uint16_t port) { favorite_request(false, host, port); }

// ---- tiny JSON reader (just enough for the list format) ----
struct json_reader {
    const char *pos, *end;
};
static void skip_space(json_reader &json) {
    while (json.pos < json.end && (*json.pos == ' ' || *json.pos == '\t' || *json.pos == '\r' || *json.pos == '\n')) json.pos++;
}
static bool accept(json_reader &json, char c) {  // skips whitespace, then consumes c if it's next
    skip_space(json);
    if (json.pos < json.end && *json.pos == c) {
        json.pos++;
        return true;
    }
    return false;
}

static void put_utf8(char *out, size_t out_size, size_t &len, unsigned code_point) {
    char bytes[4];
    int count;
    if (code_point < 0x80) {
        bytes[0] = (char)code_point;
        count = 1;
    } else if (code_point < 0x800) {
        bytes[0] = (char)(0xC0 | code_point >> 6);
        bytes[1] = (char)(0x80 | (code_point & 0x3F));
        count = 2;
    } else {
        bytes[0] = (char)(0xE0 | code_point >> 12);
        bytes[1] = (char)(0x80 | (code_point >> 6 & 0x3F));
        bytes[2] = (char)(0x80 | (code_point & 0x3F));
        count = 3;
    }
    for (int i = 0; i < count; i++)
        if (len + 1 < out_size) out[len++] = bytes[i];
}

static bool read_string(json_reader &json, char *out, size_t out_size) {  // out may be null (skip); truncates to out_size-1 bytes
    if (!accept(json, '"')) return false;
    size_t len = 0;
    while (json.pos < json.end && *json.pos != '"') {
        char c = *json.pos++;
        if (c == '\\' && json.pos < json.end) {
            char escape = *json.pos++;
            unsigned code_point = escape;
            if (escape == 'n') code_point = '\n';
            else if (escape == 't') code_point = '\t';
            else if (escape == 'r') code_point = '\r';
            else if (escape == 'b') code_point = '\b';
            else if (escape == 'f') code_point = '\f';
            else if (escape == 'u' && json.end - json.pos >= 4) {
                char hex[5] = {json.pos[0], json.pos[1], json.pos[2], json.pos[3], 0};
                code_point = strtoul(hex, nullptr, 16);
                json.pos += 4;
            }
            if (out) put_utf8(out, out_size, len, code_point);
        } else if (out && len + 1 < out_size) {
            out[len++] = c;
        }
    }
    if (out && out_size) out[len] = 0;
    return accept(json, '"');
}

static bool skip_value(json_reader &json) {
    skip_space(json);
    if (json.pos >= json.end) return false;
    if (*json.pos == '"') return read_string(json, nullptr, 0);
    if (*json.pos == '{' || *json.pos == '[') {
        char close = *json.pos == '{' ? '}' : ']';
        json.pos++;
        if (accept(json, close)) return true;
        do {
            if (close == '}' && (!read_string(json, nullptr, 0) || !accept(json, ':'))) return false;
            if (!skip_value(json)) return false;
        } while (accept(json, ','));
        return accept(json, close);
    }
    while (json.pos < json.end && !strchr(",}] \t\r\n", *json.pos)) json.pos++;  // number, true, false, null
    return true;
}

static bool read_number(json_reader &json, double *value) {
    skip_space(json);
    char *number_end;
    *value = strtod(json.pos, &number_end);
    if (number_end == json.pos) return skip_value(json) && false;
    json.pos = number_end;
    return true;
}

static bool parse_server(json_reader &json, entry *out) {
    memset(out, 0, sizeof *out);
    if (!accept(json, '{')) return false;
    if (accept(json, '}')) return true;
    do {
        char key[32];
        if (!read_string(json, key, sizeof key) || !accept(json, ':')) return false;
        double number;
        if (!strcmp(key, "name")) {
            if (!read_string(json, out->name, sizeof out->name)) return false;
        } else if (!strcmp(key, "host")) {
            if (!read_string(json, out->host, sizeof out->host)) return false;
        } else if (!strcmp(key, "region")) {
            if (!read_string(json, out->region, sizeof out->region)) return false;
        } else if (!strcmp(key, "description")) {
            if (!read_string(json, out->desc, sizeof out->desc)) return false;
        } else if (!strcmp(key, "tag")) {
            char tag[16] = "";
            skip_space(json);
            if (json.pos < json.end && *json.pos != '"') {  // not a string: no tag, keep the server
                if (!skip_value(json)) return false;
            } else if (!read_string(json, tag, sizeof tag)) {
                return false;
            }
            out->tag = !strcmp(tag, "official") ? TAG_OFFICIAL : !strcmp(tag, "verified") ? TAG_VERIFIED : TAG_NONE;
        } else if (!strcmp(key, "port")) {
            if (read_number(json, &number) && number > 0 && number < 65536) out->port = (uint16_t)number;
        } else if (!skip_value(json)) {
            return false;
        }
    } while (accept(json, ','));
    return accept(json, '}');
}

// {"servers":[...]} or a bare [...]. Returns the number read, -1 = not valid JSON.
static int parse_list(const char *text, size_t len, entry *out, int max) {
    json_reader json = {text, text + len};
    if (len >= 3 && (unsigned char)text[0] == 0xEF) json.pos += 3;  // UTF-8 BOM
    int count = 0;
    auto read_array = [&]() -> bool {
        if (!accept(json, '[')) return false;
        if (accept(json, ']')) return true;
        do {
            entry server;
            if (!parse_server(json, &server)) return false;
            if (server.host[0] && count < max) out[count++] = server;
        } while (accept(json, ','));
        return accept(json, ']');
    };
    skip_space(json);
    if (json.pos < json.end && *json.pos == '[') return read_array() ? count : -1;
    if (!accept(json, '{')) return -1;
    if (accept(json, '}')) return 0;
    do {
        char key[32];
        if (!read_string(json, key, sizeof key) || !accept(json, ':')) return -1;
        if (!strcmp(key, "servers")) {
            if (!read_array()) return -1;
        } else if (!skip_value(json)) {
            return -1;
        }
    } while (accept(json, ','));
    return count;
}

// ---- list sources ----
static bool read_file(const char *path, std::string *out) { return otupd::read_file(path, out) && out->size() <= (1u << 20); }

// GET over http(s): status 200 only, at most 256 KB. False with *err in the list server's words.
static bool http_get(const char *url, std::string *out, char *err, size_t err_size) {
    static const otupd::http_options options = {L"opentruck/1", 5000, 5000, 5000, 8000};
    int status;
    if (!otupd::http_send("GET", url, "", "", 256u << 10, &status, out, err, err_size, &g_http_cancel, nullptr, &options)) {
        if (!strncmp(err, "can't reach the server", 22)) {
            std::string rest = err + 22;
            snprintf(err, err_size, "can't reach the list server%s", rest.c_str());
        } else if (!strcmp(err, "download too big")) {
            snprintf(err, err_size, "list is too big");
        } else if (!strncmp(err, "no HTTP status", 14)) {
            snprintf(err, err_size, "the list server answered HTTP 0");
        } else if (!strcmp(err, "URL too long")) {
            snprintf(err, err_size, "bad URL");
        }
        return false;
    }
    if (status != 200) {
        snprintf(err, err_size, "the list server answered HTTP %d", status);
        return false;
    }
    return true;
}

static entry g_listed[MAX];
static int g_listed_count;
struct favorite {
    char host[64];
    uint16_t port;
};
static favorite g_favorites[MAX];
static int g_favorite_count;

static void data_path(char *out, size_t out_size, const char *file) { snprintf(out, out_size, "%s%s", g_host->data_dir, file); }

static const char DEFAULT_LIST[] = "https://client.opentruck.xyz/servers.json";

static void load_list() {
    char source[512], path[MAX_PATH], err[128] = "";
    g_current.list_state = L_LOADING;
    g_current.busy = true;
    g_published.publish(g_current);
    bool is_url = false;
    if (!ui_config_read("server_list", source, sizeof source)) snprintf(source, sizeof source, "%s", DEFAULT_LIST);
    is_url = !_strnicmp(source, "http://", 7) || !_strnicmp(source, "https://", 8);
    std::string text;
    bool got = is_url ? http_get(source, &text, err, sizeof err) : read_file(source, &text);
    if (!got && !is_url) snprintf(err, sizeof err, "no server list (set server_list in config.ini)");
    int count = got ? parse_list(text.c_str(), text.size(), g_listed, MAX) : -1;
    if (got && count < 0) snprintf(err, sizeof err, "the server list isn't valid JSON");
    if (count >= 0) {
        g_listed_count = count;
        g_current.list_state = L_OK;
        snprintf(g_current.list_msg, sizeof g_current.list_msg, "%d server%s from %s", count, count == 1 ? "" : "s", source);
        if (is_url) {  // keep the last good download for when the URL is down
            data_path(path, sizeof path, "servers_cache.json");
            if (FILE *out = fopen(path, "wb")) {
                fwrite(text.data(), 1, text.size(), out);
                fclose(out);
            }
        }
    } else {
        data_path(path, sizeof path, "servers_cache.json");
        std::string cache;
        int cache_count = is_url && read_file(path, &cache) ? parse_list(cache.c_str(), cache.size(), g_listed, MAX) : -1;
        if (cache_count >= 0) {
            g_listed_count = cache_count;
            g_current.list_state = L_CACHED;
            snprintf(g_current.list_msg, sizeof g_current.list_msg, "Showing the saved list: %s", err);
        } else {
            g_listed_count = 0;
            g_current.list_state = is_url || got ? L_FAILED : L_NONE;
            snprintf(g_current.list_msg, sizeof g_current.list_msg, "%s", err);
        }
    }
    g_host->log("[core] servers: %s", g_current.list_msg);
}

static void load_favorites() {
    char path[MAX_PATH];
    data_path(path, sizeof path, "favorites.txt");
    g_favorite_count = 0;
    FILE *in = fopen(path, "rt");
    if (!in) return;
    char line[160];
    while (g_favorite_count < MAX && fgets(line, sizeof line, in)) {
        favorite fav = {};
        unsigned port = 0;
        if (line[0] == '#' || sscanf(line, "%63s %u", fav.host, &port) < 1 || port > 65535) continue;
        fav.port = (uint16_t)port;
        g_favorites[g_favorite_count++] = fav;
    }
    fclose(in);
}

static void save_favorites() {
    char path[MAX_PATH];
    data_path(path, sizeof path, "favorites.txt");
    FILE *out = fopen(path, "wt");
    if (!out) return;
    fprintf(out, "# opentruck favourite servers: host port, or only the host (edited by the in-game server browser)\n");
    for (int i = 0; i < g_favorite_count; i++) {
        if (g_favorites[i].port) fprintf(out, "%s %u\n", g_favorites[i].host, g_favorites[i].port);
        else fprintf(out, "%s\n", g_favorites[i].host);
    }
    fclose(out);
}

static bool same_server(const char *host_a, uint16_t port_a, const char *host_b, uint16_t port_b) {
    return port_a == port_b && !_stricmp(host_a, host_b);
}

// Listed servers first (list order), then favourites not in the list. Keeps the last answer of servers that stay.
static void rebuild() {
    snapshot previous = g_current;
    int count = 0;
    for (int i = 0; i < g_listed_count && count < MAX; i++) {
        bool duplicate = false;
        for (int k = 0; k < count; k++)
            duplicate |= same_server(g_current.entries[k].host, g_current.entries[k].port, g_listed[i].host, g_listed[i].port);
        if (duplicate) continue;
        g_current.entries[count] = g_listed[i];
        g_current.entries[count].listed = true;
        count++;
    }
    for (int i = 0; i < g_favorite_count; i++) {
        int index = -1;
        for (int k = 0; k < count; k++)
            if (same_server(g_current.entries[k].host, g_current.entries[k].port, g_favorites[i].host, g_favorites[i].port)) index = k;
        if (index < 0 && count < MAX) {
            index = count++;
            memset(&g_current.entries[index], 0, sizeof g_current.entries[index]);
            snprintf(g_current.entries[index].host, sizeof g_current.entries[index].host, "%s", g_favorites[i].host);
            g_current.entries[index].port = g_favorites[i].port;
        }
        if (index >= 0) g_current.entries[index].favorite = true;
    }
    for (int k = 0; k < count; k++) {
        entry &server = g_current.entries[k];
        server.state = Q_WAIT;
        for (int old = 0; old < previous.count; old++) {
            const entry &before = previous.entries[old];
            if (!same_server(before.host, before.port, server.host, server.port)) continue;
            server.state = before.state;
            server.players = before.players;
            server.max_players = before.max_players;
            server.proto = before.proto;
            server.info = before.info;
            server.ping_ms = before.ping_ms;
            memcpy(server.live_name, before.live_name, sizeof server.live_name);
        }
    }
    g_current.count = count;
    g_published.publish(g_current);
}

static bool resolve(const char *host, uint16_t port, sockaddr_in *out) {
    addrinfo hints = {}, *result = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    bool ok = getaddrinfo(host, nullptr, &hints, &result) == 0 && result;
    if (ok) {
        *out = *(sockaddr_in *)result->ai_addr;
        out->sin_port = htons(port);
    }
    if (result) freeaddrinfo(result);
    return ok;
}
// Where this server is: its SRV record when no port is given, else (or without a record) the name itself
static bool find_server(const entry &server, sockaddr_in *out) {
    srv::answer found;
    if (!server.port && srv::find(server.host, &found))
        for (int i = 0; i < found.count; i++)
            if (resolve(found.targets[i].host, found.targets[i].port, out)) return true;
    return resolve(server.host, server.port ? server.port : otp::DEFAULT_PORT, out);
}

// One ping round: INFO_REQ to everyone, a resend at 0.8 s to whoever hasn't answered, give up at 2 s.
static void ping_round(SOCKET sock) {
    static uint32_t round;
    round = (round + 1) & 0xFFFF;
    g_current.busy = true;
    g_published.publish(g_current);
    int count = g_current.count;
    sockaddr_in to[MAX] = {};
    bool resolved[MAX] = {}, done[MAX] = {};
    uint64_t sent_at[MAX][2] = {};
    for (int i = 0; i < count; i++) {
        entry &server = g_current.entries[i];
        if (find_server(server, &to[i])) {
            resolved[i] = true;
        } else {
            server.state = Q_BAD_HOST;
            done[i] = true;
        }
        if (g_stop) return;
    }
    auto send_one = [&](int i, int attempt) {
        uint8_t packet[otp::HEADER_SIZE + otp::INFO_REQ_SIZE] = {};
        otp::write_header(packet, otp::INFO_REQ, 0, 0);
        otp::info_req_body request = {round << 16 | (uint32_t)attempt << 8 | (uint32_t)i};  // token: round, attempt, index
        memcpy(packet + otp::HEADER_SIZE, &request, sizeof request);
        sendto(sock, (const char *)packet, sizeof packet, 0, (const sockaddr *)&to[i], sizeof to[i]);
        sent_at[i][attempt] = GetTickCount64();
    };
    for (int i = 0; i < count; i++)
        if (resolved[i]) send_one(i, 0);
    uint64_t start = GetTickCount64();
    bool resent = false;
    for (;;) {
        uint64_t now = GetTickCount64();
        if (!resent && now - start >= 800) {
            for (int i = 0; i < count; i++)
                if (resolved[i] && !done[i]) send_one(i, 1);
            resent = true;
        }
        bool all_done = true;
        for (int i = 0; i < count; i++) all_done &= done[i];
        if (all_done || now - start >= 2000 || g_stop) break;
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(sock, &readable);
        timeval wait = {0, 50000};
        if (select(0, &readable, nullptr, nullptr, &wait) <= 0) continue;
        uint8_t packet[512];
        int len;
        bool changed = false;
        while ((len = recv(sock, (char *)packet, sizeof packet, 0)) > 0) {
            otp::header header;
            if (!otp::read_header(packet, len, &header) || header.type != otp::INFO ||
                len < otp::HEADER_SIZE + (int)sizeof(otp::info_body))
                continue;
            otp::info_body info;
            memcpy(&info, packet + otp::HEADER_SIZE, sizeof info);
            int i = info.token & 0xFF, attempt = info.token >> 8 & 0xFF;
            if ((info.token >> 16) != round || i >= count || attempt > 1 || done[i] || !sent_at[i][attempt]) continue;
            entry &server = g_current.entries[i];
            int name_len = info.name_len;
            if (otp::HEADER_SIZE + (int)sizeof info + name_len > len) name_len = len - otp::HEADER_SIZE - (int)sizeof info;
            if (name_len > otp::MAX_SERVER_NAME) name_len = otp::MAX_SERVER_NAME;
            memcpy(server.live_name, packet + otp::HEADER_SIZE + sizeof info, name_len);
            server.live_name[name_len] = 0;
            server.state = Q_ONLINE;
            server.players = info.players;
            server.max_players = info.max_players;
            server.proto = info.proto;
            int rest = otp::HEADER_SIZE + (int)sizeof info + info.name_len;  // after the full name; older servers stop there
            server.info = read_info(packet + rest, len > rest ? len - rest : 0);
            server.ping_ms = (int)(GetTickCount64() - sent_at[i][attempt]);
            done[i] = changed = true;
        }
        if (changed) g_published.publish(g_current);
    }
    for (int i = 0; i < count; i++)
        if (!done[i]) g_current.entries[i].state = Q_NO_ANSWER;
    g_current.busy = false;
    g_current.pinged_at = GetTickCount64();
    g_published.publish(g_current);
}

static DWORD WINAPI worker(void *) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return 1;
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock != INVALID_SOCKET) {
        u_long non_blocking = 1;
        ioctlsocket(sock, FIONBIO, &non_blocking);
        BOOL off = FALSE;  // SIO_UDP_CONNRESET off: an ICMP "port unreachable" mustn't break recv for the others
        DWORD returned = 0;
        WSAIoctl(sock, _WSAIOW(IOC_VENDOR, 12), &off, sizeof off, NULL, 0, &returned, NULL, NULL);
    }
    load_favorites();
    bool reload = true, ping = true;
    uint64_t list_loaded_at = 0;
    while (!g_stop) {
        favorite_op ops[8];
        int op_count;
        AcquireSRWLockExclusive(&g_request_lock);
        reload |= g_request_reload;
        ping |= g_request_ping;
        g_request_reload = g_request_ping = false;
        op_count = g_favorite_op_count;
        memcpy(ops, g_favorite_ops, op_count * sizeof ops[0]);
        g_favorite_op_count = 0;
        ReleaseSRWLockExclusive(&g_request_lock);
        if (op_count) {
            for (int k = 0; k < op_count; k++) {
                int index = -1;
                for (int i = 0; i < g_favorite_count; i++)
                    if (same_server(g_favorites[i].host, g_favorites[i].port, ops[k].host, ops[k].port)) index = i;
                if (ops[k].add && index < 0 && g_favorite_count < MAX) {
                    snprintf(g_favorites[g_favorite_count].host, sizeof g_favorites[0].host, "%s", ops[k].host);
                    g_favorites[g_favorite_count++].port = ops[k].port;
                } else if (!ops[k].add && index >= 0) {
                    memmove(&g_favorites[index], &g_favorites[index + 1], (g_favorite_count - index - 1) * sizeof g_favorites[0]);
                    g_favorite_count--;
                }
            }
            save_favorites();
            rebuild();
            ping = true;
        }
        uint64_t now = GetTickCount64();
        bool on_screen = now - (uint64_t)g_viewed_at < 1500;
        if (on_screen && now - list_loaded_at > 5 * 60 * 1000) reload = true;
        if (on_screen && !g_current.busy && now - g_current.pinged_at > 20 * 1000) ping = true;
        if (reload) {
            load_list();
            rebuild();
            list_loaded_at = GetTickCount64();
            reload = false;
            ping = true;
        }
        if (ping && sock != INVALID_SOCKET && !g_stop) {
            ping_round(sock);
            ping = false;
        }
        WaitForSingleObject(g_wake, 500);
    }
    if (sock != INVALID_SOCKET) closesocket(sock);
    WSACleanup();
    return 0;
}

void start(const ot_host *host) {
    g_host = host;
    if (g_thread) return;
    g_stop = 0;
    InterlockedExchange(&g_http_cancel.stop, 0);  // a stop() before a hot reload left it set
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
}

void stop() {
    if (!g_thread) return;
    InterlockedExchange(&g_stop, 1);
    SetEvent(g_wake);
    g_http_cancel.abort();  // aborts a download in progress
    if (WaitForSingleObject(g_thread, 10000) != WAIT_OBJECT_0 && g_host) g_host->log("[core] servers: worker didn't stop in 10 s");
    CloseHandle(g_thread);
    CloseHandle(g_wake);
    g_thread = g_wake = nullptr;
}

}  // namespace servers
