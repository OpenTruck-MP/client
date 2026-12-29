// Log bundle for F2 "Report problem" / "Send logs" and the live log upload (docs/17): the same files and redaction as
// tools/alpha/collect_logs.ps1, packed into a zip in memory. No game calls; safe on any thread.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string>

namespace logpack {

struct bundle {
    std::string zip;      // the zip file
    uint8_t hash[32];     // SHA-256 of the contents without the "collected:" time (unchanged logs = same hash)
    char summary[160];    // "opentruck.log (812 lines), game.log.txt, info.txt"
};

// data_dir: %LOCALAPPDATA%\opentruck\ with a trailing backslash. Collects:
//   opentruck.log   from the last "[host] ---- init" line, at most 20000 lines
//   game.log.txt    Documents\<game>\game.log.txt
//   game.crash.txt  only when it was written in the last 24 h
//   info.txt        build, game version, remote_mode / sync / traffic / autoconnect / upload_logs
// Never identity.key, config.ini (other than those settings), state.json or saves.
void collect(const char *data_dir, bundle *out);
// info.txt alone (a report sent without logs).
std::string info_text(const char *data_dir);
// %USERPROFILE% (both slash styles), user name and PC name replaced; 16-hex key ids after "key " cut to 4 digits + "....".
std::string redact(const std::string &text);

// The zip writer, exposed for the selftest: deflate (fixed Huffman) or stored when that's smaller.
struct zip_writer {
    std::string out, central_dir;
    int count = 0;
    void add(const char *name, const std::string &data);
    std::string finish();
};
std::string deflate_fixed(const uint8_t *data, size_t len);  // raw deflate stream (one fixed-Huffman block)
uint32_t crc32(const void *data, size_t len);

}  // namespace logpack
