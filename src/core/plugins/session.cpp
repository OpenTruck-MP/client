// Client plugins for the joined server (Plugins-Plan.md "Join flow"):
//   1. PLUGIN_MANIFEST lists the server's client plugins (id, name, version, permissions, sha256, size).
//   2. Consent: "This server uses these plugins. Join?" (hud.cpp). Accepting is remembered per server (by its key, or by
//      its address with the old login) and per set of ids + permissions (%LOCALAPPDATA%\opentruck\plugins\consent.txt), so a new version doesn't ask again but a new
//      plugin or permission does. Declining leaves the server.
//   3. Bundles missing from plugins\cache\<sha256>.otb are pulled with PLUGIN_GET (chunks, resent until complete) and checked
//      against the manifest's sha256.
//   4. Each plugin runs in its own VM (runtime.cpp). A changed manifest swaps only what changed; leaving the server, a new
//      session or a core reload stops them all (the next manifest, at most 5 s later, starts them again).
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>

#include "plugins.h"
#include "plugins_internal.h"
#include "../net/net.h"
#include "../net/srv.h"
#include "shared/hex.h"
#include "../../common/otupd.h"  // sha256

namespace cplug {
const ot_host *g_host;
}
using namespace cplug;

namespace {
struct offer_entry {
    std::string id, name, version;
    uint8_t sha[32];
    uint32_t size;
    uint16_t perms;
    std::string hex() const {
        char out[65];
        hex::encode(sha, 32, out);
        out[64] = 0;
        return out;
    }
};
struct download {
    offer_entry entry;
    std::vector<uint8_t> data;
    std::vector<bool> have;
    uint32_t window_lo = 0, window_hi = 0;  // chunk indexes asked for by the last PLUGIN_GET
    double next_get = 0;
    int tries = 0, restarts = 0;
};
struct running {
    offer_entry entry;
    std::unique_ptr<plugin> p;
};
enum stage { ST_IDLE, ST_ASK, ST_FETCH, ST_RUN, ST_FAILED };

stage g_stage = ST_IDLE;
uint16_t g_session;            // net::my_id() the state belongs to
std::string g_server;          // srv::address of that session
std::vector<offer_entry> g_offer;
uint32_t g_offer_hash;         // of the manifest entries (not the serial): unchanged = nothing to do
std::vector<download> g_downloads;
std::map<std::string, std::vector<uint8_t>> g_blobs;  // sha hex -> verified bundle
std::vector<running> g_running;
double g_next_tick, g_last_tick;
const char *g_ghost_why;
bool g_ghost_known;

std::string dir_path(const char *sub) { return std::string(g_host->data_dir) + "plugins" + (sub[0] ? "\\" : "") + sub; }
std::string cache_path(const std::string &hex) { return dir_path("cache") + "\\" + hex + ".otb"; }

// Ids + permissions, in manifest order. SHA-256, because a server could look for plugins with the same short hash.
std::string consent_key() {
    std::string text;
    for (auto &e : g_offer) text += e.id + '\0' + (char)e.perms + (char)(e.perms >> 8);
    uint8_t sha[32];
    char out[65];
    otupd::sha256((const uint8_t *)text.data(), text.size(), sha);
    hex::encode(sha, 32, out);
    return out;
}
std::string consent_who() {  // another server at the same address has another key, so it has to ask
    char id[33];
    return net::secure_with(id) ? "key:" + std::string(id) : g_server;
}
std::string consent_line() { return consent_who() + " " + consent_key(); }
bool consent_remembered() {
    FILE *in = fopen(dir_path("consent.txt").c_str(), "rb");
    if (!in) return false;
    char line[256];
    std::string want = consent_line();
    bool found = false;
    while (!found && fgets(line, sizeof line, in)) {
        line[strcspn(line, "\r\n")] = 0;
        found = want == line;
    }
    fclose(in);
    return found;
}
void consent_write(bool add) {  // add: remember this server + key; else forget every line of this server
    std::vector<std::string> keep;
    FILE *in = fopen(dir_path("consent.txt").c_str(), "rb");
    char line[256];
    std::string prefix = consent_who() + " ", by_address = g_server + " ";
    while (in && fgets(line, sizeof line, in)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] && strncmp(line, prefix.c_str(), prefix.size()) && strncmp(line, by_address.c_str(), by_address.size())) keep.push_back(line);
    }
    if (in) fclose(in);
    if (add) keep.push_back(consent_line());
    CreateDirectoryA(dir_path("").c_str(), nullptr);
    FILE *out = fopen(dir_path("consent.txt").c_str(), "wb");
    if (!out) return;
    for (auto &l : keep) fprintf(out, "%s\n", l.c_str());
    fclose(out);
}

bool cache_load(const offer_entry &e) {
    std::string hex = e.hex();
    if (g_blobs.count(hex)) return true;
    FILE *in = fopen(cache_path(hex).c_str(), "rb");
    if (!in) return false;
    std::vector<uint8_t> data(e.size);
    bool ok = fread(data.data(), 1, data.size(), in) == data.size() && fgetc(in) == EOF;
    fclose(in);
    uint8_t sha[32];
    if (ok) otupd::sha256(data.data(), data.size(), sha);
    if (!ok || memcmp(sha, e.sha, 32)) {
        g_host->log("[plugins] cached %s is damaged; fetching it again", e.id.c_str());
        return false;
    }
    g_blobs[hex] = std::move(data);
    return true;
}
void cache_store(const offer_entry &e, const std::vector<uint8_t> &data) {
    CreateDirectoryA(dir_path("").c_str(), nullptr);
    CreateDirectoryA(dir_path("cache").c_str(), nullptr);
    std::string path = cache_path(e.hex()), tmp = path + ".tmp";
    FILE *out = fopen(tmp.c_str(), "wb");
    bool ok = out && fwrite(data.data(), 1, data.size(), out) == data.size();
    if (out) fclose(out);
    if (!ok || !MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        g_host->log("[plugins] could not write the cache for %s (it runs anyway)", e.id.c_str());
}

void publish_consent(bool active) {
    consent_view view = {};
    view.active = active;
    snprintf(view.server, sizeof view.server, "%s", g_server.c_str());
    for (auto &e : g_offer) {
        auto &out = view.entries[view.count++];
        snprintf(out.name, sizeof out.name, "%s", e.name.c_str());
        snprintf(out.version, sizeof out.version, "%s", e.version.c_str());
        snprintf(out.id, sizeof out.id, "%s", e.id.c_str());
        out.perms = e.perms;
    }
    hud_consent(view);
}

void stop(running &r, const char *why) {
    runtime_unload(*r.p, why, true);
    hud_drop(r.entry.id);
}
void stop_all(const char *why) {
    for (auto &r : g_running) stop(r, why);
    g_running.clear();
}
void reset(const char *why) {
    if (!g_running.empty()) stop_all(why);
    netmsg_reset();
    camera_reset();
    fatigue_reset();
    g_offer.clear();
    g_offer_hash = 0;
    g_downloads.clear();
    g_stage = ST_IDLE;
    publish_consent(false);
}

// Every bundle of the offer is in g_blobs: stop what left or changed, start what is new.
void apply() {
    for (size_t i = 0; i < g_running.size();) {
        auto &r = g_running[i];
        bool kept = std::any_of(g_offer.begin(), g_offer.end(), [&](const offer_entry &e) {
            return e.id == r.entry.id && !memcmp(e.sha, r.entry.sha, 32) && e.perms == r.entry.perms;
        });
        if (kept) i++;
        else {
            stop(r, "unloaded (the server changed it)");
            g_running.erase(g_running.begin() + i);
        }
    }
    g_ghost_why = api_ghost_why();
    g_ghost_known = true;
    for (auto &e : g_offer) {
        if (std::any_of(g_running.begin(), g_running.end(), [&](const running &r) { return r.entry.id == e.id; })) continue;
        running r{e, std::make_unique<plugin>()};
        r.p->id = e.id;
        r.p->name = e.name;
        r.p->version = e.version;
        r.p->perms = e.perms;
        std::string err;
        if (!bundle_parse(g_blobs[e.hex()], &r.p->files, &err)) {
            r.p->status = "failed: " + err;
            g_host->log("[plugins] %s: %s", e.id.c_str(), r.p->status.c_str());
        } else runtime_load(*r.p);
        g_running.push_back(std::move(r));
    }
    g_stage = ST_RUN;
}

void fetch() {
    g_downloads.clear();
    for (auto &e : g_offer)
        if (!cache_load(e)) {
            download d;
            d.entry = e;
            d.data.resize(e.size);
            d.have.assign((e.size + otp::PLUGIN_CHUNK_DATA - 1) / otp::PLUGIN_CHUNK_DATA, false);
            g_downloads.push_back(std::move(d));
        }
    if (!g_downloads.empty())
        g_host->log("[plugins] downloading %zu plugin bundle(s) from the server", g_downloads.size());
    g_stage = ST_FETCH;
}

void accept(bool remember) {
    if (remember) consent_write(true);
    publish_consent(false);
    fetch();
}

void on_manifest(const uint8_t *body, int body_len) {
    otp::manifest_head head;
    if (body_len < (int)sizeof head) return;
    memcpy(&head, body, sizeof head);
    uint32_t hash = otp::fnv1a(body + sizeof head, body_len - sizeof head);
    if (hash == g_offer_hash && g_stage != ST_IDLE) return;  // the 5 s repeat
    std::vector<offer_entry> offer;
    int at = sizeof head;
    for (int i = 0; i < head.count && i < otp::MAX_CLIENT_PLUGINS; i++) {
        otp::manifest_entry raw;
        if (at + (int)sizeof raw > body_len) return;
        memcpy(&raw, body + at, sizeof raw);
        at += sizeof raw;
        if (raw.id_len == 0 || raw.id_len > otp::MAX_PLUGIN_ID || raw.name_len > otp::MAX_PLUGIN_NAME ||
            raw.version_len > otp::MAX_PLUGIN_VERSION || at + raw.id_len + raw.name_len + raw.version_len > body_len ||
            raw.size == 0 || raw.size > otp::MAX_BUNDLE)
            return;
        offer_entry e;
        e.id.assign((const char *)body + at, raw.id_len);
        at += raw.id_len;
        e.name.assign((const char *)body + at, raw.name_len);
        at += raw.name_len;
        e.version.assign((const char *)body + at, raw.version_len);
        at += raw.version_len;
        for (char &ch : e.name) if ((unsigned char)ch < 0x20) ch = ' ';
        for (char &ch : e.version) if ((unsigned char)ch < 0x20) ch = ' ';
        bool id_ok = true;
        for (char ch : e.id) id_ok = id_ok && (islower((unsigned char)ch) || isdigit((unsigned char)ch) || ch == '_' || ch == '-');
        if (!id_ok) return;
        if (e.name.empty()) e.name = e.id;
        memcpy(e.sha, raw.sha256, 32);
        e.size = raw.size;
        e.perms = raw.perms & ((1u << otp::PLUGIN_PERM_COUNT) - 1);
        offer.push_back(e);
    }
    g_offer_hash = hash;
    std::string old_key = g_offer.empty() ? "" : consent_key();
    bool was_accepted = g_stage == ST_FETCH || g_stage == ST_RUN || g_stage == ST_FAILED;
    g_offer = offer;
    g_downloads.clear();
    if (g_offer.empty()) {
        if (!g_running.empty()) stop_all("unloaded (the server has no client plugins now)");
        g_stage = ST_IDLE;
        publish_consent(false);
        return;
    }
    std::string list;
    for (auto &e : g_offer) list += (list.empty() ? "" : ", ") + e.id + " " + e.version;
    g_host->log("[plugins] server %s offers: %s", g_server.c_str(), list.c_str());
    if ((was_accepted && consent_key() == old_key) || consent_remembered()) {
        accept(false);  // same ids and permissions as what the player already agreed to
        return;
    }
    if (!g_running.empty()) stop_all("unloaded (the server's plugins changed: asking again)");
    g_stage = ST_ASK;
    publish_consent(true);
    ui_request_mode(OT_UI_PANEL);
    g_host->log("[plugins] waiting for the player: `plugins accept` or `plugins decline`");
}

void on_chunk(const uint8_t *body, int body_len) {
    otp::plugin_chunk_head head;
    if (g_stage != ST_FETCH || body_len < (int)sizeof head) return;
    memcpy(&head, body, sizeof head);
    for (auto &d : g_downloads) {
        if (memcmp(d.entry.sha, head.sha256, 32)) continue;
        uint32_t index = head.offset / otp::PLUGIN_CHUNK_DATA;
        uint32_t expect = std::min<uint32_t>(otp::PLUGIN_CHUNK_DATA, d.entry.size - std::min(head.offset, d.entry.size));
        if (head.total != d.entry.size || head.offset % otp::PLUGIN_CHUNK_DATA || index >= d.have.size() || head.len != expect ||
            (int)sizeof head + head.len > body_len || d.have[index])
            return;
        memcpy(d.data.data() + head.offset, body + sizeof head, head.len);
        d.have[index] = true;
        d.tries = 0;
        bool window_done = true;
        for (uint32_t i = d.window_lo; i < d.window_hi && i < d.have.size(); i++) window_done = window_done && d.have[i];
        if (window_done) d.next_get = 0;  // ask for the next window now
        return;
    }
}

void on_net(uint8_t type, const uint8_t *body, int body_len) {
    if (type == otp::PLUGIN_MANIFEST) {
        if (!g_server.empty()) on_manifest(body, body_len);  // else the next one (5 s) once the session's address is known
    }
    else if (type == otp::PLUGIN_CHUNK) on_chunk(body, body_len);
    else if (type == otp::PLUGIN_MSG || type == otp::PLUGIN_ACK) netmsg_packet(type, body, body_len);
}

void pump_downloads(double now) {
    while (!g_downloads.empty()) {
        download &d = g_downloads.front();
        auto missing = std::find(d.have.begin(), d.have.end(), false);
        if (missing == d.have.end()) {
            uint8_t sha[32];
            otupd::sha256(d.data.data(), d.data.size(), sha);
            if (memcmp(sha, d.entry.sha, 32)) {
                g_host->log("[plugins] %s: the download doesn't match its sha256%s", d.entry.id.c_str(),
                            d.restarts < 2 ? ", trying again" : "");
                if (++d.restarts > 2) {
                    g_stage = ST_FAILED;
                    g_downloads.clear();
                    return;
                }
                d.have.assign(d.have.size(), false);
                d.next_get = 0;
                continue;
            }
            g_host->log("[plugins] downloaded %s %s (%u bytes)", d.entry.id.c_str(), d.entry.version.c_str(), d.entry.size);
            cache_store(d.entry, d.data);
            g_blobs[d.entry.hex()] = std::move(d.data);
            g_downloads.erase(g_downloads.begin());
            continue;
        }
        if (now < d.next_get) return;
        if (++d.tries > 20) {  // ~10 s without progress
            g_host->log("[plugins] %s: the server stopped answering the download", d.entry.id.c_str());
            g_stage = ST_FAILED;
            g_downloads.clear();
            return;
        }
        otp::plugin_get_body get = {};
        memcpy(get.sha256, d.entry.sha, 32);
        d.window_lo = (uint32_t)(missing - d.have.begin());
        d.window_hi = std::min<uint32_t>(d.window_lo + otp::MAX_GET_CHUNKS, (uint32_t)d.have.size());
        get.offset = d.window_lo * otp::PLUGIN_CHUNK_DATA;
        get.count = (uint8_t)(d.window_hi - d.window_lo);
        net::send_plugin_get(&get, sizeof get);
        d.next_get = now + 0.5;
        return;
    }
    apply();
}
}  // namespace

plugin *cplug::running_plugin(const std::string &id) {
    for (auto &r : g_running)
        if (r.entry.id == id && r.p->L) return r.p.get();
    return nullptr;
}

void cplugins_init(const ot_host *host) {
    g_host = host;
    hud_init();
    input_init();
    net::set_plugin_handler(on_net);
}

void cplugins_shutdown() {
    net::set_plugin_handler(nullptr);
    stop_all("unloaded (core reload)");
    input_shutdown();
    hud_shutdown();
}

void cplugins_frame(const ot_state *s) {
    uint16_t id = net::my_id();
    if (id != g_session) {  // left, or a new session: nothing of the old server's runs on
        reset(g_session ? "unloaded (left the server)" : "unloaded");
        g_session = id;
        g_server.clear();
    }
    net::persist session = {};
    if (id && g_server.empty() && net::get_persist(&session) && session.host[0])  // consent of older servers is kept per address
        g_server = srv::address(session.host, session.port);
    api_frame(s);
    double now = runtime_now();
    if (g_stage == ST_FETCH) pump_downloads(now);
    input_frame(s);  // every frame: keys feel late at 10 Hz, and the preview follows the aim smoothly
    world_frame();
    netmsg_frame();
    camera_switch cam;
    if (camera_frame(s, &cam) && g_stage == ST_RUN)  // at once, not at the 10 Hz tick: a plugin may want to answer it
        for (auto &r : g_running)
            runtime_fire(*r.p, EV_CAMERA_SWITCH, [&](lua_State *T) {
                lua_pushstring(T, cam.now);
                lua_pushstring(T, cam.before);
                lua_pushboolean(T, cam.by_plugin);
                return 3;
            });
    const char *fatigue_changed[2];
    int fatigue_moves = fatigue_frame(fatigue_changed);
    for (int i = 0; i < fatigue_moves && g_stage == ST_RUN; i++)
        for (auto &r : g_running)
            runtime_fire(*r.p, EV_FATIGUE_CHANGE, [&](lua_State *T) {
                fatigue_push(T);
                lua_pushstring(T, fatigue_changed[i]);
                return 2;
            });
    if (g_stage == ST_RUN && now >= g_next_tick) {
        double dt = g_last_tick ? now - g_last_tick : TICK_SECS;
        g_next_tick = now + TICK_SECS;
        g_last_tick = now;
        const char *why = api_ghost_why();
        bool ghost_changed = g_ghost_known && (why != nullptr) != (g_ghost_why != nullptr);
        if (ghost_changed) g_host->log("[plugins] ghost: %s", why ? why : "solid");
        g_ghost_why = why;
        g_ghost_known = true;
        for (auto &r : g_running) {
            plugin &p = *r.p;
            runtime_tick(p, now);
            runtime_fire(p, EV_TICK, [&](lua_State *T) {
                lua_pushnumber(T, dt);
                return 1;
            });
            if (ghost_changed)
                runtime_fire(p, EV_GHOST_CHANGE, [&](lua_State *T) {
                    lua_pushboolean(T, why != nullptr);
                    if (why) lua_pushstring(T, why);
                    else lua_pushnil(T);
                    return 2;
                });
        }
    }
    hud_frame();
}

// plugins [list] | accept | decline | reload | forget
void cplugins_cmd(const char *args) {
    char verb[16] = {};
    sscanf(args, "%15s", verb);
    if (!verb[0] || !strcmp(verb, "list")) {
        static const char *const STAGES[] = {"none", "waiting for the player's answer", "downloading", "running", "failed"};
        g_host->log("[plugins] %s: %s", g_server.empty() ? "not joined" : g_server.c_str(), STAGES[g_stage]);
        for (auto &e : g_offer) {
            std::string perms;
            for (int i = 0; i < otp::PLUGIN_PERM_COUNT; i++)
                if (e.perms & (1u << i)) perms += std::string(perms.empty() ? "" : ",") + otp::PLUGIN_PERM_NAMES[i];
            const plugin *p = nullptr;
            for (auto &r : g_running)
                if (r.entry.id == e.id) p = r.p.get();
            if (p && p->L)
                g_host->log("  %s %s '%s' [%s]: %s, %.1f MB (peak %.1f), %llu calls, %.1f ms cpu", e.id.c_str(), e.version.c_str(),
                            e.name.c_str(), perms.c_str(), p->status.c_str(), p->mem_used / 1048576.0, p->mem_peak / 1048576.0,
                            (unsigned long long)p->calls, p->cpu_ms);
            else g_host->log("  %s %s '%s' [%s]: %s", e.id.c_str(), e.version.c_str(), e.name.c_str(), perms.c_str(),
                             p ? p->status.c_str() : "not loaded");
        }
    } else if (!strcmp(verb, "accept")) {
        if (g_stage != ST_ASK) g_host->log("[plugins] nothing to accept");
        else accept(true);
    } else if (!strcmp(verb, "decline")) {
        if (g_stage != ST_ASK) {
            g_host->log("[plugins] nothing to decline");
            return;
        }
        g_host->log("[plugins] declined: leaving %s", g_server.c_str());
        reset("declined");
        ui_request_mode(OT_UI_CLOSED);
        ui_post_command("net disconnect");
    } else if (!strcmp(verb, "reload")) {  // restart every plugin from the cache (after a fault)
        if (g_stage != ST_RUN && g_stage != ST_FAILED) {
            g_host->log("[plugins] nothing running");
            return;
        }
        stop_all("unloaded for reload");
        fetch();
    } else if (!strcmp(verb, "forget")) {  // ask again next time
        if (g_server.empty()) g_host->log("[plugins] not joined");
        else {
            consent_write(false);
            g_host->log("[plugins] forgot the answers for %s", g_server.c_str());
        }
    } else g_host->log("[plugins] usage: plugins [list] | accept | decline | reload | forget");
}
