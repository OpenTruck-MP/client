// The player key on disk (identity.key and its backups). Protected with DPAPI: only this Windows account can open it, so a
// copied file is worth nothing. It can't stop a program that runs as the same user.
//   opentruck-key 2        cores from before this say the file is damaged and join without a key, they don't replace it
//   dpapi <hex>            CryptProtectData over the 32-byte seed
//   id <16 hex digits>     which key it is, readable even when Windows can't open it anymore
// device.key (device_key.h) is the same with "opentruck-device 1", so neither can be taken for the other.
// Exported files keep the old format, 64 hex digits, because they have to work on another PC.
#pragma once
#include <stdint.h>
#include <stdio.h>

namespace keyfile {

enum kind { PLAYER, DEVICE };
enum result {
    OK,
    MISSING,
    DAMAGED,
    LOCKED,  // good, but this Windows account can't open it (another account, Windows reinstalled or its password reset)
};
// Reads both formats. *plain (may be null): the file isn't protected. key_id (may be null): "" unless the file names it.
result read(const wchar_t *path, uint8_t seed[32], bool *plain = nullptr, char key_id[17] = nullptr, kind what = PLAYER);
// Writes a protected file next to `path`, reads it back, and only then replaces `path`. False: nothing changed.
bool write(const wchar_t *path, const uint8_t seed[32], kind what = PLAYER);
bool write_plain(FILE *out, const uint8_t seed[32]);  // the export format; closes `out`
void id_of(const uint8_t seed[32], char out[17]);
bool widen(const char *utf8, wchar_t *out, int size);
bool widen_path(const char *local, wchar_t *out, int size);  // our own data folder comes in the ANSI code page

}  // namespace keyfile
