// The secret of this PC (device_key.h).
#define _CRT_RAND_S
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device_key.h"
#include "keyfile.h"
#include "net.h"

namespace device_key {

void init(const ot_host *host) {
    char path[300];
    wchar_t wide[300];
    uint8_t secret[32];
    snprintf(path, sizeof path, "%sdevice.key", host->data_dir);
    if (!keyfile::widen_path(path, wide, 300)) return;
    keyfile::result got = keyfile::read(wide, secret, nullptr, nullptr, keyfile::DEVICE);
    if (got != keyfile::OK) {  // a new one only costs another "yes" from the host
        for (int i = 0; i < 32; i += 4) {
            unsigned random;
            if (rand_s(&random)) return;
            memcpy(secret + i, &random, 4);
        }
        if (!keyfile::write(wide, secret, keyfile::DEVICE)) {
            host->log("[key] can't save device.key, servers will see another PC next time");
        } else if (got != keyfile::MISSING) {
            host->log("[key] device.key was damaged or from another Windows account, made a new one");
        }
    }
    net::set_device(secret);
    SecureZeroMemory(secret, sizeof secret);
}

}  // namespace device_key
