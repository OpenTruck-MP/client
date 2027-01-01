// Jobs: inject a job through the game's convoy take path (docs/11 "Injecting a job").
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <algorithm>

#include "jobs.h"
#include "job_cancel.h"
#include "job_market.h"
#include "../game.h"
#include "../hook.h"
#include "../net/net.h"
#include "shared/otp.h"

using namespace game;

static const ot_host *g_host;

// ---- game (1.61.3.1) ----
constexpr uint64_t ECONOMY_PTR = 0x14304fd20;  // economy*; +0x18 player, +0x19c game time (min)
constexpr uint64_t FN_JOB_PICK = 0x14082f750;     // bool (job_info*, u64 *src_city_tok, u64 *dst_city_tok)
constexpr uint64_t FN_JOB_PREPARE = 0x140831650;  // void (prep_result*, job_info*, u8 tp, u8 own_trailer)
constexpr uint64_t FN_JOB_TAKE = 0x140830570;     // int (job_info*, prep_obj*, u8 tp, u8 own_trailer, u8 0)
constexpr uint64_t FN_JOB_CLEAR = 0x14082f910;    // (job_info*)
constexpr uint64_t FN_STR_ASSIGN = 0x1400f5d60;   // (string_dyn_t*, const char*)
constexpr uint64_t FN_STR_DTOR = 0x14011b620;     // (string_dyn_t*)
constexpr uint64_t FN_COMPANY_FIND = 0x1407d2390; // company* (u64 *company_tok, u64 *city_tok)
constexpr uint64_t FN_CITY_FIND = 0x140849040;    // city_data* (u64 *city_tok): registry lookup "city.<tok>", no ref
// docs/11 "Where the player is": economy+0x20 companies (owner_ptr_array: +0x08 data, +0x10 count),
// company+0x10 -> company_item_t (map item): +0x40 uid, +0x48 city token, +0x58 company*, +0x60 -> fixed3 (i32, m*256),
// +0xb8 company token. city_data+0x18 = city_name char*.
constexpr size_t ECON_COMPANIES = 0x28, ECON_COMPANIES_N = 0x30, ECON_GAME_MINUTES = 0x19c, CO_ITEM = 0x10, ITEM_CITY = 0x48,
                 ITEM_COMPANY = 0x58, ITEM_POS = 0x60, ITEM_CO_TOK = 0xb8, CITY_NAME = 0x18;
constexpr uint64_t STR_ALLOC = 0x1421d2cc0, STR_EMPTY = 0x141df246e;  // string_dyn_t init values (as get_job)
constexpr uint64_t JOB_F64_DEFAULT = 0x14251e9bc;                     // u32 (float -1.0) get_job puts at +0x64
constexpr uint64_t RESULT_STRINGS = 0x141e1bbf0;                      // const char*[] @@mp_job_*@@ by result code
constexpr size_t PLAYER = 0x18, PLAYER_JOB_A = 0x28, PLAYER_JOB_B = 0x30, PLAYER_JOB_C = 0x38, PLAYER_VEHS = 0x78,
                 PLAYER_VEHS_N = 0x80, PVEH_TRAILER = 0x48;

#pragma pack(push, 1)
struct job_info {          // docs/11 "Job info", 0x70 bytes (also mp_player_info+0x210)
    uint64_t src_company;  // +0x00 tokens
    uint64_t src_city;     // +0x08
    uint64_t dst_company;  // +0x10
    uint64_t dst_city;     // +0x18
    uint64_t cargo;        // +0x20
    uint8_t type;          // +0x28 low 3 bits job type, bits 5-7 market kind
    uint8_t pad29[7];
    uint64_t trailer_def[4];  // +0x30 string_dyn_t {alloc, char*, size, cap}
    uint8_t online_valid;     // +0x50
    uint8_t online_token[16]; // +0x51
    uint16_t f61;             // +0x61 (get_job: 1)
    uint8_t pad63;
    uint32_t f64;             // +0x64 float road km (get_job: -1.0 = unknown, refused; set_road_km fills it)
    uint64_t f68;             // +0x68
};
#pragma pack(pop)
static_assert(sizeof(job_info) == 0x70, "job_info");

struct prep_result {  // get_job: {obj = 0, code = 1}
    void *obj;
    int32_t code;
    int32_t pad;
};

static uint8_t *economy() {
    __try {
        return *(uint8_t **)game_addr(ECONOMY_PTR);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
static uint8_t *player() {
    uint8_t *econ = economy();
    if (!econ) return nullptr;
    __try {
        return *(uint8_t **)(econ + PLAYER);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
// Same test as get_job: player_vehicles[0] exists and has a trailer (a unit is alive while its refword is negative: bit 31).
// player_vehicles (descriptor 0x141e17fd0): +0x10 `vehicle`, +0x48 `trailer` (unit attribute names; docs/11 called the flag
// has_truck). With it set, prepare checks the player's current trailer against the cargo's allowed trailers (code 8).
static bool own_trailer(uint8_t *player) {
    __try {
        if (!*(uint64_t *)(player + PLAYER_VEHS_N)) return false;
        uint8_t *player_vehicle = **(uint8_t ***)(player + PLAYER_VEHS);
        if (!player_vehicle || *(int32_t *)(player_vehicle + UNIT_REFWORD) >= 0) return false;
        uint8_t *trailer = *(uint8_t **)(player_vehicle + PVEH_TRAILER);
        return trailer && *(int32_t *)(trailer + UNIT_REFWORD) < 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static const char *result_text(int code) {
    if (code < 0 || code > 27) return "?";
    __try {
        const char *text = *(const char **)game_addr(RESULT_STRINGS + 8ull * code);
        return text ? text : "?";
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "?";
    }
}

static void job_info_init(job_info *info) {
    memset(info, 0, sizeof *info);
    info->trailer_def[0] = (uint64_t)game_addr(STR_ALLOC);
    info->trailer_def[1] = (uint64_t)game_addr(STR_EMPTY);
    info->f61 = 1;
    info->f64 = *(uint32_t *)game_addr(JOB_F64_DEFAULT);
}
static void job_info_free(job_info *info) {
    game_fn<void(job_info *)>(FN_JOB_CLEAR)(info);
    game_fn<void(void *)>(FN_STR_DTOR)(info->trailer_def);
}
static void log_job_info(const char *what, const job_info *info) {
    g_host->log("[core] job %s: src co %016llx city %016llx, dst co %016llx city %016llx, cargo %016llx, type %02x, trailer '%s'",
                what, info->src_company, info->src_city, info->dst_company, info->dst_city, info->cargo, info->type,
                info->trailer_def[1] ? (const char *)info->trailer_def[1] : "");
}

// job_info+0x64 is the job's road distance in km (float). Prepare refuses a negative one with 6 missing_target_navigation
// (comiss 0, [ji+0x64]; jbe ok) and stores it as the offer's u16 km (offer+0x50); take checks it again. get_job leaves the
// -1.0 default in, so the console command and our `job get`/`job take` always failed (2026-12-25). The road km comes from the
// source company's navigation targets, as the offer generator gets it: company vt+0x80(company, target company) -> nav
// target entry {u64 key, u16 km at +8, u16 ferry at +0xa} (0x140487c60 reads the ferry the same way), or null = no route.
constexpr size_t V_NAV_FIND = 0x80, NAV_KM = 0x8;
static void set_road_km(job_info *info) {
    float km = -1.0f;
    __try {
        uint64_t src_co = info->src_company, src_city = info->src_city, dst_co = info->dst_company, dst_city = info->dst_city;
        auto find = game_fn<void *(uint64_t *, uint64_t *)>(FN_COMPANY_FIND);
        void *src = find(&src_co, &src_city), *dst = find(&dst_co, &dst_city);
        uint8_t *entry = src && dst ? vcall<uint8_t *>(src, V_NAV_FIND, dst) : nullptr;
        if (entry) km = (float)*(uint16_t *)(entry + NAV_KM);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job: road km lookup faulted");
    }
    if (km < 0) g_host->log("[core] job: no road route from the source company to the target");
    else g_host->log("[core] job: road distance %.0f km", km);
    memcpy(&info->f64, &km, sizeof km);
}

// prepare + take, as get_job (0x1405c93e0) plus the road km it leaves out. Returns the result code (0 ok), -1 on a fault.
static int run_take(job_info *info, bool teleport, bool trailer) {
    set_road_km(info);
    __try {
        prep_result prepared = {nullptr, 1, 0};
        game_fn<void(prep_result *, job_info *, uint8_t, uint8_t)>(FN_JOB_PREPARE)(&prepared, info, teleport, trailer);
        log_job_info("prepared", info);
        int code = prepared.code;
        if (code != 0) {
            g_host->log("[core] job: prepare failed: %d %s", code, result_text(code));
        } else {
            code = game_fn<int(job_info *, void *, uint8_t, uint8_t, uint8_t)>(FN_JOB_TAKE)(info, prepared.obj, teleport, trailer, 0);
            g_host->log("[core] job: take -> %d %s", code, result_text(code));
        }
        if (prepared.obj) {  // as get_job: vcall +8, then drop its reference
            vcall<void>(prepared.obj, V_UNIT_RELEASE);
            long left = InterlockedDecrement((volatile long *)((uint8_t *)prepared.obj + UNIT_REFWORD));
            if (((unsigned long)left & REF_COUNT_MASK) == 0) game_fn<void(void *)>(FN_UNIT_FREE)(prepared.obj);
        }
        return code;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job: FAULT in prepare/take (code 0x%08lx)", GetExceptionCode());
        return -1;
    }
}

static void cmd_status() {
    uint8_t *pl = player();
    if (!pl) {
        g_host->log("[core] job: no economy/player (load a profile)");
        return;
    }
    __try {
        g_host->log("[core] job: player %p, job ptrs %p %p %p, own trailer %d, game time %u min", pl, *(void **)(pl + PLAYER_JOB_A),
                    *(void **)(pl + PLAYER_JOB_B), *(void **)(pl + PLAYER_JOB_C), own_trailer(pl),
                    *(uint32_t *)(economy() + ECON_GAME_MINUTES));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job: status read faulted");
    }
}

static bool check_company(const char *what, uint64_t company_token, uint64_t city_token) {
    void *company = nullptr;
    __try {
        company = game_fn<void *(uint64_t *, uint64_t *)>(FN_COMPANY_FIND)(&company_token, &city_token);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        company = nullptr;
    }
    if (!company) g_host->log("[core] job: %s company not found (company.volatile.<co>.<city>)", what);
    return company != nullptr;
}

// ---- where the player is (read only) ----
struct nearby_company {
    double dist_sq;
    uint8_t *company;
    uint64_t company_token, city_token;
    double x, y, z;
};

static const char *city_name(uint64_t city_token) {
    __try {
        uint8_t *city = game_fn<uint8_t *(uint64_t *)>(FN_CITY_FIND)(&city_token);
        const char *name = city ? *(const char **)(city + CITY_NAME) : nullptr;
        return name && *name ? name : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The `max` companies nearest to world (x, z), closest first. Returns how many were filled; -1 when there's no economy.
// *total / *placed: companies in the economy / with a map item.
static int nearest_companies(double x, double z, nearby_company *out, int max, int *total, int *placed) {
    uint8_t *econ = economy();
    *total = *placed = 0;
    if (!econ) return -1;
    int found = 0;
    __try {
        uint8_t **companies = *(uint8_t ***)(econ + ECON_COMPANIES);
        size_t count = *(size_t *)(econ + ECON_COMPANIES_N);
        *total = (int)count;
        for (size_t i = 0; i < count; i++) {
            uint8_t *company = companies[i];
            if (!company) continue;
            uint8_t *item = *(uint8_t **)(company + CO_ITEM);
            if (!item || *(uint8_t **)(item + ITEM_COMPANY) != company) continue;  // item must point back at this company
            int32_t *pos = *(int32_t **)(item + ITEM_POS);
            if (!pos) continue;
            ++*placed;
            nearby_company candidate = {0, company, *(uint64_t *)(item + ITEM_CO_TOK), *(uint64_t *)(item + ITEM_CITY),
                                        pos[0] / 256.0, pos[1] / 256.0, pos[2] / 256.0};
            candidate.dist_sq = (candidate.x - x) * (candidate.x - x) + (candidate.z - z) * (candidate.z - z);
            int k = found < max ? found++ : max;  // insertion into the sorted top-max
            while (k > 0 && out[k - 1].dist_sq > candidate.dist_sq) {
                if (k < max) out[k] = out[k - 1];
                k--;
            }
            if (k < max) out[k] = candidate;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job: FAULT reading companies (code 0x%08lx)", GetExceptionCode());
        return -1;
    }
    return found;
}

// City token of the company nearest the truck, 0 when unknown.
static uint64_t here_city(const ot_state *s) {
    nearby_company nearest;
    int total, placed;
    return s && nearest_companies(s->x, s->z, &nearest, 1, &total, &placed) == 1 ? nearest.city_token : 0;
}

static void cmd_where(const ot_state *s, int count) {
    if (!s) {
        g_host->log("[core] job where: no truck position");
        return;
    }
    if (count < 1) count = 1;
    if (count > 32) count = 32;
    nearby_company nearest[32];
    int total, placed;
    int found = nearest_companies(s->x, s->z, nearest, count, &total, &placed);
    if (found < 0) {
        g_host->log("[core] job where: no economy (load a profile)");
        return;
    }
    if (found == 0) {
        g_host->log("[core] job where: no placed companies (%d in economy)", total);
        return;
    }
    char token_a[13], token_b[13];
    const char *name = city_name(nearest[0].city_token);
    g_host->log("[core] job where: truck %.1f %.1f -> nearest city %s (%s), company %s %.0f m away; %d/%d companies placed", s->x,
                s->z, otp::token_str(nearest[0].city_token, token_a), name ? name : "?", otp::token_str(nearest[0].company_token, token_b),
                sqrt(nearest[0].dist_sq), placed, total);
    for (int i = 0; i < found; i++) {
        name = city_name(nearest[i].city_token);
        g_host->log("[core]   %2d %7.0f m  %-12s %-12s %-20s at %.1f %.1f %.1f", i + 1, sqrt(nearest[i].dist_sq),
                    otp::token_str(nearest[i].company_token, token_a), otp::token_str(nearest[i].city_token, token_b), name ? name : "?",
                    nearest[i].x, nearest[i].y, nearest[i].z);
    }
}

// job dump [file]: every placed company (job point) as "company city x y z city name", for the server's company table.
// Default file companies.txt in the data dir. Read only; one dump per DLC set (DLC map companies only exist with that DLC).
static void write_companies(FILE *out, uint8_t **companies, size_t count, int *written) {
    __try {
        for (size_t i = 0; i < count; i++) {
            uint8_t *company = companies[i];
            if (!company) continue;
            uint8_t *item = *(uint8_t **)(company + CO_ITEM);
            if (!item || *(uint8_t **)(item + ITEM_COMPANY) != company) continue;
            int32_t *pos = *(int32_t **)(item + ITEM_POS);
            if (!pos) continue;
            uint64_t city_token = *(uint64_t *)(item + ITEM_CITY);
            char company_name[13], city[13];
            const char *name = city_name(city_token);
            fprintf(out, "%s %s %.1f %.1f %.1f %s\n", otp::token_str(*(uint64_t *)(item + ITEM_CO_TOK), company_name),
                    otp::token_str(city_token, city), pos[0] / 256.0, pos[1] / 256.0, pos[2] / 256.0, name ? name : "?");
            ++*written;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job dump: FAULT reading companies (code 0x%08lx)", GetExceptionCode());
    }
}

static void cmd_dump(const char *file) {
    uint8_t *econ = economy();
    if (!econ) {
        g_host->log("[core] job dump: no economy (load a profile)");
        return;
    }
    char path[MAX_PATH];
    if (!file || !*file) file = "companies.txt";
    if (strchr(file, ':') || file[0] == '\\' || file[0] == '/') snprintf(path, sizeof path, "%s", file);
    else snprintf(path, sizeof path, "%s%s", g_host->data_dir, file);
    FILE *out = fopen(path, "wt");
    if (!out) {
        g_host->log("[core] job dump: can't write %s", path);
        return;
    }
    uint8_t **companies = nullptr;
    size_t count = 0;
    __try {
        companies = *(uint8_t ***)(econ + ECON_COMPANIES);
        count = *(size_t *)(econ + ECON_COMPANIES_N);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        count = 0;
    }
    fprintf(out, "# opentruck companies v1: company city x y z city_name (game metres, y = height)\n");
    int written = 0;
    if (companies) write_companies(out, companies, count, &written);
    fclose(out);
    g_host->log("[core] job dump: wrote %d/%zu companies to %s", written, count, path);
}

// ---- freight-market offer (docs/11 "Freight-market offer rewrite") ----
// The dev console `cheat job` worker: (economy*, string_dyn_t *cargo, *"src_co.city", *"dst_co.city"). It rewrites the source
// company's first job offer (keeping its trailer spot) with our cargo/target, trailer, distance and units.
constexpr uint64_t FN_CHEAT_JOB = 0x1404a16d0;
constexpr size_t CO_OFFERS = 0x80, CO_OFFERS_N = 0x88;  // company+0x78 job_offer array_t: +0x08 data, +0x10 count
// job_offer_data: target "co.city" (string_dyn_t), expiry (game minutes), urgency, road km, cargo_data*, trailer def, units
constexpr size_t OF_TARGET = 0x10, OF_EXPIRE = 0x48, OF_URGENCY = 0x4c, OF_DIST = 0x50, OF_CARGO = 0x58, OF_TRL_DEF = 0x90,
                 OF_UNITS = 0xcc;

static void str_init(uint64_t str[4], const char *value) {
    str[0] = (uint64_t)game_addr(STR_ALLOC);
    str[1] = (uint64_t)game_addr(STR_EMPTY);
    str[2] = str[3] = 0;
    game_fn<void(void *, const char *)>(FN_STR_ASSIGN)(str, value);
}
static void str_free(uint64_t str[4]) { game_fn<void(void *)>(FN_STR_DTOR)(str); }
static const char *offer_target(uint8_t *offer) { return *(const char **)(offer + OF_TARGET + STR_DATA); }

static void log_offer(const char *what, uint8_t *offer) {
    __try {
        uint8_t *econ = economy();
        uint32_t now = *(uint32_t *)(econ + ECON_GAME_MINUTES), expires = *(uint32_t *)(offer + OF_EXPIRE);
        g_host->log("[core] job offer %s: %p target '%s' cargo %p trailer def %p, urgency %u, %u km, %u units, expires in %d min",
                    what, offer, offer_target(offer), *(void **)(offer + OF_CARGO), *(void **)(offer + OF_TRL_DEF),
                    *(uint32_t *)(offer + OF_URGENCY), *(uint16_t *)(offer + OF_DIST), *(uint32_t *)(offer + OF_UNITS),
                    (int)(expires - now));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job offer: read faulted");
    }
}

// ---- server-job tag in the freight market list (docs/11 "Freight market row") ----
// 0x14106cfc0(?, ?, row*) builds one freight-market row as '|'-separated rich text; row[1] = job_offer_data, and the text starts
// with a copy of the cargo's name (offer+0x58 -> cargo_data, +0x10 string_dyn_t {alloc, char*, u32 len, u32 cap}). For our
// offers the detour points that name at a tagged copy for the duration of the call.
constexpr uint64_t FN_OFFER_ROW = 0x14106cfc0;
static const uint8_t OFFER_ROW_PROLOGUE[16] = {0x48, 0x89, 0x54, 0x24, 0x10,               // mov [rsp+10h], rdx
                                               0x55, 0x41, 0x54,                           // push rbp; push r12
                                               0x48, 0x8d, 0xac, 0x24, 0xa8, 0xee, 0xff, 0xff};  // lea rbp, [rsp-1158h]
constexpr size_t CARGO_NAME = 0x10;
constexpr int ROW_OFFER = 1, ROW_3 = 3;  // row[1] = the offer; we only tag rows whose row[3] is 0 (as tested; meaning unknown)
static const char ROW_COLOR[] = "<color value=FF33DD33>";  // green either way round (R == B)
static uint32_t offer_pay(void *offer);                  // what the server pays on top, 0 = nothing
constexpr int MARK_MAX = 32;
static void *g_marked[MARK_MAX];
static inline_hook g_row_hook;
static void (*g_row_orig)(void *, void *, int64_t *);
static unsigned g_rows_tagged;

static bool is_marked(void *offer) {
    for (int i = 0; i < MARK_MAX; i++)
        if (g_marked[i] == offer) return true;
    return false;
}
static void mark_offer(void *offer) {
    if (is_marked(offer)) return;
    for (int i = 0; i < MARK_MAX; i++)
        if (!g_marked[i]) {
            g_marked[i] = offer;
            return;
        }
    memmove(g_marked, g_marked + 1, sizeof g_marked - sizeof *g_marked);  // full: drop the oldest
    g_marked[MARK_MAX - 1] = offer;
}

static void row_detour(void *arg1, void *arg2, int64_t *row) {
    uint8_t *name = nullptr;
    uint64_t saved_data = 0;
    uint32_t saved_len = 0;
    static char tagged[512];
    __try {
        uint8_t *offer = row ? (uint8_t *)row[ROW_OFFER] : nullptr;
        if (!row[ROW_3] && jobs_from_server(offer)) {
            uint8_t *cargo = *(uint8_t **)(offer + OF_CARGO);
            const char *original = cargo ? *(const char **)(cargo + CARGO_NAME + STR_DATA) : nullptr;
            if (original) {
                char pays[32] = "";
                if (uint32_t pay = offer_pay(offer)) snprintf(pays, sizeof pays, ", +%u", pay);
                int len = snprintf(tagged, sizeof tagged, "%s[SERVER JOB%s] %s", ROW_COLOR, pays, original);
                if (len > 0 && len < (int)sizeof tagged) {
                    name = cargo + CARGO_NAME;
                    saved_data = *(uint64_t *)(name + STR_DATA);
                    saved_len = *(uint32_t *)(name + STR_LEN);
                    *(uint64_t *)(name + STR_DATA) = (uint64_t)tagged;
                    *(uint32_t *)(name + STR_LEN) = (uint32_t)len;
                    g_rows_tagged++;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        name = nullptr;
    }
    g_row_orig(arg1, arg2, row);
    if (name) {
        *(uint64_t *)(name + STR_DATA) = saved_data;
        *(uint32_t *)(name + STR_LEN) = saved_len;
    }
}

static void row_hook_on() {
    if (g_row_hook.target) return;
    void *trampoline = g_row_hook.install(game_addr(FN_OFFER_ROW), OFFER_ROW_PROLOGUE, sizeof OFFER_ROW_PROLOGUE, (void *)row_detour);
    if (trampoline) {
        g_row_orig = (void (*)(void *, void *, int64_t *))trampoline;
        g_host->log("[core] job: freight row hook installed");
    } else {
        g_host->log("[core] job: freight row hook NOT installed (prologue mismatch)");
    }
}

// job mark <co> <city> [clear]: tag (or untag) the company's first offer in the freight market list.
static void cmd_mark(char args[8][64], int count) {
    if (count >= 2 && !strcmp(args[1], "clear")) {
        memset(g_marked, 0, sizeof g_marked);
        g_host->log("[core] job mark: cleared");
        return;
    }
    if (count < 3) {
        g_host->log("[core] job mark: usage: job mark <co> <city> | job mark clear");
        return;
    }
    uint64_t company_token = otp::token(args[1]), city_token = otp::token(args[2]);
    if (!company_token || !city_token || !check_company("", company_token, city_token)) return;
    uint8_t *company = game_fn<uint8_t *(uint64_t *, uint64_t *)>(FN_COMPANY_FIND)(&company_token, &city_token);
    __try {
        if (!*(uint64_t *)(company + CO_OFFERS_N)) {
            g_host->log("[core] job mark: no offers");
            return;
        }
        uint8_t *offer = **(uint8_t ***)(company + CO_OFFERS);
        mark_offer(offer);
        log_offer("marked", offer);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job mark: read faulted");
    }
    row_hook_on();
}

// job offer <src_co> <src_city> <dst_co> <dst_city> <cargo> [urgency 0-2, default 2] [hours, default 72]
static void cmd_offer(char args[8][64], int count) {
    if (count < 6) {
        g_host->log("[core] job offer: usage: job offer <src_co> <src_city> <dst_co> <dst_city> <cargo> [urgency] [hours]");
        return;
    }
    uint32_t urgency = count >= 7 ? (uint32_t)atoi(args[6]) : 2, hours = count >= 8 ? (uint32_t)atoi(args[7]) : 72;
    uint64_t src_company = otp::token(args[1]), src_city = otp::token(args[2]);
    if (!src_company || !src_city || !otp::token(args[3]) || !otp::token(args[4]) || !otp::token(args[5])) {
        g_host->log("[core] job offer: bad name");
        return;
    }
    if (!check_company("source", src_company, src_city) || !check_company("target", otp::token(args[3]), otp::token(args[4]))) return;
    uint8_t *econ = economy();
    if (!econ) {
        g_host->log("[core] job offer: no economy");
        return;
    }
    uint8_t *company = game_fn<uint8_t *(uint64_t *, uint64_t *)>(FN_COMPANY_FIND)(&src_company, &src_city);
    __try {
        if (!*(uint64_t *)(company + CO_OFFERS_N)) {
            g_host->log("[core] job offer: source company has no offers to reuse");
            return;
        }
        log_offer("before", **(uint8_t ***)(company + CO_OFFERS));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job offer: company read faulted");
        return;
    }
    char src[32], dst[32];
    snprintf(src, sizeof src, "%s.%s", args[1], args[2]);
    snprintf(dst, sizeof dst, "%s.%s", args[3], args[4]);
    uint64_t cargo_str[4], src_str[4], dst_str[4];
    str_init(cargo_str, args[5]);
    str_init(src_str, src);
    str_init(dst_str, dst);
    row_hook_on();
    __try {
        game_fn<void(uint8_t *, void *, void *, void *)>(FN_CHEAT_JOB)(econ, cargo_str, src_str, dst_str);
        uint8_t *offer = **(uint8_t ***)(company + CO_OFFERS);
        if (urgency <= 2) *(uint32_t *)(offer + OF_URGENCY) = urgency;
        *(uint32_t *)(offer + OF_EXPIRE) = *(uint32_t *)(econ + ECON_GAME_MINUTES) + hours * 60;
        log_offer("after", offer);
        mark_offer(offer);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job offer: FAULT (code 0x%08lx)", GetExceptionCode());
    }
    str_free(dst_str);
    str_free(src_str);
    str_free(cargo_str);
}

// ---- server jobs (JOB_POST / JOB_REMOVE, docs/11 "Server jobs") ----
// Each server job becomes a tagged offer at its source company. Re-sent every 10 s by the server, so a job that can't be
// applied yet (no profile loaded) is simply retried. After a core reload the matching offer is found again instead of
// injecting a second one.
constexpr uint64_t FN_CARGO_FIND = 0x140ab8f50;  // cargo_data* (u64 *cargo_tok): registry lookup "cargo.<tok>"
constexpr uint16_t DIST_PLACEHOLDER = 666;       // what the cheat worker leaves in shortest_distance_km
constexpr int SERVER_JOB_MAX = 64;
struct server_job {
    bool used;
    net::job_msg msg;
    uint8_t *offer;  // applied offer, null until then
    void *cargo;     // what it carries, and where to: the game refills a company's offers now and then and uses the memory again
    char target[32];
};
static server_job g_server_jobs[SERVER_JOB_MAX];
static server_job *server_job_of(void *offer) {  // null: none of ours, or not any more
    if (!offer) return nullptr;
    for (auto &job : g_server_jobs) {
        if (!job.used || job.offer != offer) continue;
        __try {
            const char *to = offer_target(job.offer);
            if (*(void **)(job.offer + OF_CARGO) == job.cargo && to && !strcmp(to, job.target)) return &job;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return nullptr;
}
static uint32_t offer_pay(void *offer) {
    server_job *job = server_job_of(offer);
    return job ? job->msg.pay : 0;
}
bool jobs_from_server(void *offer) { return offer && (server_job_of(offer) || is_marked(offer)); }

static bool company_pos(uint8_t *company, double *x, double *z) {
    __try {
        uint8_t *item = *(uint8_t **)(company + CO_ITEM);
        if (!item || *(uint8_t **)(item + ITEM_COMPANY) != company) return false;
        int32_t *pos = *(int32_t **)(item + ITEM_POS);
        if (!pos) return false;
        *x = pos[0] / 256.0;
        *z = pos[2] / 256.0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static uint8_t *find_company(uint64_t company_token, uint64_t city_token) {
    __try {
        return game_fn<uint8_t *(uint64_t *, uint64_t *)>(FN_COMPANY_FIND)(&company_token, &city_token);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
// "co.city" target string -> company*
static uint8_t *target_company(const char *target) {
    char company[32], city[32];
    const char *dot = target ? strchr(target, '.') : nullptr;
    if (!dot || dot - target >= (int)sizeof company || strlen(dot + 1) >= sizeof city) return nullptr;
    memcpy(company, target, dot - target);
    company[dot - target] = 0;
    strcpy(city, dot + 1);
    uint64_t company_token = otp::token(company), city_token = otp::token(city);
    return company_token && city_token ? find_company(company_token, city_token) : nullptr;
}
static double straight_metres(uint8_t *company_a, uint8_t *company_b) {
    double ax, az, bx, bz;
    if (!company_pos(company_a, &ax, &az) || !company_pos(company_b, &bx, &bz)) return -1;
    return sqrt((ax - bx) * (ax - bx) + (az - bz) * (az - bz));
}
// Road km per straight-line metre, from the company's own real offers (median). <= 0 when there is nothing to learn from.
static double km_per_metre(uint8_t *company) {
    double ratios[64];
    int count = 0;
    __try {
        uint8_t **offers = *(uint8_t ***)(company + CO_OFFERS);
        size_t offer_count = *(size_t *)(company + CO_OFFERS_N);
        for (size_t i = 0; i < offer_count && count < 64; i++) {
            uint8_t *offer = offers[i];
            uint16_t km = offer ? *(uint16_t *)(offer + OF_DIST) : 0;
            if (!offer || jobs_from_server(offer) || !km || km == DIST_PLACEHOLDER) continue;
            uint8_t *target = target_company(offer_target(offer));
            double metres = target ? straight_metres(company, target) : -1;
            if (metres > 100) ratios[count++] = km / metres;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    if (!count) return -1;
    for (int i = 1; i < count; i++)  // insertion sort, count is small
        for (int k = i; k > 0 && ratios[k - 1] > ratios[k]; k--) {
            double swap = ratios[k];
            ratios[k] = ratios[k - 1];
            ratios[k - 1] = swap;
        }
    return ratios[count / 2];
}
// job offers <co> <city>: read only, each offer's km against the straight-line distance (distance calibration).
static void cmd_offers(char args[8][64], int count) {
    if (count < 3) {
        g_host->log("[core] job offers: usage: job offers <co> <city>");
        return;
    }
    uint8_t *company = find_company(otp::token(args[1]), otp::token(args[2]));
    if (!company) {
        g_host->log("[core] job offers: company not found");
        return;
    }
    __try {
        uint8_t **offers = *(uint8_t ***)(company + CO_OFFERS);
        size_t offer_count = *(size_t *)(company + CO_OFFERS_N);
        g_host->log("[core] job offers: %s.%s has %zu offers, median %.4f km per straight m", args[1], args[2], offer_count,
                    km_per_metre(company));
        for (size_t i = 0; i < offer_count; i++) {
            uint8_t *offer = offers[i];
            if (!offer) continue;
            const char *target = offer_target(offer);
            uint8_t *target_co = target_company(target);
            double metres = target_co ? straight_metres(company, target_co) : -1;
            uint16_t km = *(uint16_t *)(offer + OF_DIST);
            g_host->log("[core]   [%zu] %-28s %5u km, straight %8.0f m, ratio %.4f%s", i, target ? target : "?", km, metres,
                        metres > 0 ? km / metres : 0.0, jobs_from_server(offer) ? "  [SERVER JOB]" : "");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] job offers: read faulted");
    }
}

// Is `offer` still one of `company`'s offers, carrying `cargo` to `target`?
static bool offer_matches(uint8_t *company, uint8_t *offer, void *cargo, const char *target) {
    __try {
        uint8_t **offers = *(uint8_t ***)(company + CO_OFFERS);
        size_t offer_count = *(size_t *)(company + CO_OFFERS_N);
        for (size_t i = 0; i < offer_count; i++)
            if (offers[i] == offer) {
                const char *offer_to = offer_target(offer);
                return *(void **)(offer + OF_CARGO) == cargo && offer_to && !strcmp(offer_to, target);
            }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

static void apply_server_job(server_job &job) {
    uint8_t *econ = economy();
    if (!econ) return;  // no profile: the server's resend retries
    const net::job_msg &msg = job.msg;
    char src_company[13], src_city[13], dst_company[13], dst_city[13], cargo_name[13], target[32], src[32];
    otp::token_str(msg.src_company, src_company);
    otp::token_str(msg.src_city, src_city);
    otp::token_str(msg.dst_company, dst_company);
    otp::token_str(msg.dst_city, dst_city);
    otp::token_str(msg.cargo, cargo_name);
    snprintf(src, sizeof src, "%s.%s", src_company, src_city);
    snprintf(target, sizeof target, "%s.%s", dst_company, dst_city);
    uint8_t *company = find_company(msg.src_company, msg.src_city);
    if (!company || !find_company(msg.dst_company, msg.dst_city)) {
        if (!job.offer) g_host->log("[core] server job #%u: company not found (%s -> %s); skipped", msg.id, src, target);
        job.offer = nullptr;
        return;
    }
    void *cargo = nullptr;
    uint64_t cargo_token = msg.cargo;
    __try {
        cargo = game_fn<void *(uint64_t *)>(FN_CARGO_FIND)(&cargo_token);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        cargo = nullptr;
    }
    if (!cargo) {
        g_host->log("[core] server job #%u: cargo '%s' not found; skipped", msg.id, cargo_name);
        return;
    }
    row_hook_on();
    if (job.offer && offer_matches(company, job.offer, cargo, target)) {  // already in
        return;
    }
    job.offer = nullptr;
    job.cargo = cargo;
    strcpy(job.target, target);

    uint8_t *offer = nullptr;
    __try {
        uint8_t **offers = *(uint8_t ***)(company + CO_OFFERS);
        size_t offer_count = *(size_t *)(company + CO_OFFERS_N);
        // after a core reload: the offer is still in the market, find it instead of injecting another one
        for (size_t i = 0; i < offer_count && !offer; i++) {
            uint8_t *candidate = offers[i];
            const char *candidate_to = candidate ? offer_target(candidate) : nullptr;
            bool taken = false;
            for (int k = 0; k < SERVER_JOB_MAX; k++)
                taken = taken || (g_server_jobs[k].used && g_server_jobs[k].offer == candidate && &g_server_jobs[k] != &job);
            if (candidate && !taken && *(void **)(candidate + OF_CARGO) == cargo && candidate_to && !strcmp(candidate_to, target) &&
                *(uint32_t *)(candidate + OF_URGENCY) == msg.urgency)
                offer = candidate;
        }
        if (offer) {
            job.offer = offer;
            g_host->log("[core] server job #%u: found %s %s -> %s already in the market", msg.id, cargo_name, src, target);
            return;
        }
        // the cheat worker rewrites offer [0]: put an offer there that isn't one of ours
        size_t free_index = offer_count;
        for (size_t i = 0; i < offer_count && free_index == offer_count; i++)
            if (offers[i] && !jobs_from_server(offers[i])) free_index = i;
        if (free_index == offer_count) {
            g_host->log("[core] server job #%u: no free offer slot at %s", msg.id, src);
            return;
        }
        uint8_t *first = offers[0];
        offers[0] = offers[free_index];
        offers[free_index] = first;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] server job #%u: company read faulted", msg.id);
        return;
    }

    double ratio = km_per_metre(company);  // before the rewrite: learn from the real offers
    uint64_t cargo_str[4], src_str[4], dst_str[4];
    str_init(cargo_str, cargo_name);
    str_init(src_str, src);
    str_init(dst_str, target);
    __try {
        game_fn<void(uint8_t *, void *, void *, void *)>(FN_CHEAT_JOB)(econ, cargo_str, src_str, dst_str);
        offer = **(uint8_t ***)(company + CO_OFFERS);
        if (*(void **)(offer + OF_CARGO) != cargo) {
            g_host->log("[core] server job #%u: the game didn't take it (see the [economy] log lines); skipped", msg.id);
            offer = nullptr;
        } else {
            *(uint32_t *)(offer + OF_URGENCY) = msg.urgency;
            *(uint32_t *)(offer + OF_EXPIRE) = *(uint32_t *)(econ + ECON_GAME_MINUTES) + (uint32_t)msg.hours * 60;
            double metres = straight_metres(company, find_company(msg.dst_company, msg.dst_city));
            if (ratio > 0 && metres > 0) {
                double km = metres * ratio;
                *(uint16_t *)(offer + OF_DIST) = (uint16_t)(km < 1 ? 1 : km > 65000 ? 65000 : km);
            }
            char what[48];
            snprintf(what, sizeof what, "server job #%u", msg.id);
            log_offer(what, offer);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_host->log("[core] server job #%u: FAULT (code 0x%08lx)", msg.id, GetExceptionCode());
        offer = nullptr;
    }
    str_free(dst_str);
    str_free(src_str);
    str_free(cargo_str);
    job.offer = offer;
}

static void on_job_post(const net::job_msg &msg) {
    server_job *slot = nullptr;
    for (auto &job : g_server_jobs)
        if (job.used && job.msg.id == msg.id) {
            slot = &job;
            break;
        }
    if (!slot) {
        for (auto &job : g_server_jobs)
            if (!job.used) {
                slot = &job;
                break;
            }
        if (!slot) return;
        *slot = {true, msg, nullptr};
        char cargo_name[13];
        g_host->log("[core] server job #%u received: %s, %u h, urgency %u", msg.id, otp::token_str(msg.cargo, cargo_name), msg.hours,
                    msg.urgency);
    }
    slot->msg = msg;
    apply_server_job(*slot);
}
static void on_job_remove(uint32_t id) {
    for (auto &job : g_server_jobs)
        if (job.used && (!id || job.msg.id == id)) {
            g_host->log("[core] server job #%u removed (its offer stays in the market, untagged)", job.msg.id);
            job = {};
        }
}
static void on_job_list(const uint32_t *ids, int count) {
    static uint32_t s_missing[64];  // in the list before
    uint32_t missing[64];
    int missing_count = 0;
    for (auto &job : g_server_jobs) {
        if (!job.used || std::find(ids, ids + count, job.msg.id) != ids + count) continue;
        uint32_t id = job.msg.id;
        if (std::find(s_missing, s_missing + 64, id) != s_missing + 64) on_job_remove(id);
        else if (missing_count < 64) missing[missing_count++] = id;
    }
    memset(s_missing, 0, sizeof s_missing);
    memcpy(s_missing, missing, missing_count * sizeof missing[0]);
}
static void cmd_server_jobs() {
    int count = 0;
    for (auto &job : g_server_jobs)
        if (job.used) {
            char cargo_name[13], src_company[13], dst_company[13];
            g_host->log("[core] server job #%u: %s %s -> %s, offer %p", job.msg.id, otp::token_str(job.msg.cargo, cargo_name),
                        otp::token_str(job.msg.src_company, src_company), otp::token_str(job.msg.dst_company, dst_company), job.offer);
            count++;
        }
    if (!count) g_host->log("[core] server jobs: none");
}

void jobs_init(const ot_host *host) {
    g_host = host;
    static const net::job_handlers handlers = {on_job_post, on_job_remove, on_job_list};
    net::set_job_handlers(&handlers);
}

void jobs_unhook() {
    job_market_unhook();
    net::set_job_handlers(nullptr);
    if (g_row_hook.target) {
        g_row_hook.remove();
        if (g_host) g_host->log("[core] job: freight row hook removed (%u rows tagged)", g_rows_tagged);
    }
}

void jobs_cmd(const char *line, const ot_state *s) {
    char args[8][64] = {};
    int count = sscanf(line, " %63s %63s %63s %63s %63s %63s %63s %63s", args[0], args[1], args[2], args[3], args[4], args[5], args[6],
                       args[7]);
    if (count <= 0 || !strcmp(args[0], "status")) {
        cmd_status();
        return;
    }
    if (!strcmp(args[0], "cancel")) {
        job_cancel(g_host, count >= 2 && !strcmp(args[1], "yes"));
        return;
    }
    if (!strcmp(args[0], "where")) {
        cmd_where(s, count >= 2 ? atoi(args[1]) : 5);
        return;
    }
    if (!strcmp(args[0], "dump")) {
        cmd_dump(count >= 2 ? args[1] : nullptr);
        return;
    }
    if (!strcmp(args[0], "offer")) {
        cmd_offer(args, count);
        return;
    }
    if (!strcmp(args[0], "mark")) {
        cmd_mark(args, count);
        return;
    }
    if (!strcmp(args[0], "offers")) {
        cmd_offers(args, count);
        return;
    }
    if (!strcmp(args[0], "hide")) {
        bool on = !strcmp(args[1], "on");
        bool works = job_market_force(on);
        g_host->log("[core] job hide: %s%s", on ? "on" : "off", on && !works ? ", but the hook isn't there" : "");
        return;
    }
    if (!strcmp(args[0], "server")) {
        cmd_server_jobs();
        return;
    }
    uint8_t *pl = player();
    if (!pl) {
        g_host->log("[core] job: no economy/player (load a profile)");
        return;
    }
    bool trailer = own_trailer(pl);
    job_info info;
    if (!strcmp(args[0], "get") && count >= 3) {
        bool teleport = count >= 4 && !strcmp(args[3], "tp");
        uint64_t src = strcmp(args[1], "here") ? otp::token(args[1]) : here_city(s), dst = otp::token(args[2]);
        if (!src || !dst) {
            g_host->log("[core] job: bad city name (or no company near the truck for 'here')");
            return;
        }
        if (!strcmp(args[1], "here")) {
            char name[13];
            g_host->log("[core] job: here = %s", otp::token_str(src, name));
        }
        job_info_init(&info);
        bool ok;
        __try {
            ok = game_fn<bool(job_info *, uint64_t *, uint64_t *)>(FN_JOB_PICK)(&info, &src, &dst);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
            g_host->log("[core] job: FAULT in pick");
        }
        if (!ok) {
            g_host->log("[core] job: no linked companies between %s and %s", args[1], args[2]);
        } else {
            log_job_info("picked", &info);
            run_take(&info, teleport, trailer);
        }
        job_info_free(&info);
    } else if (!strcmp(args[0], "take") && count >= 5) {
        bool teleport = false;
        const char *cargo = nullptr, *trailer = nullptr;
        for (int i = 5; i < count; i++) {
            if (!strcmp(args[i], "tp")) teleport = true;
            else if (i == 5 && strcmp(args[i], "-")) cargo = args[i];
            else if (i == 6 && strcmp(args[i], "-")) trailer = args[i];
        }
        job_info_init(&info);
        info.src_company = otp::token(args[1]);
        info.src_city = otp::token(args[2]);
        info.dst_company = otp::token(args[3]);
        info.dst_city = otp::token(args[4]);
        info.cargo = cargo ? otp::token(cargo) : 0;
        if (!info.src_company || !info.src_city || !info.dst_company || !info.dst_city || (cargo && !info.cargo)) {
            g_host->log("[core] job: bad name (a-z 0-9 _, up to 12 chars)");
        } else if (check_company("source", info.src_company, info.src_city) &&
                   check_company("target", info.dst_company, info.dst_city)) {
            if (trailer) game_fn<void(void *, const char *)>(FN_STR_ASSIGN)(info.trailer_def, trailer);
            run_take(&info, teleport, trailer);
        }
        job_info_free(&info);
    } else {
        g_host->log("[core] job: usage: job status | job cancel [yes] | job where [n] | job dump [file] |job get <src_city|here> <dst_city> [tp] | "
                    "job take <src_co> <src_city> <dst_co> <dst_city> [cargo|-] [trailer_def|-] [tp]");
    }
}
