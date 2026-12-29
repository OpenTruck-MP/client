// The shared sky (docs/08 "Sky"): clouds and light come from a skybox variant per sun keyframe of each climate, rolled by
// the game with its own RNG (twice a game day, on a climate change, on set_weather), so every player saw a different sky.
// The server sends a seed with WEATHER; we roll every climate from it the same way on every client and keep the game's own
// rolls off. Native convoy does the same with one seed (0x1408abfa0 -> 0x1404f7650); we seed each climate on its own so a
// player with another climate list (map DLC) still matches on the climates both have. Game thread, once a second.
#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "../core_internal.h"

using namespace game;

constexpr uint64_t FN_RNG_SEED = 0x1413cc160;    // (mt19937 *, u32 seed)
constexpr uint64_t FN_SKY_REROLL = 0x1408574c0;  // (climate, mt19937 *, keep a, keep b, char day flag): variants per keyframe
// environment_u (docs/08 tables)
constexpr size_t ENV_CLIMATES = 0x128,       // array_t of climate_profile_u *: data +0x8, count +0x10
    ENV_RNG = 0x2af0,                        // mt19937
    ENV_WEATHER = 0x3e78, ENV_PROFILE_A = 0x4568, ENV_PROFILE_B = 0x456c,
    ENV_SKY_AUTO = 0x4680;                   // u8: 1 = the game rerolls at hour 0 and 12 (0x1404e7f80); 0 in the weather editor
// climate_profile_u: a sun-profile set per weather index (+0xd0 normal, +0x120 bad); in a set the keyframes are an array_t at
// +0x0 (data +0x8, count +0x10) and the chosen variant per keyframe an array_t of u64 at +0x28 (data +0x30, count +0x38)
constexpr size_t CLIMATE_SET[2] = {0xd0, 0x120}, SET_VARIANTS = 0x30, SET_VARIANT_COUNT = 0x38;
constexpr size_t MAX_CLIMATES = 64, MAX_KEYFRAMES = 256;

static bool g_sky_applied;         // our seed is in the variant arrays
static bool g_sky_faulted;         // the apply of g_sky_seed faulted: wait for the next seed
static uint32_t g_sky_seed, g_sky_print;  // applied seed; fingerprint of all variant arrays right after
static uint8_t g_sky_flag;
static unsigned g_sky_reapplied;   // local rolls undone this session

static uint8_t *env_obj() {
    void *ctrl = game_ctrl();
    return ctrl ? field<uint8_t *>(ctrl, CTRL_ENVIRONMENT) : nullptr;
}
static size_t climate_count(uint8_t *env) {
    size_t count = field<size_t>(env, ENV_CLIMATES + 0x10);
    return count <= MAX_CLIMATES ? count : 0;
}
static uint8_t *climate_at(uint8_t *env, size_t i) { return field<uint8_t **>(env, ENV_CLIMATES + 0x8)[i]; }

// FNV-1a over every climate's variant arrays: changes when anything rolls them.
static uint32_t sky_fingerprint(uint8_t *env) {
    uint32_t hash = otp::FNV1A_BASIS;
    size_t climates = climate_count(env);
    for (size_t i = 0; i < climates; i++) {
        uint8_t *climate = climate_at(env, i);
        if (!climate) continue;
        for (size_t set : CLIMATE_SET) {
            size_t count = field<size_t>(climate, set + SET_VARIANT_COUNT);
            uint64_t *variants = field<uint64_t *>(climate, set + SET_VARIANTS);
            if (variants && count <= MAX_KEYFRAMES) hash = otp::fnv1a(variants, count * sizeof *variants, hash);
        }
    }
    return hash;
}

// Roll every climate from the seed, the keyframes on screen included (keep a/b = null, like the game's reset 0x1404f6200;
// the game's own roll keeps the two on screen, which would split players at different sun heights).
static bool sky_apply(uint8_t *env, uint32_t seed, uint8_t flag) {
    __try {
        void *rng = env + ENV_RNG;
        size_t climates = climate_count(env);
        for (size_t i = 0; i < climates; i++) {
            uint8_t *climate = climate_at(env, i);
            if (!climate) continue;
            uint64_t token = 0;
            if (field<uint32_t>(climate, 0xc))
                game_fn<uint64_t *(uint64_t *, uint32_t, void *)>(FN_UNIT_NAME_TOKEN)(&token, field<uint32_t>(climate, 0xc), climate);
            game_fn<void(void *, uint32_t)>(FN_RNG_SEED)(rng, seed ^ otp::fnv1a(&token, sizeof token));
            game_fn<void(void *, void *, void *, void *, char)>(FN_SKY_REROLL)(climate, rng, nullptr, nullptr, flag);
        }
        field<uint8_t>(env, ENV_SKY_AUTO) = 0;
        g_sky_print = sky_fingerprint(env);
        return true;
    } __except (fault_filter(GetExceptionInformation())) {
        return false;
    }
}

// The variant on screen: "<climate set> <keyframe a>:<variant> <keyframe b>:<variant>", for comparing two PCs.
static void sky_visible(uint8_t *env, char *out, size_t size) {
    snprintf(out, size, "?");
    __try {
        uint8_t *climate = field<uint8_t *>(env, 0x2ab8);
        int set = field<int32_t>(env, ENV_WEATHER) != 0;
        if (!climate) return;
        size_t count = field<size_t>(climate, CLIMATE_SET[set] + SET_VARIANT_COUNT);
        uint64_t *variants = field<uint64_t *>(climate, CLIMATE_SET[set] + SET_VARIANTS);
        uint32_t a = field<uint32_t>(env, ENV_PROFILE_A), b = field<uint32_t>(env, ENV_PROFILE_B);
        snprintf(out, size, "%s %d:%d %d:%d", set ? "bad" : "nice", (int)a, a < count ? (int)variants[a] : -1, (int)b,
                 b < count ? (int)variants[b] : -1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Once a second from weather_tick. sync = the weather sync is on.
void sky_tick(bool sync) {
    uint8_t *env = env_obj();
    uint32_t seed;
    uint8_t flag;
    if (!sync || !env || !net::sky(&seed, &flag)) {
        if (g_sky_applied && env) {
            __try {
                field<uint8_t>(env, ENV_SKY_AUTO) = 1;  // the game's own rolls again
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
            g_host->log("[core] sky: back to the game's own sky");
        }
        g_sky_applied = g_sky_faulted = false;
        return;
    }
    bool same = seed == g_sky_seed && flag == g_sky_flag;
    if (g_sky_faulted && same) return;
    const char *why = nullptr;
    if (!g_sky_applied || !same) why = "server seed";
    else {
        __try {
            if (field<uint8_t>(env, ENV_SKY_AUTO)) why = "auto roll back on";
            else if (sky_fingerprint(env) != g_sky_print) why = "local roll";
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return;
        }
    }
    if (!why) return;
    bool repeat = g_sky_applied && same;
    g_sky_seed = seed, g_sky_flag = flag;
    g_sky_faulted = !sky_apply(env, seed, flag);
    g_sky_applied = !g_sky_faulted;
    if (g_sky_faulted) {
        g_host->log("[core] sky: apply faulted; waiting for the next seed");
        return;
    }
    if (repeat && ++g_sky_reapplied > 3 && g_sky_reapplied % 50) return;  // a noisy re-roller: log the first few, then 1 in 50
    char visible[64];
    sky_visible(env, visible, sizeof visible);
    g_host->log("[core] sky: seed %08x%s applied (%s, %zu climates), on screen %s", seed, flag ? " flag" : "", why,
                climate_count(env), visible);
}

// `weather sky`: what is applied and on screen.
void sky_dump() {
    uint8_t *env = env_obj();
    if (!env) {
        g_host->log("[core] sky: no environment");
        return;
    }
    char visible[64];
    sky_visible(env, visible, sizeof visible);
    uint32_t seed = 0, print = 0;
    uint8_t flag = 0, automatic = 0;
    bool have = net::sky(&seed, &flag);
    __try {
        print = sky_fingerprint(env);
        automatic = field<uint8_t>(env, ENV_SKY_AUTO);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_host->log("[core] sky: server %s%08x%s, applied %s (print %08x, now %08x, %u local rolls undone), game rolls %s, on screen %s",
                have ? "" : "none ", seed, flag ? " flag" : "", g_sky_applied ? "yes" : "no", g_sky_print, print,
                g_sky_reapplied, automatic ? "on" : "off", visible);
}
