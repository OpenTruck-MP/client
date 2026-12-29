// config.ini lines (`key = value`, docs/04 "Client"), shared by the core, the plugin host and setup.exe. Header-only, CRT
// only: no core or game dependencies. Keys match in any case; '#' and ';' start a comment line.
#pragma once
#include <string.h>

namespace ini {

// When `line` sets `key` (spaces/tabs, the key, spaces/tabs, '='): the character right after the '=' (value not trimmed).
// Else null.
inline const char *match_key(const char *line, const char *key) {
    while (*line == ' ' || *line == '\t') line++;
    size_t key_len = strlen(key);
    if (_strnicmp(line, key, key_len)) return nullptr;
    const char *after = line + key_len;
    while (*after == ' ' || *after == '\t') after++;
    return *after == '=' ? after + 1 : nullptr;
}

// Splits a `key = value` line in place: *key and *value trimmed of spaces/tabs, the value also of the line break.
// False for comment lines and lines without '='.
inline bool split(char *line, char **key, char **value) {
    char *text = line;
    while (*text == ' ' || *text == '\t') text++;
    if (*text == '#' || *text == ';') return false;
    char *eq = strchr(text, '=');
    if (!eq) return false;
    *eq = 0;
    for (char *end = eq - 1; end >= text && (*end == ' ' || *end == '\t'); end--) *end = 0;
    char *after = eq + 1;
    while (*after == ' ' || *after == '\t') after++;
    after[strcspn(after, "\r\n")] = 0;
    for (char *end = after + strlen(after) - 1; end >= after && (*end == ' ' || *end == '\t'); end--) *end = 0;
    *key = text;
    *value = after;
    return true;
}

}  // namespace ini
