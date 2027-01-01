// OTP v1 client (docs/04-our-protocol.md): one non-blocking UDP socket, polled from the game thread (ot_core_frame).
// Knows nothing about game memory; core.cpp feeds it the local pose and turns remote poses into vehicle placements.
#pragma once
#include <stdint.h>

#include "shared/otp.h"

namespace net {

struct pose {
    uint8_t flags;          // otp::SF_*
    double pos[3];          // world metres
    float q[4];             // w, x, y, z
    float vel[3];
    float steer, speed, rpm;
    bool trailer;
    double trailer_pos[3];
    float trailer_q[4];
    bool extras;            // lights/horns valid (otp::SF_EXTRAS)
    uint32_t lights;        // veh+0x2a0 lamp word
    uint8_t horns;          // otp::HB_*
    bool drive;             // the fields below are valid (otp::SF_DRIVE; needs a plugin dll with the 2026-10-17 telemetry)
    otp::state_drive drive_data;
};

typedef void (*log_fn)(const char *fmt, ...);
void set_log(log_fn fn);

// host: IPv4 literal, "localhost" or a hostname (resolved asynchronously; joining starts once it resolves).
// port 0 = none given: the domain's SRV record says which server and port (srv.h), else it's 42870. nonce 0 = pick a random one.
bool connect(const char *host, uint16_t port, const char *name, uint32_t nonce, double now);
// The secure login (net/secure_session.h). untrusted(): we stopped because the server isn't the one we know from before.
constexpr uint8_t REFUSED_UNTRUSTED = 0xfe;  // refused(), next to otp::RF_*
bool untrusted();
bool old_server();                 // that's because it only has the old login and we never asked about it
bool trust_server();               // the player says it's fine: the next connect() takes it. false = nothing to say yes to
// The server wants a password: none given, a wrong one, or closed after too many (net/server_password.h). true until the next connect().
struct password_question {
    char host[64];
    uint16_t port;
    char text[96];                 // what the server says about it
    uint32_t seq;                  // +1 per refusal
};
bool wants_password(password_question *out);
bool join_again(double now);       // the same server as last time
bool secure_with(char id[33]);     // false: not joined, or with the old login. id = the server key's fingerprint
void disconnect(bool send_leave);  // closes the socket; send_leave=false on a core reload (the server keeps our id via the nonce)
bool active();                     // socket open (joined or still joining)
uint16_t my_id();                  // 0 until WELCOME
bool roster_ready(double now);     // joined for >= 1 s, so the remote list is complete
void poll(double now);             // receive everything pending, JOIN retries, keepalive, server timeout
void send_state(double now, const pose &local);
// Local accessory list; sent on change and every 5 s while joined. kind 0 = truck, 1 = trailer.
void set_accessories(int kind, const char *const *paths, int count);
void status(double now);
const char *status_text();        // one line: offline / resolving / joining (try n) / joined, plus the last problem
uint8_t refused();                // REFUSE reason of the last session (0 = not refused); reset by connect()
// Kicked or banned by the server admin (docs/04 "Admin"): the session is already closed when this changes; the player keeps
// driving in single player. Kept until the next kick/ban (not reset by connect()); a UI shows a notice when seq changes.
// Game thread only (written by poll()); copy it in ot_core_frame for the render thread.
struct removal {
    uint8_t kind;           // otp::RM_KICKED or otp::RM_BANNED
    uint32_t seq;           // +1 per kick/ban this core lifetime
    double at;              // poll()'s `now` when it happened
    char reason[201];       // the admin's text, "" if none
};
bool removed(removal *out);       // false = never kicked/banned since the core loaded
// Ask a server for its name / player count / protocol without joining (IPv4 literal, localhost or the connected server's
// name). The answer is logged by poll(), which must be called even while not connected.
void query_info(const char *host, uint16_t port, double now);
void shutdown();                  // core unload: disconnect(false) + close everything (cancels a pending lookup)

// Shared time of day (WORLD_TIME, docs/08). send_world_time reports our own clock (the server adopts it only while it has
// none); world_time gives the server's latest value and the local time it arrived (false until one arrived this session).
void send_world_time(double day_secs, float rate);
bool world_time(double *day_secs, float *rate, double *rx_at);
// Server-rolled weather (WEATHER, docs/08): false until one arrived this session.
bool weather(uint8_t *bad, uint8_t *seq, float *remaining);
// The server's sky seed and day flag (sent with WEATHER by newer servers, docs/08 "Sky"): false until one arrived.
bool sky(uint32_t *seed, uint8_t *flag);

// World props (PROP_SET / PROP_REMOVE / PROP_LIST, docs/07). The server owns the list; these only send requests. Incoming
// messages go to the handlers (called from poll(), on the game thread).
struct prop_msg {
    uint32_t id;            // server id (0 in a create request)
    uint16_t owner;         // player who created it
    double pos[3];
    float q[4];
    uint64_t look, variant;
    char path[161];
    uint8_t attach_part;    // otp::prop_part, 0 = a world prop (docs/07 "Attachment")
    uint16_t attach_player; // whose vehicle
    float attach_off[3], attach_q[4];  // pose in that part's frame
    uint8_t light;          // otp::prop_light
    uint8_t solid;          // otp::PF_SOLID: give it a collider
};
struct prop_handlers {
    void (*set)(const prop_msg &msg);
    void (*remove)(uint32_t id);                    // 0 = all
    void (*list)(const uint32_t *ids, int count);   // the server's complete id list
};
void set_prop_handlers(const prop_handlers *handlers);  // nullptr = none (core unload)
bool send_prop(const prop_msg &msg);                  // false when not joined
bool send_prop_remove(uint32_t id);
// Named prop layouts on the server (PROP_LAYOUT): op = otp::LO_SAVE / LO_LOAD / LO_LIST / LO_DELETE. The server answers with
// SERVER_TEXT, which poll() logs as "[server] ...".
bool send_layout(uint8_t op, const char *name);

// AI traffic (TRAFFIC_*, docs/09 phase 1). The server names one owner; only the owner's traffic is relayed. Incoming messages
// go to the handlers (called from poll(), on the game thread). header.player of every traffic message is the owner.
struct traffic_create_msg {
    uint32_t car;
    uint8_t type;
    int count;
    char paths[8][161];
    bool has_spec;          // the game's own spawn spec (newer owners): traffic unit chain, trailer chain, variant, seed
    char chain[128], trailer_chain[128];
    uint16_t variant;
    uint32_t seed;
    bool has_body_off;      // (after the spec, newer owners) the car's +0x28 -> physics actor offset, car frame, metres
    float body_off[3];
    uint64_t cargo;         // (after the offset, newer owners) the trailer's cargo token, 0 = none
};
struct traffic_car_msg {
    uint32_t car;
    double pos[3];          // world metres
    float q[4];             // w, x, y, z
    float speed;            // m/s
    uint32_t lights;
};
struct traffic_handlers {
    void (*create)(uint16_t owner, const traffic_create_msg &msg);
    void (*state)(uint16_t owner, uint32_t time_ms, const traffic_car_msg *cars, int count);
    void (*remove)(uint16_t owner, const uint32_t *cars, int count, bool all);
};
void set_traffic_handlers(const traffic_handlers *handlers);  // nullptr = none (core unload)
uint16_t traffic_owner();                              // last TRAFFIC_OWNER (0 = none or not heard yet)
bool traffic_shared();                                 // server --traffic shared: every player sends its own cars
bool traffic_handover_pause();                         // server --handover-pause: others take our cars while we're paused
int traffic_sender_cars(uint16_t player, double now);  // that player's own AI car count (from its TRAFFIC_STATE), -1 unknown
int server_traffic_mode();                             // the joined server's otp::TM_* setting; -1 = none / not joined
int server_state_hz();                                // the joined server's STATE rate (WELCOME / TRAFFIC_OWNER); 0 = none
// RAYCAST (a plugin's ot.world.raycast): the core answers with a game ray; nullptr = none (core unload), then no answer.
using raycast_fn = bool (*)(const double from[3], double len, double *hit_y, float normal[3]);
void set_raycast_handler(raycast_fn fn);
// Our own ground ray cast by another player's game (RAY_ASK, docs/18 "Raycast"): straight down from (x, top, z), len metres,
// by the player nearest the spot. *req 0 = a new ask (set here), else resend that one. False when not joined / bad numbers.
bool ray_ask(uint32_t *req, double x, double top, double z, float len);
// True once answered: *status 0 = miss, 1 = hit (y, normal), otp::RAY_FAILED = nobody near / no answer. Game thread.
bool ray_answer(uint32_t req, int *status, double *y, float normal[3]);
// GHOST: -1 = the server has no ghost policy (use rvghost), else 1 = it ghosts this player (our own id works too), 0 = not
int server_ghost(uint16_t player);
int server_remote_mode();                              // the joined server's otp::RMODE_* setting; -1 = none / not joined
bool send_traffic_create(const traffic_create_msg &msg);  // false when not joined
bool send_traffic_state(uint32_t time_ms, const traffic_car_msg *cars, int count, int own_cars);  // splits into packets; own_cars = our game's AI car count
bool send_traffic_remove(const uint32_t *cars, int count, bool all);
// TRAFFIC_LANE / TRAFFIC_HANDOVER / TRAFFIC_TRAILERS (docs/04 "Traffic", handover, trailers): bodies go to the handler as they came (from poll(), game
// thread, joined only; `player` = header.player) and are parsed in world/traffic_send.cpp + traffic_handover.cpp.
typedef void (*traffic_raw_handler)(uint8_t type, uint16_t player, const uint8_t *body, int body_len);
void set_traffic_raw_handler(traffic_raw_handler handler);  // nullptr = none (core unload)
bool send_traffic_raw(uint8_t type, const void *body, int body_len);  // TRAFFIC_LANE/HANDOVER/TRAILERS; false when not joined
void set_map_share(bool on);  // MAP_SHARE: may the server put us on the public map; sent at once on a change
void set_traffic_caps(uint8_t caps);  // otp::TC_* we answer TRAFFIC_OWNER with (default TC_SHARED); sent at once on a change

// Server jobs (JOB_POST / JOB_REMOVE, docs/11 "Server jobs"). The server owns the list and resends it every 10 s; incoming
// messages go to the handlers (called from poll(), on the game thread).
struct job_msg {
    uint32_t id;
    uint64_t src_company, src_city, dst_company, dst_city, cargo;  // SCS tokens
    uint16_t hours;
    uint8_t urgency;
    uint32_t pay;  // what the server pays on top, 0 = nothing
};
struct job_handlers {
    void (*post)(const job_msg &msg);
    void (*remove)(uint32_t id);  // 0 = all
    void (*list)(const uint32_t *ids, int count);  // all there are (JOB_LIST)
};
void set_job_handlers(const job_handlers *handlers);  // nullptr = none (core unload)
// Job reports and p:setGps (world/job_events.cpp): JOB_REPORT_ACK and GPS_SET bodies go to the handler (from poll(), game thread).
typedef void (*job_event_handler)(uint8_t type, const uint8_t *body, int body_len);
void set_job_event_handler(job_event_handler handler);  // nullptr = none (core unload)
bool send_job_report(const void *body, int body_len);   // false: not joined, or the server doesn't take them

// CLIENT_UPDATE (docs/04 "Client update"): the server admin wants this client updated now. build = the build id the server
// named, "" = whatever is published. Called from poll() on the game thread; every copy the server sends (it sends 3).
typedef void (*update_handler)(const char *build);
void set_update_handler(update_handler handler);  // nullptr = none (core unload)

// Chat (docs/04 "Chat", net/chat.cpp): CHAT_MSG, CHAT_ACK and SERVER_TEXT bodies go to the handler (from poll(), game thread);
// send_chat sends a CHAT_SEND body (false when not joined).
typedef void (*chat_handler)(uint8_t type, uint16_t about, const uint8_t *body, int body_len);
void set_chat_handler(chat_handler handler);  // nullptr = none (core unload)
bool send_chat(const void *body, int body_len);
// MAP_STYLE (players' map dots, docs/18 "Map dots"): the body goes to the handler (from poll(), game thread).
typedef void (*map_style_handler)(const uint8_t *body, int body_len, bool more);  // more = MAP_STYLE_MORE
void set_map_style_handler(map_style_handler handler);  // nullptr = none (core unload)
typedef void (*rules_handler)(const uint8_t *body, int body_len);
void set_rules_handler(rules_handler handler);  // RULES (world/rules.cpp), only while joined
typedef void (*zones_handler)(const uint8_t *body, int body_len);
void set_zones_handler(zones_handler handler);  // ZONES (ui/mapzones.cpp), only while joined
void set_zone_label_handler(zones_handler handler);  // ZONE_LABEL, the same

// Client plugins (docs/18 "Client plugins", core/plugins/): PLUGIN_MANIFEST/CHUNK/MSG/ACK bodies go to the handler (from
// poll(), game thread, joined only); send_plugin_get sends a PLUGIN_GET body (false when not joined).
typedef void (*plugin_handler)(uint8_t type, const uint8_t *body, int body_len);
void set_plugin_handler(plugin_handler handler);  // nullptr = none (core unload)
bool send_plugin_get(const void *body, int body_len);
// The F2 pages of server plugins (net/server_menu.cpp): MENU_* bodies go to the handler (from poll(), game thread).
void set_menu_handler(plugin_handler handler);                // nullptr = none (core unload)
bool send_menu(uint8_t type, const void *body, int body_len);  // false: not joined, or the server has no menus
bool send_plugin_msg(uint8_t type, const void *body, int body_len);  // PLUGIN_MSG or PLUGIN_ACK (ot.net); false when not joined

// Remote players (current roster).
int remotes(uint16_t *ids, int max);
bool has_remote(uint16_t id);
const char *remote_name(uint16_t id);
// Server-assigned role (PLAYER_ROLE, docs/04 "Player keys and roles"): *role "" = plain member; colours 0xRRGGBB,
// name_rgb otp::NAME_RGB_DEFAULT = default. False if `id` isn't in the roster.
bool remote_role(uint16_t id, const char **role, uint32_t *role_rgb, uint32_t *name_rgb);
const char *my_role();
// Player key (%LOCALAPPDATA%\opentruck\identity.key): loads it, or makes and saves a new one. Without a key the client
// still joins but ignores AUTH_CHALLENGE (no role, bans by IP/name only). my_key_id: 16 hex digits + NUL.
bool load_identity(const char *path);
enum identity_note { IN_NONE, IN_NEW, IN_PROTECTED /* was a plain file until now */, IN_LOCKED, IN_DAMAGED };
identity_note last_identity_note();  // how the last load_identity went
bool my_key_id(char out[17]);
bool my_public_key(uint8_t out[32]);
// Goes to every server we join from now on (recovery.h). null = none. recovery_state: this server's answer, 0 = none yet.
void set_recovery(const otp::recovery_set_body *said);
uint8_t recovery_state();
void set_device(const uint8_t secret[32]);  // this PC's secret (device_key.h)
uint8_t device_state();                     // otp::DS_*, 0 = this server didn't say
int ping(uint16_t id);  // ms of a player, us too. -1 = unknown
void rejoin();  // log in again, with the player key we have now
// Signs text with the player key. Every use needs its own prefix, never one a server can pick (otp.h AUTH_DOMAIN).
bool sign_text(const char *text, uint8_t public_key[32], uint8_t signature[64]);
bool sample(uint16_t id, double now, pose *out);
// Sync quality (docs/04 "Sync quality"). Mode 1 = fixed 150 ms delay, linear, straight extrapolation (the proven default);
// mode 2 = adaptive delay from measured jitter, Hermite with the sent velocities, turn-aware extrapolation, and corrections
// blended out over ~0.2 s instead of snapping. Counters count sample() frames (first call per remote per `now`).
struct sync_counters {
    uint64_t frames, extrapolated, held, teleports;
    double delay_sum;  // / frames = mean interpolation delay
};
void set_sync_mode(int mode);
int sync_mode();
void get_sync_counters(sync_counters *out);  // interpolated pose ~150 ms in the past; false before the first state
// A remote's complete accessory set (kind 0 truck, 1 trailer): `count` NUL-terminated entries back to back, each a data_path
// with optional ";o=<wheel offset>" / ";p=<36 hex digits paint colours>" (docs/04). Valid until the next poll(). False until
// every part has arrived.
bool accessories(uint16_t id, int kind, uint32_t *hash, const char **list, int *count);

struct persist {  // what a core reload needs to reconnect
    char host[64];
    uint16_t port;
    char name[33];
    uint32_t nonce;
};
bool get_persist(persist *out);  // false when not active

}  // namespace net
