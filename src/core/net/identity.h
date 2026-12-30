// Moving the player key (identity.key, net.h) to another PC: export to a file, import from one. Linking it to a site account. Game thread, except status().
#pragma once
#include "../../common/ot_api.h"

namespace identity {

struct key_status {
    char key_id[17];  // "" = no key
    char text[160];   // result of the last export or import, "" = none yet
    bool failed;
    char link_code[5];  // 4 digits to type into the browser, "" = no link made
    char link[512];     // for "Copy link", if the browser didn't open. Not for the log: whoever has it and the code can use it
};

void init(const ot_host *host);  // loads identity.key, or makes one
// Writes opentruck-key-<id>.txt into `folder` (UTF-8, null = the Documents folder).
bool export_key(const char *folder = nullptr);
// Takes over the key in an exported file or an identity.key (UTF-8 path, quotes around it are fine). The key it replaces is
// kept as identity-<id>.key. A running session stays on the old key until the next join.
bool import_key(const char *path);
bool new_key();                      // a fresh one, for when it's stolen (recovery_key.h). The old one is kept too
void set_site(const char *url);      // config.ini account_url, "" = client.opentruck.xyz
// Makes a link that proves we hold the key (site: client-site src/lib/playerkey.ts), good for 15 minutes, and opens it.
bool link_account(bool open_browser = true);
void command(const char *args);      // `key`, `key export`, `key import <file>`, `key link`, `key recovery`
void status(key_status *out);        // any thread

}  // namespace identity
