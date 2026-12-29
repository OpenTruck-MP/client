// Release signing for the self-updater (docs/16). Same EdDSA (Monocypher) as the client's check in src/core/update.cpp.
//   ot_sign keygen <key file>        new secret key (refuses to overwrite); prints the public key for client/update_pubkey.txt
//   ot_sign pub <key file>           prints the public key
//   ot_sign sign <key file> <manifest.txt>     drops an old "sig" line, appends "sig <hex>" over everything before it
//   ot_sign verify <public hex> <manifest.txt>
// Keep the key file outside the repo: whoever has it can push code to every client with this public key built in.
#define _CRT_RAND_S  // rand_s for the key seed
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include "monocypher.h"
#include "shared/hex.h"


static bool read_all(const char *path, std::string *out) {
    FILE *in = fopen(path, "rb");
    if (!in) return false;
    char buf[4096];
    size_t got;
    out->clear();
    while ((got = fread(buf, 1, sizeof buf, in)) > 0) out->append(buf, got);
    fclose(in);
    return true;
}

static bool load_key(const char *path, uint8_t secret_key[64], uint8_t public_key[32]) {
    std::string key_file;
    uint8_t seed[32];
    if (!read_all(path, &key_file) || key_file.size() < 64 || !hex::decode(key_file.c_str(), 32, seed)) {
        fprintf(stderr, "can't read the key from %s\n", path);
        return false;
    }
    crypto_eddsa_key_pair(secret_key, public_key, seed);  // wipes seed
    return true;
}

int main(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "";
    uint8_t secret_key[64], public_key[32];
    char public_hex[65];
    if (!strcmp(cmd, "keygen") && argc == 3) {
        if (GetFileAttributesA(argv[2]) != INVALID_FILE_ATTRIBUTES) {
            fprintf(stderr, "%s exists; not overwriting it\n", argv[2]);
            return 1;
        }
        uint8_t seed[32];
        for (int i = 0; i < 32; i += 4) {
            unsigned random;
            if (rand_s(&random)) {
                fprintf(stderr, "no random source\n");
                return 1;
            }
            memcpy(seed + i, &random, 4);
        }
        char seed_hex[65];
        hex::encode(seed, 32, seed_hex);
        FILE *out = fopen(argv[2], "w");
        if (!out) {
            fprintf(stderr, "can't write %s\n", argv[2]);
            return 1;
        }
        fprintf(out, "%s\n# opentruck release signing key. SECRET: anyone with it can push updates to clients.\n", seed_hex);
        if (fclose(out)) {
            fprintf(stderr, "can't write %s\n", argv[2]);
            return 1;
        }
        crypto_eddsa_key_pair(secret_key, public_key, seed);
        hex::encode(public_key, 32, public_hex);
        printf("%s\n", public_hex);
        return 0;
    }
    if (!strcmp(cmd, "pub") && argc == 3) {
        if (!load_key(argv[2], secret_key, public_key)) return 1;
        hex::encode(public_key, 32, public_hex);
        printf("%s\n", public_hex);
        return 0;
    }
    if (!strcmp(cmd, "sign") && argc == 4) {
        if (!load_key(argv[2], secret_key, public_key)) return 1;
        std::string manifest;
        if (!read_all(argv[3], &manifest)) {
            fprintf(stderr, "can't read %s\n", argv[3]);
            return 1;
        }
        size_t sig_at = manifest.compare(0, 4, "sig ") ? manifest.find("\nsig ") : 0;
        if (sig_at != std::string::npos) manifest.resize(sig_at ? sig_at + 1 : 0);
        if (!manifest.empty() && manifest.back() != '\n') manifest += '\n';
        uint8_t signature[64];
        char signature_hex[129];
        crypto_eddsa_sign(signature, secret_key, (const uint8_t *)manifest.data(), manifest.size());
        crypto_wipe(secret_key, sizeof secret_key);
        hex::encode(signature, 64, signature_hex);
        manifest += "sig ";
        manifest += signature_hex;
        manifest += '\n';
        FILE *out = fopen(argv[3], "wb");
        if (!out || fwrite(manifest.data(), 1, manifest.size(), out) != manifest.size() || fclose(out)) {
            fprintf(stderr, "can't write %s\n", argv[3]);
            return 1;
        }
        hex::encode(public_key, 32, public_hex);
        printf("signed %s (public key %s)\n", argv[3], public_hex);
        return 0;
    }
    if (!strcmp(cmd, "verify") && argc == 4) {
        std::string manifest;
        uint8_t signature[64];
        if (strlen(argv[2]) != 64 || !hex::decode(argv[2], 32, public_key)) {
            fprintf(stderr, "public key: 64 hex digits\n");
            return 1;
        }
        if (!read_all(argv[3], &manifest)) {
            fprintf(stderr, "can't read %s\n", argv[3]);
            return 1;
        }
        size_t sig_at = manifest.find("\nsig ");
        if (sig_at == std::string::npos || manifest.size() < sig_at + 5 + 128 || !hex::decode(manifest.c_str() + sig_at + 5, 64, signature)) {
            fprintf(stderr, "no signature\n");
            return 1;
        }
        bool ok = crypto_eddsa_check(signature, public_key, (const uint8_t *)manifest.data(), sig_at + 1) == 0;
        printf("%s\n", ok ? "signature OK" : "signature BAD");
        return ok ? 0 : 1;
    }
    fprintf(stderr, "usage: ot_sign keygen <key file> | pub <key file> | sign <key file> <manifest.txt> | verify <public hex> <manifest.txt>\n");
    return 2;
}
