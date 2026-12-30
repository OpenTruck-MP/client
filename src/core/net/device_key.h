// This PC's own secret (shared/device.h, PROTOCOL.md "Device key"), device.key in our data folder. Unlike the player key it's never
// exported, so somebody who got hold of a player key still can't act as staff on servers with --staff-devices. Game thread.
#pragma once
#include "../../common/ot_api.h"

namespace device_key {

void init(const ot_host *host);  // loads it or makes one, and gives it to net

}  // namespace device_key
