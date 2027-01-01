// See server_menu.h. Everything from the server is hostile: shared/menu_page.h checks a page before anybody sees it.
#include <windows.h>
#include <algorithm>
#include <map>
#include <random>

#include "server_menu.h"
#include "net.h"
#include "shared/otp.h"
#include "shared/plugin_msg.h"

namespace server_menu {
namespace {
struct plugin_menu {
    plugin_msg::link link;
    menu_page::receiver receiver;
    menu_page::sender sender;
};
const ot_host *g_host;
// game thread
std::map<std::string, plugin_menu> g_menus;
uint32_t g_session, g_epoch;
uint16_t g_session_as;  // our player id then
bool g_answered;
double g_now, g_next_hello;
bool g_driving;
// g_lock
SRWLOCK g_lock = SRWLOCK_INIT;
std::vector<shown> g_pages;
unsigned g_seq = 1;
uint32_t g_version;
struct press {
    std::string plugin;
    menu_page::event event;
};
std::vector<press> g_presses;
std::string g_open;
bool g_open_driving;

struct locked {
    locked() { AcquireSRWLockExclusive(&g_lock); }
    ~locked() { ReleaseSRWLockExclusive(&g_lock); }
};
uint32_t random_u32() {
    static std::mt19937 rng{std::random_device{}()};
    uint32_t v;
    do v = rng();
    while (!v);
    return v;
}
void drop_pages() {
    locked lock;
    if (!g_pages.empty()) g_pages.clear(), g_seq++;
    g_presses.clear();
    g_open.clear();
}
void new_epoch(uint32_t epoch) {
    if (epoch == g_epoch) return;
    g_epoch = epoch;
    drop_pages();
}
void pump(const std::string &id, plugin_menu &m) {
    m.sender.pump([&](std::string &&part) { return m.link.out.size() < plugin_msg::WINDOW && !m.link.queue(std::move(part), g_now); });
    m.link.pump(g_now, [&](uint32_t mid, const std::string &value) {
        uint8_t body[otp::MAX_PACKET];
        int len = plugin_msg::write_body(body, otp::MAX_BODY, id, m.link.out_stream, mid, &value);
        if (len) net::send_menu(otp::MENU_MSG, body, len);
    });
}
void take(const std::string &id, const std::string &message) {
    menu_page::reader r(message.data(), message.size());
    uint8_t what = r.u8();
    uint32_t epoch = r.u32();
    if (!r.ok) return;
    if (what == menu_page::MM_SHOW) {
        r.u32();  // the server's version, ours counts on over servers
        auto page = std::make_shared<menu_page::page>();
        if (!menu_page::read(r, page.get())) {
            g_host->log("[menus] %s: a page that makes no sense, ignored", id.c_str());
            return;
        }
        new_epoch(epoch);
        locked lock;
        auto it = std::find_if(g_pages.begin(), g_pages.end(), [&](const shown &s) { return s.plugin == id; });
        if (it == g_pages.end()) {
            if (g_pages.size() == MAX_MENUS) return;
            it = g_pages.insert(it, {id, 0, nullptr});
        }
        it->version = ++g_version;
        it->page = std::move(page);
        g_seq++;
    } else if (what == menu_page::MM_HIDE) {
        new_epoch(epoch);
        locked lock;
        g_pages.erase(std::remove_if(g_pages.begin(), g_pages.end(), [&](const shown &s) { return s.plugin == id; }), g_pages.end());
        g_seq++;
    } else if (what == menu_page::MM_OPEN && epoch == g_epoch) {
        locked lock;
        g_open = id;
        g_open_driving = g_driving;
    }
}
void on_net(uint8_t type, const uint8_t *body, int body_len) {
    if (type == otp::MENU_HELLO) {
        uint32_t answer[2];
        if (body_len < (int)sizeof answer) return;
        memcpy(answer, body, sizeof answer);
        if (answer[0] != g_session) return;
        g_answered = true;
        new_epoch(answer[1]);
        return;
    }
    plugin_msg::parsed msg;
    if (!plugin_msg::read_body(body, body_len, type == otp::MENU_MSG, &msg)) return;
    auto it = g_menus.find(msg.id);
    if (type == otp::MENU_ACK) {
        if (it != g_menus.end()) it->second.link.acked(msg.stream, msg.mid);
        return;
    }
    if (!g_session) return;
    if (it == g_menus.end()) {
        if (g_menus.size() >= 64) return;
        it = g_menus.try_emplace(msg.id).first;
        it->second.link.out_stream = random_u32();
    }
    plugin_menu &m = it->second;
    std::vector<std::string> ready;
    bool ack = m.link.received(msg.stream, msg.mid, msg.value, msg.len, g_now, [&](const std::string &value) {
        if (m.receiver.take((const uint8_t *)value.data(), value.size(), menu_page::MAX_PAGE)) ready.push_back(m.receiver.data);
    });
    if (!ack) return;
    uint8_t reply[64];
    int len = plugin_msg::write_body(reply, sizeof reply, msg.id, msg.stream, msg.mid, nullptr);
    if (len) net::send_menu(otp::MENU_ACK, reply, len);
    for (auto &message : ready) take(msg.id, message);
}
}  // namespace

void init(const ot_host *host) {
    g_host = host;
    net::set_menu_handler(on_net);
}
void shutdown() { net::set_menu_handler(nullptr); }

void frame(const ot_state *s) {
    g_now = s->time_s;
    g_driving = s->speed > 1 || s->speed < -1;  // m/s
    uint16_t me = net::my_id();
    if (me != g_session_as) {  // joined, left, or another server
        g_session_as = me;
        g_session = me ? random_u32() : 0;
        g_epoch = 0;
        g_answered = false;
        g_next_hello = 0;
        g_menus.clear();
        drop_pages();
    }
    if (!me) return;
    if (g_now >= g_next_hello || g_next_hello - g_now > 11) {
        g_next_hello = g_now + (g_answered ? 10 : 1);
        net::send_menu(otp::MENU_HELLO, &g_session, sizeof g_session);
    }
    std::vector<press> presses;
    {
        locked lock;
        presses.swap(g_presses);
    }
    for (press &p : presses) {
        auto it = g_menus.find(p.plugin);
        if (it == g_menus.end()) continue;
        menu_page::writer w;
        w.u8(menu_page::MM_EVENT), w.u32(0);
        menu_page::write(w, p.event);
        if (w.out.size() <= menu_page::MAX_EVENT && it->second.sender.waiting.size() < 16) it->second.sender.waiting.push_back(std::move(w.out));
    }
    for (auto &[id, m] : g_menus) {
        pump(id, m);
        std::vector<std::string> ready;
        m.link.check_gap(g_now, [&](const std::string &value) {
            if (m.receiver.take((const uint8_t *)value.data(), value.size(), menu_page::MAX_PAGE)) ready.push_back(m.receiver.data);
        });
        for (auto &message : ready) take(id, message);
    }
}

bool read(std::vector<shown> *pages, unsigned *seq) {
    AcquireSRWLockShared(&g_lock);
    bool changed = g_seq != *seq;
    if (changed) *pages = g_pages, *seq = g_seq;
    ReleaseSRWLockShared(&g_lock);
    return changed;
}
void send(const std::string &plugin, menu_page::event &&event) {
    locked lock;
    if (g_presses.size() < 32) g_presses.push_back({plugin, std::move(event)});
}
bool take_open(std::string *plugin, bool *driving) {
    locked lock;
    if (g_open.empty()) return false;
    plugin->swap(g_open);
    g_open.clear();
    *driving = g_open_driving;
    return true;
}
}  // namespace server_menu
