// ot.net for client plugins (docs/18 "Plugin messages"): Luau values to and from the plugin's own server part over
// PLUGIN_MSG / PLUGIN_ACK. Codec and resend rules: common/plugin_msg.h, the same file the server uses. One link per plugin,
// all dropped on a new session (the server sees a new stream and starts over too).
#include <windows.h>
#include <random>

#include "plugins_internal.h"
#include "../net/net.h"
#include "shared/plugin_msg.h"

namespace cplug {
namespace {
std::map<std::string, plugin_msg::link> g_links;

uint32_t random_stream() {
    static std::mt19937 rng{std::random_device{}()};
    uint32_t v;
    do v = rng();
    while (!v);
    return v;
}
plugin_msg::link &link_for(const std::string &id) {
    auto [it, fresh] = g_links.try_emplace(id);
    if (fresh) it->second.out_stream = random_stream();
    return it->second;
}
void pump(const std::string &id, plugin_msg::link &l) {
    l.pump(runtime_now(), [&](uint32_t mid, const std::string &value) {
        uint8_t body[otp::MAX_PACKET];
        int len = plugin_msg::write_body(body, otp::MAX_PACKET - otp::HEADER_SIZE, id, l.out_stream, mid, &value);
        if (len) net::send_plugin_msg(otp::PLUGIN_MSG, body, len);
    });
}
plugin *receiver(const std::string &id) {
    plugin *p = running_plugin(id);
    return p && (p->perms & otp::PP_NET) ? p : nullptr;
}
void deliver(const std::string &id, const std::string &value) {
    plugin *p = receiver(id);
    if (!p) return;
    runtime_fire(*p, EV_MESSAGE, [&](lua_State *T) {
        if (!plugin_msg::decode(T, (const uint8_t *)value.data(), value.size())) lua_pushnil(T);
        return 1;
    });
}

int l_send(lua_State *L) {  // send(msg) -> (boolean, string?)
    std::string value;
    const char *err = plugin_msg::encode(L, 1, &value);
    if (!err && !net::my_id()) err = "not joined";
    plugin *p = plugin_of(L);
    if (!err) {
        plugin_msg::link &l = link_for(p->id);
        err = l.queue(std::move(value), runtime_now());
        if (!err) pump(p->id, l);
    }
    lua_pushboolean(L, !err);
    if (!err) return 1;
    lua_pushstring(L, err);
    return 2;
}
const binding BINDINGS[] = {{"net", "send", l_send}};
}  // namespace

const binding_list NET_BINDINGS = {BINDINGS, sizeof BINDINGS / sizeof *BINDINGS};

void netmsg_packet(uint8_t type, const uint8_t *body, int body_len) {
    plugin_msg::parsed msg;
    if (type == otp::PLUGIN_ACK) {
        auto it = plugin_msg::read_body(body, body_len, false, &msg) ? g_links.find(msg.id) : g_links.end();
        if (it != g_links.end()) it->second.acked(msg.stream, msg.mid);
        return;
    }
    if (!plugin_msg::read_body(body, body_len, true, &msg)) return;
    plugin *p = receiver(msg.id);
    if (!p || !p->T) return;  // not running (yet): no ACK, the server tries again
    int top = lua_gettop(p->T);
    bool ok = plugin_msg::decode(p->T, msg.value, msg.len);  // garbage gets no ACK
    lua_settop(p->T, top);
    if (!ok) return;
    std::vector<std::string> ready;
    bool ack = link_for(msg.id).received(msg.stream, msg.mid, msg.value, msg.len, runtime_now(),
                                         [&](const std::string &value) { ready.push_back(value); });
    if (!ack) return;
    uint8_t reply[64];
    int len = plugin_msg::write_body(reply, sizeof reply, msg.id, msg.stream, msg.mid, nullptr);
    if (len) net::send_plugin_msg(otp::PLUGIN_ACK, reply, len);
    for (auto &value : ready) deliver(msg.id, value);
}

void netmsg_frame() {
    if (g_links.empty()) return;
    double now = runtime_now();
    std::vector<std::pair<std::string, std::string>> ready;
    for (auto &[id, l] : g_links) {
        pump(id, l);
        l.check_gap(now, [&](const std::string &value) { ready.push_back({id, value}); });
    }
    for (auto &[id, value] : ready) deliver(id, value);
}

void netmsg_reset() { g_links.clear(); }

// Its unsent messages go and the next ones start a new stream. The inbound side stays: the server's stream goes on, and
// starting it over would hold its next messages back until the gap skip.
void netmsg_plugin_gone(const plugin &p) {
    auto it = g_links.find(p.id);
    if (it == g_links.end()) return;
    it->second.out.clear();
    it->second.out_stream = random_stream();
    it->second.next_mid = 1;
}
}  // namespace cplug
