// Client plugin VMs (see plugins_internal.h). Same sandbox as the server's (server/src/plugins/plugins.cpp): luaL_sandbox
// (read-only builtins, a writable global table per plugin), no io/os in Luau, a CPU budget per call (interrupt callback) and
// a memory cap (allocator). Stricter numbers, because this runs inside the player's frame. Source only: bytecode is
// compiled here from the bundle's text, never loaded from the network.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>

#include "luacode.h"
#include "plugins_internal.h"

namespace cplug {
namespace {
int64_t g_qpf;
int64_t qpc() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!g_qpf) {
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        g_qpf = freq.QuadPart;
    }
    return now.QuadPart;
}

void *plugin_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    plugin *p = (plugin *)ud;
    if (!ptr) osize = 0;
    if (nsize == 0) {
        free(ptr);
        p->mem_used -= osize;
        return nullptr;
    }
    if (p->mem_limited && nsize > osize && p->mem_used - osize + nsize > MEM_CAP) return nullptr;  // "not enough memory"
    void *out = realloc(ptr, nsize);
    if (out) {
        p->mem_used = p->mem_used - osize + nsize;
        p->mem_peak = std::max(p->mem_peak, p->mem_used);
    }
    return out;
}
void plugin_interrupt(lua_State *L, int gc) {
    if (gc >= 0) return;  // GC step: not a safe point to raise from
    plugin *p = plugin_of(L);
    if (p->deadline && qpc() > p->deadline) luaL_error(L, "cpu budget exceeded (%.0f ms)", p->budget_ms);
}

int load_chunk(lua_State *L, const std::string &chunk_name, const std::string &source) {
    lua_CompileOptions options = {};
    options.optimizationLevel = 1;
    options.debugLevel = 1;
    size_t size = 0;
    char *bytecode = luau_compile(source.data(), source.size(), &options, &size);
    int status = luau_load(L, ("=" + chunk_name).c_str(), bytecode, size, 0);
    free(bytecode);
    return status;
}

// ---- require: the same paths as the server's (luau-lsp + the plugin's .luaurc), with client/ for server/ ----
std::string caller_dir(lua_State *L, const plugin &p) {  // what ./ means in the chunk that called require
    lua_Debug ar = {};
    std::string prefix = "=" + p.id + "/";
    if (!lua_getinfo(L, 1, "s", &ar) || !ar.source || strncmp(ar.source, prefix.c_str(), prefix.size())) return "client";
    std::string file = ar.source + prefix.size();
    size_t slash = file.find_last_of('/');
    std::string dir = slash == std::string::npos ? "" : file.substr(0, slash);
    std::string base = slash == std::string::npos ? file : file.substr(slash + 1);
    if (base == "init.luau" || base == "init.lua") {  // init.luau stands for its folder
        slash = dir.find_last_of('/');
        dir = slash == std::string::npos ? "" : dir.substr(0, slash);
    }
    return dir;
}
bool join_path(const std::string &dir, const std::string &rel, std::string *out) {  // false: leaves the bundle
    std::vector<std::string> parts;
    for (const std::string *piece : {&dir, &rel}) {
        size_t at = 0;
        while (at <= piece->size()) {
            size_t slash = piece->find('/', at);
            if (slash == std::string::npos) slash = piece->size();
            std::string part = piece->substr(at, slash - at);
            at = slash + 1;
            if (part.empty() || part == ".") continue;
            if (part == "..") {
                if (parts.empty()) return false;
                parts.pop_back();
            } else parts.push_back(part);
        }
    }
    out->clear();
    for (auto &part : parts) *out += (out->empty() ? "" : "/") + part;
    return !out->empty();
}
bool is_api_module(const std::string &base) {  // any module named opentruck is the API (that file is the IDE stub)
    return base == "opentruck" || (base.size() > 10 && !base.compare(base.size() - 10, 10, "/opentruck"));
}
int l_require(lua_State *L) {
    plugin *p = plugin_of(L);
    std::string name = luaL_checkstring(L, 1);
    for (const char *ext : {".luau", ".lua"}) {
        size_t ext_len = strlen(ext);
        if (name.size() > ext_len && !name.compare(name.size() - ext_len, ext_len, ext)) name.resize(name.size() - ext_len);
    }
    bool ok = !name.empty() && name.find("//") == std::string::npos;
    for (char ch : name) ok = ok && (isalnum((unsigned char)ch) || ch == '_' || ch == '-' || ch == '.' || ch == '/' || ch == '@');
    if (!ok) luaL_error(L, "require: bad module path '%s' (letters, digits, _ - . / @)", name.c_str());
    std::vector<std::string> bases;
    std::string joined;
    if (name == "@opentruck") bases = {"opentruck"};
    else if (name[0] == '@') {
        size_t slash = name.find('/');
        std::string alias = name.substr(1, slash == std::string::npos ? std::string::npos : slash - 1);
        if ((alias != "shared" && alias != "client") || slash == std::string::npos ||
            !join_path(alias, name.substr(slash + 1), &joined) || joined.compare(0, alias.size() + 1, alias + "/"))
            luaL_error(L, "require: unknown alias in '%s' (@opentruck, @shared/..., @client/...)", name.c_str());
        bases = {joined};
    } else if (!name.compare(0, 2, "./") || !name.compare(0, 3, "../")) {
        if (!join_path(caller_dir(L, *p), name, &joined)) luaL_error(L, "require: '%s' leaves the plugin", name.c_str());
        bases = {joined};
    } else {
        if (!join_path("", name, &joined) || joined != name) luaL_error(L, "require: bad module path '%s'", name.c_str());
        if (!name.compare(0, 7, "client/") || !name.compare(0, 7, "shared/")) bases = {name};
        else bases = {name == "opentruck" ? name : "client/" + name, "shared/" + name};
    }
    if (is_api_module(bases[0])) {
        lua_getref(L, p->module_ref);
        return 1;
    }
    std::string file;
    for (auto &base : bases)
        for (const char *suffix : {".luau", ".lua", "/init.luau", "/init.lua"})
            if (file.empty() && p->files.count(base + suffix)) file = base + suffix;
    if (file.empty()) luaL_error(L, "require: no module '%s' in the plugin", name.c_str());
    auto cached = p->modules.find(file);
    if (cached != p->modules.end()) {
        lua_getref(L, cached->second);
        return 1;
    }
    if (std::find(p->loading.begin(), p->loading.end(), file) != p->loading.end())
        luaL_error(L, "require: cycle through '%s'", file.c_str());
    if (load_chunk(L, p->id + "/" + file, p->files[file]) != LUA_OK) lua_error(L);
    struct pop_on_exit {  // errors unwind as C++ exceptions in Luau
        std::vector<std::string> &loading;
        ~pop_on_exit() { loading.pop_back(); }
    } guard{p->loading};
    p->loading.push_back(file);
    lua_call(L, 0, 1);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_pushboolean(L, 1);
    }
    p->modules[file] = lua_ref(L, -1);
    return 1;
}
}  // namespace

double runtime_now() { return qpc() / (double)g_qpf; }

bool bundle_parse(const std::vector<uint8_t> &data, std::map<std::string, std::string> *files, std::string *err) {
    size_t at = 7;
    if (data.size() < at || memcmp(data.data(), "OTPB", 4) || data[4] != otp::BUNDLE_VERSION) {
        *err = "not a bundle (or a newer format)";
        return false;
    }
    uint16_t count;
    memcpy(&count, data.data() + 5, 2);
    for (int i = 0; i < count; i++) {
        uint16_t path_len;
        uint32_t size;
        if (at + 2 > data.size()) break;
        memcpy(&path_len, data.data() + at, 2);
        at += 2;
        if (at + path_len + 4 > data.size()) break;
        std::string path((const char *)data.data() + at, path_len);
        at += path_len;
        memcpy(&size, data.data() + at, 4);
        at += 4;
        if (at + size > data.size()) break;
        bool safe = path.compare(0, 7, "client/") == 0 || path.compare(0, 7, "shared/") == 0;
        std::string clean;
        if (!safe || !join_path("", path, &clean) || clean != path) {
            *err = "bad path in bundle: " + path;
            return false;
        }
        (*files)[path].assign((const char *)data.data() + at, size);
        at += size;
        if (i + 1 == count && at == data.size()) return true;
    }
    if (count == 0 && at == data.size()) return true;
    *err = "truncated bundle";
    return false;
}

bool runtime_call(plugin &p, int nargs, const char *what, double budget_ms) {
    int64_t start = qpc();
    p.budget_ms = budget_ms;
    p.deadline = start + (int64_t)(g_qpf * budget_ms / 1000);
    int status = lua_pcall(p.T, nargs, 0, 0);
    p.deadline = 0;
    p.cpu_ms += (qpc() - start) * 1000.0 / g_qpf;
    p.calls++;
    if (status == LUA_OK) return true;
    const char *message = lua_tostring(p.T, -1);
    p.last_error = message ? message : "(error object is not a string)";
    lua_pop(p.T, 1);
    g_host->log("[plugin %s] error in %s: %s", p.id.c_str(), what, p.last_error.c_str());
    if (++p.faults >= MAX_FAULTS) {
        runtime_unload(p, "disabled: too many errors", false);
        p.disabled = true;
        p.status += " (last: " + p.last_error + ")";
    }
    return false;
}

uint32_t timer_add(plugin &p, double delay, double every, int ref) {
    if (p.timers.size() >= MAX_TIMERS) return 0;
    timer t = {p.next_timer++, runtime_now() + delay, every, ref};
    p.timers.push_back(t);
    return t.id;
}
void timer_cancel(plugin &p, uint32_t id) {
    auto it = std::find_if(p.timers.begin(), p.timers.end(), [&](const timer &t) { return t.id == id; });
    if (it == p.timers.end()) return;
    lua_unref(p.L, it->ref);
    p.timers.erase(it);
}

bool runtime_load(plugin &p) {
    p.last_error.clear();
    p.faults = 0;
    p.disabled = false;
    std::string main;
    for (const char *entry : {"client/main.luau", "client/init.luau", "client/main.lua", "client/init.lua"})
        if (main.empty() && p.files.count(entry)) main = entry;
    if (main.empty()) {
        p.status = "failed: no client/main.luau";
        return false;
    }
    p.mem_used = p.mem_peak = 0;
    p.cpu_ms = 0;
    p.calls = 0;
    p.L = lua_newstate(plugin_alloc, &p);
    if (!p.L) {
        p.status = "failed: lua_newstate";
        return false;
    }
    lua_callbacks(p.L)->userdata = &p;
    lua_callbacks(p.L)->interrupt = plugin_interrupt;
    luaL_openlibs(p.L);
    build_api(p);
    lua_pushcfunction(p.L, l_require, "require");
    lua_setglobal(p.L, "require");
    luaL_sandbox(p.L);
    p.T = lua_newthread(p.L);
    lua_ref(p.L, -1);  // kept until lua_close
    lua_pop(p.L, 1);
    luaL_sandboxthread(p.T);
    p.mem_limited = true;

    auto fail = [&](const std::string &why) {
        std::string text = "failed: " + why;
        if (p.L) runtime_unload(p, text.c_str(), false);
        g_host->log("[plugin %s] %s", p.id.c_str(), text.c_str());
        return false;
    };
    if (load_chunk(p.T, p.id + "/" + main, p.files[main]) != LUA_OK) return fail(lua_tostring(p.T, -1));
    if (!runtime_call(p, 0, main.c_str(), LOAD_BUDGET_MS)) return p.L ? fail(p.last_error) : false;
    for (int ref : std::vector<int>(p.handlers[EV_LOAD])) {
        if (!p.L) break;
        lua_settop(p.T, 0);
        lua_getref(p.T, ref);
        if (!runtime_call(p, 0, "onLoad", LOAD_BUDGET_MS)) return p.L ? fail("onLoad: " + p.last_error) : false;
    }
    if (!p.L) return false;
    p.status = "running";
    g_host->log("[plugins] loaded %s %s '%s'", p.id.c_str(), p.version.c_str(), p.name.c_str());
    return true;
}

void runtime_unload(plugin &p, const char *why, bool run_on_unload) {
    if (!p.L) return;
    if (run_on_unload)
        for (int ref : std::vector<int>(p.handlers[EV_UNLOAD])) {
            lua_settop(p.T, 0);
            lua_getref(p.T, ref);
            int64_t start = qpc();  // no fault counting here: the VM is going anyway
            p.budget_ms = CALL_BUDGET_MS;
            p.deadline = start + (int64_t)(g_qpf * CALL_BUDGET_MS / 1000);
            if (lua_pcall(p.T, 0, 0, 0) != LUA_OK) g_host->log("[plugin %s] error in onUnload: %s", p.id.c_str(), lua_tostring(p.T, -1));
            p.deadline = 0;
        }
    lua_close(p.L);
    p.L = p.T = nullptr;
    for (auto &list : p.handlers) list.clear();
    p.timers.clear();
    p.modules.clear();
    p.loading.clear();
    p.module_ref = LUA_NOREF;
    p.mem_limited = false;
    p.status = why;
    api_plugin_gone(p);
    g_host->log("[plugins] %s %s", p.id.c_str(), why);
}

void runtime_tick(plugin &p, double now) {
    if (!p.L) return;
    std::vector<std::pair<double, uint32_t>> due;
    for (auto &t : p.timers)
        if (t.due <= now) due.push_back({t.due, t.id});
    std::sort(due.begin(), due.end());
    for (auto &[at, id] : due) {
        if (!p.L) return;
        auto it = std::find_if(p.timers.begin(), p.timers.end(), [&](const timer &t) { return t.id == id; });
        if (it == p.timers.end()) continue;  // cancelled by an earlier timer
        lua_settop(p.T, 0);
        lua_getref(p.T, it->ref);
        if (it->every > 0) it->due = std::max(it->due + it->every, now + 0.001);
        else {
            lua_unref(p.L, it->ref);
            p.timers.erase(it);
        }
        runtime_call(p, 0, "timer");
    }
}
}  // namespace cplug
