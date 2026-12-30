// Community server browser (docs/14 "Server browser"). A worker thread of its own (so it also works on the main menu, where
// no game frames run) downloads the server list, merges the player's favourites and asks every server for its live name,
// player count and protocol with INFO_REQ (docs/04), timing the answer as the ping.
//
// List: config.ini `server_list = <http(s) URL or file path>`, else https://client.opentruck.xyz/servers.json. The last good
// download is kept in servers_cache.json and used when the URL can't be reached. Format (unknown keys are ignored):
//   { "servers": [ { "name": "Home US West", "host": "1.2.3.4", "port": 42871,
//                    "region": "US West", "description": "Freeroam, no AI traffic", "tag": "official" } ] }
// port: leave it out for a domain with an SRV record (net/srv.h), or for 42870.
// tag: "official" (we run it) or "verified" (someone we trust runs it), shown as a badge. It only comes from the list.
// Favourites: favorites.txt, one `host port` or `host` per line (added from the UI).
#pragma once
#include <stdint.h>
#include "ui.h"
#include "shared/otp.h"
#include "shared/games.h"
#include "server_info.h"

namespace servers {

enum : uint8_t { Q_WAIT, Q_ONLINE, Q_NO_ANSWER, Q_BAD_HOST };
enum : uint8_t { TAG_NONE, TAG_OFFICIAL, TAG_VERIFIED };
enum : uint8_t { L_NONE, L_LOADING, L_OK, L_CACHED, L_FAILED };

struct entry {
    char name[64];          // from the list ("" for a favourite: live_name is used)
    char desc[128];
    char region[32];
    char host[64];
    uint16_t port;          // 0 = none given
    bool listed, favorite;
    uint8_t tag;            // TAG_*, from the list
    uint8_t state;          // Q_*
    uint8_t players, max_players;
    uint16_t proto;         // == otp::VERSION to be joinable
    server_info info;       // what it says about itself. info.game == games::running() to be joinable
    int ping_ms;
    char live_name[otp::MAX_SERVER_NAME + 1];
};
bool joinable(const entry &server);                      // online, our game and version, not full
bool needs_password(const entry &server);                // it has one and we don't know it
bool matches(const filter &wanted, const entry &server);
constexpr int MAX = 48;
struct snapshot {
    int count;
    entry entries[MAX];
    uint8_t list_state;     // L_*
    char list_msg[160];     // where the list came from, or what went wrong
    uint64_t pinged_at;     // GetTickCount64 of the last finished ping round (0 = none yet)
    bool busy;              // a download or ping round is running
};

void start(const ot_host *host);   // ui/menu init (game thread)
void stop();                       // ui/menu shutdown: stops and joins the worker (aborts a download)
// Any thread, non-blocking:
void refresh(bool reload_list);    // ping again (and download the list again)
void add_favorite(const char *host, uint16_t port);
void remove_favorite(const char *host, uint16_t port);
void viewed();                     // the browser is on screen: keep pings fresh (every 20 s)
unsigned read(snapshot *out);      // ui_shared semantics
unsigned seq();

}  // namespace servers
