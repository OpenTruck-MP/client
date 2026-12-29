// The spawned vehicle (docs/03): definitions (game clone, or built from an accessory entry list), spawn/finalize/despawn,
// movement (circle, follow, net), wheels and steering, collision, and the draw/shadow detours that render it. Game thread
// (the detours run inside the game's own render calls).
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "../core_internal.h"
#include "../world/props.h"  // props_draw

using namespace game;

// ---- spawned vehicle (one for now) ----
spawn_state g_spawn_state = SP_NONE;
void *g_vehicle, *g_vehicle_def;
placement_t g_vehicle_place;
static double g_load_deadline;
bool g_spawn_clone;        // spawnmode clone|share (for the next spawn)
bool g_vehicle_def_owned;  // g_vehicle_def is our own clone (safe to release on despawn); false = shared with the local truck
bool g_update_tick = true; // call vfunc +0xa8 (update) every frame
static int g_info_countdown = -1; // frames until an automatic info dump

// Offset a placement by `metres` along its local +X (right) axis, keeping x/z inside the sector cell.
static placement_t offset_right(placement_t p, float metres) {
    float w = p.qw, x = p.qx, y = p.qy, z = p.qz;
    float right_x = 1 - 2 * (y * y + z * z), right_y = 2 * (x * y + w * z), right_z = 2 * (x * z - w * y);
    p.x += right_x * metres;
    p.y += right_y * metres;
    p.z += right_z * metres;
    while (p.x >= 512) { p.x -= 512; p.sx++; }
    while (p.x <= -512) { p.x += 512; p.sx--; }
    while (p.z >= 512) { p.z -= 512; p.sz++; }
    while (p.z <= -512) { p.z += 512; p.sz--; }
    return p;
}

void accessory_entry(void *acc, char *out, size_t out_size);

// Read-only: list the accessories of the local truck's definition (`defdump trailer [file]`: the coupled trailer's). With a file
// name, also write them in the ACCESSORIES entry format (one per line; `spawnlist` and `fake_client.py --accessories @file` /
// `--trailer-accessories @file` read it).
void cmd_defdump(const char *file) {
    bool trailer = file && !strncmp(file, "trailer", 7) && (file[7] == 0 || file[7] == ' ');
    if (trailer) file = file[7] ? file + 8 : nullptr;
    void *vehicle = trailer ? local_trailer() : local_truck();
    if (!vehicle) {
        g_host->log("[core] defdump: no local %s", trailer ? "trailer" : "truck");
        return;
    }
    void *def = field<void *>(vehicle, VEH_DEF);
    void *accs = (uint8_t *)def + DEF_ACCESSORIES;
    g_host->log("[core] defdump: def=%p class=%s refword=%08x plate='%s' accessories=%llu", def, desc_name(unit_desc(def)),
                field<uint32_t>(def, UNIT_REFWORD), str_get((uint8_t *)def + DEF_PLATE), (unsigned long long)arr_size(accs));
    FILE *out = nullptr;
    char path[MAX_PATH];
    if (file && *file) {
        if (strchr(file, ':') || file[0] == '\\' || file[0] == '/') snprintf(path, sizeof path, "%s", file);
        else snprintf(path, sizeof path, "%s%s", g_host->data_dir, file);
        out = fopen(path, "wt");
        if (!out) g_host->log("[core] defdump: can't write %s", path);
    }
    for (uint64_t i = 0; i < arr_size(accs) && i < 128; i++) {
        void *acc = arr_get(accs, i);
        char entry[224];
        accessory_entry(acc, entry, sizeof entry);
        g_host->log("[core]   [%llu] %p %-28s %s", (unsigned long long)i, acc, desc_name(unit_desc(acc)), entry);
        if (out) fprintf(out, "%s\n", entry);
    }
    if (out) {
        fclose(out);
        g_host->log("[core] defdump: wrote %s", path);
    }
}

// The game's own deep clone, vcall(u,+0x10)(u) (unit_base_clone.cpp, docs/03 "Generic clone"). SEH-guarded on its own so a
// fault only fails the spawn. Returns the clone with refcount 0, or null.
static void *game_clone(void *src, bool *faulted) {
    *faulted = false;
    __try {
        return vcall<void *>(src, V_UNIT_CLONE);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *faulted = true;
        return nullptr;
    }
}

// Deep copy of a local definition (`vehicle` or `trailer`, accessories included), owned by us (one reference, owner style).
void *clone_def(void *src, const def_kind &kind) {
    if (!src || IsBadReadPtr(src, kind.size)) {
        g_host->log("[core] clone: bad source def %p", src);
        return nullptr;
    }
    void *vtable = *(void **)src;
    void *clone_fn =
        (vtable && !IsBadReadPtr((uint8_t *)vtable + V_UNIT_CLONE, 8)) ? *(void **)((uint8_t *)vtable + V_UNIT_CLONE) : nullptr;
    // Only call into the unit (even the descriptor getter) when it is exactly the vtable/vfunc we read statically: a different
    // build or class would run unknown code.
    if (vtable != (void *)game_addr(kind.vtable) || clone_fn != (void *)game_addr(kind.clone_fn)) {
        g_host->log("[core] clone: src=%p vtable=%p (expect %p) clone fn=%p (expect %p): not the expected `%s` class; refusing", src,
                    vtable, game_addr(kind.vtable), clone_fn, game_addr(kind.clone_fn), kind.name);
        return nullptr;
    }
    void *desc = unit_desc(src);
    g_host->log("[core] clone: src=%p class=%s vtable=%p clone fn=%p refword=%08x accessories=%llu", src, desc_name(desc), vtable,
                clone_fn, field<uint32_t>(src, UNIT_REFWORD), (unsigned long long)arr_size((uint8_t *)src + DEF_ACCESSORIES));
    if (desc != (void *)game_addr(kind.desc)) {
        g_host->log("[core] clone: descriptor is not `%s`; refusing", kind.name);
        return nullptr;
    }
    bool faulted;
    void *def = game_clone(src, &faulted);
    if (faulted) {
        g_host->log("[core] clone: game clone FAULTED (possible leaked partial clone)");
        return nullptr;
    }
    if (!def) {
        g_host->log("[core] clone: game clone returned null (_clone_attributes_to failed)");
        return nullptr;
    }
    if (def == src || *(void **)def != (void *)game_addr(kind.vtable) || unit_desc(def) != (void *)game_addr(kind.desc)) {
        g_host->log("[core] clone: unexpected result %p (class %s); not using it (leaked)", def, desc_name(unit_desc(def)));
        return nullptr;
    }
    g_host->log("[core] clone: new def=%p refword=%08x (expect count 0)", def, field<uint32_t>(def, UNIT_REFWORD));
    addref(def);  // like a create_unit result; release() drops it on despawn
    void *src_accs = (uint8_t *)src + DEF_ACCESSORIES, *accs = (uint8_t *)def + DEF_ACCESSORIES;
    if (arr_size(accs) != arr_size(src_accs))
        g_host->log("[core] clone: WARNING accessory count %llu differs from source %llu", (unsigned long long)arr_size(accs),
                    (unsigned long long)arr_size(src_accs));
    for (uint64_t i = 0; i < arr_size(accs) && i < 64; i++) {
        void *acc = arr_get(accs, i);
        void *src_acc = i < arr_size(src_accs) ? arr_get(src_accs, i) : nullptr;
        if (!acc) {
            g_host->log("[core]   [%llu] null accessory", (unsigned long long)i);
            continue;
        }
        g_host->log("[core]   [%llu] %p (src %p) %-28s refword=%08x data_path='%s'%s", (unsigned long long)i, acc, src_acc,
                    desc_name(unit_desc(acc)), field<uint32_t>(acc, UNIT_REFWORD), str_get((uint8_t *)acc + ACC_PATH),
                    acc == src_acc ? "  SHARED?!" : "");
    }
    str_set((uint8_t *)def + DEF_PLATE, games::running().plate);
    g_host->log("[core] clone: def=%p refword=%08x plate='%s' accessories=%llu", def, field<uint32_t>(def, UNIT_REFWORD),
                str_get((uint8_t *)def + DEF_PLATE), (unsigned long long)arr_size(accs));
    return def;
}

// ---- a `vehicle` definition from a data_path list (docs/03 "Building a definition from data_paths") ----
// Entry format (docs/04 ACCESSORIES): data_path, then optional ";o=<wheel offset>" and ";p=<36 hex digits>" (paint job colours,
// six RGB bytes in attribute order mask_r, mask_g, mask_b, flake, flip, base).
// Full unit name ("cargo.moving_cont") with the game's own formatter FN_UNIT_NAME(string*, name id, unit*), on a stack string laid
// out like the online garage's (0x14137e890): {vtable 0x1421e0e30, char* buf, u32 len, u32 capacity 0x101, inline buffer}.
constexpr uint64_t VT_STACK_STRING = 0x1421e0e30;
struct name_string {
    void *vtable;
    char *buf;
    uint32_t len, capacity;
    char inline_buf[0x110];
};
static const char *unit_name(void *unit, name_string *out) {
    out->vtable = game_addr(VT_STACK_STRING);
    out->buf = out->inline_buf;
    out->len = 0;
    out->capacity = 0x101;
    out->inline_buf[0] = 0;
    game_fn<void(void *, uint32_t, void *)>(FN_UNIT_NAME)(out, field<uint32_t>(unit, UNIT_NAME_ID), unit);
    return out->buf ? out->buf : "";
}
static bool has_vtable(void *unit, uint64_t vtable) { return unit && *(void **)unit == (void *)game_addr(vtable); }

void accessory_entry(void *acc, char *out, size_t out_size) {
    int len = snprintf(out, out_size, "%s", str_get((uint8_t *)acc + ACC_PATH));
    if (len < 0 || (size_t)len >= out_size) return;
    if (has_vtable(acc, VT_WHEEL_ACC)) {
        len += snprintf(out + len, out_size - len, ";o=%u", field<uint16_t>(acc, WHEEL_OFFSET));
    } else if (has_vtable(acc, VT_PAINT_ACC) && (size_t)len + 40 < out_size) {
        len += snprintf(out + len, out_size - len, ";p=");
        const float *colors = (const float *)((uint8_t *)acc + PAINT_COLORS);
        for (int i = 0; i < 18; i++) {  // byte conversion: ceil(clamp(v, 0, 1) * 255)
            float v = colors[i] < 0 ? 0 : colors[i] > 1 ? 1 : colors[i];
            len += snprintf(out + len, out_size - len, "%02x", (unsigned)ceilf(v * 255.0f));
        }
    } else if (has_vtable(acc, VT_CARGO_ACC)) {  // the trailer's load (docs/04 ";k=")
        void *cargo_data = field<void *>(acc, CARGO_DATA);
        name_string name_buf;
        const char *name = cargo_data ? unit_name(cargo_data, &name_buf) : "";
        const float *hook = (const float *)((uint8_t *)acc + CARGO_HOOK), *dims = (const float *)((uint8_t *)acc + CARGO_DIMS);
        if (*name && !strchr(name, ';'))
            snprintf(out + len, out_size - len, ";k=%s;s=%llx;m=%u,%u,%u;h=%g,%g,%g;u=%g;n=%u;d=%g,%g,%g", name,
                     (unsigned long long)field<uint64_t>(acc, CARGO_SEED), field<uint32_t>(acc, CARGO_METHODS),
                     field<uint32_t>(acc, CARGO_METHODS + 4), field<uint32_t>(acc, CARGO_METHODS + 8), hook[0], hook[1], hook[2],
                     field<float>(acc, CARGO_UNITS), field<uint32_t>(acc, CARGO_MODELS), dims[0], dims[1], dims[2]);
    }
}

// One parsed accessory entry.
struct entry_fields {
    char path[224];
    int offset;
    bool paint;
    float color[18];
    bool cargo;  // ;k= and friends: a vehicle_cargo_accessory (the trailer's load)
    char cargo_name[96];
    uint64_t seed;
    uint32_t methods[3], models;
    float hook[3], units, dims[3];
};
static bool parse_entry(const char *entry, entry_fields *out) {
    out->offset = -1;
    out->paint = false;
    out->cargo = false;
    out->cargo_name[0] = 0;
    out->seed = 0;
    out->methods[0] = out->methods[1] = out->methods[2] = 0;
    out->models = 1;
    out->units = 1;
    out->hook[0] = out->hook[1] = out->hook[2] = 0;
    out->dims[0] = out->dims[1] = out->dims[2] = 0;
    size_t path_len = strcspn(entry, ";");
    if (!path_len || path_len >= sizeof out->path) return false;
    memcpy(out->path, entry, path_len);
    out->path[path_len] = 0;
    for (const char *f = strchr(entry, ';'); f; f = strchr(f + 1, ';')) {
        if (!strncmp(f, ";o=", 3)) {
            out->offset = atoi(f + 3);
        } else if (!strncmp(f, ";p=", 3) && strspn(f + 3, "0123456789abcdefABCDEF") >= 36) {
            for (int i = 0; i < 18; i++) {
                char hex[3] = {f[3 + 2 * i], f[4 + 2 * i], 0};
                out->color[i] = (float)strtoul(hex, nullptr, 16) / 255.0f;
            }
            out->paint = true;
        } else if (!strncmp(f, ";k=", 3)) {
            size_t len = strcspn(f + 3, ";");
            if (len && len < sizeof out->cargo_name) {
                memcpy(out->cargo_name, f + 3, len);
                out->cargo_name[len] = 0;
                out->cargo = true;
            }
        } else if (!strncmp(f, ";s=", 3)) {
            out->seed = strtoull(f + 3, nullptr, 16);
        } else if (!strncmp(f, ";m=", 3)) {
            sscanf(f + 3, "%u,%u,%u", &out->methods[0], &out->methods[1], &out->methods[2]);
        } else if (!strncmp(f, ";h=", 3)) {
            sscanf(f + 3, "%f,%f,%f", &out->hook[0], &out->hook[1], &out->hook[2]);
        } else if (!strncmp(f, ";u=", 3)) {
            out->units = (float)atof(f + 3);
        } else if (!strncmp(f, ";n=", 3)) {
            out->models = (uint32_t)strtoul(f + 3, nullptr, 10);
        } else if (!strncmp(f, ";d=", 3)) {
            sscanf(f + 3, "%f,%f,%f", &out->dims[0], &out->dims[1], &out->dims[2]);
        }
    }
    return true;
}

// Fresh accessory of a known class with data_path set; null (and logged) if the class or the path don't check out.
static void *new_accessory(uint64_t desc, uint64_t vtable, const char *path) {
    void *acc = create_unit(desc);
    if (!acc) {
        g_host->log("[core] look: create_unit(%llx) returned null", (unsigned long long)desc);
        return nullptr;
    }
    if (!has_vtable(acc, vtable)) {  // leaked rather than released through a vtable we haven't checked
        g_host->log("[core] look: accessory %p has vtable %p, expected %p; not using it", acc, *(void **)acc, game_addr(vtable));
        return nullptr;
    }
    addref(acc, false);  // plain ref: 0x140667e10 adds the owner one (+0x20000001); an owner-style ref here made it look owned twice
    str_set((uint8_t *)acc + ACC_PATH, path);
    return acc;
}
static void *accessory_data(void *acc) { return game_fn<void *(void *)>(FN_ACC_GET_DATA)(acc); }

// One accessory for `entry`: a game clone of the local truck's accessory with the same data_path when there is one (keeps addon
// slots/hookups and colours), else a fresh unit whose class follows the resolved data's class, like the game's accept checks
// (vtable +0x68). Returns an owned reference, or null.
static void *make_accessory(const entry_fields &entry, void *local_accs, bool *used, bool *from_local) {
    *from_local = false;
    uint64_t local_count = local_accs ? arr_size(local_accs) : 0;
    for (uint64_t i = 0; i < local_count && i < 128; i++) {
        void *local_acc = arr_get(local_accs, i);
        if (used[i] || !local_acc || _stricmp(str_get((uint8_t *)local_acc + ACC_PATH), entry.path)) continue;
        void *desc = unit_desc(local_acc);
        if (!desc_is(desc, DESC_VEH_ACC)) continue;
        void *copy = vcall<void *>(local_acc, V_UNIT_CLONE);
        if (!copy || copy == local_acc || unit_desc(copy) != desc) {
            g_host->log("[core] look: clone of local accessory %p failed (%p)", local_acc, copy);
            return nullptr;
        }
        addref(copy, false);  // plain, see new_accessory
        used[i] = true;
        *from_local = true;
        if (!accessory_data(copy)) {
            g_host->log("[core] look: cloned '%s' has no data", entry.path);
            release(copy);
            return nullptr;
        }
        return copy;
    }
    void *acc = new_accessory(DESC_VEH_ACC, VT_VEH_ACC, entry.path);  // the base class accepts any accessory_data: a probe
    if (!acc) return nullptr;
    void *data = accessory_data(acc);
    if (!data) {
        g_host->log("[core] look: '%s' doesn't resolve (missing def/mod, or not an accessory)", entry.path);
        release(acc);
        return nullptr;
    }
    void *data_desc = unit_desc(data);
    uint64_t desc = 0, vtable = 0;
    if (desc_is(data_desc, DESC_ADDON_DATA)) {
        desc = DESC_ADDON_ACC;
        vtable = VT_ADDON_ACC;
    } else if (desc_is(data_desc, DESC_PAINT_DATA)) {
        desc = DESC_PAINT_ACC;
        vtable = VT_PAINT_ACC;
    } else if (desc_is(data_desc, DESC_WHEEL_DATA) || desc_is(data_desc, DESC_RIM_DATA)) {
        desc = DESC_WHEEL_ACC;
        vtable = VT_WHEEL_ACC;
    } else if (!desc_is(data_desc, DESC_ACC_DATA)) {  // e.g. a unit_proxy: the class can't be told, so don't guess
        g_host->log("[core] look: '%s' resolved to class %s; refusing", entry.path, desc_name(data_desc));
        release(acc);
        return nullptr;
    }
    if (!desc && entry.cargo) {
        // the load: cargo accessories accept any accessory_data (vtable +0x68 = the base 0x140904f20), so the class comes from the
        // wire. cargo_data (volatile_link_ptr +0x40) is found by its unit name; unknown cargo (e.g. a mod) -> plain accessory, no load.
        const char *cargo_name = entry.cargo_name;
        void *cargo_data = game_fn<void *(const char *const *)>(FN_FIND_UNIT)(&cargo_name);
        if (!cargo_data || !desc_is(unit_desc(cargo_data), DESC_CARGO_DATA)) {
            g_host->log("[core] look: cargo '%s' not found here (%p); the trailer comes without its load", entry.cargo_name, cargo_data);
            return acc;
        }
        void *cargo = new_accessory(DESC_CARGO_ACC, VT_CARGO_ACC, entry.path);
        if (!cargo) return acc;
        release(acc);
        addref(cargo_data, false);  // link_ptr: a plain reference, like the clone's link handler (0x1401490f0)
        field<void *>(cargo, CARGO_DATA) = cargo_data;
        field<uint64_t>(cargo, CARGO_SEED) = entry.seed;
        for (int k = 0; k < 3; k++) field<uint32_t>(cargo, CARGO_METHODS + 4 * k) = entry.methods[k];
        memcpy((uint8_t *)cargo + CARGO_HOOK, entry.hook, sizeof entry.hook);
        field<float>(cargo, CARGO_UNITS) = entry.units;
        field<uint32_t>(cargo, CARGO_MODELS) = entry.models;
        memcpy((uint8_t *)cargo + CARGO_DIMS, entry.dims, sizeof entry.dims);
        if (!accessory_data(cargo)) {
            g_host->log("[core] look: cargo accessory '%s' has no data", entry.path);
            release(cargo);
            return nullptr;
        }
        return cargo;
    }
    if (!desc) return acc;  // plain vehicle_accessory (chassis, cabin, engine, ...)
    release(acc);
    acc = new_accessory(desc, vtable, entry.path);
    if (!acc) return nullptr;
    if (!accessory_data(acc)) {
        g_host->log("[core] look: '%s' rejected by %s", entry.path, desc_name(game_addr(desc)));
        release(acc);
        return nullptr;
    }
    return acc;
}

// Build our own definition from a remote's entry list (NUL-separated, `count` entries).
// Truck: a game clone of OUR `vehicle` definition (the one `spawnmode clone` spawns, tested) with its accessory list swapped for
// one accessory unit per entry (tested on two PCs 2026-10-11).
// Trailer: a fresh `trailer` unit: the receiver may have no trailer to clone, and a clone would bring its
// own slave sections; `trailer_definition` (+0x1a0) is linked to entry 0 of game_ctrl+0x438 with a plain ref.
// Null on any failure (logged); the caller falls back.
static void *build_def_inner(const char *list, int count, bool trailer) {
    void *local_vehicle = local_truck();
    void *local_def = nullptr, *def = nullptr;
    if (!trailer) {
        local_def = local_vehicle ? field<void *>(local_vehicle, VEH_DEF) : nullptr;
        if (!local_def || !has_vtable(local_def, VT_VEHICLE)) {
            g_host->log("[core] look: no local `vehicle` definition to start from");
            return nullptr;
        }
        def = clone_def(local_def);  // addref'd, plate set
        if (!def) return nullptr;
    } else {
        void *local_trl = local_trailer();
        // only a source of accessories to clone
        local_def = (local_trl && is_trailer_actor(local_trl)) ? field<void *>(local_trl, VEH_DEF) : nullptr;
        if (local_def && !has_vtable(local_def, VT_TRAILER)) local_def = nullptr;
        void *ctrl = game_ctrl();
        if (!ctrl || !field<uint64_t>(ctrl, CTRL_TRAILER_DEFS + 8) || !field<void **>(ctrl, CTRL_TRAILER_DEFS)[0]) {
            g_host->log("[core] look: game_ctrl has no trailer_def entries; can't build a trailer");
            return nullptr;
        }
        def = create_unit(DESC_TRAILER);
        if (!def || !has_vtable(def, VT_TRAILER)) {
            g_host->log("[core] look: create_unit(trailer) gave %p; not using it", def);
            return nullptr;
        }
        addref(def);  // ours, owner style (released like a clone on removal)
        void *trailer_data = field<void **>(ctrl, CTRL_TRAILER_DEFS)[0];
        addref(trailer_data, false);
        field<void *>(def, TRL_DEF_LINK) = trailer_data;
        str_set((uint8_t *)def + DEF_PLATE, games::running().plate);
    }
    void *local_accs = local_def ? field<void *>(local_def, DEF_ACTIVE_ACCS) : nullptr;  // the list the game uses (0x140667f50)
    void *accs = field<void *>(def, DEF_ACTIVE_ACCS);
    if (!accs || IsBadReadPtr(accs, 0x20)) {
        g_host->log("[core] look: clone has no accessory list (%p)", accs);
        release(def);
        return nullptr;
    }
    // empty it with the game's owner_ptr array remove (0x140673990, as the wheel validator removes accessories), last first
    for (int guard = 0; arr_size(accs) && guard < 256; guard++) {
        void **last = field<void **>(accs, ARR_DATA) + (arr_size(accs) - 1);
        game_fn<void *(void *, void ***)>(FN_ACC_ARRAY_REMOVE)(accs, &last);
    }
    if (arr_size(accs)) {
        g_host->log("[core] look: couldn't empty the cloned list");
        release(def);
        return nullptr;
    }
    bool used[128] = {false};
    struct wheel_counter {  // next wheel offset per accessory type
        uint64_t token;
        int next;
    } counters[16];
    int counter_count = 0, wheels = 0, cloned = 0, made = 0;
    const char *entry_text = list;
    for (int i = 0; i < count; i++, entry_text += strlen(entry_text) + 1) {
        entry_fields entry;
        if (!parse_entry(entry_text, &entry)) {
            g_host->log("[core] look: bad entry %d '%.80s'", i, entry_text);
            release(def);
            return nullptr;
        }
        if (!file_exists(entry.path)) {  // never hand the game a def file it doesn't have (docs/04 "Input validation")
            g_host->log("[core] look: '%s' isn't in the game's files (a mod we don't have?); not using this list", entry.path);
            release(def);
            return nullptr;
        }
        bool from_local;
        void *acc = make_accessory(entry, local_accs, used, &from_local);
        if (!acc) {
            release(def);
            return nullptr;
        }
        cloned += from_local;
        if (has_vtable(acc, VT_WHEEL_ACC)) {
            wheels++;
            int offset = entry.offset;
            if (offset < 0) {
                // No offset on the wire (a bare path list): number them like the game's wheel validator (0x1408707b0) renumbers a
                // short set: 0, 2, 4, ... per accessory type, in list order. Type = the last token of the data unit's name (f_tire,
                // r_hub, ...), read with 0x14012be90 like the validator does.
                void *data = accessory_data(acc);
                uint64_t token = 0;
                if (data)
                    game_fn<uint64_t *(uint64_t *, uint32_t, void *)>(FN_UNIT_NAME_TOKEN)(&token, field<uint32_t>(data, UNIT_NAME_ID),
                                                                                          data);
                int c = 0;
                while (c < counter_count && counters[c].token != token) c++;
                if (c == counter_count && counter_count < 16) {
                    counters[counter_count].token = token;
                    counters[counter_count++].next = 0;
                }
                offset = c < 16 ? counters[c].next : 0;
                if (c < 16) counters[c].next += 2;
            }
            field<uint16_t>(acc, WHEEL_OFFSET) = (uint16_t)offset;
        }
        if (entry.paint && has_vtable(acc, VT_PAINT_ACC)) memcpy((uint8_t *)acc + PAINT_COLORS, entry.color, sizeof entry.color);
        // Owner push (reserve, owner addref, store). Not 0x140667e10: tested in-game it doesn't add a
        // reference of its own, so releasing ours afterwards freed the accessory while the list still pointed at it.
        uint64_t before = arr_size(accs);
        arr_push(accs, acc);
        release_plain(acc);  // drop our temporary ref only; the list's owner ref keeps it alive (and intact)
        g_host->log("[core] look:   [%d] %-28s %s refword %08x list %llu->%llu %s", i, desc_name(unit_desc(acc)),
                    from_local ? "(ours)" : "(new) ", field<uint32_t>(acc, UNIT_REFWORD), (unsigned long long)before,
                    (unsigned long long)arr_size(accs), entry_text);
        if (arr_size(accs) != before + 1 || (field<uint32_t>(acc, UNIT_REFWORD) & REF_COUNT_MASK) != 1 ||
            !(field<uint32_t>(acc, UNIT_REFWORD) & REF_ALIVE) || !accessory_data(acc)) {
            g_host->log("[core] look: push didn't take; not using this definition");
            release(def);
            return nullptr;
        }
        made++;
    }
    if (!wheels && !trailer) {
        // A definition without wheel accessories lost the GPU device in an earlier test (docs/03 "In-game results").
        g_host->log("[core] look: no wheel accessories in the list; not using it");
        release(def);
        return nullptr;
    }
    g_host->log("[core] look: built %s def %p with %d accessories (%d wheels, %d cloned from ours, %d new)",
                trailer ? "trailer" : "truck", def, made, wheels, cloned, made - cloned);
    return def;
}

static bool g_build_disabled;  // a built definition faulted while loading: use the plain clone from now on (until the next build)
static bool g_vehicle_def_built;  // the current g_vehicle_def came from build_def

void *build_def(const char *list, int count, bool trailer) {
    if (!list || count <= 0) return nullptr;
    if (g_build_disabled) {
        g_host->log("[core] look: disabled after a load fault this session; using the plain clone");
        return nullptr;
    }
    if (count > 128) {
        g_host->log("[core] look: %d entries is too many", count);
        return nullptr;
    }
    __try {
        return build_def_inner(list, count, trailer);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] look: FAULT while building the definition (partial units leaked)");
        return nullptr;
    }
}

// ---- movement (the spawned truck is teleported every frame) ----
move_mode g_move = MV_HOLD;
double g_circle_x, g_circle_y, g_circle_z, g_circle_radius = 20, g_circle_speed = 5, g_circle_angle;
static double g_last_tick_time, g_last_tick_dt;
double g_follow_distance = 15;
trail_point g_trail[4096];
// network-driven vehicle (glue further down, "network")
uint16_t g_net_player;           // remote player shown by our (single) spawned vehicle; 0 = none
bool g_net_hidden;               // parked + not drawn (remote left and the definition is shared, so no despawn)
static float g_net_steer;               // remote veh+0x690, used instead of the bicycle-model estimate
bool g_net_have_steer, g_net_have_trailer_pose;
bool g_net_have_lights;          // remote's lamp word (STATE extras) is applied to veh+0x2a0
static uint32_t g_net_lights;
placement_t g_net_trailer_place; // remote trailer pose for this frame
int g_trail_head, g_trail_count; // ring buffer, newest at head-1

static void move_circle(double t) {
    double dt = g_last_tick_time ? t - g_last_tick_time : 0;
    g_circle_angle += dt * g_circle_speed / g_circle_radius;
    double x = g_circle_x + g_circle_radius * cos(g_circle_angle), z = g_circle_z + g_circle_radius * sin(g_circle_angle);
    float q[4];
    yaw_quat(3.14159265358979 - g_circle_angle, q);  // tangent of increasing angle
    g_vehicle_place = from_world(x, g_circle_y, z, q[0], q[1], q[2], q[3]);
}

static void move_follow() {
    placement_t local;
    void *truck = local_truck();
    if (!truck || !vcall<bool>(truck, V_GET_PLACEMENT, &local)) return;
    trail_point point = {world_x(local), (double)local.y, world_z(local), local.qw, local.qx, local.qy, local.qz};
    bool moved = true;
    if (g_trail_count) {
        const trail_point &last = g_trail[(g_trail_head + 4095) & 4095];
        moved = !(hypot(point.x - last.x, point.z - last.z) < 0.25);
    }
    if (moved) {
        g_trail[g_trail_head] = point;
        g_trail_head = (g_trail_head + 1) & 4095;
        if (g_trail_count < 4096) g_trail_count++;
    }
    // walk back along the trail until `g_follow_distance` metres of path are covered
    double covered = 0;
    for (int i = 1; i < g_trail_count; i++) {
        const trail_point &a = g_trail[(g_trail_head - i) & 4095];
        const trail_point &b = g_trail[(g_trail_head - i - 1) & 4095];
        double segment = sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
        if (covered + segment >= g_follow_distance) {
            double t = segment > 0 ? (g_follow_distance - covered) / segment : 0;  // 0 = a, 1 = b
            float sign = (a.qw * b.qw + a.qx * b.qx + a.qy * b.qy + a.qz * b.qz) < 0 ? -1.f : 1.f;
            float qw = (float)(a.qw + (sign * b.qw - a.qw) * t), qx = (float)(a.qx + (sign * b.qx - a.qx) * t);
            float qy = (float)(a.qy + (sign * b.qy - a.qy) * t), qz = (float)(a.qz + (sign * b.qz - a.qz) * t);
            float len = sqrtf(qw * qw + qx * qx + qy * qy + qz * qz);
            g_vehicle_place = from_world(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, qw / len, qx / len,
                                         qy / len, qz / len);
            return;
        }
        covered += segment;
    }
    // trail shorter than the follow distance: stay put until the player has driven far enough
}

static void move_net(double t) {
    net::pose remote;
    if (!g_net_player || !net::sample(g_net_player, t, &remote)) return;  // hold until the first state
    g_vehicle_place = from_world(remote.pos[0], remote.pos[1], remote.pos[2], remote.q[0], remote.q[1], remote.q[2], remote.q[3]);
    g_net_steer = remote.steer;
    g_net_have_steer = true;
    g_net_have_trailer_pose = remote.trailer;
    g_net_have_lights = remote.extras;
    g_net_lights = remote.lights;
    static uint32_t logged_lights = 0xffffffff;
    static uint8_t logged_horns = 0xff;
    const uint32_t blinkers = LAMP_BLINK_LEFT | LAMP_BLINK_RIGHT;
    if (remote.extras && ((remote.lights & ~blinkers) != logged_lights || remote.horns != logged_horns)) {  // not every blink
        g_host->log("[core] net: remote lights %08x horns %u", remote.lights, remote.horns);
        logged_lights = remote.lights & ~blinkers;
        logged_horns = remote.horns;
    }
    if (remote.trailer)
        g_net_trailer_place = from_world(remote.trailer_pos[0], remote.trailer_pos[1], remote.trailer_pos[2], remote.trailer_q[0],
                                         remote.trailer_q[1], remote.trailer_q[2], remote.trailer_q[3]);
}

// ---- wheels + steering, derived from how the placement moved since the last frame ----
static placement_t g_prev_vehicle_place;
bool g_have_prev_place;
static float g_steer;
float g_steer_sign = 1.0f;
static bool g_logged_wheels;     // reset on reload so the new fields get logged
int g_wheel_debug_frames; // frames left to log wheel values around the update
uint32_t g_forced_lamps;
bool g_force_lamps;       // experiment: write veh+0x2a0 every frame

// Wheel spin: wheel[i] = (frame_us * 1e-6 / veh+0x238) * v_forward / radius[i], into (veh+0x150)+0x170.
static void animate_wheels(double dt) {
    if (!g_have_prev_place || dt <= 1e-4) {
        g_prev_vehicle_place = g_vehicle_place;
        g_have_prev_place = true;
        return;
    }
    double forward_x, forward_z, prev_forward_x, prev_forward_z;
    quat_forward(g_vehicle_place, &forward_x, &forward_z);
    quat_forward(g_prev_vehicle_place, &prev_forward_x, &prev_forward_z);
    double dx = world_x(g_vehicle_place) - world_x(g_prev_vehicle_place),
           dz = world_z(g_vehicle_place) - world_z(g_prev_vehicle_place);
    double speed = (dx * forward_x + dz * forward_z) / dt;  // signed forward speed, m/s
    double yaw = atan2(-forward_x, -forward_z), prev_yaw = atan2(-prev_forward_x, -prev_forward_z), dyaw = yaw - prev_yaw;
    while (dyaw > 3.14159265) dyaw -= 6.2831853;
    while (dyaw < -3.14159265) dyaw += 6.2831853;
    g_prev_vehicle_place = g_vehicle_place;

    // steering: the remote's own value when networked, else a bicycle model (wheelbase ~4.5 m, full lock ~0.6 rad); smoothed
    if (g_move == MV_NET && g_net_have_steer) {
        g_steer += (g_net_steer - g_steer) * 0.3f;
    } else if (fabs(speed) > 0.3) {
        double target = g_steer_sign * atan(4.5 * (dyaw / dt) / speed) / 0.6;
        if (target > 1) target = 1;
        if (target < -1) target = -1;
        g_steer += (float)((target - g_steer) * 0.15);
    }
    field<float>(g_vehicle, VEH_STEER) = g_steer;

    void *wheels = field<void *>(g_vehicle, VEH_WHEELS);
    float spin_divisor = field<float>(g_vehicle, VEH_SPIN_DIVISOR);
    uint64_t frame_us = *(uint64_t *)game_addr(FRAME_US);
    if (!wheels || spin_divisor <= 0) return;
    float *spin = field<float *>(wheels, WHEELS_SPIN);
    uint64_t spin_count = field<uint64_t>(wheels, WHEELS_SPIN_COUNT);
    void *def = field<void *>(g_vehicle, VEH_DEF);
    float *radii = field<float *>(def, DEF_WHEEL_RADII);
    uint64_t radius_count = field<uint64_t>(def, DEF_WHEEL_RADII_COUNT);
    if (!g_logged_wheels) {
        g_logged_wheels = true;
        g_host->log("[core] wheels: n=%llu radii=%llu (r0=%.3f) veh+0x238=%.4f frame_us=%llu angles=%llu k=%.5f",
                    (unsigned long long)spin_count, (unsigned long long)radius_count, radius_count ? radii[0] : 0.5f,
                    spin_divisor, (unsigned long long)frame_us, (unsigned long long)field<uint64_t>(wheels, WHEELS_ANGLE_COUNT),
                    field<float>(wheels, WHEELS_ANGLE_SCALE));
    }
    if (!spin || spin_count > 32) return;
    float k = (float)(frame_us * 1e-6) / spin_divisor;
    for (uint64_t i = 0; i < spin_count; i++)
        spin[i] = k * (float)speed / (i < radius_count && radii[i] > 0.05f ? radii[i] : 0.5f);

    // integrate the per-wheel speeds into the rotation angles the wheel models use (W+0x308, count W+0x310)
    float *angles = field<float *>(wheels, WHEELS_ANGLE);
    uint64_t angle_count = field<uint64_t>(wheels, WHEELS_ANGLE_COUNT);
    float angle_scale = field<float>(wheels, WHEELS_ANGLE_SCALE);
    if (angles)
        for (uint64_t i = 0; i < spin_count && i < angle_count; i++)
            angles[i] = fmodf(angles[i] - spin[i] * angle_scale, 6.2831855f);
    // ...and pose the steering from veh+0x690 through the wheel helper: 0x14085dd10(helper, steer, is_truck=1)
    void *helper = field<void *>(g_vehicle, VEH_STEER_HELPER);
    if (helper) game_fn<void(void *, float, uint8_t)>(FN_POSE_STEERING)(helper, g_steer, 1);
}

void cmd_move(const char *args) {
    if (g_spawn_state != SP_LIVE) {
        g_host->log("[core] move: nothing spawned");
        return;
    }
    char mode[16] = {0};
    double first = 0, second = 0;
    int count = sscanf(args, "%15s %lf %lf", mode, &first, &second);
    if (count >= 1 && !strcmp(mode, "circle")) {  // circle [radius] [speed]
        placement_t local;
        if (!read_local(&local)) return;
        if (count >= 2 && first > 2) g_circle_radius = first;
        if (count >= 3 && second > 0) g_circle_speed = second;
        g_circle_x = world_x(local);
        g_circle_y = local.y;
        g_circle_z = world_z(local);
        // start from where the truck is now
        g_circle_angle = atan2(world_z(g_vehicle_place) - g_circle_z, world_x(g_vehicle_place) - g_circle_x);
        g_last_tick_time = 0;
        g_move = MV_CIRCLE;
        g_host->log("[core] move circle: centre (%.1f, %.1f) radius %.1f m speed %.1f m/s", g_circle_x, g_circle_z, g_circle_radius,
                    g_circle_speed);
    } else if (count >= 1 && !strcmp(mode, "follow")) {  // follow [distance]
        if (count >= 2 && first > 3) g_follow_distance = first;
        // seed the trail with the spawned truck's spot so it starts from where it is, then the player's path
        g_trail_count = 0;
        g_trail_head = 0;
        trail_point point = {world_x(g_vehicle_place), (double)g_vehicle_place.y, world_z(g_vehicle_place),
                             g_vehicle_place.qw, g_vehicle_place.qx, g_vehicle_place.qy, g_vehicle_place.qz};
        g_trail[g_trail_head++] = point;
        g_trail_count = 1;
        g_move = MV_FOLLOW;
        g_host->log("[core] move follow: %.1f m behind along your path", g_follow_distance);
    } else if (count >= 1 && !strcmp(mode, "park")) {  // hold at <first> m right, <second> m forward of the player, same heading
        placement_t local;
        if (!read_local(&local)) return;
        double forward_x, forward_z;
        local = offset_right(local, (float)first);
        float w = local.qw, x = local.qx, y = local.qy, z = local.qz;  // forward = local -Z
        forward_x = -2.0 * (x * z + w * y);
        double forward_y = -2.0 * (y * z - w * x);
        forward_z = -(1.0 - 2.0 * (x * x + y * y));
        g_vehicle_place = from_world(world_x(local) + forward_x * second, local.y + forward_y * second,
                                     world_z(local) + forward_z * second, w, x, y, z);
        g_move = MV_HOLD;
        log_place("move park", g_vehicle_place);
    } else if (count >= 1 && !strcmp(mode, "stop")) {
        g_move = MV_HOLD;
        g_host->log("[core] move stop");
    } else {
        g_host->log("[core] move: circle [radius] [speed] | follow [distance] | stop");
    }
}

// (b) spawn, then finalize once the load is done.
// `list`/`count`: an accessory entry list (a remote player's, or `spawnlist`) to build the definition from; on failure the plain
// clone of ours is used instead. Without a list, spawnmode decides (share/clone).
void cmd_spawn(float side, const char *list, int count) {
    if (g_spawn_state != SP_NONE) {
        g_host->log("[core] already spawned; despawn first");
        return;
    }
    void *truck = local_truck();
    if (!truck) {
        g_host->log("[core] spawn: no local truck");
        return;
    }
    placement_t local;
    if (!read_local(&local)) return;
    g_vehicle_place = offset_right(local, side);
    log_place("spawn at", g_vehicle_place);

    // share (default): reuse the local truck's full definition; despawn is then unsafe (crashed ~2.6 s later).
    // clone: the game's deep clone of that definition (accessories included), owned by us; despawn releases it.
    if (list) {
        g_host->log("[core] spawn: building the definition from %d accessory entries", count);
        g_vehicle_def = build_def(list, count);  // addref'd
        g_vehicle_def_built = g_vehicle_def != nullptr;
        if (!g_vehicle_def) {
            g_host->log("[core] spawn: build failed; falling back to a clone of our truck");
            g_vehicle_def = clone_def(field<void *>(truck, VEH_DEF));
        }
        if (!g_vehicle_def) {
            g_host->log("[core] spawn: clone failed too; not spawning");
            return;
        }
        g_vehicle_def_owned = true;
    } else {
        g_vehicle_def_built = false;
        if (g_spawn_clone) {
            g_vehicle_def = clone_def(field<void *>(truck, VEH_DEF));  // already addref'd
            if (!g_vehicle_def) {
                g_host->log("[core] spawn: clone failed; not spawning (use spawnmode share)");
                return;
            }
            g_vehicle_def_owned = true;
        } else {
            g_vehicle_def_owned = false;
            g_vehicle_def = field<void *>(truck, VEH_DEF);
            addref(g_vehicle_def, false);
        }
    }
    g_host->log("[core] spawn: def=%p (%s)", g_vehicle_def, g_vehicle_def_owned ? "clone" : "shared");
    g_host->log("[core] spawn: create_unit(game_physics_vehicle)");
    g_vehicle = create_unit(DESC_PHYSICS_VEHICLE);
    if (!g_vehicle) {
        g_host->log("[core] spawn: create_unit returned null");
        release(g_vehicle_def);
        g_vehicle_def = nullptr;
        return;
    }
    addref(g_vehicle);
    g_host->log("[core] spawn: veh=%p vtable=%p, calling set_data", g_vehicle, *(void **)g_vehicle);
    vcall<void>(g_vehicle, V_SET_DATA, g_vehicle_def, TRUCK_LOAD_FLAGS);
    g_host->log("[core] spawn: set_data ok, load state %u; loading", field<uint32_t>(g_vehicle, VEH_LOAD_STATE));
    g_spawn_state = SP_LOADING;
    g_load_deadline = 0;
}

// Per-body step after load (truck and trailer). Argument types: +0x190 gets
// (edx=0, xmm2=0.0f, r9=&zero12) and +0x1c0 gets xmm1=0.0f, so the 0s must be passed as floats, not integers.
void freeze_body(void *body) {
    g_host->log("[core] finalize: body %p", body);
    uint8_t zero[16] = {0};
    vcall<void>(body, V_BODY_INIT_190, (uint32_t)0, 0.0f, (void *)zero);
    vcall<void>(body, V_BODY_INIT_1C0, 0.0f);
    game_fn<void(void *, uint32_t)>(FN_BODY_GROUP)(body, BODY_GROUP_ID);
    void **shapes = field<void **>(body, BODY_SHAPES);
    uint64_t shape_count = field<uint64_t>(body, BODY_SHAPE_COUNT);
    for (uint64_t i = 0; i < shape_count && i < 64; i++) vcall<void>(shapes[i], V_SHAPE_INIT);
}

// Collision of our spawned vehicles with everything else (docs/03 "Collision"): each vehicle holds arrays
// of physics_shape_t* (array_t: data +8, size +0x10); a shape's vfunc +0x08 enables it, +0x10 disables it. Off = "ghost": you
// drive through them. Our vehicles are kinematic (teleported), so with collision on they act like walls; real pushing is planned.
constexpr pv_off VEHICLE_SHAPES_1{0x13c8}, VEHICLE_SHAPES_2{0x13f0};  // physics_vehicle only
constexpr vs_off TRAILER_SHAPES_1{0xfd0}, TRAILER_SHAPES_2{0x10a8};   // physics_trailer only
bool g_collision = true;
static void set_shapes_enabled(void *arr, bool on) {
    void **shapes = field<void **>(arr, ARR_DATA);
    uint64_t count = field<uint64_t>(arr, ARR_SIZE);
    for (uint64_t i = 0; shapes && i < count && i < 256; i++)
        if (shapes[i]) vcall<void>(shapes[i], on ? V_SHAPE_ENABLE : V_SHAPE_DISABLE);
}
bool set_collision(void *vehicle, bool on) {
    __try {
        for (int depth = 0; vehicle && depth < 4; depth++) {
            static const vs_off COMMON_SHAPE_ARRAYS[] = {{0x40}, {0xb0}, {0xed0}, {0xf00}, {0xf88}};
            for (size_t offset : COMMON_SHAPE_ARRAYS) set_shapes_enabled((uint8_t *)vehicle + offset, on);
            void *desc = unit_desc(vehicle);
            if (desc_is(desc, DESC_PHYSICS_VEHICLE_BASE)) {
                set_shapes_enabled((uint8_t *)vehicle + VEHICLE_SHAPES_1, on);
                set_shapes_enabled((uint8_t *)vehicle + VEHICLE_SHAPES_2, on);
            }
            if (!desc_is(desc, DESC_PHYSICS_TRAILER_BASE)) break;
            set_shapes_enabled((uint8_t *)vehicle + TRAILER_SHAPES_1, on);
            set_shapes_enabled((uint8_t *)vehicle + TRAILER_SHAPES_2, on);
            vehicle = field<void *>(vehicle, TRL_NEXT);  // chained trailer parts
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void finalize_spawn() {
    void *ctrl = game_ctrl();
    g_host->log("[core] finalize: vfunc +0x80");
    vcall<void>(g_vehicle, V_FINALIZE, g_vehicle_def, TRUCK_LOAD_FLAGS);
    g_host->log("[core] finalize: pre-add 0x140870520");
    game_fn<void(void *)>(FN_VEH_PRE_ADD)(g_vehicle);
    field<uint8_t>(g_vehicle, VEH_PRE_ADD_BYTE) = 0;
    g_host->log("[core] finalize: game_ctrl_add_vehicle");
    game_fn<void(void *, void *)>(FN_CTRL_ADD_VEHICLE)(ctrl, g_vehicle);
    void *bodies[2] = {field<void *>(g_vehicle, VEH_CHASSIS), field<void *>(g_vehicle, VEH_CABIN)};
    for (void *body : bodies)
        if (body) freeze_body(body);
    g_host->log("[core] finalize: set_placement");
    vcall<void>(g_vehicle, V_SET_PLACEMENT, (const placement_t *)&g_vehicle_place);
    g_spawn_state = SP_LIVE;
    g_info_countdown = 30;
    g_host->log("[core] spawn complete");
    if (!g_collision) apply_collision("new truck");
}

// One step of the load (pump, or finalize once loaded) under SEH: returns false if the game faulted on our vehicle.
uintptr_t g_fault_ip, g_fault_addr;
uint32_t g_fault_code;
int fault_filter(EXCEPTION_POINTERS *info) {
    g_fault_code = info->ExceptionRecord->ExceptionCode;
    g_fault_ip = (uintptr_t)info->ExceptionRecord->ExceptionAddress;
    g_fault_addr =
        info->ExceptionRecord->NumberParameters >= 2 ? (uintptr_t)info->ExceptionRecord->ExceptionInformation[1] : 0;
    return EXCEPTION_EXECUTE_HANDLER;
}
static bool load_step_guarded() {
    __try {
        if (vcall<bool>(g_vehicle, V_IS_LOADED)) finalize_spawn();
        else vcall<void>(g_vehicle, V_PUMP);
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        return false;
    }
}

// The world went away (main menu, loading another save): the game freed our vehicles' bodies along with it, so forget them
// without calling any game code on them (leaked). The net slot respawns the remote once we're back in.
static void drop_world_vehicles(const char *why) {
    if (g_spawn_state == SP_NONE && g_trailer_state == SP_NONE) return;
    g_host->log("[core] %s; dropping vehicle %p%s without game calls (leaked)", why, g_vehicle,
                g_trailer_state != SP_NONE ? " and trailer" : "");
    g_spawn_state = SP_NONE;
    g_trailer_state = SP_NONE;
    g_vehicle = g_vehicle_def = nullptr;
    g_trailer = g_trailer_def = nullptr;
    g_vehicle_def_owned = false;
    g_vehicle_def_built = false;
    g_net_hidden = false;
}

static void tick_live(const ot_state *s);
static bool tick_live_guarded(const ot_state *s) {
    __try {
        tick_live(s);
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        return false;
    }
}

void tick_spawn(const ot_state *s) {
    // A changed or missing local truck means the world was torn down or reloaded (game_ctrl itself survives the main menu).
    // Seen 2026-10-11: quit to menu + load freed our truck's physics body and set_placement crashed on it (VA 0x14166be7d).
    static void *world_truck;
    void *truck = build_ok() ? local_truck() : nullptr;
    if (truck != world_truck) {
        g_host->log("[core] local truck %p -> %p", world_truck, truck);
        if (world_truck) drop_world_vehicles("local truck changed");
        world_truck = truck;
    }
    if (g_spawn_state == SP_LOADING) {
        if (game_ctrl() == nullptr) {
            g_host->log("[core] profile unloaded while loading; dropping");
            g_spawn_state = SP_NONE;
            return;
        }
        if (g_load_deadline == 0) g_load_deadline = s->time_s + 30;
        if (!load_step_guarded()) {
            // Don't release or remove anything: the game's state for this vehicle is unknown after a fault. Leak it, stop
            // touching it, and keep the core (and the game) running.
            g_host->log("[core] FAULT %08x while loading vehicle %p (load state %u) at game VA %llx, data address %llx; dropped and "
                        "leaked",
                        g_fault_code, g_vehicle, field<uint32_t>(g_vehicle, VEH_LOAD_STATE),
                        (unsigned long long)(g_fault_ip - module_base + 0x140000000ull), (unsigned long long)g_fault_addr);
            if (g_vehicle_def_built) {
                g_build_disabled = true;
                g_host->log("[core] look: building from accessory lists is OFF until the next core build");
            }
            g_spawn_state = SP_NONE;
            g_vehicle = g_vehicle_def = nullptr;
            g_vehicle_def_owned = false;
            g_vehicle_def_built = false;
            return;
        }
        if (g_spawn_state != SP_LOADING) return;
        if (s->time_s > g_load_deadline) {
            g_host->log("[core] load timed out (state %u); releasing", field<uint32_t>(g_vehicle, VEH_LOAD_STATE));
            release(g_vehicle);
            release(g_vehicle_def);  // shared def: drops our non-owner ref; clone: frees it
            g_vehicle = g_vehicle_def = nullptr;
            g_spawn_state = SP_NONE;
            g_vehicle_def_owned = false;
        }
    } else if (g_spawn_state == SP_LIVE) {
        if (game_ctrl() == nullptr) {
            g_host->log("[core] profile unloaded; dropping vehicle%s", g_trailer_state != SP_NONE ? " and trailer" : "");
            g_spawn_state = SP_NONE;
            g_trailer_state = SP_NONE;
            return;
        }
        if (!tick_live_guarded(s)) {
            g_host->log("[core] FAULT %08x updating vehicle %p at game VA %llx, data address %llx", g_fault_code, g_vehicle,
                        (unsigned long long)(g_fault_ip - module_base + 0x140000000ull), (unsigned long long)g_fault_addr);
            drop_world_vehicles("vehicle update faulted");
        }
    }
}

static void tick_live(const ot_state *s) {
    if (!s->paused) {
        if (g_move == MV_CIRCLE) move_circle(s->time_s);
        else if (g_move == MV_FOLLOW) move_follow();
        else if (g_move == MV_NET) move_net(s->time_s);
    }
    g_last_tick_dt = g_last_tick_time ? s->time_s - g_last_tick_time : 0;
    g_last_tick_time = s->time_s;
    vcall<void>(g_vehicle, V_SET_PLACEMENT, (const placement_t *)&g_vehicle_place);  // re-applied every frame
    if (!s->paused) animate_wheels(g_last_tick_dt);
    if (g_force_lamps) field<uint32_t>(g_vehicle, VEH_LAMPS) = g_forced_lamps;
    else if (g_move == MV_NET && g_net_have_lights)  // remote lamps; keep our own update bit
        field<uint32_t>(g_vehicle, VEH_LAMPS) = (g_net_lights & ~LAMP_UPDATE) | (field<uint32_t>(g_vehicle, VEH_LAMPS) & LAMP_UPDATE);
    if (g_update_tick) {  // clear the update bit of veh+0x2a0 around the update when the vehicle is near
        uint32_t lamps = field<uint32_t>(g_vehicle, VEH_LAMPS);
        field<uint32_t>(g_vehicle, VEH_LAMPS) = lamps & ~LAMP_UPDATE;
        float *spin = g_wheel_debug_frames ? field<float *>(field<void *>(g_vehicle, VEH_WHEELS), WHEELS_SPIN) : nullptr;
        float spin_before = spin ? spin[0] : 0, steer_before = field<float>(g_vehicle, VEH_STEER);
        vcall<void>(g_vehicle, V_UPDATE);
        if (spin && g_wheel_debug_frames-- > 0)
            g_host->log("[core] wheeldbg: spin[0] before update %.4f after %.4f | steer before %.3f after %.3f", spin_before, spin[0],
                        steer_before, field<float>(g_vehicle, VEH_STEER));
        field<uint32_t>(g_vehicle, VEH_LAMPS) = (field<uint32_t>(g_vehicle, VEH_LAMPS) & ~LAMP_UPDATE) | (lamps & LAMP_UPDATE);
    }
    if (g_info_countdown > 0 && --g_info_countdown == 0) cmd_info();
    tick_trailer(s);  // after the truck so the hitch follows this frame's truck placement
}

// (e) render: detour the function that draws the local truck + trailer, 0x140799cc0(slot, ctx) (docs/03 section 5),
// and draw our vehicle with the same vcall the game uses: vcall(veh,+0x300)(veh, ctx, flag, lod=0).
constexpr uint64_t FN_DRAW_PLAYER_VEHICLES = 0x140799cc0, FN_SHADOW_PASS = 0x140484630;
inline_hook g_draw_hook;
static void (*g_draw_orig)(void *, void *);
volatile bool g_draw_on, g_draw_fault;
unsigned g_draw_calls;
static const uint8_t DRAW_PROLOGUE[14] = {0x48, 0x89, 0x74, 0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x42, 0x18};

static void draw_ours(void *ctx) {
    void *camera = field<void *>(game_ctrl(), CTRL_CAMERA);
    uint32_t saved = camera ? field<uint32_t>(camera, CAM_EXTERIOR) : 0;
    if (camera) field<uint32_t>(camera, CAM_EXTERIOR) = 1;  // forced to 1 around the draw
    vcall<bool>(g_vehicle, V_DRAW, ctx, (uint8_t)0, (uint64_t)0);
    if (camera) field<uint32_t>(camera, CAM_EXTERIOR) = saved;
}

// The game draws the player's trailer in the same function with the same call (0x140799dba:
// vcall(slot+0xc8,+0x300)(trailer, ctx, flag, 0)). Own fault flag, so a
// trailer fault doesn't stop the truck from drawing.
static void draw_trailer(void *ctx) {
    void *camera = field<void *>(game_ctrl(), CTRL_CAMERA);
    uint32_t saved = camera ? field<uint32_t>(camera, CAM_EXTERIOR) : 0;
    if (camera) field<uint32_t>(camera, CAM_EXTERIOR) = 1;
    vcall<bool>(g_trailer, V_DRAW, ctx, (uint8_t)0, (uint64_t)0);
    if (camera) field<uint32_t>(camera, CAM_EXTERIOR) = saved;
}

static void draw_detour(void *slot, void *ctx) {
    g_draw_orig(slot, ctx);
    props_draw(ctx);  // world props (docs/07); own fault flag, independent of the spawned vehicle
    if (!g_draw_on || g_draw_fault || g_spawn_state != SP_LIVE || !g_vehicle || g_net_hidden || !game_ctrl()) return;
    __try {
        draw_ours(ctx);
        g_draw_calls++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_draw_fault = true;  // logged from the frame callback (no I/O in the render path)
    }
    if (g_trailer_state != SP_LIVE || !g_trailer || g_trailer_draw_fault) return;
    __try {
        draw_trailer(ctx);
        g_trailer_draw_calls++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_trailer_draw_fault = true;
    }
}

// Shadows: detour the shadow pass 0x140484630(game_ctrl, a2, a3) (docs/03 section 5). For the local truck it does
// vcall(veh,+0x158)(veh, a2, *a3, fade) behind the gates below; we repeat the gates and the call for ours after the original.
inline_hook g_shadow_hook;
static void (*g_shadow_orig)(void *, void *, void **);
volatile bool g_shadow_fault, g_shadow_off;
unsigned g_shadow_calls;
static const uint8_t SHADOW_PROLOGUE[15] = {0x40, 0x55, 0x56, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xE9, 0x4D, 0x8B, 0xF0};
constexpr uint64_t CVAR_SHADOW_GATE = 0x142d5abb0;          // cvar the pass checks first (FN_CVAR_INT(cvar) < 1: no shadows)
constexpr size_t PASS_MASK = 0x18;                          // u64 bit mask of the pass (pass_args[0])
constexpr uint64_t PASS_SHADOW_BITS = 0x980000000003fc0full;  // the pass casts shadows
constexpr uint64_t PASS_NO_PLAYER_BITS = 0x180000000001fc00ull; // the pass skips the player's vehicles
constexpr size_t PASS_ARGS_FLAGS = 8;                       // u8 in the argument block; bit 0 skips the player's vehicles

// Returns the fade value, or a negative number when this pass shouldn't get vehicle shadows (the game's gates for the player's
// truck and trailer, 0x140484630).
static float shadow_gate(void *ctrl, void **pass_args) {
    if (game_fn<int(void *)>(FN_CVAR_INT)(game_addr(CVAR_SHADOW_GATE)) < 1) return -1;  // cvar gate at the top of the pass
    void *pass = pass_args[0];
    uint64_t mask = field<uint64_t>(pass, PASS_MASK);
    if (!(mask & PASS_SHADOW_BITS)) return -1;                                                           // no shadow bits
    if ((field<uint8_t>(pass_args, PASS_ARGS_FLAGS) & 1) || (mask & PASS_NO_PLAYER_BITS)) return -1;  // player-vehicle gate
    return 1.0f + (1.0f - field<float>(ctrl, CTRL_SHADOW_F9A8)) * field<float>(field<void *>(ctrl, CTRL_ENVIRONMENT), ENV_RAIN) *
                      (field<float>(field<void *>(ctrl, CTRL_SHADOW_OBJ), SHADOW_OBJ_F154) - 1.0f);
}

static void shadow_detour(void *ctrl, void *shadow_ctx, void **pass_args) {
    g_shadow_orig(ctrl, shadow_ctx, pass_args);
    if (!g_draw_on || g_shadow_off || g_spawn_state != SP_LIVE || !g_vehicle || g_net_hidden || !ctrl || !pass_args) return;
    float fade = -1;
    if (!g_shadow_fault) {
        __try {
            fade = shadow_gate(ctrl, pass_args);
            if (fade >= 0) {
                vcall<void>(g_vehicle, V_SHADOW, shadow_ctx, pass_args[0], fade);
                g_shadow_calls++;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_shadow_fault = true;
            return;
        }
    }
    // the game shadows the player's trailer right after the truck with the same arguments (0x1404846f7..0x14048470f)
    if (fade < 0 || g_trailer_state != SP_LIVE || !g_trailer || g_trailer_shadow_fault) return;
    __try {
        vcall<void>(g_trailer, V_SHADOW, shadow_ctx, pass_args[0], fade);
        g_trailer_shadow_calls++;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_trailer_shadow_fault = true;
    }
}

void hook_on() {
    if (g_draw_hook.target) {
        g_host->log("[core] draw hook already installed");
        return;
    }
    void *trampoline =
        g_draw_hook.install(game_addr(FN_DRAW_PLAYER_VEHICLES), DRAW_PROLOGUE, sizeof DRAW_PROLOGUE, (void *)draw_detour);
    if (!trampoline) {
        g_host->log("[core] draw hook: prologue bytes differ or install failed; not hooked");
        return;
    }
    g_draw_orig = (void (*)(void *, void *))trampoline;
    g_draw_fault = false;
    g_draw_on = true;
    g_host->log("[core] draw hook installed at %p (trampoline %p)", game_addr(FN_DRAW_PLAYER_VEHICLES), trampoline);
    trampoline = g_shadow_hook.install(game_addr(FN_SHADOW_PASS), SHADOW_PROLOGUE, sizeof SHADOW_PROLOGUE, (void *)shadow_detour);
    if (!trampoline) {
        g_host->log("[core] shadow hook: prologue bytes differ or install failed; no shadows");
        return;
    }
    g_shadow_orig = (void (*)(void *, void *, void **))trampoline;
    g_shadow_fault = false;
    g_host->log("[core] shadow hook installed at %p", game_addr(FN_SHADOW_PASS));
}

void hook_off() {
    g_draw_on = false;
    if (g_shadow_hook.target) {
        g_shadow_hook.remove();
        g_host->log("[core] shadow hook removed (shadow calls so far: %u)", g_shadow_calls);
    }
    if (!g_draw_hook.target) return;
    g_draw_hook.remove();
    g_host->log("[core] draw hook removed (draw calls so far: %u)", g_draw_calls);
}

// (d) remove
void cmd_despawn() {
    if (g_spawn_state == SP_NONE) {
        g_host->log("[core] nothing spawned");
        return;
    }
    // Decided by how THIS vehicle's definition was made, not by the current spawnmode.
    if (!g_vehicle_def_owned) {
        g_host->log("[core] despawn refused: shared definition (crashes the game); restart instead");
        return;
    }
    void *local_vehicle = local_truck();
    if (local_vehicle && field<void *>(local_vehicle, VEH_DEF) == g_vehicle_def) {
        g_host->log("[core] despawn refused: def %p is the local truck's definition after all", g_vehicle_def);
        return;
    }
    trailer_remove("truck despawn");  // trailer before the truck
    void *ctrl = game_ctrl();
    if (ctrl) {
        g_host->log("[core] despawn: game_ctrl_remove_vehicle");
        game_fn<void(void *, void *)>(FN_CTRL_REMOVE_VEHICLE)(ctrl, g_vehicle);
    }
    // docs/03 (d): release = vcall(u,+0x08) + lock dec, free via 0x1400fd290 at 0. The vehicle goes first (it holds its own
    // reference to the definition at +0x1f8); our reference on the clone is the last one we know of, so this should free the
    // clone and, through its owner_ptr_array, its cloned accessories. Untested in-game.
    g_host->log("[core] despawn: release veh %p (refword %08x)", g_vehicle, field<uint32_t>(g_vehicle, UNIT_REFWORD));
    release(g_vehicle);
    g_host->log("[core] despawn: release cloned def %p (refword %08x before)", g_vehicle_def,
                field<uint32_t>(g_vehicle_def, UNIT_REFWORD));
    release(g_vehicle_def);
    g_vehicle = g_vehicle_def = nullptr;
    g_spawn_state = SP_NONE;
    g_vehicle_def_owned = false;
    g_host->log("[core] despawned");
}

// Read-only diagnostics for the trailer load (cargo accessory): its fields, the cargo_data unit, how to find it again by name.
constexpr uint64_t FN_PATH_CACHE_FIND = 0x14048e550;  // unit* (game_ctrl*, string_view* path): the game's path cache lookup
constexpr ctrl_off GAME_CTRL_SCAN_END{0x4748};         // how far cargodump looks for {data, size} arrays in game_ctrl
static void cargodump_inner() {
    void *trailer = local_trailer();
    if (!trailer || !is_trailer_actor(trailer)) {
        g_host->log("[core] cargodump: no trailer");
        return;
    }
    void *def = field<void *>(trailer, VEH_DEF);
    void *accs = field<void *>(def, DEF_ACTIVE_ACCS);
    for (uint64_t i = 0; i < arr_size(accs) && i < 64; i++) {
        void *acc = arr_get(accs, i);
        if (!desc_is(unit_desc(acc), DESC_CARGO_ACC)) continue;
        void *cargo_data = field<void *>(acc, CARGO_DATA);
        float *hook = (float *)((uint8_t *)acc + CARGO_HOOK);
        g_host->log("[core] cargodump: [%llu] %p path='%s' cargo_data=%p (%s, refword %08x) seed=%llx load=%u lash=%u gear=%u "
                    "hook=(%.3f %.3f %.3f) units=%.3f models=%u dims=(%.3f %.3f %.3f)",
                    (unsigned long long)i, acc, str_get((uint8_t *)acc + ACC_PATH), cargo_data,
                    cargo_data ? desc_name(unit_desc(cargo_data)) : "-", cargo_data ? field<uint32_t>(cargo_data, UNIT_REFWORD) : 0,
                    (unsigned long long)field<uint64_t>(acc, CARGO_SEED), field<uint32_t>(acc, CARGO_METHODS),
                    field<uint32_t>(acc, CARGO_METHODS + 4), field<uint32_t>(acc, CARGO_METHODS + 8), hook[0], hook[1], hook[2],
                    field<float>(acc, CARGO_UNITS), field<uint32_t>(acc, CARGO_MODELS), field<float>(acc, CARGO_DIMS),
                    field<float>(acc, CARGO_DIMS + 4), field<float>(acc, CARGO_DIMS + 8));
        if (!cargo_data) continue;
        name_string name_buf;
        g_host->log("[core] cargodump:   cargo_data full name '%s' (name id %08x)", unit_name(cargo_data, &name_buf),
                    field<uint32_t>(cargo_data, UNIT_NAME_ID));
        // (b) arrays in game_ctrl ({data, size} pairs) that contain this cargo_data unit
        void *ctrl = game_ctrl();
        for (size_t offset = 0; offset + 0x10 <= GAME_CTRL_SCAN_END; offset += 8) {
            void **data = field<void **>(ctrl, offset);
            uint64_t size = field<uint64_t>(ctrl, offset + 8);
            if (!data || size == 0 || size > 20000 || IsBadReadPtr(data, size * 8)) continue;
            for (uint64_t k = 0; k < size; k++)
                if (data[k] == cargo_data) {
                    g_host->log("[core] cargodump:   found in game_ctrl+0x%llx[%llu] of %llu", (unsigned long long)offset,
                                (unsigned long long)k, (unsigned long long)size);
                    break;
                }
        }
        // (a) the path cache with /def/cargo/<token>.sii
        char path[160];
        const char *name = name_buf.buf ? name_buf.buf : "";
        snprintf(path, sizeof path, "/def/cargo/%s.sii", strncmp(name, "cargo.", 6) ? name : name + 6);
        struct {
            const char *buf;
            uint64_t len;
        } path_view = {path, strlen(path)};
        void *by_path = game_fn<void *(void *, void *)>(FN_PATH_CACHE_FIND)(ctrl, &path_view);
        g_host->log("[core] cargodump:   path cache '%s' -> %p (%s)%s", path, by_path, by_path ? desc_name(unit_desc(by_path)) : "-",
                    by_path == cargo_data ? " SAME UNIT" : "");
        const char *name_ref = name;
        void *by_name = game_fn<void *(const char *const *)>(FN_FIND_UNIT)(&name_ref);
        g_host->log("[core] cargodump:   find_unit('%s') -> %p%s", name, by_name, by_name == cargo_data ? " SAME UNIT" : "");
    }
}
void cmd_cargodump() {
    __try {
        cargodump_inner();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] cargodump: FAULT");
    }
}

// `spawnlist <file> [metres right]`: spawn with a definition built from an entry file (one per line, as `defdump <file>` writes).
void cmd_spawnlist(const char *args) {
    char name[MAX_PATH] = {0}, path[MAX_PATH];
    float side = 6.0f;
    if (sscanf(args, "%259s %f", name, &side) < 1) {
        g_host->log("[core] spawnlist <file> [metres right]");
        return;
    }
    if (strchr(name, ':') || name[0] == '\\' || name[0] == '/') snprintf(path, sizeof path, "%s", name);
    else snprintf(path, sizeof path, "%s%s", g_host->data_dir, name);
    FILE *in = fopen(path, "rt");
    if (!in) {
        g_host->log("[core] spawnlist: can't open %s", path);
        return;
    }
    static char list[128 * 224];
    int count = 0, used = 0;
    char line[256];
    while (count < 128 && fgets(line, sizeof line, in)) {
        line[strcspn(line, "\r\n")] = 0;
        size_t len = strlen(line);
        if (!len || line[0] == '#' || len >= 224) continue;
        memcpy(list + used, line, len + 1);
        used += (int)len + 1;
        count++;
    }
    fclose(in);
    g_host->log("[core] spawnlist: %d entries from %s", count, path);
    if (count) cmd_spawn(side, list, count);
}
