// Damage (docs/12): the wear fields live on the definition units (truck: `vehicle`, trailer: `trailer`), not on the physics
// actors. The game's telemetry getters (0x1405a3940 engine, ...) return clamp(wear + wear_unfixable, 0, 1) straight from them,
// and cargo damage is the trailer unit's +0x1b0 (getter 0x140882650).
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "damage.h"
#include "../game.h"

using namespace game;

static const ot_host *g_host;

// ---- game (1.61.3.1) ----
// core_vehicle (truck and trailer): wear per part, "unfixable" = what a service can't repair; wheels are array_t<float>
constexpr size_t CV_CHASSIS = 0x98, CV_CHASSIS_UNF = 0x9c, CV_WHEELS = 0xa0, CV_WHEELS_UNF = 0xc8;
// vehicle: engine, transmission, cabin; then the three unfixable parts
constexpr size_t VH_ENGINE = 0x1a0, VH_TRANS = 0x1a4, VH_CABIN = 0x1a8, VH_ENGINE_UNF = 0x1ac, VH_TRANS_UNF = 0x1b0,
                 VH_CABIN_UNF = 0x1b4;
// trailer (the next section of the chain is DEF_SLAVE_TRAILER)
constexpr size_t TR_CARGO_DAMAGE = 0x1b0, TR_BODY = 0x1c4, TR_BODY_UNF = 0x1c8;

void damage_init(const ot_host *host) { g_host = host; }

static void *safe_desc(void *unit) {
    __try {
        return unit_desc(unit);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The player's truck / first trailer definition (null if missing or not the expected class).
static void *truck_unit() {
    void *truck = local_truck();
    void *def = truck ? field<void *>(truck, VEH_DEF) : nullptr;
    return def && safe_desc(def) == game_addr(DESC_VEHICLE) ? def : nullptr;
}
static void *trailer_unit() {
    void *trailer = local_trailer();
    void *def = trailer ? field<void *>(trailer, VEH_DEF) : nullptr;
    return def && safe_desc(def) == game_addr(DESC_TRAILER) ? def : nullptr;
}

static int format_wheels(char *out, size_t out_size, void *def) {
    float *wear = field<float *>(def, CV_WHEELS + ARR_DATA), *wear_unf = field<float *>(def, CV_WHEELS_UNF + ARR_DATA);
    uint64_t count = field<uint64_t>(def, CV_WHEELS + ARR_SIZE), count_unf = field<uint64_t>(def, CV_WHEELS_UNF + ARR_SIZE);
    int len = 0;
    for (uint64_t i = 0; i < count && i < 16 && len < (int)out_size; i++)
        len += snprintf(out + len, out_size - len, "%s%.3f+%.3f", i ? " " : "", wear[i], i < count_unf ? wear_unf[i] : 0.0f);
    if (!count) len += snprintf(out + len, out_size - len, "-");
    return len;
}

static void log_core(const char *who, void *def) {
    char wheels[256];
    format_wheels(wheels, sizeof wheels, def);
    g_host->log("[core] damage: %s %p chassis %.3f+%.3f wheels [%s] (fixable+unfixable)", who, def, field<float>(def, CV_CHASSIS),
                field<float>(def, CV_CHASSIS_UNF), wheels);
}

static void cmd_damage() {
    void *truck = truck_unit();
    if (!truck) {
        g_host->log("[core] damage: no player truck");
    } else {
        g_host->log("[core] damage: truck %p engine %.3f+%.3f transmission %.3f+%.3f cabin %.3f+%.3f", truck,
                    field<float>(truck, VH_ENGINE), field<float>(truck, VH_ENGINE_UNF), field<float>(truck, VH_TRANS),
                    field<float>(truck, VH_TRANS_UNF), field<float>(truck, VH_CABIN), field<float>(truck, VH_CABIN_UNF));
        log_core("truck", truck);
    }
    void *trailer = trailer_unit();
    if (!trailer) {
        g_host->log("[core] damage: no trailer attached");
        return;
    }
    for (int i = 0; trailer && i < 4; i++, trailer = field<void *>(trailer, DEF_SLAVE_TRAILER)) {
        g_host->log("[core] damage: trailer[%d] %p body %.3f+%.3f cargo %.3f", i, trailer, field<float>(trailer, TR_BODY),
                    field<float>(trailer, TR_BODY_UNF), field<float>(trailer, TR_CARGO_DAMAGE));
        log_core(i ? "trailer(slave)" : "trailer", trailer);
    }
}

static void zero_wheels(void *def, size_t array) {
    float *wear = field<float *>(def, array + ARR_DATA);
    uint64_t count = field<uint64_t>(def, array + ARR_SIZE);
    for (uint64_t i = 0; wear && i < count && i < 64; i++) wear[i] = 0;
}
static void repair_core(void *def, bool unfixable_too) {
    field<float>(def, CV_CHASSIS) = 0;
    zero_wheels(def, CV_WHEELS);
    if (unfixable_too) {
        field<float>(def, CV_CHASSIS_UNF) = 0;
        zero_wheels(def, CV_WHEELS_UNF);
    }
}

static void cmd_repair(const char *args) {
    bool unfixable_too = !strstr(args, "fixable");
    bool all = !strstr(args, "truck") && !strstr(args, "trailer") && !strstr(args, "cargo");
    bool do_truck = all || strstr(args, "truck"), do_trailer = all || strstr(args, "trailer"), do_cargo = all || strstr(args, "cargo");
    if (do_truck) {
        void *truck = truck_unit();
        if (!truck) {
            g_host->log("[core] repair: no player truck");
        } else {
            field<float>(truck, VH_ENGINE) = field<float>(truck, VH_TRANS) = field<float>(truck, VH_CABIN) = 0;
            if (unfixable_too)
                field<float>(truck, VH_ENGINE_UNF) = field<float>(truck, VH_TRANS_UNF) = field<float>(truck, VH_CABIN_UNF) = 0;
            repair_core(truck, unfixable_too);
            g_host->log("[core] repair: truck %p%s", truck, unfixable_too ? "" : " (fixable only)");
        }
    }
    if (do_trailer || do_cargo) {
        void *trailer = trailer_unit();
        if (!trailer) g_host->log("[core] repair: no trailer attached");
        for (int i = 0; trailer && i < 4; i++, trailer = field<void *>(trailer, DEF_SLAVE_TRAILER)) {
            if (do_trailer) {
                field<float>(trailer, TR_BODY) = 0;
                if (unfixable_too) field<float>(trailer, TR_BODY_UNF) = 0;
                repair_core(trailer, unfixable_too);
            }
            if (do_cargo) field<float>(trailer, TR_CARGO_DAMAGE) = 0;
            g_host->log("[core] repair: trailer[%d] %p%s%s", i, trailer, do_trailer ? " body/chassis/wheels" : "",
                        do_cargo ? " cargo" : "");
        }
    }
    cmd_damage();
}

void damage_cmd(const char *line) {
    __try {
        if (!strncmp(line, "repair", 6)) cmd_repair(line + 6);
        else cmd_damage();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] damage: fault (0x%08lx)", GetExceptionCode());
    }
}
