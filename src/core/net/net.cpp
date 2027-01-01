// OTP v1 client. Every call runs on the game thread and never blocks: the socket is non-blocking, and a hostname is resolved
// with the OS's asynchronous GetAddrInfoExW (an event, no callback: no code of ours runs on another thread, which matters
// because the core DLL can be unloaded by a hot reload at any time).
#define _CRT_RAND_S  // rand_s for the player key seed and the session nonce
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <unordered_map>
#include <vector>

#include "net.h"
#include "shared/otp.h"
#include "shared/games.h"
#include "shared/hex.h"
#include "shared/otvalid.h"
#include "../quat.h"
#include "keyfile.h"
#include "secure_session.h"
#include "srv.h"
#include "monocypher.h"

namespace net {

static log_fn g_log = [](const char *, ...) {};
void set_log(log_fn fn) { g_log = fn; }

static SOCKET g_socket = INVALID_SOCKET;
static bool g_wsa_started;
static sockaddr_in g_server_addr;
static persist g_session;
static uint32_t g_send_seq;
static uint16_t g_my_id;
static double g_last_receive, g_last_join_sent, g_welcome_time, g_last_send, g_now;
static uint64_t g_states_sent, g_packets_received;
static uint32_t g_server_features;  // otp::FT_* from WELCOME, 0 = an older server
static int g_auth_tries;          // SECURE_AUTHs without an answer
static int g_join_tries;          // JOINs since the last WELCOME (backoff)
static uint8_t g_refuse_reason;   // last REFUSE reason (0 = none) since connect()
static password_question g_password_question;  // the last RF_PASSWORD
static char g_last_error[96];     // last connection problem, for status_text()
static removal g_removal;         // last kick/ban (kept until the next one; seq counts them)
static void info_poll(double now);
static SOCKET g_info_socket = INVALID_SOCKET;  // info query socket (keeps Winsock up while open)

// ---- async hostname resolution ----
static bool g_resolving;
static double g_resolve_retry;    // resolution failed: try again at this time
static OVERLAPPED g_resolve_overlapped;
static PADDRINFOEXW g_resolve_result;
static HANDLE g_resolve_cancel_handle;
// A domain without a port: its SRV record first (srv.h), then the name in there is resolved like any other
static struct {
    srv::lookup lookup;
    srv::answer found;  // count 0 = no record: the domain itself
    int at;             // the target we use
    std::string said;   // last logged, so trying again and again isn't in the log
} g_srv;
static bool finding() { return g_srv.lookup.running() || g_resolving || g_resolve_retry; }  // no address yet
static bool resolve_literal(const char *host, in_addr *out) {
    const char *ip = !_stricmp(host, "localhost") ? "127.0.0.1" : host;
    return inet_pton(AF_INET, ip, out) == 1;
}
static void resolve_cancel() {
    if (!g_resolving) return;
    GetAddrInfoExCancel(&g_resolve_cancel_handle);
    // the OS writes g_resolve_result until it signals; we may be about to unload
    WaitForSingleObject(g_resolve_overlapped.hEvent, 2000);
    if (g_resolve_result) {
        FreeAddrInfoExW(g_resolve_result);
        g_resolve_result = nullptr;
    }
    g_resolving = false;
}
static bool resolve_start(const char *host) {
    wchar_t host_w[srv::MAX_HOST];
    if (!MultiByteToWideChar(CP_UTF8, 0, host, -1, host_w, srv::MAX_HOST)) return false;
    if (!g_resolve_overlapped.hEvent) g_resolve_overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ResetEvent(g_resolve_overlapped.hEvent);
    g_resolve_result = nullptr;
    ADDRINFOEXW hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    int result = GetAddrInfoExW(host_w, nullptr, NS_DNS, nullptr, &hints, &g_resolve_result, nullptr, &g_resolve_overlapped,
                                nullptr, &g_resolve_cancel_handle);
    if (result == NO_ERROR) {
        SetEvent(g_resolve_overlapped.hEvent);  // answered synchronously (cache hit)
    } else if (result != WSA_IO_PENDING) {
        snprintf(g_last_error, sizeof g_last_error, "can't resolve '%s' (%d)", host, result);
        return false;
    }
    g_resolving = true;
    return true;
}

// ---- remotes ----
constexpr int MAX_REMOTES = 64, SNAPSHOTS = 64;  // 64 snapshots: > SYNC_MAX_DELAY at 60 Hz
constexpr double INTERP_DELAY = 0.15, MAX_EXTRAP = 0.5;
constexpr double REMOTE_EXPIRE = 15.0;  // s without a STATE from a remote that had sent some: treat it as gone
struct snapshot {
    double time;  // sender clock, s
    pose state;
};
constexpr int ACC_PARTS = 32;
struct accessory_set {
    uint32_t hash;
    uint8_t parts;
    uint32_t received_mask;          // bitmask of received parts
    int count;
    bool logged;
    uint8_t *part_data[ACC_PARTS];   // raw entry bytes per part (malloc), until all parts are in
    int part_len[ACC_PARTS];
    char *list;                      // complete set: `count` NUL-terminated entries back to back (malloc); null while incomplete
};
struct remote_player {
    bool used;
    uint16_t id;
    char name[otp::MAX_NAME + 1];
    snapshot snaps[SNAPSHOTS];
    int head, count;                 // ring, newest at head-1
    uint32_t last_seq;
    bool have_seq, have_clock_offset;
    double clock_offset;             // local time - sender time (min-tracking)
    double last_receive;
    uint64_t states;
    accessory_set accessories[2];
    char role[otp::MAX_ROLE + 1];    // PLAYER_ROLE; empty = plain member
    uint32_t role_rgb, name_rgb;
    // sync mode 2 (docs/04 "Sync quality"): adaptive delay, error smoothing
    double jitter;                   // lateness estimate (s): fast up, slow down
    double gap;                      // sender-time gap between received states (s), fast up, slow down: covers lost packets
    double delay;                    // current interpolation delay (s), eased toward the target
    double last_sample_time;         // `now` of the last mode-2 sample (0 = none)
    double target_pos[3];            // last un-smoothed target position
    float target_vel[3];             // its velocity
    double smoothing_error[3];       // visual offset still being blended out (output = target + error)
};
static remote_player g_remotes[MAX_REMOTES];

static remote_player *find_remote(uint16_t id) {
    for (auto &remote : g_remotes)
        if (remote.used && remote.id == id) return &remote;
    return nullptr;
}
static void free_accessory_set(accessory_set &set) {
    for (int i = 0; i < ACC_PARTS; i++) {
        free(set.part_data[i]);
        set.part_data[i] = nullptr;
        set.part_len[i] = 0;
    }
    free(set.list);
    set.list = nullptr;
}
static void remote_free(remote_player &remote) {
    free_accessory_set(remote.accessories[0]);
    free_accessory_set(remote.accessories[1]);
}
static void clear_remotes(const char *why) {
    for (auto &remote : g_remotes)
        if (remote.used) {
            g_log("[net] player %u '%s' dropped (%s)", remote.id, remote.name, why);
            remote_free(remote);
            remote.used = false;
        }
}

// ---- local accessories ----
constexpr int MAX_ACC = 128;
static char g_local_acc_paths[2][MAX_ACC][224];  // data_path plus optional ";o=" / ";p=" fields (docs/04 ACCESSORIES)
static int g_local_acc_count[2];
static uint32_t g_local_acc_hash[2];
static bool g_local_acc_known[2];
static double g_next_acc_send;

// ---- player key (docs/04 "Player keys and roles") ----
static uint8_t g_secret_key[64], g_public_key[otp::AUTH_KEY_SIZE];
static bool g_have_key;
static char g_my_role[otp::MAX_ROLE + 1];
static uint32_t g_my_role_rgb, g_my_name_rgb = otp::NAME_RGB_DEFAULT;

static void key_id_hex(const uint8_t public_key[otp::AUTH_KEY_SIZE], char out[17]) {
    uint8_t hash[32];
    crypto_blake2b(hash, sizeof hash, public_key, otp::AUTH_KEY_SIZE);
    hex::encode(hash, 8, out);
}

static identity_note g_identity_note;
identity_note last_identity_note() { return g_identity_note; }
bool load_identity(const char *path) {
    uint8_t seed[32];
    wchar_t file[300];
    bool plain = false;
    g_have_key = false;
    g_identity_note = IN_DAMAGED;
    if (!keyfile::widen_path(path, file, 300)) return false;
    keyfile::result got = keyfile::read(file, seed, &plain);
    if (got == keyfile::LOCKED) {
        g_identity_note = IN_LOCKED;
        g_log("[net] Windows can't open %s; not using a player key (import an exported one, or delete it to make a new one)", path);
        return false;
    }
    if (got == keyfile::DAMAGED) {
        g_log("[net] %s is damaged; not using a player key (delete it to make a new one)", path);
        return false;
    }
    if (got == keyfile::MISSING) {
        for (int i = 0; i < 32; i += 4) {
            unsigned random;
            if (rand_s(&random)) {
                g_log("[net] no random source for a player key");
                return false;
            }
            memcpy(seed + i, &random, 4);
        }
    }
    g_identity_note = got == keyfile::MISSING ? IN_NEW : IN_NONE;
    if (got == keyfile::MISSING || plain) {
        if (keyfile::write(file, seed)) {
            if (plain) g_identity_note = IN_PROTECTED;
        } else {
            g_log("[net] Windows can't protect the player key (%lu), it stays a plain file", GetLastError());
            if (!plain && !keyfile::write_plain(_wfopen(file, L"wx"), seed)) {
                g_log("[net] can't write %s", path);
                crypto_wipe(seed, sizeof seed);
                g_identity_note = IN_DAMAGED;
                return false;
            }
        }
    }
    crypto_eddsa_key_pair(g_secret_key, g_public_key, seed);  // wipes seed
    g_have_key = true;
    char key_id[17];
    key_id_hex(g_public_key, key_id);
    g_log("[net] player key %s (%s%s)", key_id, got == keyfile::MISSING ? "new" : path, g_identity_note == IN_PROTECTED ? ", now protected" : "");
    return true;
}
bool my_key_id(char out[17]) {
    if (!g_have_key) return false;
    key_id_hex(g_public_key, out);
    return true;
}

bool sign_text(const char *text, uint8_t public_key[32], uint8_t signature[64]) {
    if (!g_have_key) return false;
    memcpy(public_key, g_public_key, sizeof g_public_key);
    crypto_eddsa_sign(signature, g_secret_key, (const uint8_t *)text, strlen(text));
    return true;
}

static otp::recovery_set_body g_recovery;
static bool g_have_recovery;
static uint8_t g_recovery_state;
static int g_recovery_tries;  // since we joined
static double g_recovery_sent;
bool my_public_key(uint8_t out[32]) {
    if (g_have_key) memcpy(out, g_public_key, 32);
    return g_have_key;
}
void set_recovery(const otp::recovery_set_body *said) {
    g_have_recovery = said != nullptr;
    if (said) g_recovery = *said;
    g_recovery_state = 0;
    g_recovery_tries = 0;
}
uint8_t recovery_state() { return g_my_id ? g_recovery_state : 0; }

static struct {
    uint8_t secret[32];
    bool have;
    uint8_t state;
    int tries;  // since we joined
    double sent;
} g_device;
void set_device(const uint8_t secret[32]) {
    memcpy(g_device.secret, secret, 32);
    g_device.have = true;
}
uint8_t device_state() { return g_my_id ? g_device.state : 0; }

static void send_plain(const uint8_t *packet, int len) {
    if (g_socket == INVALID_SOCKET) return;
    sendto(g_socket, (const char *)packet, len, 0, (const sockaddr *)&g_server_addr, sizeof g_server_addr);
    g_last_send = g_now;
}
static void send_packet(const uint8_t *packet, int len) {
    if (secure_session::sealed()) secure_session::seal(packet, len, &g_send_seq, send_plain);
    else send_plain(packet, len);
}
static void send_msg(uint8_t type, const void *body = nullptr, int body_len = 0) {
    uint8_t packet[otp::MAX_PACKET];
    int len = otp::write_header(packet, type, ++g_send_seq, g_my_id);
    if (body_len) memcpy(packet + len, body, body_len);
    send_packet(packet, len + body_len);
}

// Never sealed: the server knows a repeat by its bytes, also when we could already open something else it sent.
static void send_auth(const uint8_t *auth, int auth_len) {
    uint8_t packet[otp::MAX_PACKET];
    int len = otp::write_header(packet, otp::SECURE_AUTH, ++g_send_seq, 0);
    memcpy(packet + len, auth, (size_t)auth_len);
    send_plain(packet, len + auth_len);
}

static otp::world_time_body g_world_time;
static double g_world_time_received;
static bool g_have_world_time;
void send_world_time(double day_secs, float rate) {
    if (!g_my_id) return;
    otp::world_time_body world_time = {day_secs, rate};
    send_msg(otp::WORLD_TIME, &world_time, sizeof world_time);
}
static otp::weather_body g_weather;
static otp::weather_sky g_sky;
static bool g_have_weather, g_have_sky;
bool weather(uint8_t *bad, uint8_t *seq, float *remaining) {
    if (!g_have_weather) return false;
    *bad = g_weather.bad;
    *seq = g_weather.seq;
    *remaining = g_weather.remaining;
    return true;
}
bool sky(uint32_t *seed, uint8_t *flag) {
    if (!g_have_sky) return false;
    *seed = g_sky.seed;
    *flag = g_sky.flag;
    return true;
}
bool world_time(double *day_secs, float *rate, double *rx_at) {
    if (!g_have_world_time) return false;
    *day_secs = g_world_time.day_secs;
    *rate = g_world_time.rate;
    *rx_at = g_world_time_received;
    return true;
}
static prop_handlers g_prop_handlers;
void set_prop_handlers(const prop_handlers *handlers) { g_prop_handlers = handlers ? *handlers : prop_handlers{}; }
// Create requests the server hasn't answered (PROP_ACK). Only with servers that know request ids: an older one would make a
// second prop out of a repeat.
struct prop_request {
    uint32_t request;  // 0 = free
    double next_send;
    int tries, len;
    uint8_t body[sizeof(otp::prop_body) + otp::MAX_PROP_PATH + sizeof(otp::prop_attach) + 4];
};
constexpr int PROP_REQUEST_TRIES = 6;  // over about 10 s
static prop_request g_prop_requests[32];
static void prop_requests_poll(double now) {
    for (auto &pending : g_prop_requests) {
        if (!pending.request || now < pending.next_send) continue;
        if (pending.tries >= PROP_REQUEST_TRIES) {
            g_log("[net] the server didn't answer a request for a new prop");
            pending.request = 0;
            continue;
        }
        send_msg(otp::PROP_SET, pending.body, pending.len);
        pending.next_send = now + 0.4 * (1 << (pending.tries < 3 ? pending.tries : 3));
        pending.tries++;
    }
}
static void on_prop_ack(const uint8_t *body, int body_len) {
    otp::prop_ack_body ack;
    if (body_len < (int)sizeof ack) return;
    memcpy(&ack, body, sizeof ack);
    for (auto &pending : g_prop_requests)
        if (pending.request && pending.request == ack.request) {
            pending.request = 0;
            if (!ack.id) g_log("[net] the server refused a new prop");
        }
}
bool send_prop(const prop_msg &msg) {
    if (!g_my_id) return false;
    uint8_t body[sizeof(prop_request::body)];
    otp::prop_body prop = {};
    prop.id = msg.id;
    memcpy(prop.pos, msg.pos, sizeof prop.pos);
    memcpy(prop.q, msg.q, sizeof prop.q);
    prop.look = msg.look;
    prop.variant = msg.variant;
    size_t path_len = strnlen(msg.path, otp::MAX_PROP_PATH);
    if (path_len == 0) return false;
    prop.path_len = (uint8_t)path_len;
    prop.flags = (uint8_t)(((msg.light << otp::PF_LIGHT_SHIFT) & otp::PF_LIGHT_MASK) | (msg.solid ? otp::PF_SOLID : 0));
    size_t len = sizeof prop + path_len;
    if (msg.attach_part) {
        prop.flags |= otp::PF_ATTACHED;
        otp::prop_attach attach = {msg.attach_player, msg.attach_part, 0};
        memcpy(attach.off, msg.attach_off, sizeof attach.off);
        memcpy(attach.q, msg.attach_q, sizeof attach.q);
        memcpy(body + len, &attach, sizeof attach);
        len += sizeof attach;
    }
    memcpy(body, &prop, sizeof prop);
    memcpy(body + sizeof prop, msg.path, path_len);
    if (!msg.id && (g_server_features & otp::FT_PROP_ACK)) {
        for (auto &pending : g_prop_requests) {
            if (pending.request) continue;
            unsigned random;
            if (rand_s(&random)) break;
            pending = {random | 1, 0, 0, (int)len + 4, {}};
            memcpy(pending.body, body, len);
            memcpy(pending.body + len, &pending.request, 4);
            prop_requests_poll(g_now);
            return true;
        }
    }
    send_msg(otp::PROP_SET, body, (int)len);
    return true;
}
bool send_layout(uint8_t op, const char *name) {
    if (!g_my_id) return false;
    uint8_t body[sizeof(otp::layout_body) + otp::MAX_LAYOUT_NAME];
    size_t name_len = name ? strnlen(name, otp::MAX_LAYOUT_NAME) : 0;
    otp::layout_body request = {op, (uint8_t)name_len};
    memcpy(body, &request, sizeof request);
    if (name_len) memcpy(body + sizeof request, name, name_len);
    send_msg(otp::PROP_LAYOUT, body, (int)(sizeof request + name_len));
    return true;
}
bool send_prop_remove(uint32_t id) {
    if (!g_my_id) return false;
    otp::prop_remove_body remove = {id};
    send_msg(otp::PROP_REMOVE, &remove, sizeof remove);
    return true;
}
static void on_prop_set(uint16_t owner, const uint8_t *body, int body_len) {
    otp::prop_body prop;
    if (!g_prop_handlers.set || body_len < (int)sizeof prop) return;
    memcpy(&prop, body, sizeof prop);
    if (!prop.id || !prop.path_len || prop.path_len > otp::MAX_PROP_PATH || body_len < (int)sizeof prop + prop.path_len) return;
    prop_msg msg = {};
    msg.id = prop.id;
    msg.owner = owner;
    memcpy(msg.pos, prop.pos, sizeof msg.pos);
    memcpy(msg.q, prop.q, sizeof msg.q);
    msg.look = prop.look;
    msg.variant = prop.variant;
    memcpy(msg.path, body + sizeof prop, prop.path_len);
    msg.path[prop.path_len] = 0;
    msg.light = (uint8_t)((prop.flags & otp::PF_LIGHT_MASK) >> otp::PF_LIGHT_SHIFT);
    msg.solid = (prop.flags & otp::PF_SOLID) ? 1 : 0;
    otp::prop_attach attach;
    if ((prop.flags & otp::PF_ATTACHED) && body_len >= (int)(sizeof prop + prop.path_len + sizeof attach)) {
        memcpy(&attach, body + sizeof prop + prop.path_len, sizeof attach);
        if (attach.part >= otp::PP_TRUCK && attach.part <= otp::PP_TRAILER) {
            msg.attach_part = attach.part;
            msg.attach_player = attach.player;
            memcpy(msg.attach_off, attach.off, sizeof msg.attach_off);
            memcpy(msg.attach_q, attach.q, sizeof msg.attach_q);
        }
    }
    g_prop_handlers.set(msg);
}
static void on_prop_list(const uint8_t *body, int body_len) {
    uint16_t count;
    if (!g_prop_handlers.list || body_len < 2) return;
    memcpy(&count, body, 2);
    if (count > otp::MAX_PROPS || body_len < 2 + 4 * (int)count) return;
    uint32_t ids[otp::MAX_PROPS];
    memcpy(ids, body + 2, 4 * (size_t)count);
    g_prop_handlers.list(ids, count);
}

// ---- server jobs (docs/11) ----
static job_handlers g_job_handlers;
void set_job_handlers(const job_handlers *handlers) { g_job_handlers = handlers ? *handlers : job_handlers{}; }
static update_handler g_update_handler;
void set_update_handler(update_handler handler) { g_update_handler = handler; }
static chat_handler g_chat_handler;
void set_chat_handler(chat_handler handler) { g_chat_handler = handler; }
static map_style_handler g_map_style_handler;
void set_map_style_handler(map_style_handler handler) { g_map_style_handler = handler; }
static rules_handler g_rules_handler;
void set_rules_handler(rules_handler handler) { g_rules_handler = handler; }
static zones_handler g_zones_handler;
void set_zones_handler(zones_handler handler) { g_zones_handler = handler; }
static zones_handler g_zone_label_handler;
void set_zone_label_handler(zones_handler handler) { g_zone_label_handler = handler; }
bool send_chat(const void *body, int body_len) {
    if (!g_my_id || body_len > otp::MAX_BODY) return false;
    send_msg(otp::CHAT_SEND, body, body_len);
    return true;
}
static plugin_handler g_plugin_handler;
void set_plugin_handler(plugin_handler handler) { g_plugin_handler = handler; }
bool send_plugin_get(const void *body, int body_len) {
    if (!g_my_id || body_len > otp::MAX_BODY) return false;
    send_msg(otp::PLUGIN_GET, body, body_len);
    return true;
}
bool send_plugin_msg(uint8_t type, const void *body, int body_len) {
    if (!g_my_id || (type != otp::PLUGIN_MSG && type != otp::PLUGIN_ACK) || body_len > otp::MAX_BODY)
        return false;
    send_msg(type, body, body_len);
    return true;
}
static plugin_handler g_menu_handler;
void set_menu_handler(plugin_handler handler) { g_menu_handler = handler; }
bool send_menu(uint8_t type, const void *body, int body_len) {
    if (!g_my_id || !(g_server_features & otp::FT_MENUS) || body_len > otp::MAX_BODY) return false;
    send_msg(type, body, body_len);
    return true;
}
static void on_job_post(const uint8_t *body, int body_len) {
    if (body_len < (int)sizeof(otp::job_body) || !g_job_handlers.post) return;
    otp::job_body job;
    memcpy(&job, body, sizeof job);
    if (!otv::token_ok(job.src_company) || !otv::token_ok(job.src_city) || !otv::token_ok(job.dst_company) ||
        !otv::token_ok(job.dst_city) || !otv::token_ok(job.cargo) || job.urgency > 2) {
        g_log("[net] job %u: invalid token or urgency; ignored", job.id);
        return;
    }
    job_msg msg = {job.id, job.src_company, job.src_city, job.dst_company, job.dst_city, job.cargo, job.hours, job.urgency, 0};
    if (body_len >= (int)sizeof job + 4) memcpy(&msg.pay, body + sizeof job, 4);
    g_job_handlers.post(msg);
}
static job_event_handler g_job_event_handler;
void set_job_event_handler(job_event_handler handler) { g_job_event_handler = handler; }
bool send_job_report(const void *body, int body_len) {
    if (!g_my_id || !(g_server_features & otp::FT_JOBS)) return false;
    send_msg(otp::JOB_REPORT, body, body_len);
    return true;
}

// ---- server raycasts (RAYCAST, docs/18 "Raycast"): answered on the game thread (poll runs in the frame) ----
static raycast_fn g_raycast;
void set_raycast_handler(raycast_fn fn) { g_raycast = fn; }
static void on_raycast(const uint8_t *body, int body_len) {
    otp::raycast_body ray;
    if (!g_my_id || !g_raycast || body_len < (int)sizeof ray) return;
    memcpy(&ray, body, sizeof ray);
    if (!isfinite(ray.x) || !isfinite(ray.top) || !isfinite(ray.z) || !(ray.len > 0 && ray.len <= otp::MAX_RAY_LEN)) return;
    otp::raycast_hit_body reply = {ray.req, 0, 0, {0, 1, 0}};
    double from[3] = {ray.x, ray.top, ray.z};
    reply.hit = g_raycast(from, ray.len, &reply.y, reply.normal) ? 1 : 0;
    send_msg(otp::RAYCAST_HIT, &reply, sizeof reply);
}

// ---- our own ground rays through the server (RAY_ASK -> RAY_ANSWER): cast by the game of the player nearest the spot ----
struct ray_answer_slot {
    uint32_t req;
    uint8_t status;
    double y;
    float normal[3];
};
static ray_answer_slot g_ray_answers[4];
static int g_ray_answer_next;
static uint32_t g_ray_ask_next = 1;
bool ray_ask(uint32_t *req, double x, double top, double z, float len) {
    if (!g_my_id || !isfinite(x) || !isfinite(top) || !isfinite(z) || !(len > 0 && len <= otp::MAX_RAY_LEN)) return false;
    if (!*req) *req = g_ray_ask_next++;  // 0 = a new ask, else a resend of that one
    otp::raycast_body ask = {*req, x, top, z, len};
    send_msg(otp::RAY_ASK, &ask, sizeof ask);
    return true;
}
bool ray_answer(uint32_t req, int *status, double *y, float normal[3]) {
    for (const auto &answer : g_ray_answers)
        if (req && answer.req == req) {
            *status = answer.status;
            *y = answer.y;
            memcpy(normal, answer.normal, sizeof answer.normal);
            return true;
        }
    return false;
}
static void on_ray_answer(const uint8_t *body, int body_len) {
    otp::raycast_hit_body reply;
    if (body_len < (int)sizeof reply) return;
    memcpy(&reply, body, sizeof reply);
    if (reply.hit == 1 && !isfinite(reply.y)) reply.hit = 0;
    g_ray_answers[g_ray_answer_next] = {reply.req, reply.hit, reply.y, {reply.normal[0], reply.normal[1], reply.normal[2]}};
    g_ray_answer_next = (g_ray_answer_next + 1) % 4;
}

// ---- server ghost policy (GHOST, docs/18 "World") ----
static bool g_ghost_owned;
static std::vector<uint16_t> g_ghost_ids;
static void on_ghost(const uint8_t *body, int body_len) {
    otp::ghost_head head;
    if (body_len < (int)sizeof head) return;
    memcpy(&head, body, sizeof head);
    if (body_len < (int)(sizeof head + 2 * (size_t)head.count)) return;
    std::vector<uint16_t> ids(head.count);
    if (head.count) memcpy(ids.data(), body + sizeof head, 2 * (size_t)head.count);
    if ((head.owned != 0) != g_ghost_owned) g_log("[net] ghost policy: %s", head.owned ? "the server's (a plugin)" : "ours (rvghost)");
    else if (head.owned && ids != g_ghost_ids) g_log("[net] server ghosts %u player(s)", head.count);
    g_ghost_owned = head.owned != 0;
    g_ghost_ids = head.owned ? ids : std::vector<uint16_t>{};
}
int server_ghost(uint16_t player) {
    if (!g_my_id || !g_ghost_owned) return -1;
    for (uint16_t id : g_ghost_ids)
        if (id == player) return 1;
    return 0;
}

// ---- AI traffic (docs/09 phase 1) ----
static traffic_handlers g_traffic_handlers;
static uint16_t g_traffic_owner;
void set_traffic_handlers(const traffic_handlers *handlers) { g_traffic_handlers = handlers ? *handlers : traffic_handlers{}; }
static int g_server_traffic_mode = -1;  // TRAFFIC_OWNER byte 2 (otp::TM_*), -1 = not sent by this server
static int g_server_remote_mode = -1;   // TRAFFIC_OWNER byte 3 (otp::RMODE_*), -1 = not sent by this server
static bool g_traffic_shared;           // TRAFFIC_OWNER byte 6 has otp::TF_SHARED
static bool g_traffic_handover_pause;   // and otp::TF_HANDOVER_PAUSE
// The own-car count each traffic sender puts after its TRAFFIC_STATE cars (newer owners), for the spawn tie-break
struct owner_cars {
    uint16_t player;
    uint16_t cars;
    double at;
};
static owner_cars g_owner_cars[32];
uint16_t traffic_owner() { return g_my_id ? g_traffic_owner : 0; }
bool traffic_shared() { return g_my_id && g_traffic_shared; }
bool traffic_handover_pause() { return traffic_shared() && g_traffic_handover_pause; }
int traffic_sender_cars(uint16_t player, double now) {
    for (const auto &entry : g_owner_cars)
        if (entry.player == player && player && now - entry.at < 5) return entry.cars;
    return -1;
}
int server_traffic_mode() { return g_my_id ? g_server_traffic_mode : -1; }
int server_remote_mode() { return g_my_id ? g_server_remote_mode : -1; }
static int g_server_state_hz;          // WELCOME / TRAFFIC_OWNER bytes 4..5; 0 = not sent by this server
int server_state_hz() { return g_my_id ? g_server_state_hz : 0; }
bool send_traffic_create(const traffic_create_msg &msg) {
    if (!g_my_id || !msg.car || msg.count < 0 || msg.count > otp::MAX_TRAFFIC_PATHS) return false;
    uint8_t body[otp::MAX_PACKET - otp::HEADER_SIZE];
    otp::traffic_create_body create = {msg.car, msg.type, (uint8_t)msg.count};
    int len = sizeof create;
    memcpy(body, &create, sizeof create);
    for (int i = 0; i < msg.count; i++) {
        size_t path_len = strnlen(msg.paths[i], otp::MAX_TRAFFIC_PATH);
        if (len + 1 + (int)path_len > (int)sizeof body) return false;
        body[len++] = (uint8_t)path_len;
        memcpy(body + len, msg.paths[i], path_len);
        len += (int)path_len;
    }
    if (msg.has_spec) {
        size_t chain_len = strnlen(msg.chain, 127), trailer_len = strnlen(msg.trailer_chain, 127);
        if (len + 2 + (int)(chain_len + trailer_len) + 6 > (int)sizeof body) return false;
        body[len++] = (uint8_t)chain_len;
        memcpy(body + len, msg.chain, chain_len);
        len += (int)chain_len;
        body[len++] = (uint8_t)trailer_len;
        memcpy(body + len, msg.trailer_chain, trailer_len);
        len += (int)trailer_len;
        memcpy(body + len, &msg.variant, 2);
        memcpy(body + len + 2, &msg.seed, 4);
        len += 6;
        bool cargo = msg.cargo && otv::token_ok(msg.cargo) && len + 14 <= (int)sizeof body;
        if ((msg.has_body_off || cargo) && len + 6 <= (int)sizeof body) {  // (all zero = not known yet)
            for (int i = 0; i < 3; i++) {
                float mm = msg.body_off[i] * 1000.0f;
                int16_t v = (int16_t)lrintf(mm < -32767 ? -32767 : mm > 32767 ? 32767 : mm);
                memcpy(body + len + 2 * i, &v, 2);
            }
            len += 6;
        }
        if (cargo) {
            memcpy(body + len, &msg.cargo, 8);
            len += 8;
        }
    }
    if (const char *why = otv::traffic_create(body, len)) {  // the server would refuse it (and count a strike)
        static double last_log;
        if (g_now - last_log > 10) g_log("[net] traffic car %u not sent: %s ('%s')", msg.car, why, msg.chain), last_log = g_now;
        return false;
    }
    send_msg(otp::TRAFFIC_CREATE, body, len);
    return true;
}
static int16_t quantize_unit(float v) { return (int16_t)lrintf((v < -1 ? -1 : v > 1 ? 1 : v) * 32767.0f); }  // -1..1 -> i16
bool send_traffic_state(uint32_t time_ms, const traffic_car_msg *cars, int count, int own_cars) {
    if (!g_my_id) return false;
    for (int first = 0; first < count; first += otp::SEND_TRAFFIC_PER_PACKET) {
        int in_packet = count - first < otp::SEND_TRAFFIC_PER_PACKET ? count - first : otp::SEND_TRAFFIC_PER_PACKET;
        uint8_t body[otp::MAX_PACKET - otp::HEADER_SIZE];
        otp::traffic_state_head head = {time_ms, (uint8_t)in_packet};
        memcpy(body, &head, sizeof head);
        for (int i = 0; i < in_packet; i++) {
            const traffic_car_msg &car = cars[first + i];
            otp::traffic_car wire;
            wire.car = car.car;
            for (int j = 0; j < 3; j++) wire.pos[j] = (int32_t)llround(car.pos[j] * 100.0);
            for (int j = 0; j < 4; j++) wire.q[j] = quantize_unit(car.q[j]);
            float speed_cm = car.speed * 100.0f;
            wire.speed = (uint16_t)(speed_cm < 0 ? 0 : speed_cm > 65535 ? 65535 : lrintf(speed_cm));
            wire.lights = car.lights;
            memcpy(body + sizeof head + i * sizeof wire, &wire, sizeof wire);
        }
        int len = (int)(sizeof head + in_packet * sizeof(otp::traffic_car));
        uint16_t own = (uint16_t)(own_cars < 0 ? 0 : own_cars > 65535 ? 65535 : own_cars);  // older readers stop before it
        memcpy(body + len, &own, 2);
        send_msg(otp::TRAFFIC_STATE, body, len + 2);
    }
    return true;
}
bool send_traffic_remove(const uint32_t *cars, int count, bool all) {
    if (!g_my_id) return false;
    const int per_packet = (otp::MAX_BODY - (int)sizeof(otp::traffic_remove_head)) / 4;
    for (int first = 0; first < count || (all && first == 0); first += per_packet) {
        int in_packet = count - first < per_packet ? count - first : per_packet;
        if (in_packet < 0) in_packet = 0;
        uint8_t body[otp::MAX_PACKET - otp::HEADER_SIZE];
        otp::traffic_remove_head head = {(uint8_t)(all ? otp::TR_ALL : 0), (uint16_t)in_packet};
        memcpy(body, &head, sizeof head);
        if (in_packet) memcpy(body + sizeof head, cars + first, 4 * (size_t)in_packet);
        send_msg(otp::TRAFFIC_REMOVE, body, (int)(sizeof head + 4 * in_packet));
        if (all) break;
    }
    return true;
}
static traffic_raw_handler g_traffic_raw;
static uint8_t g_traffic_caps = otp::TC_SHARED;
void set_traffic_raw_handler(traffic_raw_handler handler) { g_traffic_raw = handler; }
bool send_traffic_raw(uint8_t type, const void *body, int body_len) {
    if (!g_my_id || (type != otp::TRAFFIC_LANE && type != otp::TRAFFIC_HANDOVER && type != otp::TRAFFIC_TRAILERS) ||
        body_len > otp::MAX_BODY)
        return false;
    send_msg(type, body, body_len);
    return true;
}
void set_traffic_caps(uint8_t caps) {
    if (caps == g_traffic_caps) return;
    g_traffic_caps = caps;
    if (g_my_id) send_msg(otp::TRAFFIC_OWNER, &g_traffic_caps, 1);
}
static uint8_t g_map_share;
void set_map_share(bool on) {
    if (g_map_share == (uint8_t)on) return;
    g_map_share = on;
    if (g_my_id) send_msg(otp::MAP_SHARE, &g_map_share, 1);
}
static void on_traffic_create(uint16_t owner, const uint8_t *body, int body_len) {
    otp::traffic_create_body create;
    if (!g_traffic_handlers.create || body_len < (int)sizeof create) return;
    if (const char *why = otv::traffic_create(body, body_len)) {  // paths and chains go to the game's spawn
        static double last_log;
        if (g_now - last_log > 10) g_log("[net] player %u: bad TRAFFIC_CREATE dropped (%s)", owner, why), last_log = g_now;
        return;
    }
    memcpy(&create, body, sizeof create);
    if (!create.car || create.count > otp::MAX_TRAFFIC_PATHS) return;
    traffic_create_msg msg = {};
    msg.car = create.car;
    msg.type = create.type;
    msg.count = create.count;
    int at = sizeof create;
    for (int i = 0; i < create.count; i++) {
        if (at >= body_len) return;
        int path_len = body[at++];
        if (path_len > otp::MAX_TRAFFIC_PATH || at + path_len > body_len) return;
        memcpy(msg.paths[i], body + at, path_len);
        msg.paths[i][path_len] = 0;
        at += path_len;
    }
    if (at < body_len) {  // the spawn spec (absent from older owners)
        int chain_len = body[at];
        if (chain_len < 128 && at + 1 + chain_len < body_len) {
            int trailer_at = at + 1 + chain_len, trailer_len = body[trailer_at];
            if (trailer_len < 128 && trailer_at + 1 + trailer_len + 6 <= body_len) {
                memcpy(msg.chain, body + at + 1, chain_len);
                memcpy(msg.trailer_chain, body + trailer_at + 1, trailer_len);
                memcpy(&msg.variant, body + trailer_at + 1 + trailer_len, 2);
                memcpy(&msg.seed, body + trailer_at + 3 + trailer_len, 4);
                msg.has_spec = chain_len > 0;
                int off_at = trailer_at + 1 + trailer_len + 6;
                if (off_at + 6 <= body_len) {  // the body offset (newer owners)
                    for (int i = 0; i < 3; i++) {
                        int16_t v;
                        memcpy(&v, body + off_at + 2 * i, 2);
                        msg.body_off[i] = v / 1000.0f;
                    }
                    msg.has_body_off = msg.body_off[0] || msg.body_off[1] || msg.body_off[2];
                }
                if (off_at + 14 <= body_len) {  // the cargo token (newer owners)
                    memcpy(&msg.cargo, body + off_at + 6, 8);
                    if (!otv::token_ok(msg.cargo)) msg.cargo = 0;
                }
            }
        }
    }
    g_traffic_handlers.create(owner, msg);
}
static void on_traffic_state(uint16_t owner, const uint8_t *body, int body_len) {
    otp::traffic_state_head head;
    if (!g_traffic_handlers.state || body_len < (int)sizeof head) return;
    memcpy(&head, body, sizeof head);
    if (head.count > otp::MAX_TRAFFIC_PER_PACKET || body_len < (int)(sizeof head + head.count * sizeof(otp::traffic_car))) return;
    traffic_car_msg cars[otp::MAX_TRAFFIC_PER_PACKET];
    for (int i = 0; i < head.count; i++) {
        otp::traffic_car wire;
        memcpy(&wire, body + sizeof head + i * sizeof wire, sizeof wire);
        cars[i].car = wire.car;
        for (int j = 0; j < 3; j++) cars[i].pos[j] = wire.pos[j] / 100.0;
        for (int j = 0; j < 4; j++) cars[i].q[j] = wire.q[j] / 32767.0f;
        cars[i].speed = wire.speed / 100.0f;
        cars[i].lights = wire.lights;
    }
    int cars_end = (int)(sizeof head + head.count * sizeof(otp::traffic_car));
    if (body_len >= cars_end + 2) {  // the sender's own car count (newer owners)
        uint16_t own;
        memcpy(&own, body + cars_end, 2);
        owner_cars *slot = nullptr, *oldest = &g_owner_cars[0];
        for (auto &entry : g_owner_cars) {
            if (entry.player == owner) slot = &entry;
            if (entry.at < oldest->at) oldest = &entry;
        }
        if (!slot) slot = oldest;
        *slot = {owner, own, g_now};
    }
    g_traffic_handlers.state(owner, head.time_ms, cars, head.count);
}
static void on_traffic_remove(uint16_t owner, const uint8_t *body, int body_len) {
    otp::traffic_remove_head head;
    if (!g_traffic_handlers.remove || body_len < (int)sizeof head) return;
    memcpy(&head, body, sizeof head);
    if (body_len < (int)(sizeof head + 4 * (size_t)head.count)) return;
    uint32_t ids[(otp::MAX_PACKET - otp::HEADER_SIZE) / 4];
    if (head.count > sizeof ids / 4) return;
    memcpy(ids, body + sizeof head, 4 * (size_t)head.count);
    g_traffic_handlers.remove(owner, ids, head.count, (head.flags & otp::TR_ALL) != 0);
}

static void join_from_start() {  // the next JOIN is a new login
    g_my_id = 0;
    g_welcome_time = 0;
    secure_session::restart();
}
static void send_join(double now) {
    g_last_join_sent = now;
    g_join_tries++;
    int auth_len;
    if (const uint8_t *auth = secure_session::auth(&auth_len)) {  // they have our JOIN, only the end is missing
        if (++g_auth_tries < 5) {
            send_auth(auth, auth_len);
            return;
        }
        secure_session::restart();  // they forgot about it, a restart for example
    }
    g_auth_tries = 0;
    uint8_t body[sizeof(otp::join_body) + otp::MAX_NAME + 2 + sizeof(otp::secure_join)];
    otp::join_body join = {g_session.nonce, otp::VERSION, (uint8_t)strlen(g_session.name)};
    memcpy(body, &join, sizeof join);
    memcpy(body + sizeof join, g_session.name, join.name_len);
    body[sizeof join + join.name_len] = games::running().id;
    int len = (int)sizeof join + join.name_len + 1;
    if (g_have_key) {
        int tail = secure_session::join_tail(body + len + 1);
        if (tail) {
            body[len] = otp::JF_SECURE | otp::JF_PASSWORD | otp::JF_ENCRYPT;
            len += 1 + tail;
            secure_session::joined_with(body, len);
        }
    }
    send_msg(otp::JOIN, body, len);
}
void rejoin() {
    if (g_socket == INVALID_SOCKET) return;
    if (g_my_id) send_msg(otp::LEAVE);
    g_join_tries = 0;
    join_from_start();
    clear_remotes("rejoin");
}
static void recovery_poll(double now) {
    if (!g_have_recovery || g_recovery_state || g_recovery_tries >= 5 || !(g_server_features & otp::FT_RECOVERY) || !secure_session::sealed()) return;
    if (g_recovery_tries && now - g_recovery_sent < 2) return;
    g_recovery_tries++;
    g_recovery_sent = now;
    send_msg(otp::RECOVERY_SET, &g_recovery, sizeof g_recovery);
}
static void device_poll(double now) {
    if (!g_device.have || g_device.state || g_device.tries >= 5 || !(g_server_features & otp::FT_DEVICE)) return;
    if (g_device.tries && now - g_device.sent < 2) return;
    otp::device_body body;
    if (!secure_session::prove_device(g_device.secret, &body)) return;
    g_device.tries++;
    g_device.sent = now;
    send_msg(otp::DEVICE, &body, sizeof body);
}
static void on_device_state(uint8_t state) {
    if (g_device.state == state) return;
    g_device.state = state;
    if (state != otp::DS_NO_ROLE) g_log("[net] your role %s", state == otp::DS_OK ? "counts on this PC" : "doesn't count on this PC until the host allows it");
}
static void on_recovery_state(uint8_t state) {
    if (g_recovery_state == state) return;
    g_recovery_state = state;
    g_log("[net] recovery key: %s", state == otp::RS_OK      ? "this server knows it"
                                    : state == otp::RS_OTHER ? "this server has another one for you"
                                    : state == otp::RS_MOVED ? "your account belongs to this player key now"
                                    : state == otp::RS_HOST  ? "the host has to give you your account back"
                                                             : "this server had a newer one, or the clock of this PC is wrong");
    if (state != otp::RS_MOVED) return;
    g_join_tries = 0;  // the server let us go already, we come back as the account
    join_from_start();
    clear_remotes("rejoin");
}
// Pings. Ours is measured with the real clock, not the frame's, so a slow frame doesn't count twice.
static double g_ping_sent, g_ping_ms;  // ms 0 = none yet
static uint32_t clock_ms() {
    LARGE_INTEGER ticks, per_s;
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&per_s);
    return (uint32_t)(ticks.QuadPart / per_s.QuadPart * 1000 + ticks.QuadPart % per_s.QuadPart * 1000 / per_s.QuadPart);
}
static std::unordered_map<uint16_t, uint16_t> g_pings;
static void ping_poll(double now) {
    if (!(g_server_features & otp::FT_PING) || now - g_ping_sent < 2) return;
    g_ping_sent = now;
    otp::ping_body ping = {clock_ms(), g_ping_ms ? (uint16_t)(g_ping_ms + 0.5) : otp::NO_PING};
    send_msg(otp::PING, &ping, sizeof ping);
}
static void on_pong(const uint8_t *body, int body_len) {
    uint32_t sent;
    if (body_len < (int)sizeof sent) return;
    memcpy(&sent, body, sizeof sent);
    uint32_t ms = clock_ms() - sent;
    if (ms > otp::TIMEOUT_MS) return;
    double real = ms ? ms : 1;
    g_ping_ms = g_ping_ms ? g_ping_ms * 0.6 + real * 0.4 : real;  // one late packet shouldn't make it jump
}
static void on_pings(const uint8_t *body, int body_len) {
    if (body_len < 1 || body_len < 1 + body[0] * (int)sizeof(otp::ping_entry)) return;
    g_pings.clear();
    for (int i = 0; i < body[0]; i++) {
        otp::ping_entry entry;
        memcpy(&entry, body + 1 + i * sizeof entry, sizeof entry);
        if (entry.ms != otp::NO_PING) g_pings[entry.player] = entry.ms;
    }
}
int ping(uint16_t id) {
    if (!g_my_id) return -1;
    if (id == g_my_id) return g_ping_ms ? (int)(g_ping_ms + 0.5) : -1;
    auto found = g_pings.find(id);
    return found == g_pings.end() ? -1 : found->second;
}
// 1 s for the first 5 tries, then 2, 4, 8 s: a dead or restarting server isn't flooded, a live one answers the first.
static double join_interval() { return g_join_tries < 5 ? 1.0 : g_join_tries < 8 ? 2.0 : g_join_tries < 11 ? 4.0 : 8.0; }
// Fit as many entries as possible into each part (entries are < 224 bytes, so every part takes at least one).
// Returns the index after the last entry that fits, starting at `first`.
static int pack_part(int kind, int first, int *count) {
    int size = otp::HEADER_SIZE + (int)sizeof(otp::acc_head), in_part = 0;
    while (first + in_part < g_local_acc_count[kind] && in_part < 255 &&
           size + 1 + (int)strlen(g_local_acc_paths[kind][first + in_part]) <= otp::HEADER_SIZE + otp::MAX_BODY)
        size += 1 + (int)strlen(g_local_acc_paths[kind][first + in_part++]);
    *count = in_part;
    return first + in_part;
}
static int parts_of(int kind) {
    int parts = 0, in_part;
    for (int next = 0;;) {
        next = pack_part(kind, next, &in_part);
        parts++;
        if (next >= g_local_acc_count[kind] || !in_part) return parts;
    }
}
// Our two lists go out part by part. Servers take 24 parts at once and then 3 a second (older ones), and a long list has 26: over that they
// drop them, always the same ones at the end. So we stay below it, and one round takes longer when the lists are long.
constexpr double ACC_BURST = 20, ACC_PER_S = 2.5;
static struct {
    bool sending;
    int kind, part, entry;  // the next one
    double budget = ACC_BURST, at;
} g_acc_round;
static void send_accessory_part(int kind, int part, int *entry) {
    int in_part, parts = parts_of(kind);
    uint8_t packet[otp::MAX_PACKET];
    int len = otp::write_header(packet, otp::ACCESSORIES, ++g_send_seq, g_my_id);
    int end = pack_part(kind, *entry, &in_part);
    otp::acc_head head = {g_local_acc_hash[kind], (uint8_t)kind, (uint8_t)part, (uint8_t)parts, (uint8_t)in_part};
    memcpy(packet + len, &head, sizeof head);
    len += sizeof head;
    for (; *entry < end; ++*entry) {
        int path_len = (int)strlen(g_local_acc_paths[kind][*entry]);
        packet[len++] = (uint8_t)path_len;
        memcpy(packet + len, g_local_acc_paths[kind][*entry], path_len);
        len += path_len;
    }
    send_packet(packet, len);
}
static void accessories_poll(double now) {
    auto &round = g_acc_round;
    round.budget = fmin(ACC_BURST, round.budget + fmax(0, now - round.at) * ACC_PER_S);
    round.at = now;
    if (!g_next_acc_send) round.sending = false;  // a new list, or we just joined: from the start
    if (!round.sending && now >= g_next_acc_send) {
        g_next_acc_send = now + 5;
        round.sending = true;
        round.kind = round.part = round.entry = 0;
    }
    while (round.sending && round.budget >= 1) {
        if (g_local_acc_known[round.kind]) {
            round.budget -= 1;
            send_accessory_part(round.kind, round.part++, &round.entry);
        }
        if (g_local_acc_known[round.kind] && round.entry < g_local_acc_count[round.kind]) continue;
        round.part = round.entry = 0;
        round.sending = ++round.kind < 2;
    }
}

static void resolve_target(double now) {
    const srv::target *target = g_srv.at < g_srv.found.count ? &g_srv.found.targets[g_srv.at] : nullptr;
    g_server_addr.sin_port = htons(target ? target->port : g_session.port ? g_session.port : otp::DEFAULT_PORT);
    if (resolve_start(target ? target->host : g_session.host)) return;
    g_log("[net] %s; retrying in 10 s", g_last_error);
    g_resolve_retry = now + 10;
}
static void find_server(double now) {
    g_srv.found = {};
    g_srv.at = 0;
    if (g_session.port || !g_srv.lookup.start(g_session.host)) resolve_target(now);
}
bool connect(const char *host, uint16_t port, const char *name, uint32_t nonce, double now) {
    disconnect(true);
    memset(&g_server_addr, 0, sizeof g_server_addr);
    g_server_addr.sin_family = AF_INET;
    g_server_addr.sin_port = htons(port ? port : otp::DEFAULT_PORT);
    g_refuse_reason = 0;
    g_last_error[0] = 0;
    g_join_tries = 0;
    if (!host || !*host || strlen(host) >= sizeof g_session.host) {
        g_log("[net] bad server address");
        return false;
    }
    bool literal = resolve_literal(host, &g_server_addr.sin_addr);
    size_t name_len = strlen(name);
    if (name_len < 1 || name_len > otp::MAX_NAME) {
        g_log("[net] name must be 1..%d bytes", otp::MAX_NAME);
        return false;
    }
    if (!g_wsa_started) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa)) {
            g_log("[net] WSAStartup failed");
            return false;
        }
        g_wsa_started = true;
    }
    g_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_socket == INVALID_SOCKET) {
        g_log("[net] socket failed (%d)", WSAGetLastError());
        return false;
    }
    u_long non_blocking = 1;
    ioctlsocket(g_socket, FIONBIO, &non_blocking);
    BOOL off = FALSE;
    DWORD returned = 0;
    WSAIoctl(g_socket, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &off, sizeof off, NULL, 0, &returned, NULL, NULL);
    snprintf(g_session.host, sizeof g_session.host, "%s", host);
    g_session.port = port;
    snprintf(g_session.name, sizeof g_session.name, "%s", name);
    if (!nonce) {
        unsigned random;
        if (rand_s(&random)) {
            g_log("[net] no random source");
            return false;
        }
        nonce = random | 1;
    }
    g_session.nonce = nonce;
    g_my_id = 0;
    g_auth_tries = 0;
    secure_session::begin(host, port);
    // Receivers drop packets whose seq isn't newer than the last one. A reloaded core starts with fresh statics, so seed from the
    // host clock (continuous across reloads): 4 per ms is far more than we send, and seq_diff copes with the wrap.
    uint32_t seed = (uint32_t)(int64_t)(now * 4000.0);
    if (otp::seq_diff(seed, g_send_seq) > 0) g_send_seq = seed;
    g_last_receive = g_now = now;  // server-timeout clock starts now
    g_welcome_time = 0;
    g_states_sent = g_packets_received = 0;
    g_next_acc_send = 0;
    clear_remotes("connect");
    if (literal) {
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &g_server_addr.sin_addr, ip, sizeof ip);
        g_log("[net] connecting to %s:%u as '%s' (nonce %08x)", ip, ntohs(g_server_addr.sin_port), name, nonce);
        send_join(now);
    } else {
        g_log("[net] resolving %s ... (then join as '%s', nonce %08x)", host, name, nonce);
        g_srv.said.clear();
        find_server(now);
    }
    return true;
}

// Resolution finished? Then start joining. Failure: retry every 10 s (DNS hiccups, no network yet).
static void resolve_poll(double now) {
    if (g_srv.lookup.running()) {
        if (g_srv.lookup.poll(&g_srv.found)) resolve_target(now);
        return;
    }
    if (!g_resolving) {
        if (g_resolve_retry && now >= g_resolve_retry) {
            g_resolve_retry = 0;
            find_server(now);
        }
        return;
    }
    if (WaitForSingleObject(g_resolve_overlapped.hEvent, 0) != WAIT_OBJECT_0) return;
    g_resolving = false;
    int result = GetAddrInfoExOverlappedResult(&g_resolve_overlapped);
    bool ok = false;
    for (PADDRINFOEXW addr = g_resolve_result; result == NO_ERROR && addr; addr = addr->ai_next)
        if (addr->ai_family == AF_INET && addr->ai_addr) {
            g_server_addr.sin_addr = ((sockaddr_in *)addr->ai_addr)->sin_addr;
            ok = true;
            break;
        }
    if (g_resolve_result) {
        FreeAddrInfoExW(g_resolve_result);
        g_resolve_result = nullptr;
    }
    const char *name = g_srv.at < g_srv.found.count ? g_srv.found.targets[g_srv.at].host : g_session.host;
    if (!ok) {
        snprintf(g_last_error, sizeof g_last_error, "can't resolve '%s' (%d)", name, result);
        if (g_srv.at + 1 < g_srv.found.count) {
            g_log("[net] %s; trying the next one", g_last_error);
            g_srv.at++;
            resolve_target(now);
            return;
        }
        g_log("[net] %s; retrying in 10 s", g_last_error);
        g_resolve_retry = now + 10;
        return;
    }
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &g_server_addr.sin_addr, ip, sizeof ip);
    std::string is = srv::address(g_session.host, g_session.port) + " is ";
    if (g_srv.found.count) is += srv::address(name, ntohs(g_server_addr.sin_port)) + " (SRV), ";
    is += ip;
    if (is != g_srv.said) g_log("[net] %s; connecting", is.c_str());
    g_srv.said = is;
    g_last_receive = now;
    send_join(now);
}

void disconnect(bool send_leave) {
    resolve_cancel();
    g_srv.lookup.cancel();
    g_resolve_retry = 0;
    if (g_socket == INVALID_SOCKET) return;
    if (send_leave && g_my_id) send_msg(otp::LEAVE);
    closesocket(g_socket);
    g_socket = INVALID_SOCKET;
    g_my_id = 0;
    secure_session::restart();
    g_have_world_time = false;
    g_have_weather = g_have_sky = false;
    clear_remotes(send_leave ? "disconnect" : "core reload");
    if (g_wsa_started && g_info_socket == INVALID_SOCKET) {
        WSACleanup();
        g_wsa_started = false;
    }
    g_log("[net] socket closed%s", send_leave ? " (left)" : "");
}

// Kick/ban (docs/04 "Admin"): body = u8 reason [+ u8 len + text].
static void set_removal(uint8_t kind, const uint8_t *body, int body_len, double now) {
    removal notice = {};
    notice.kind = kind;
    notice.seq = g_removal.seq + 1;
    notice.at = now;
    if (body_len >= 2 && body[1] <= otp::MAX_SERVER_TEXT && body_len >= 2 + body[1]) memcpy(notice.reason, body + 2, body[1]);
    g_removal = notice;
    bool ban = kind == otp::RM_BANNED;
    g_log("[net] %s by the server%s%s; you are offline (keep driving in single player)", ban ? "BANNED" : "KICKED",
          notice.reason[0] ? ": " : "", notice.reason);
    snprintf(g_last_error, sizeof g_last_error, "%s%s%.60s", ban ? "banned" : "kicked", notice.reason[0] ? ": " : "",
             notice.reason);
}
bool removed(removal *out) {
    if (!g_removal.seq) return false;
    *out = g_removal;
    return true;
}

bool active() { return g_socket != INVALID_SOCKET; }
uint16_t my_id() { return g_my_id; }
bool roster_ready(double now) { return g_my_id && g_welcome_time && now - g_welcome_time >= 1.0; }

// The server isn't who we know from before, or an old one: stay off until the player says so (`net trust`).
static void stop_untrusted() {
    if (secure_session::problem() == secure_session::OLD_SERVER) {
        snprintf(g_last_error, sizeof g_last_error, "this is an old server");
        g_log("[net] this is an old server, it only has the login from before. A bad host could use that to be you on other old servers. "
              "`net trust` and join again if you know the host");
        disconnect(false);
        g_refuse_reason = REFUSED_UNTRUSTED;
        return;
    }
    bool key = secure_session::problem() == secure_session::OTHER_KEY;
    snprintf(g_last_error, sizeof g_last_error, "%s", key ? "this server has another key than last time" : "this server only offers the old login now");
    g_log("[net] %s; not joining. If the host changed something, `net trust` and join again. If not, it may be somebody else's server",
          g_last_error);
    disconnect(false);
    g_refuse_reason = REFUSED_UNTRUSTED;
}
// A server we can't join, and no answer from the player changes that.
static void stop_with(const char *why) {
    snprintf(g_last_error, sizeof g_last_error, "%s", why);
    g_log("[net] %s; not joining", why);
    disconnect(false);
    g_refuse_reason = 0xff;
}
static void on_password_refused(const uint8_t *body, int body_len) {
    password_question &ask = g_password_question;
    int text_len = body_len >= 2 && body_len >= 2 + body[1] ? body[1] : 0, len = 0;
    for (int i = 0; i < text_len && len < (int)sizeof ask.text - 1; i++)
        if (body[2 + i] >= ' ' && body[2 + i] <= '~') ask.text[len++] = (char)body[2 + i];
    ask.text[len] = 0;
    if (!len) snprintf(ask.text, sizeof ask.text, "This server has a password.");
    snprintf(ask.host, sizeof ask.host, "%s", g_session.host);
    ask.port = g_session.port;
    ask.seq++;
    snprintf(g_last_error, sizeof g_last_error, "%s", ask.text);
    g_log("[net] server refused us: %s Enter it under Servers in F2", ask.text);
    disconnect(false);
    g_refuse_reason = otp::RF_PASSWORD;
}
bool wants_password(password_question *out) {
    if (g_refuse_reason != otp::RF_PASSWORD) return false;
    *out = g_password_question;
    return true;
}
bool trust_server() {
    if (secure_session::problem() == secure_session::NONE) return false;
    secure_session::trust();
    g_refuse_reason = 0;
    g_last_error[0] = 0;
    return true;
}
bool untrusted() { return g_refuse_reason == REFUSED_UNTRUSTED && secure_session::problem() != secure_session::NONE; }
bool old_server() { return untrusted() && secure_session::problem() == secure_session::OLD_SERVER; }
bool join_again(double now) {
    std::string host = g_session.host, name = g_session.name;  // connect() writes over them
    return !host.empty() && connect(host.c_str(), g_session.port, name.c_str(), 0, now);
}
bool secure_with(char id[33]) {
    secure_session::server_id(id);
    return id[0] != 0;
}
// What may reach the switch in poll(): the length, or 0. Once the login is secure that's only what the server sealed.
static int take_packet(uint8_t *packet, int len, double now) {
    otp::header header;
    if (len > otp::MAX_PACKET || !otp::read_header(packet, len, &header)) return 0;
    bool half;
    if (int opened = secure_session::open(packet, len, &half)) return opened;
    if (half) g_last_receive = now;
    if (half || g_my_id) return secure_session::sealed() || half ? 0 : len;  // joined with the old login: as it is
    const uint8_t *body = packet + otp::HEADER_SIZE;
    int auth_len, body_len = len - otp::HEADER_SIZE;
    bool waiting = secure_session::auth(&auth_len) != nullptr;
    switch (header.type) {
    case otp::SECURE_RETRY:
        if (waiting || !g_have_key) return 0;
        secure_session::on_retry(body, body_len);
        send_join(now);
        return 0;
    case otp::SECURE_HELLO: {
        const uint8_t *auth;
        if (g_have_key && secure_session::on_hello(body, body_len, g_secret_key, g_public_key, &auth, &auth_len)) send_auth(auth, auth_len);
        else if (secure_session::problem() == secure_session::OTHER_KEY) stop_untrusted();
        else if (secure_session::password_trouble()) stop_with("can't make the key for this server's password");
        return 0;
    }
    case otp::WELCOME:
        if (waiting) return 0;
        if (secure_session::old_login_ok() || (!g_have_key && !secure_session::known())) return len;  // without a key there's nothing to sign
        // Anybody on the way could have sent this. Go on trying, and only tell the player when nothing better comes
        secure_session::on_old_welcome();
        if (g_join_tries >= (secure_session::known() ? 5 : 3)) stop_untrusted();
        return 0;
    case otp::REFUSE: return waiting ? 0 : len;
    default: return 0;
    }
}

static void on_state(remote_player &remote, const otp::header &header, const uint8_t *body, int body_len, double now) {
    if (body_len < (int)sizeof(otp::state_body)) return;
    if (remote.have_seq && otp::seq_diff(header.seq, remote.last_seq) <= 0) return;  // late or duplicate
    remote.last_seq = header.seq;
    remote.have_seq = true;
    otp::state_body state;
    memcpy(&state, body, sizeof state);
    snapshot &snap = remote.snaps[remote.head];
    double sent_at = state.time_ms / 1000.0;
    if (remote.count) {  // gap since the previous state we got (0.1 s at 10 Hz; 0.2 after one lost packet, ...)
        double gap = sent_at - remote.snaps[(remote.head + SNAPSHOTS - 1) % SNAPSHOTS].time;
        if (gap > 0 && gap < 2) remote.gap += (gap - remote.gap) * (gap > remote.gap ? 0.3 : 0.01);
    }
    if (remote.count && sent_at < remote.snaps[(remote.head + SNAPSHOTS - 1) % SNAPSHOTS].time - 60) {
        remote.count = 0;  // sender clock jumped back (restart)
        remote.have_clock_offset = false;
    }
    snap.time = sent_at;
    pose &received = snap.state;
    received.flags = state.flags;
    memcpy(received.pos, state.pos, sizeof received.pos);
    memcpy(received.q, state.q, sizeof received.q);
    memcpy(received.vel, state.vel, sizeof received.vel);
    received.steer = state.steer;
    received.speed = state.speed;
    received.rpm = state.rpm;
    received.trailer = (state.flags & otp::SF_TRAILER) && body_len >= (int)(sizeof state + sizeof(otp::trailer_pose));
    if (received.trailer) {
        otp::trailer_pose trailer;
        memcpy(&trailer, body + sizeof state, sizeof trailer);
        memcpy(received.trailer_pos, trailer.pos, sizeof received.trailer_pos);
        memcpy(received.trailer_q, trailer.q, sizeof received.trailer_q);
    }
    int extras_at = (int)sizeof state + (received.trailer ? (int)sizeof(otp::trailer_pose) : 0);
    received.extras = (state.flags & otp::SF_EXTRAS) && body_len >= extras_at + (int)sizeof(otp::state_extras);
    if (received.extras) {
        otp::state_extras extras;
        memcpy(&extras, body + extras_at, sizeof extras);
        received.lights = extras.lights;
        received.horns = extras.horns;
    } else {
        received.lights = 0;
        received.horns = 0;
    }
    remote.head = (remote.head + 1) % SNAPSHOTS;
    if (remote.count < SNAPSHOTS) remote.count++;
    double offset = now - sent_at;
    if (!remote.have_clock_offset || offset < remote.clock_offset) {
        remote.clock_offset = offset;
        remote.have_clock_offset = true;
    } else {
        remote.clock_offset += (offset - remote.clock_offset) * 0.02;  // drift up slowly (clock skew, a route change)
    }
    double late = offset - remote.clock_offset;  // how much later than the fastest packet this one came (jitter)
    if (late > remote.jitter) remote.jitter += (late - remote.jitter) * 0.5;
    else remote.jitter += (late - remote.jitter) * 0.01;
    if (remote.states++ == 0)
        g_log("[net] first state from %u '%s': (%.1f, %.1f, %.1f)%s", remote.id, remote.name, received.pos[0], received.pos[1],
              received.pos[2], received.trailer ? " + trailer" : "");
    remote.last_receive = now;
}

static void on_accessories(remote_player &remote, const uint8_t *body, int body_len) {
    if (body_len < (int)sizeof(otp::acc_head)) return;
    otp::acc_head head;
    memcpy(&head, body, sizeof head);
    if (head.kind > 1 || !head.parts || head.part >= head.parts || head.parts > ACC_PARTS) return;
    accessory_set &set = remote.accessories[head.kind];
    if (set.hash != head.hash || set.parts != head.parts) {  // a new set: start over
        free_accessory_set(set);
        set.hash = head.hash;
        set.parts = head.parts;
        set.received_mask = 0;
        set.count = 0;
        set.logged = false;
    }
    if (set.received_mask & (1u << head.part)) return;  // duplicate (the sender repeats the set every 5 s)
    // Validate the entries before keeping them, so the assembled list can be walked without bounds checks.
    int at = sizeof head, entries = 0;
    while (entries < head.count && at < body_len && at + 1 + body[at] <= body_len) {
        at += 1 + body[at];
        entries++;
    }
    if (entries != head.count) {
        static double last_log;  // a hostile peer can send these as fast as it likes
        if (g_now - last_log > 10 || g_now < last_log)
            g_log("[net] player %u: malformed accessory part %u/%u; dropped", remote.id, head.part, head.parts), last_log = g_now;
        return;
    }
    int part_len = at - (int)sizeof head;
    set.part_data[head.part] = (uint8_t *)malloc(part_len ? part_len : 1);
    if (!set.part_data[head.part]) return;
    memcpy(set.part_data[head.part], body + sizeof head, part_len);
    set.part_len[head.part] = part_len;
    set.received_mask |= 1u << head.part;
    set.count += head.count;
    uint32_t all_parts = head.parts >= 32 ? 0xffffffffu : (1u << head.parts) - 1;
    if (set.received_mask != all_parts || set.logged) return;
    set.logged = true;
    // Assemble: each {u8 len, bytes} becomes a NUL-terminated string (same byte count), parts in order.
    int total = 0;
    for (int i = 0; i < set.parts; i++) total += set.part_len[i];
    set.list = (char *)malloc(total + 1);
    if (!set.list) return;
    int written = 0;
    for (int i = 0; i < set.parts; i++)
        for (int entry_at = 0; entry_at < set.part_len[i];) {
            int entry_len = set.part_data[i][entry_at];
            memcpy(set.list + written, set.part_data[i] + entry_at + 1, entry_len);
            written += entry_len;
            set.list[written++] = 0;
            entry_at += 1 + entry_len;
        }
    for (int i = 0; i < ACC_PARTS; i++) {
        free(set.part_data[i]);
        set.part_data[i] = nullptr;
    }
    // Every entry reaches game lookups: drop bad paths, strip malformed fields, or refuse the list (docs/04 "Input validation")
    otv::list_report report;
    int kept = otv::clean_list(set.list, set.count, &report);
    if (kept < 0) {
        g_log("[net] player %u '%s': %s accessories refused (%s; %d of %d entries bad); showing the default", remote.id,
              remote.name, head.kind ? "trailer" : "truck", report.why, report.dropped, set.count);
        free(set.list);
        set.list = nullptr;
        set.count = 0;
        return;
    }
    if (report.dropped || report.stripped)
        g_log("[net] player %u '%s': %s accessories: dropped %d bad entries (first #%d: %s), stripped %d malformed fields",
              remote.id, remote.name, head.kind ? "trailer" : "truck", report.dropped, report.first_bad,
              report.why ? report.why : "-", report.stripped);
    set.count = kept;
    g_log("[net] player %u '%s' %s accessories: %d entries, hash %08x (first '%s')", remote.id, remote.name,
          head.kind ? "trailer" : "truck", set.count, set.hash, set.count ? set.list : "");
}

bool accessories(uint16_t id, int kind, uint32_t *hash, const char **list, int *count) {
    remote_player *remote = find_remote(id);
    if (!remote || kind < 0 || kind > 1 || !remote->accessories[kind].list) return false;
    *hash = remote->accessories[kind].hash;
    *list = remote->accessories[kind].list;
    *count = remote->accessories[kind].count;
    return true;
}

void poll(double now) {
    info_poll(now);
    if (g_socket == INVALID_SOCKET) return;
    g_now = now;
    if (finding()) {  // nothing to receive or send
        resolve_poll(now);
        if (finding()) {
            g_last_receive = now;
            return;
        }
    }
    for (int guard = 0; guard < 256; guard++) {
        uint8_t packet[2048];
        sockaddr_in from;
        int from_len = sizeof from;
        int len = recvfrom(g_socket, (char *)packet, sizeof packet, 0, (sockaddr *)&from, &from_len);
        if (len == SOCKET_ERROR) {
            int error = WSAGetLastError();
            if (error != WSAEWOULDBLOCK && error != WSAECONNRESET && error != WSAEMSGSIZE) g_log("[net] recvfrom error %d", error);
            if (error == WSAECONNRESET || error == WSAEMSGSIZE) continue;
            break;
        }
        if (from.sin_addr.s_addr != g_server_addr.sin_addr.s_addr || from.sin_port != g_server_addr.sin_port)
            continue;  // only the server
        otp::header header;
        len = take_packet(packet, len, now);
        if (g_socket == INVALID_SOCKET) return;
        if (!len || !otp::read_header(packet, len, &header)) continue;
        g_packets_received++;
        g_last_receive = now;
        const uint8_t *body = packet + otp::HEADER_SIZE;
        int body_len = len - otp::HEADER_SIZE;
        switch (header.type) {
        case otp::WELCOME:
            g_join_tries = 0;
            g_last_error[0] = 0;
            if (g_my_id != header.player) {
                g_traffic_shared = g_traffic_handover_pause = false;
                g_server_traffic_mode = g_server_remote_mode = -1;  // until this server's TRAFFIC_OWNER says otherwise
                g_ghost_owned = false;                             // and its GHOST
                g_server_state_hz = 0;
                for (auto &pending : g_prop_requests) pending.request = 0;
                char id[33];
                const char *how = !secure_with(id) ? "old login" : secure_session::encrypted() ? "secure login, encrypted, server key " : "secure login, server key ";
                g_log("[net] joined as player %u (%s%s)", header.player, how, id);
                g_welcome_time = now;
                g_recovery_state = 0;
                g_recovery_tries = 0;
                g_device.state = 0;
                g_device.tries = 0;
                g_ping_sent = g_ping_ms = 0;
                g_pings.clear();
                g_next_acc_send = 0;  // announce accessories right away
            }
            g_my_id = header.player;
            secure_session::password_worked();
            if (body_len >= (int)sizeof(otp::welcome_body)) {
                otp::welcome_body welcome;
                memcpy(&welcome, body, sizeof welcome);
                g_server_features = 0;
                if (body_len >= (int)sizeof welcome + 4) memcpy(&g_server_features, body + sizeof welcome, 4);
                if (welcome.state_hz >= 1 && welcome.state_hz <= otp::MAX_STATE_HZ) g_server_state_hz = welcome.state_hz;
            }
            break;
        case otp::AUTH_CHALLENGE: {
            // Only where the old login is fine, never in a secure session: it could be another server's challenge, and we'd let this one in there
            if (!g_have_key || !g_my_id || !secure_session::old_login_ok()) break;
            if (body_len == otp::AUTH_CHALLENGE_SIZE + otp::AUTH_SALT_SIZE) {  // everybody on the way could guess the password from that proof
                stop_with("this server asks for its password with the old login, which isn't safe");
                return;
            }
            if (body_len != otp::AUTH_CHALLENGE_SIZE) break;
            uint8_t signed_msg[otp::AUTH_MESSAGE_SIZE];
            otp::auth_message(body, signed_msg);
            otp::auth_proof_body proof;
            memcpy(proof.key, g_public_key, sizeof proof.key);
            crypto_eddsa_sign(proof.sig, g_secret_key, signed_msg, sizeof signed_msg);
            send_msg(otp::AUTH_PROOF, &proof, sizeof proof);
            break;
        }
        case otp::PLAYER_ROLE: {
            if (body_len < (int)sizeof(otp::role_body)) break;
            otp::role_body role_msg;
            memcpy(&role_msg, body, sizeof role_msg);
            int role_len = role_msg.role_len < body_len - (int)sizeof role_msg ? role_msg.role_len : body_len - (int)sizeof role_msg;
            if (role_len > otp::MAX_ROLE) role_len = otp::MAX_ROLE;
            char role[otp::MAX_ROLE + 1] = {};
            memcpy(role, body + sizeof role_msg, role_len);
            if (header.player == g_my_id) {
                if (strcmp(g_my_role, role)) g_log("[net] our role: %s", role[0] ? role : "member");
                memcpy(g_my_role, role, sizeof role);
                g_my_role_rgb = role_msg.role_rgb;
                g_my_name_rgb = role_msg.name_rgb;
            } else if (remote_player *remote = find_remote(header.player)) {
                if (strcmp(remote->role, role))
                    g_log("[net] player %u '%s' role: %s", remote->id, remote->name, role[0] ? role : "member");
                memcpy(remote->role, role, sizeof role);
                remote->role_rgb = role_msg.role_rgb;
                remote->name_rgb = role_msg.name_rgb;
            }
            break;
        }
        case otp::REFUSE: {
            static const char *reason_names[] = {"?", "protocol version", "server full", "bad name", "banned",
                                                 "kicked (rejoin later)", "server is for the other game"};
            constexpr int reason_count = (int)(sizeof reason_names / sizeof reason_names[0]);
            uint8_t reason = body_len > 0 ? body[0] : 0;
            if (reason == otp::RF_PASSWORD) {
                on_password_refused(body, body_len);
                return;
            }
            g_log("[net] server refused us: %s; disconnecting", reason < reason_count ? reason_names[reason] : "?");
            snprintf(g_last_error, sizeof g_last_error, "refused: %s", reason < reason_count ? reason_names[reason] : "?");
            if (reason == otp::RF_BANNED || reason == otp::RF_KICKED)
                set_removal(reason == otp::RF_BANNED ? otp::RM_BANNED : otp::RM_KICKED, body, body_len, now);
            disconnect(false);
            g_refuse_reason = reason ? reason : 0xff;
            return;
        }
        case otp::PLAYER_ADD: {
            if (header.player == g_my_id || body_len < 1) break;
            remote_player *remote = find_remote(header.player);
            if (!remote) {
                for (auto &slot : g_remotes)
                    if (!slot.used) {
                        remote = &slot;
                        break;
                    }
                if (!remote) {
                    g_log("[net] roster full; ignoring player %u", header.player);
                    break;
                }
                memset(remote, 0, sizeof *remote);
                remote->used = true;
                remote->id = header.player;
                remote->name_rgb = otp::NAME_RGB_DEFAULT;
                int name_len = body[0] < body_len - 1 ? body[0] : body_len - 1;
                if (name_len > otp::MAX_NAME) name_len = otp::MAX_NAME;
                memcpy(remote->name, body + 1, name_len);
                for (int i = 0; i < name_len; i++)
                    if ((uint8_t)remote->name[i] < 0x20 || remote->name[i] == 0x7f) remote->name[i] = '?';
                remote->last_receive = now;
                g_log("[net] player %u '%s' is here", remote->id, remote->name);
            }
            break;
        }
        case otp::PLAYER_REMOVE: {
            static const char *reason_names[] = {"left", "timeout", "replaced", "server shutdown", "kicked", "banned"};
            uint8_t reason = body_len > 0 ? body[0] : 0;
            if (g_my_id && header.player == g_my_id && (reason == otp::RM_KICKED || reason == otp::RM_BANNED)) {
                set_removal(reason, body, body_len, now);  // removed by the admin: stay off
                disconnect(false);  // no LEAVE: the server already dropped us
                return;
            }
            if (header.player == g_my_id) {
                g_log("[net] server dropped us (%s); rejoining", reason < 6 ? reason_names[reason] : "?");
                join_from_start();
                clear_remotes("we were dropped");
                break;
            }
            if (remote_player *remote = find_remote(header.player)) {
                g_log("[net] player %u '%s' removed (%s)", remote->id, remote->name, reason < 6 ? reason_names[reason] : "?");
                remote_free(*remote);
                remote->used = false;
            }
            break;
        }
        case otp::STATE:
            if (remote_player *remote = find_remote(header.player)) on_state(*remote, header, body, body_len, now);
            break;
        case otp::ACCESSORIES:
            if (remote_player *remote = find_remote(header.player)) on_accessories(*remote, body, body_len);
            break;
        case otp::WORLD_TIME:
            if (body_len >= (int)sizeof(otp::world_time_body)) {
                otp::world_time_body world_time;
                memcpy(&world_time, body, sizeof world_time);
                if (world_time.day_secs >= 0 && world_time.day_secs < otp::DAY_SECS && world_time.rate > 0 &&
                    world_time.rate <= 1000) {
                    if (!g_have_world_time)
                        g_log("[net] server time of day %02d:%02d (rate %.2f)", (int)(world_time.day_secs / 3600),
                              (int)(world_time.day_secs / 60) % 60, world_time.rate);
                    g_world_time = world_time;
                    g_world_time_received = now;
                    g_have_world_time = true;
                }
            }
            break;
        case otp::PROP_SET: on_prop_set(header.player, body, body_len); break;
        case otp::PROP_REMOVE:
            if (g_prop_handlers.remove && body_len >= (int)sizeof(otp::prop_remove_body)) {
                uint32_t id;
                memcpy(&id, body, 4);
                g_prop_handlers.remove(id);
            }
            break;
        case otp::PROP_LIST: on_prop_list(body, body_len); break;
        case otp::PROP_ACK: on_prop_ack(body, body_len); break;
        case otp::SERVER_TEXT:
            if (body_len >= 1 && body[0] <= otp::MAX_SERVER_TEXT && body_len >= 1 + body[0]) {
                char text[otp::MAX_SERVER_TEXT + 1];
                memcpy(text, body + 1, body[0]);
                text[body[0]] = 0;
                g_log("[server] %s", text);
                if (g_chat_handler) g_chat_handler(header.type, header.player, body, body_len);
            }
            break;
        case otp::CHAT_MSG:
        case otp::CHAT_ACK:
        case otp::COMMANDS:
            if (g_my_id && g_chat_handler) g_chat_handler(header.type, header.player, body, body_len);
            break;
        case otp::JOB_POST: on_job_post(body, body_len); break;
        case otp::JOB_LIST: {
            uint16_t count;
            uint32_t ids[otp::MAX_JOB_LIST];
            if (body_len < 2 || !g_job_handlers.list) break;
            memcpy(&count, body, 2);
            if (count > otp::MAX_JOB_LIST || body_len < 2 + 4 * count) break;
            memcpy(ids, body + 2, 4 * (size_t)count);
            g_job_handlers.list(ids, count);
            break;
        }
        case otp::JOB_REMOVE:
            if (body_len >= 4 && g_job_handlers.remove) {
                uint32_t id;
                memcpy(&id, body, 4);
                g_job_handlers.remove(id);
            }
            break;
        case otp::JOB_REPORT_ACK:
        case otp::GPS_SET:
            if (g_my_id && g_job_event_handler) g_job_event_handler(header.type, body, body_len);
            break;
        case otp::TRAFFIC_CREATE: on_traffic_create(header.player, body, body_len); break;
        case otp::TRAFFIC_STATE: on_traffic_state(header.player, body, body_len); break;
        case otp::TRAFFIC_REMOVE: on_traffic_remove(header.player, body, body_len); break;
        case otp::TRAFFIC_LANE:
        case otp::TRAFFIC_HANDOVER:
        case otp::TRAFFIC_TRAILERS:
            if (g_my_id && g_traffic_raw) g_traffic_raw(header.type, header.player, body, body_len);
            break;
        case otp::TRAFFIC_OWNER:
            if (body_len >= 2) {
                uint16_t owner;
                memcpy(&owner, body, 2);
                if (owner != g_traffic_owner) {
                    if (owner) g_log("[net] traffic owner: player %u%s", owner, owner == g_my_id ? " (us)" : "");
                    else g_log("[net] traffic owner: none");
                }
                g_traffic_owner = owner;
                g_server_traffic_mode = body_len >= 3 ? body[2] : -1;
                g_server_remote_mode = body_len >= 4 ? body[3] : -1;
                g_traffic_shared = body_len >= 7 && (body[6] & otp::TF_SHARED);
                g_traffic_handover_pause = body_len >= 7 && (body[6] & otp::TF_HANDOVER_PAUSE);
                // TC_SHARED: we keep a clock per owner (traffic_recv.cpp), send us everyone's cars; TC_HANDOVER: set_traffic_caps
                send_msg(otp::TRAFFIC_OWNER, &g_traffic_caps, 1);
                send_msg(otp::MAP_SHARE, &g_map_share, 1);
                if (body_len >= 6) {
                    uint16_t hz;
                    memcpy(&hz, body + 4, 2);
                    if (hz >= 1 && hz <= otp::MAX_STATE_HZ && hz != g_server_state_hz) {
                        if (g_server_state_hz) g_log("[net] the server asks for STATE at %u Hz (was %d)", hz, g_server_state_hz);
                        g_server_state_hz = hz;
                    }
                }
            }
            break;
        case otp::GHOST: on_ghost(body, body_len); break;
        case otp::MAP_STYLE_MORE:
            if (g_my_id && g_map_style_handler) g_map_style_handler(body, body_len, true);
            break;
        case otp::MAP_STYLE:
            if (g_map_style_handler) g_map_style_handler(body, body_len, false);
            break;
        case otp::RULES:
            if (g_my_id && g_rules_handler) g_rules_handler(body, body_len);
            break;
        case otp::ZONES:
            if (g_my_id && g_zones_handler) g_zones_handler(body, body_len);
            break;
        case otp::ZONE_LABEL:
            if (g_my_id && g_zone_label_handler) g_zone_label_handler(body, body_len);
            break;
        case otp::RAYCAST: on_raycast(body, body_len); break;
        case otp::RAY_ANSWER: on_ray_answer(body, body_len); break;
        case otp::MENU_MSG:
        case otp::MENU_ACK:
        case otp::MENU_HELLO:
            if (g_my_id && g_menu_handler) g_menu_handler(header.type, body, body_len);
            break;
        case otp::PLUGIN_MANIFEST:
        case otp::PLUGIN_CHUNK:
        case otp::PLUGIN_MSG:
        case otp::PLUGIN_ACK:
            if (g_my_id && g_plugin_handler) g_plugin_handler(header.type, body, body_len);
            break;
        case otp::WEATHER:
            if (body_len >= (int)sizeof(otp::weather_body)) {
                otp::weather_body weather;
                memcpy(&weather, body, sizeof weather);
                if (weather.bad <= 1) {
                    if (!g_have_weather || weather.seq != g_weather.seq)
                        g_log("[net] server weather: %s (next roll in %.0f s)", weather.bad ? "bad" : "normal", weather.remaining);
                    g_weather = weather;
                    g_have_weather = true;
                    if (body_len >= (int)(sizeof weather + sizeof g_sky)) {  // older servers send no sky
                        memcpy(&g_sky, body + sizeof weather, sizeof g_sky);
                        g_have_sky = true;
                    }
                }
            }
            break;
        case otp::PONG: on_pong(body, body_len); break;
        case otp::PINGS: on_pings(body, body_len); break;
        case otp::DEVICE_STATE:
            if (g_my_id && body_len >= 1) on_device_state(body[0]);
            break;
        case otp::RECOVERY_STATE:
            if (g_my_id && body_len >= 1) on_recovery_state(body[0]);
            break;
        case otp::CLIENT_UPDATE:
            if (g_my_id && g_update_handler) {  // only from the server we joined
                char build[otp::MAX_BUILD_ID + 1] = {};
                int build_len = body_len < otp::MAX_BUILD_ID ? body_len : otp::MAX_BUILD_ID;
                for (int i = 0; i < build_len; i++) build[i] = body[i] >= 0x20 && body[i] != 0x7f ? (char)body[i] : '?';
                g_update_handler(build);
            }
            break;
        default: break;  // KEEPALIVE: only refreshes g_last_receive
        }
    }
    if (!g_my_id) {
        const uint8_t *auth;
        int auth_len;
        if (secure_session::password_ready(g_secret_key, g_public_key, &auth, &auth_len)) {
            send_auth(auth, auth_len);
            g_last_join_sent = now;
        } else if (secure_session::password_trouble()) {
            stop_with("not enough memory for the key of this server's password");
            return;
        }
        if (now - g_last_join_sent >= join_interval()) send_join(now);
    } else {
        prop_requests_poll(now);
        recovery_poll(now);
        device_poll(now);
        ping_poll(now);
        accessories_poll(now);
        if (now - g_last_send >= 1.0) send_msg(otp::KEEPALIVE);  // nothing else sent for a second
    }
    // A remote whose states stopped (its PLAYER_REMOVE got lost): drop it. If it's still there, the server's 5 s roster
    // re-announce (PLAYER_ADD) brings it back. Only remotes that sent states expire, so a stateless observer doesn't cycle.
    for (auto &remote : g_remotes)
        if (remote.used && remote.states && now - remote.last_receive > REMOTE_EXPIRE) {
            g_log("[net] player %u '%s' dropped (no state for %.0f s)", remote.id, remote.name, now - remote.last_receive);
            remote_free(remote);
            remote.used = false;
        }
    if (now - g_last_receive > otp::TIMEOUT_MS / 1000.0) {
        bool next = false;
        if (g_my_id) {
            g_log("[net] server silent for %.0f s; rejoining", now - g_last_receive);
            g_join_tries = 0;
        } else if (g_join_tries) {
            snprintf(g_last_error, sizeof g_last_error, "no answer from the server");
            next = !g_session.port && srv::wanted(g_session.host);
        }
        join_from_start();
        clear_remotes("server timeout");
        g_last_receive = now;  // next report in another 5 s
        if (next && g_srv.at + 1 < g_srv.found.count) {  // the next one in the record, a backup for example
            g_srv.at++;
            resolve_target(now);
        } else if (next) {  // look again, maybe the host moved it
            find_server(now);
        }
    }
}

void send_state(double now, const pose &local) {
    if (g_socket == INVALID_SOCKET || !g_my_id) return;
    g_now = now;
    uint8_t packet[otp::MAX_PACKET];
    int len = otp::write_header(packet, otp::STATE, ++g_send_seq, g_my_id);
    otp::state_body state;
    state.time_ms = (uint32_t)(int64_t)(now * 1000.0);
    state.flags = local.flags | (local.trailer ? otp::SF_TRAILER : 0) | (local.extras ? otp::SF_EXTRAS : 0) |
                  (local.drive ? otp::SF_DRIVE : 0);
    memcpy(state.pos, local.pos, sizeof state.pos);
    memcpy(state.q, local.q, sizeof state.q);
    memcpy(state.vel, local.vel, sizeof state.vel);
    state.steer = local.steer;
    state.speed = local.speed;
    state.rpm = local.rpm;
    state.acc_hash = g_local_acc_hash[0] ^ (g_local_acc_hash[1] * 31u);
    memcpy(packet + len, &state, sizeof state);
    len += sizeof state;
    if (local.trailer) {
        otp::trailer_pose trailer;
        memcpy(trailer.pos, local.trailer_pos, sizeof trailer.pos);
        memcpy(trailer.q, local.trailer_q, sizeof trailer.q);
        memcpy(packet + len, &trailer, sizeof trailer);
        len += sizeof trailer;
    }
    if (local.extras) {
        otp::state_extras extras = {local.lights, local.horns};
        memcpy(packet + len, &extras, sizeof extras);
        len += sizeof extras;
    }
    if (local.drive) {
        memcpy(packet + len, &local.drive_data, sizeof local.drive_data);
        len += sizeof local.drive_data;
    }
    send_packet(packet, len);
    g_states_sent++;
}

void set_accessories(int kind, const char *const *paths, int count) {
    if (kind < 0 || kind > 1) return;
    if (count > MAX_ACC) count = MAX_ACC;
    // Same rules the server and every receiver apply (otvalid.h): a bad path (a mod's odd name) isn't sent, a malformed field
    // is left off. Otherwise the server would refuse the whole part.
    static char clean[MAX_ACC][224];
    int kept = 0, dropped = 0, stripped = 0;
    for (int i = 0; i < count; i++) {
        int fields;
        const char *why = otv::clean_entry(paths[i], strlen(paths[i]), clean[kept], sizeof clean[kept], &fields);
        if (why) {
            if (!dropped++) g_log("[net] local %s accessory '%.100s' not sent: %s", kind ? "trailer" : "truck", paths[i], why);
            continue;
        }
        stripped += fields;
        kept++;
    }
    count = kept;
    uint32_t hash = otp::FNV1A_BASIS;  // over every path including its terminating zero
    for (int i = 0; i < count; i++) hash = otp::fnv1a(clean[i], strlen(clean[i]) + 1, hash);
    if (g_local_acc_known[kind] && hash == g_local_acc_hash[kind] && count == g_local_acc_count[kind]) return;
    if (dropped || stripped) g_log("[net] local %s accessories: %d entries not sent, %d fields left off", kind ? "trailer" : "truck", dropped, stripped);
    for (int i = 0; i < count; i++) memcpy(g_local_acc_paths[kind][i], clean[i], sizeof clean[i]);
    g_local_acc_count[kind] = count;
    g_local_acc_hash[kind] = hash;
    g_local_acc_known[kind] = true;
    g_log("[net] local %s accessories: %d paths, hash %08x", kind ? "trailer" : "truck", count, hash);
    g_next_acc_send = 0;  // send on the next poll
}

void status(double now) {
    if (g_socket == INVALID_SOCKET) {
        g_log("[net] status: not connected");
        return;
    }
    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &g_server_addr.sin_addr, ip, sizeof ip);
    g_log("[net] status: server %s:%u name '%s' id %u (%s), last packet %.1f s ago, %llu states sent, %llu packets in", ip,
          ntohs(g_server_addr.sin_port), g_session.name, g_my_id, g_my_id ? "joined" : "joining", now - g_last_receive,
          (unsigned long long)g_states_sent, (unsigned long long)g_packets_received);
    for (auto &remote : g_remotes)
        if (remote.used)
            g_log("[net]   player %u '%s': %llu states, last %.1f s ago, clock offset %.3f s, gap %.0f ms, jitter %.0f ms, "
                  "sync delay %.0f ms, accessories truck %d / trailer %d",
                  remote.id, remote.name, (unsigned long long)remote.states, now - remote.last_receive, remote.clock_offset,
                  remote.gap * 1000, remote.jitter * 1000, remote.delay * 1000, remote.accessories[0].count,
                  remote.accessories[1].count);
}

int remotes(uint16_t *ids, int max) {
    int count = 0;
    for (auto &remote : g_remotes)
        if (remote.used && count < max) ids[count++] = remote.id;
    return count;
}
bool has_remote(uint16_t id) { return find_remote(id) != nullptr; }
const char *remote_name(uint16_t id) {
    remote_player *remote = find_remote(id);
    return remote ? remote->name : "?";
}
bool remote_role(uint16_t id, const char **role, uint32_t *role_rgb, uint32_t *name_rgb) {
    remote_player *remote = find_remote(id);
    if (!remote) return false;
    *role = remote->role;
    *role_rgb = remote->role_rgb;
    *name_rgb = remote->name_rgb;
    return true;
}
const char *my_role() { return g_my_role; }

// ---- sync mode 2 (docs/04 "Sync quality") ----
static int g_sync_mode = 2;  // 2 since 2026-10-16 (two PCs, one over a VPN); 1 stays as the fallback (`sync = 1`)
static sync_counters g_sync_counters;
void set_sync_mode(int mode) { g_sync_mode = mode == 2 ? 2 : 1; }
int sync_mode() { return g_sync_mode; }
void get_sync_counters(sync_counters *out) { *out = g_sync_counters; }

// SYNC_INTERVAL: the shortest send interval the delay assumes (a 60 Hz sender, server `--hz`); above it the measured gap is used
constexpr double SYNC_MIN_DELAY = 0.06, SYNC_MAX_DELAY = 0.6, SYNC_MARGIN = 0.03, SYNC_INTERVAL = 1.0 / 60;
constexpr double SYNC_ERR_TAU = 0.2;     // s: a correction fades to 37 % in this time
constexpr double SYNC_SNAP_DIST = 15.0;  // m: bigger jumps teleport (respawn, ferry)

// Angular velocity (rad/s, world axes) that turns q_from into q_to in dt.
static void angular_velocity(const float *q_from, const float *q_to, double dt, float *omega) {
    float inverse[4] = {q_from[0], -q_from[1], -q_from[2], -q_from[3]}, delta[4];
    quat_mul(q_to, inverse, delta);
    if (delta[0] < 0)
        for (int i = 0; i < 4; i++) delta[i] = -delta[i];
    float sin_half = sqrtf(delta[1] * delta[1] + delta[2] * delta[2] + delta[3] * delta[3]);
    float angle = 2 * atan2f(sin_half, delta[0]);
    for (int i = 0; i < 3; i++) omega[i] = sin_half > 1e-6f && dt > 1e-4 ? (float)(delta[i + 1] / sin_half * angle / dt) : 0.f;
}
// Rotate v by angle |omega|*t about omega (Rodrigues).
static void rotate_vector(const float *omega, double t, const float *v, float *out) {
    float rate = sqrtf(omega[0] * omega[0] + omega[1] * omega[1] + omega[2] * omega[2]);
    if (rate < 1e-6f) {
        memcpy(out, v, 12);
        return;
    }
    float axis[3] = {omega[0] / rate, omega[1] / rate, omega[2] / rate}, angle = (float)(rate * t), cos_a = cosf(angle),
          sin_a = sinf(angle);
    float axis_dot_v = axis[0] * v[0] + axis[1] * v[1] + axis[2] * v[2];
    float axis_cross_v[3] = {axis[1] * v[2] - axis[2] * v[1], axis[2] * v[0] - axis[0] * v[2], axis[0] * v[1] - axis[1] * v[0]};
    for (int i = 0; i < 3; i++) out[i] = v[i] * cos_a + axis_cross_v[i] * sin_a + axis[i] * axis_dot_v * (1 - cos_a);
}
// Raw mode-2 target at render time render_t (sender clock): Hermite between snapshots, turn-aware extrapolation past the
// newest. *mode: 0 interpolated, 1 extrapolated, 2 held (past MAX_EXTRAP), 3 older than everything buffered.
static void sample2_target(remote_player *remote, double render_t, pose *out, int *mode) {
    const snapshot *newest = &remote->snaps[(remote->head + SNAPSHOTS - 1) % SNAPSHOTS];
    if (render_t >= newest->time) {
        *out = newest->state;
        double dt = render_t - newest->time;
        *mode = dt > MAX_EXTRAP ? 2 : 1;
        if (dt > MAX_EXTRAP) dt = MAX_EXTRAP;
        float omega[3] = {0, 0, 0};
        if (remote->count >= 2) {
            const snapshot *prev = &remote->snaps[(remote->head + SNAPSHOTS - 2) % SNAPSHOTS];
            angular_velocity(prev->state.q, newest->state.q, newest->time - prev->time, omega);
        }
        // position: integrate the velocity turning at omega (8 steps), heading turns with it
        double pos[3] = {newest->state.pos[0], newest->state.pos[1], newest->state.pos[2]};
        const int STEPS = 8;
        for (int step = 0; step < STEPS; step++) {
            float vel[3];
            rotate_vector(omega, dt * (step + 0.5) / STEPS, newest->state.vel, vel);
            for (int i = 0; i < 3; i++) pos[i] += vel[i] * dt / STEPS;
        }
        for (int i = 0; i < 3; i++) {
            if (out->trailer) out->trailer_pos[i] += pos[i] - out->pos[i];
            out->pos[i] = pos[i];
        }
        rotate_vector(omega, dt, newest->state.vel, out->vel);
        quat_step(newest->state.q, omega, dt, out->q);
        return;
    }
    *mode = 0;
    for (int k = 1; k < remote->count; k++) {
        const snapshot &b = remote->snaps[(remote->head + SNAPSHOTS - k) % SNAPSHOTS];
        const snapshot &a = remote->snaps[(remote->head + SNAPSHOTS - k - 1) % SNAPSHOTS];
        if (a.time <= render_t) {
            double span = b.time - a.time, t = span > 0 ? (render_t - a.time) / span : 1;
            *out = b.state;
            // cubic Hermite with the sent velocities; plain lerp when the step is long (a gap) or the velocities disagree badly
            double t2 = t * t, t3 = t2 * t;
            double h00 = 2 * t3 - 3 * t2 + 1, h10 = t3 - 2 * t2 + t, h01 = -2 * t3 + 3 * t2, h11 = t3 - t2;
            bool use_hermite = span > 0 && span < 0.5;
            for (int i = 0; i < 3; i++) {
                double linear = a.state.pos[i] + (b.state.pos[i] - a.state.pos[i]) * t;
                double hermite = h00 * a.state.pos[i] + h10 * span * a.state.vel[i] + h01 * b.state.pos[i] + h11 * span * b.state.vel[i];
                out->pos[i] = use_hermite && fabs(hermite - linear) < 2.0 ? hermite : linear;
                out->vel[i] = (float)(a.state.vel[i] + (b.state.vel[i] - a.state.vel[i]) * t);
            }
            nlerp(a.state.q, b.state.q, t, out->q);
            out->steer = (float)(a.state.steer + (b.state.steer - a.state.steer) * t);
            out->speed = (float)(a.state.speed + (b.state.speed - a.state.speed) * t);
            if (a.state.trailer && b.state.trailer) {
                for (int i = 0; i < 3; i++)
                    out->trailer_pos[i] = a.state.trailer_pos[i] + (b.state.trailer_pos[i] - a.state.trailer_pos[i]) * t;
                nlerp(a.state.trailer_q, b.state.trailer_q, t, out->trailer_q);
            }
            return;
        }
    }
    *out = remote->snaps[(remote->head + SNAPSHOTS - remote->count) % SNAPSHOTS].state;  // older than everything buffered
    *mode = 3;
}

static bool sample2(remote_player *remote, double now, pose *out) {
    // delay target: the gap between states we've been seeing (one send interval, more with loss) + the jitter + a margin;
    // eased so playback speed changes <= 5 %
    double target = (remote->gap > SYNC_INTERVAL ? remote->gap : SYNC_INTERVAL) + remote->jitter * 1.5 + SYNC_MARGIN;
    if (target < SYNC_MIN_DELAY) target = SYNC_MIN_DELAY;
    if (target > SYNC_MAX_DELAY) target = SYNC_MAX_DELAY;
    double dt = remote->last_sample_time > 0 ? now - remote->last_sample_time : 0;
    bool advance = dt > 0;  // several callers per frame: only the first call at a new `now` moves the smoothing state
    if (!remote->delay) {
        remote->delay = target;
    } else if (advance) {
        double step = (dt < 0.25 ? dt : 0.25) * 0.05;
        if (target > remote->delay) remote->delay = target - remote->delay < step ? target : remote->delay + step;
        else remote->delay = remote->delay - target < step ? target : remote->delay - step;
    }
    int mode;
    sample2_target(remote, now - remote->clock_offset - remote->delay, out, &mode);
    if (advance) {
        g_sync_counters.frames++;
        if (mode == 1) g_sync_counters.extrapolated++;
        else if (mode == 2) g_sync_counters.held++;
        g_sync_counters.delay_sum += remote->delay;
        // a jump in the target (new data corrected an extrapolation, a lost packet): carry the old visual position over and
        // blend it out, unless it's a teleport
        double predicted[3], jump_sq = 0;
        for (int i = 0; i < 3; i++) {
            predicted[i] = remote->target_pos[i] + remote->target_vel[i] * (dt < 0.25 ? dt : 0.25);
            double d = predicted[i] - out->pos[i];
            jump_sq += d * d;
        }
        double fade = exp(-dt / SYNC_ERR_TAU);
        for (int i = 0; i < 3; i++) remote->smoothing_error[i] *= fade;
        if (remote->last_sample_time > 0 && jump_sq > 0.05 * 0.05) {
            if (jump_sq > SYNC_SNAP_DIST * SYNC_SNAP_DIST) {
                remote->smoothing_error[0] = remote->smoothing_error[1] = remote->smoothing_error[2] = 0;
                g_sync_counters.teleports++;
            } else {
                for (int i = 0; i < 3; i++) remote->smoothing_error[i] += predicted[i] - out->pos[i];
            }
        }
        for (int i = 0; i < 3; i++) {
            remote->target_pos[i] = out->pos[i];
            remote->target_vel[i] = out->vel[i];
        }
        remote->last_sample_time = now;
    } else if (remote->last_sample_time == 0) {
        for (int i = 0; i < 3; i++) {
            remote->target_pos[i] = out->pos[i];
            remote->target_vel[i] = out->vel[i];
        }
        remote->last_sample_time = now;
    }
    for (int i = 0; i < 3; i++) {
        out->pos[i] += remote->smoothing_error[i];
        if (out->trailer) out->trailer_pos[i] += remote->smoothing_error[i];
    }
    return true;
}

bool sample(uint16_t id, double now, pose *out) {
    remote_player *remote = find_remote(id);
    if (!remote || !remote->count) return false;
    if (g_sync_mode == 2) return sample2(remote, now, out);
    double render_t = now - remote->clock_offset - INTERP_DELAY;  // render time on the sender's clock
    const snapshot *newest = &remote->snaps[(remote->head + SNAPSHOTS - 1) % SNAPSHOTS];
    if (now > remote->last_sample_time) {  // first call for this remote at this `now`: count the frame
        remote->last_sample_time = now;
        g_sync_counters.frames++;
        g_sync_counters.delay_sum += INTERP_DELAY;
        if (render_t >= newest->time)
            (render_t - newest->time > MAX_EXTRAP ? g_sync_counters.held : g_sync_counters.extrapolated)++;
    }
    if (render_t >= newest->time) {  // past the newest: dead-reckon a little, then hold
        *out = newest->state;
        double dt = render_t - newest->time;
        if (dt > MAX_EXTRAP) dt = MAX_EXTRAP;
        for (int i = 0; i < 3; i++) out->pos[i] += out->vel[i] * dt;
        if (out->trailer)
            for (int i = 0; i < 3; i++) out->trailer_pos[i] += out->vel[i] * dt;
        return true;
    }
    for (int k = 1; k < remote->count; k++) {  // newest -> oldest: find a <= render_t < b
        const snapshot &b = remote->snaps[(remote->head + SNAPSHOTS - k) % SNAPSHOTS];
        const snapshot &a = remote->snaps[(remote->head + SNAPSHOTS - k - 1) % SNAPSHOTS];
        if (a.time <= render_t) {
            double t = b.time > a.time ? (render_t - a.time) / (b.time - a.time) : 1;
            *out = b.state;
            for (int i = 0; i < 3; i++) {
                out->pos[i] = a.state.pos[i] + (b.state.pos[i] - a.state.pos[i]) * t;
                out->vel[i] = (float)(a.state.vel[i] + (b.state.vel[i] - a.state.vel[i]) * t);
            }
            nlerp(a.state.q, b.state.q, t, out->q);
            out->steer = (float)(a.state.steer + (b.state.steer - a.state.steer) * t);
            out->speed = (float)(a.state.speed + (b.state.speed - a.state.speed) * t);
            if (a.state.trailer && b.state.trailer) {
                for (int i = 0; i < 3; i++)
                    out->trailer_pos[i] = a.state.trailer_pos[i] + (b.state.trailer_pos[i] - a.state.trailer_pos[i]) * t;
                nlerp(a.state.trailer_q, b.state.trailer_q, t, out->trailer_q);
            }
            return true;
        }
    }
    *out = remote->snaps[(remote->head + SNAPSHOTS - remote->count) % SNAPSHOTS].state;  // older than everything buffered
    return true;
}

const char *status_text() {
    static char text[200];
    if (g_socket == INVALID_SOCKET)
        snprintf(text, sizeof text, "offline%s%s", g_last_error[0] ? ": " : "", g_last_error);
    else if (g_resolving || g_srv.lookup.running())
        snprintf(text, sizeof text, "resolving %s", g_session.host);
    else if (g_resolve_retry)
        snprintf(text, sizeof text, "waiting to resolve %s (%s)", g_session.host, g_last_error);
    else if (!g_my_id)
        snprintf(text, sizeof text, "joining %s (try %d)%s%s", srv::address(g_session.host, g_session.port).c_str(), g_join_tries,
                 g_last_error[0] ? ": " : "", g_last_error);
    else
        snprintf(text, sizeof text, "joined %s as player %u", srv::address(g_session.host, g_session.port).c_str(), g_my_id);
    return text;
}
uint8_t refused() { return g_refuse_reason; }

// ---- server info query (INFO_REQ / INFO): its own socket, independent of the session ----
static uint32_t g_info_token;
static double g_info_deadline;
static char g_info_host[80];
void query_info(const char *host, uint16_t port, double now) {
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    bool ok = resolve_literal(host, &to.sin_addr);
    if (!ok && !_stricmp(host, g_session.host) && g_server_addr.sin_addr.s_addr) {  // the resolved server
        to.sin_addr = g_server_addr.sin_addr;
        ok = true;
    }
    if (!ok) {
        g_log("[net] info: '%s' needs to be an IPv4 address (or the connected server's name)", host);
        return;
    }
    if (!g_wsa_started) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa)) return;
        g_wsa_started = true;
    }
    if (g_info_socket == INVALID_SOCKET) {
        g_info_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (g_info_socket == INVALID_SOCKET) return;
        u_long non_blocking = 1;
        ioctlsocket(g_info_socket, FIONBIO, &non_blocking);
        BOOL off = FALSE;
        DWORD returned = 0;
        WSAIoctl(g_info_socket, _WSAIOW(IOC_VENDOR, 12), &off, sizeof off, NULL, 0, &returned, NULL, NULL);
    }
    g_info_token = (uint32_t)GetTickCount() | 1;
    uint8_t packet[otp::HEADER_SIZE + otp::INFO_REQ_SIZE] = {};
    otp::write_header(packet, otp::INFO_REQ, 0, 0);
    otp::info_req_body request = {g_info_token};
    memcpy(packet + otp::HEADER_SIZE, &request, sizeof request);
    sendto(g_info_socket, (const char *)packet, sizeof packet, 0, (const sockaddr *)&to, sizeof to);
    snprintf(g_info_host, sizeof g_info_host, "%s:%u", host, port);
    g_info_deadline = now + 2;
    g_log("[net] info: asking %s", g_info_host);
}
static void info_poll(double now) {
    if (g_info_socket == INVALID_SOCKET) return;
    uint8_t packet[512];
    int len;
    while ((len = recv(g_info_socket, (char *)packet, sizeof packet, 0)) > 0) {
        otp::header header;
        if (!otp::read_header(packet, len, &header) || header.type != otp::INFO ||
            len < otp::HEADER_SIZE + (int)sizeof(otp::info_body))
            continue;
        otp::info_body info;
        memcpy(&info, packet + otp::HEADER_SIZE, sizeof info);
        if (info.token != g_info_token) continue;
        int name_len = info.name_len;
        if (otp::HEADER_SIZE + (int)sizeof info + name_len > len) name_len = len - otp::HEADER_SIZE - (int)sizeof info;
        g_log("[net] info: %s is '%.*s', %u/%u players, protocol %u%s", g_info_host, name_len,
              (const char *)packet + otp::HEADER_SIZE + sizeof info, info.players, info.max_players, info.proto,
              info.proto == otp::VERSION ? "" : " (NOT ours: can't join)");
        g_info_deadline = 0;
    }
    if (g_info_deadline && now > g_info_deadline) {
        g_log("[net] info: no answer from %s within 2 s", g_info_host);
        g_info_deadline = 0;
    }
}
void shutdown() {  // core unload: nothing of ours may stay in flight
    disconnect(false);
    if (g_info_socket != INVALID_SOCKET) {
        closesocket(g_info_socket);
        g_info_socket = INVALID_SOCKET;
    }
    if (g_resolve_overlapped.hEvent) {
        CloseHandle(g_resolve_overlapped.hEvent);
        g_resolve_overlapped.hEvent = nullptr;
    }
    if (g_wsa_started) {
        WSACleanup();
        g_wsa_started = false;
    }
}

bool get_persist(persist *out) {
    if (g_socket == INVALID_SOCKET) return false;
    *out = g_session;
    return true;
}

}  // namespace net
