// A remote's trailer in rv mode (docs/05 "Trailers in rv mode"): a remote_trailer_u under the slot's rv, linked into the MP
// object tree and coupled to the truck's physics; spawned and despawned for vehicle/remotes.cpp and rv_despawn. Game thread.
#include <windows.h>
#include <string.h>

#include "../core_internal.h"

using namespace game;

// ---- the remote's trailer as a remote_trailer_u under the rv (docs/05 "Trailers in rv mode") ----
// The game links a trailer with mp_object attach 0x141614c20, which ends in the netobj's on_parent_changed (0x1409dc0c0) calling
// the MP manager (0x14160a120, netobj+0x08: null for us in single player). So we link the tree by hand BEFORE vt+0x20: add_trailer
// (0x14079b650) then sees a towed trailer (flag 0x80 clear) and never lists it in ctrl+0xb0 itself. After the model is built we
// run the two hooks attach would have: truck rv vt+0xe8 (0x1409d4dc0, "children changed") and trailer rv vt+0xe0(null)
// (0x140b27c00: joins its physics to the truck's, 0x1409d8fd0, and raises the legs).
static bool rv_trailer_create_guarded(rv_slot &slot, int i, const placement_t *place, void *owner_manager) {
    __try {
        uint32_t id[2] = {0x00020000u | (uint32_t)(RV_OWNER + i), 0};  // same owner as the truck, object index 2
        uint8_t *netobj = game_fn<uint8_t *(void *, void *)>(FN_TRL_NETOBJ_NEW)(owner_manager, id);
        if (!netobj) {
            g_host->log("[core] rv[%d]: trailer factory returned null", i);
            return false;
        }
        if (*(void **)netobj != (void *)game_addr(VT_NETOBJ_TRAILER)) {
            g_host->log("[core] rv[%d]: trailer netobj %p has vtable %p, not the trailer's; leaking it untouched", i, netobj,
                        *(void **)netobj);
            return false;
        }
        slot.trailer_netobj = netobj;
        field<uint8_t>(netobj, NETOBJ_STATE) = 1;
        memcpy(netobj + NETOBJ_PREV_PLACE, place, sizeof *place);
        memcpy(netobj + NETOBJ_PLACE, place, sizeof *place);
        field<uint8_t>(netobj, NETOBJ_PLACE_DIRTY) = 2;
        field<int64_t>(netobj, NETOBJ_PREV_TS) = field<int64_t>(netobj, NETOBJ_TS) = rv_net_time();
        field<uint32_t>(netobj, NETOBJ_STATUS) |= NETOBJ_DEF_READY;  // definition "built" + "parsed": the deferred build never runs
        field<void *>(netobj, NETOBJ_CHILD) = nullptr;
        field<uint8_t *>(netobj, NETOBJ_PARENT) = slot.netobj;  // tree link (mp_object attach, without its manager call)
        field<void *>(netobj, NETOBJ_SIBLING) = field<void *>(slot.netobj, NETOBJ_CHILD);
        field<uint8_t *>(slot.netobj, NETOBJ_CHILD) = netobj;
        vcall<void>(netobj, V_NETOBJ_ADD, RV_LOCAL);  // 0x140b20830 -> add_trailer + the def link at +0x298
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        rv_log_fault("trailer create");
        return false;
    }
}
// Push the trailer definition's accessories into the trailer rv's definition (+0x298 link = rv+0x278), build the model
// (vt+0x68, 0x140b26ed0), then couple it. False = not usable (the caller despawns it).
static bool rv_trailer_build_guarded(rv_slot &slot, int i, void *src_accs) {
    __try {
        uint8_t *trailer_rv = field<uint8_t *>(slot.trailer_netobj, NETOBJ_RV), *def = field<uint8_t *>(slot.trailer_netobj, NETOBJ_DEF);
        uint8_t *rv = field<uint8_t *>(slot.netobj, NETOBJ_RV);
        void *accs = def ? field<void *>(def, DEF_ACTIVE_ACCS) : nullptr;
        void *accs_vtable = accs && !IsBadReadPtr(accs, 0x18) ? *(void **)accs : nullptr;
        if (!trailer_rv || !rv || !accs_vtable || (uintptr_t)accs_vtable < module_base ||
            (uintptr_t)accs_vtable > module_base + GAME_IMAGE_SIZE) {
            g_host->log("[core] rv[%d]: trailer rv %p / definition %p / array %p not as expected", i, trailer_rv, def, accs);
            return false;
        }
        uint64_t count = arr_size(src_accs);
        for (uint64_t k = 0; k < count; k++)
            if (void *acc = arr_get(src_accs, k)) arr_push(accs, acc);
        vcall<void>(trailer_rv, V_RV_BUILD_MODEL);
        uint8_t *trailer_phys = field<uint8_t *>(trailer_rv, RV_PHYS);
        g_host->log("[core] rv[%d]: trailer built from %llu accessories: model %p phys %p chassis %p flags %04x", i,
                    (unsigned long long)count, field<void *>(trailer_rv, RV_MODEL), trailer_phys,
                    field<void *>(trailer_rv, RVT_CHASSIS), field<uint16_t>(trailer_rv, RV_FLAGS));
        // the trailer reader (0x140b25e30) dereferences the chassis accessory without a check
        if (!field<void *>(trailer_rv, RV_MODEL) || !trailer_phys || !field<void *>(trailer_rv, RVT_CHASSIS)) return false;
        vcall<void>(rv, V_RV_CHILDREN_CHANGED);                          // truck rv: rv+0x25c = 1
        vcall<void>(trailer_rv, V_RV_PARENT_CHANGED, (void *)nullptr);  // trailer rv: hitch physics, legs up, flag 0x80 off
        uint8_t *phys = field<uint8_t *>(rv, RV_PHYS);
        g_host->log("[core] rv[%d]: trailer coupled: truck phys %p -> trailer %p, trailer -> towing %p, flags %04x", i, phys,
                    phys ? field<void *>(phys, PHYS_TRAILER) : nullptr, field<void *>(trailer_phys, PHYS_TOWING),
                    field<uint16_t>(trailer_rv, RV_FLAGS));
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        rv_log_fault("trailer build");
        return false;
    }
}
// Teardown, in the order detach (0x141614ca0) + trailer remove would run: unhook the physics join first (the truck's physics
// keeps a raw pointer to the trailer's, phys+0x20), unlink the tree, tell the truck (netobj vt+0xd8 -> rv vt+0xf0 0x1409d4dd0),
// then netobj vt+0x28 (0x140b20890: unlink from the ctrl, destroys the rv) + vt+0x00 (delete).
static bool rv_trailer_destroy_guarded(rv_slot &slot) {
    __try {
        uint8_t *netobj = slot.trailer_netobj, *trailer_rv = field<uint8_t *>(netobj, NETOBJ_RV),
                *rv = field<uint8_t *>(slot.netobj, NETOBJ_RV);
        uint8_t *trailer_phys = trailer_rv ? field<uint8_t *>(trailer_rv, RV_PHYS) : nullptr,
                *phys = rv ? field<uint8_t *>(rv, RV_PHYS) : nullptr;
        if (phys && trailer_phys && field<uint8_t *>(phys, PHYS_TRAILER) == trailer_phys)
            game_fn<void(void *, void *)>(FN_PHYS_SET_TRAILER)(phys, nullptr);
        if (trailer_phys) field<void *>(trailer_phys, PHYS_TOWING) = nullptr;
        if (field<uint8_t *>(netobj, NETOBJ_PARENT) == slot.netobj) {
            uint8_t **link = (uint8_t **)(slot.netobj + NETOBJ_CHILD);
            for (int guard = 0; *link && guard < 16; guard++, link = (uint8_t **)(*link + NETOBJ_SIBLING))
                if (*link == netobj) {
                    *link = field<uint8_t *>(netobj, NETOBJ_SIBLING);
                    break;
                }
            field<void *>(netobj, NETOBJ_PARENT) = nullptr;
            field<void *>(netobj, NETOBJ_SIBLING) = nullptr;
            vcall<void>(slot.netobj, V_NETOBJ_CHILD_REMOVED, netobj);
        }
        vcall<void>(netobj, V_NETOBJ_REMOVE, RV_LOCAL);
        vcall<void *>(netobj, V_DESTROY, 1u);
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        rv_log_fault("trailer despawn");
        return false;
    }
}
void rv_trailer_despawn(int i, const char *why) {
    rv_slot &slot = g_rv_slots[i];
    if (!slot.trailer_netobj) return;
    uint8_t *rvc = rv_ctrl();
    uint64_t before = rvc ? field<uint64_t>(rvc, RVC_TRAILER_COUNT) : 0;
    bool ok = rv_trailer_destroy_guarded(slot);
    g_host->log("[core] rv[%d]: trailer despawn (%s) %s; ctrl trailers %llu -> %llu", i, why, ok ? "done" : "FAILED (object leaked)",
                (unsigned long long)before, (unsigned long long)(rvc ? field<uint64_t>(rvc, RVC_TRAILER_COUNT) : 0));
    void *def = ok ? slot.trailer_def : nullptr;
    slot.trailer_netobj = nullptr;
    slot.trailer_def = nullptr;
    slot.trailer_hash = 0;
    if (def && rv_release_def_guarded(def)) g_host->log("[core] rv[%d]: released the trailer definition %p", i, def);
    rv_save();
}
// A trailer for the rv in slot `i` at `place` from definition `def` (owned: released here on failure).
bool rv_trailer_spawn(int i, const placement_t &place, void *def) {
    rv_slot &slot = g_rv_slots[i];
    if (!slot.netobj || slot.stage < 3 || slot.trailer_netobj) return false;
    void *player_slot = field<void *>(game_ctrl(), CTRL_LOCAL_SLOT);
    uint8_t *player_netobj = player_slot ? field<uint8_t *>(player_slot, SLOT_NETOBJ) : nullptr;
    void *manager = player_netobj ? field<void *>(player_netobj, NETOBJ_MANAGER) : nullptr;
    uint8_t *rvc = rv_ctrl();
    uint64_t before = field<uint64_t>(rvc, RVC_TRAILER_COUNT);
    if (!rv_trailer_create_guarded(slot, i, &place, manager)) {
        if (slot.trailer_netobj) rv_trailer_despawn(i, "create faulted");
        if (rv_release_def_guarded(def)) g_host->log("[core] rv[%d]: released the unused trailer definition %p", i, def);
        return false;
    }
    g_host->log("[core] rv[%d]: trailer netobj %p added under %p; ctrl trailers %llu -> %llu; trailer rv %p", i, slot.trailer_netobj,
                slot.netobj, (unsigned long long)before, (unsigned long long)field<uint64_t>(rvc, RVC_TRAILER_COUNT),
                field<void *>(slot.trailer_netobj, NETOBJ_RV));
    slot.trailer_def = def;
    if (!rv_trailer_build_guarded(slot, i, field<void *>(def, DEF_ACTIVE_ACCS))) {
        rv_trailer_despawn(i, "build failed");
        return false;
    }
    rv_save();
    return true;
}
