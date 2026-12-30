// opentruck_setup.exe: installer with both DLLs and the tester config.ini built in (docs/16 "Setup exe").
// Before installing it asks the update server (config.ini update_url) for the signed manifest; if the server has another
// build, it downloads that one (signature + SHA-256 checked) and installs it instead. If the server can't be reached or
// rejects, the built-in build is installed.
//
//   opentruck_setup.exe [--name <name>] [--game ats|ets2] [--dir <game folder>] [--offline] [--url <update url>]
//   opentruck_setup.exe --uninstall [--purge]
// The plugin goes into every installed game it finds (ATS and ETS2, games.h), or only the --game / --dir one (--ats <folder>
// is the old spelling of --dir). The data folder (core, config.ini) is one for both games.
// The web server appends "OTSETUP-URL=<url>" to the exe it hands a tester (web/src/routes/updates.ts): that keyed update
// URL is used like --url. --data <folder> installs the data part elsewhere than %LOCALAPPDATA%\opentruck (tests). Double-clicked, it waits for Enter
// at the end; run from a console, it doesn't.
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <string>
#include <vector>
#include "../src/common/otupd.h"
#include "../src/common/ini.h"
#include "shared/games.h"
#include "shared/otp.h"  // fnv1a
#include "ot_rev.h"  // OT_GIT_REV (generated)
#include "setup_res.h"

static bool g_pause;

static int finish(int code) {
    if (g_pause) {
        printf("\nPress Enter to close.");
        getchar();
    }
    return code;
}
static int fail(const char *fmt, const char *arg1 = "", const char *arg2 = "") {
    printf("\nERROR: ");
    printf(fmt, arg1, arg2);
    printf("\n");
    return finish(1);
}

static bool load_resource(int id, std::string *out) {
    HRSRC resource = FindResourceA(nullptr, MAKEINTRESOURCEA(id), (LPCSTR)RT_RCDATA);
    HGLOBAL loaded = resource ? LoadResource(nullptr, resource) : nullptr;
    const char *data = loaded ? (const char *)LockResource(loaded) : nullptr;
    if (!data) return false;
    out->assign(data, SizeofResource(nullptr, resource));
    return true;
}

static bool exists(const std::string &path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }
static bool game_ok(const std::string &dir, const games::game_t &game) {
    return !dir.empty() && exists(dir + "\\bin\\win_x64\\" + game.exe);
}
// The game whose exe is in this folder, or null.
static const games::game_t *game_in(const std::string &dir) {
    for (const games::game_t &game : games::k_games)
        if (game_ok(dir, game)) return &game;
    return nullptr;
}

// Steam's install folder and every library in steamapps\libraryfolders.vdf ("path" "D:\\SteamLibrary").
static std::vector<std::string> steam_roots() {
    std::vector<std::string> roots;
    char steam_path[MAX_PATH];
    DWORD size = sizeof steam_path;
    if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath", RRF_RT_REG_SZ, nullptr, steam_path, &size) == ERROR_SUCCESS) {
        std::string steam = steam_path;
        for (char &c : steam)
            if (c == '/') c = '\\';
        roots.push_back(steam);
        std::string vdf;
        if (otupd::read_file((steam + "\\steamapps\\libraryfolders.vdf").c_str(), &vdf)) {
            for (size_t at = vdf.find("\"path\""); at != std::string::npos; at = vdf.find("\"path\"", at)) {
                at += 6;
                size_t quote = vdf.find('"', at);
                if (quote == std::string::npos) break;
                std::string library;
                for (quote++; quote < vdf.size() && vdf[quote] != '"'; quote++) {
                    if (vdf[quote] == '\\' && quote + 1 < vdf.size()) quote++;
                    library += vdf[quote];
                }
                roots.push_back(library);
                at = quote;
            }
        }
    }
    if (const char *program_files = getenv("ProgramFiles(x86)")) roots.push_back(std::string(program_files) + "\\Steam");
    return roots;
}
static std::string find_game(const games::game_t &game) {
    for (const std::string &root : steam_roots()) {
        std::string dir = root + "\\steamapps\\common\\" + game.steam_dir;
        if (game_ok(dir, game)) return dir;
    }
    return "";
}

// The game's exe from this folder is running (one whose path we can't read counts too).
static bool game_running(const std::string &dir, const games::game_t &game) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32 entry = {sizeof entry};
    bool running = false;
    for (BOOL ok = Process32First(snapshot, &entry); ok && !running; ok = Process32Next(snapshot, &entry)) {
        if (_stricmp(entry.szExeFile, game.exe)) continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        char path[MAX_PATH];
        DWORD path_len = sizeof path;
        if (!process || !QueryFullProcessImageNameA(process, 0, path, &path_len) || !_strnicmp(path, dir.c_str(), dir.size()))
            running = true;
        if (process) CloseHandle(process);
    }
    CloseHandle(snapshot);
    return running;
}

// ---- config.ini lines ----
static std::vector<std::string> split_lines(const std::string &text) {
    std::vector<std::string> lines;
    size_t at = 0;
    while (at < text.size()) {
        size_t line_end = text.find('\n', at);
        if (line_end == std::string::npos) line_end = text.size();
        std::string line = text.substr(at, line_end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        at = line_end + 1;
    }
    return lines;
}
static bool is_key(const std::string &line, const char *key, size_t *value_at) {
    const char *value = ini::match_key(line.c_str(), key);
    if (!value) return false;
    while (*value == ' ' || *value == '\t') value++;
    *value_at = value - line.c_str();
    return true;
}
static std::string ini_get(const std::vector<std::string> &lines, const char *key) {
    for (const std::string &line : lines) {
        size_t value_at;
        if (!is_key(line, key, &value_at)) continue;
        std::string value = line.substr(value_at);
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
        return value;
    }
    return "";
}
static void ini_set(std::vector<std::string> &lines, const char *key, const std::string &value) {
    size_t value_at;
    for (std::string &line : lines) {
        if (is_key(line, key, &value_at)) {
            line = std::string(key) + " = " + value;
            return;
        }
    }
    lines.push_back(std::string(key) + " = " + value);
}
static std::string join_lines(const std::vector<std::string> &lines) {
    std::string text;
    for (const std::string &line : lines) text += line + "\r\n";
    return text;
}
// The beta server moved. Its old address is only kept as a hash.
static bool old_server(std::string host) {
    for (char &c : host) c = (char)tolower((unsigned char)c);
    return otp::fnv1a(host.data(), host.size()) == 0xbe13dc53u;
}
static bool name_ok(const std::string &name) {
    if (name.empty() || name.size() > 32) return false;
    for (char c : name)
        if (isspace((unsigned char)c)) return false;
    return true;
}

// The update URL the web server appended after our PE image, or "". Only the file's tail is searched, and the value must
// look like a URL, so the marker string in our own .rdata can't match.
static std::string embedded_url() {
    char self[MAX_PATH];
    DWORD len = GetModuleFileNameA(nullptr, self, sizeof self);
    std::string exe;
    if (!len || len >= sizeof self || !otupd::read_file(self, &exe)) return "";
    const char marker[] = "OTSETUP-URL=";
    size_t from = exe.size() > 1024 ? exe.size() - 1024 : 0, at = exe.rfind(marker);
    if (at == std::string::npos || at < from) return "";
    at += sizeof marker - 1;
    size_t end = exe.find_first_of("\r\n", at);
    std::string url = exe.substr(at, end == std::string::npos ? std::string::npos : end - at);
    if (url.compare(0, 7, "http://") && url.compare(0, 8, "https://")) return "";
    for (char c : url)
        if ((unsigned char)c <= ' ' || (unsigned char)c >= 0x7f) return "";
    return url;
}

// ---- files ----
static void delete_matching(const std::string &dir, const char *pattern) {
    WIN32_FIND_DATAA found;
    HANDLE search = FindFirstFileA((dir + "\\" + pattern).c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileA((dir + "\\" + found.cFileName).c_str());
    } while (FindNextFileA(search, &found));
    FindClose(search);
}
static void delete_tree(const std::string &dir) {
    WIN32_FIND_DATAA found;
    HANDLE search = FindFirstFileA((dir + "\\*").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(found.cFileName, ".") || !strcmp(found.cFileName, "..")) continue;
            std::string path = dir + "\\" + found.cFileName;
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                delete_tree(path);
            } else {
                SetFileAttributesA(path.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileA(path.c_str());
            }
        } while (FindNextFileA(search, &found));
        FindClose(search);
    }
    RemoveDirectoryA(dir.c_str());
}
// Old plugins renamed aside by the updater, staged updates, the host's loaded core copies.
static void remove_leftovers(const std::string &plugins, const std::string &data) {
    delete_matching(plugins, "opentruck-old-*.bak");
    DeleteFileA((plugins + "\\opentruck.dll.new").c_str());
    delete_tree(data + "\\update");
    DeleteFileA((data + "\\core\\opentruck_core.next.dll").c_str());
    delete_matching(data + "\\core", "loaded_*.dll");
    DeleteFileA((data + "\\core\\dev").c_str());  // deploy_client.ps1's marker: updates on again
}

int main(int argc, char **argv) {
    DWORD console_procs[2];
    g_pause = GetConsoleProcessList(console_procs, 2) <= 1;  // our own console = started from Explorer
    std::string name, game_dir, data, url;
    const games::game_t *only_game = nullptr;
    bool uninstall = false, purge = false, offline = false;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        while (*arg == '-' || *arg == '/') arg++;
        const char *value = i + 1 < argc ? argv[i + 1] : nullptr;
        if (!_stricmp(arg, "uninstall")) {
            uninstall = true;
        } else if (!_stricmp(arg, "purge")) {
            purge = true;
        } else if (!_stricmp(arg, "offline")) {
            offline = true;
        } else if (!_stricmp(arg, "name") && value) {
            name = value;
            i++;
        } else if ((!_stricmp(arg, "dir") || !_stricmp(arg, "ats")) && value) {
            game_dir = value;
            i++;
        } else if (!_stricmp(arg, "game") && value && games::find(value)) {
            only_game = games::find(value);
            i++;
        } else if (!_stricmp(arg, "data") && value) {
            data = value;
            i++;
        } else if (!_stricmp(arg, "url") && value) {
            url = value;
            i++;
        } else {
            printf("usage: opentruck_setup [--name <name>] [--game ats|ets2] [--dir <game folder>] [--offline] [--url <update url>]\n"
                   "       opentruck_setup --uninstall [--purge]\n");
            return finish(2);
        }
    }
    printf("opentruck setup (built-in build %s)\n\n", OT_GIT_REV);

    struct target {
        const games::game_t *game;
        std::string dir, plugins, plugin;
    };
    std::vector<target> targets;
    while (!game_dir.empty() && (game_dir.back() == '\\' || game_dir.back() == '/')) game_dir.pop_back();
    if (!game_dir.empty()) {
        const games::game_t *game = game_in(game_dir);
        if (!game || (only_game && game != only_game))
            return fail("no %s in %s", only_game ? only_game->exe : "amtrucks.exe or eurotrucks2.exe", game_dir.c_str());
        targets.push_back({game, game_dir});
    } else {
        for (const games::game_t &game : games::k_games) {
            if (only_game && &game != only_game) continue;
            std::string dir = find_game(game);
            if (!dir.empty()) targets.push_back({&game, dir});
        }
    }
    if (targets.empty())
        return fail("%s not found. Run again with --dir \"<...\\steamapps\\common\\<game folder>>\".",
                    only_game ? only_game->name : "American Truck Simulator / Euro Truck Simulator 2");
    for (target &t : targets) {
        if (game_running(t.dir, *t.game)) return fail("%s is running. Close the game, then run this again.", t.game->name);
        t.plugins = t.dir + "\\bin\\win_x64\\plugins";
        t.plugin = t.plugins + "\\opentruck.dll";
    }
    if (data.empty()) {
        char local_app_data[MAX_PATH];
        DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", local_app_data, sizeof local_app_data);
        if (!len || len >= sizeof local_app_data) return fail("LOCALAPPDATA is not set");
        data = std::string(local_app_data) + "\\opentruck";
    }
    std::string core_dir = data + "\\core", core = core_dir + "\\opentruck_core.dll", config_path = data + "\\config.ini";
    for (const target &t : targets) printf("Game:  %s (%s)\n", t.dir.c_str(), t.game->short_name);
    printf("Data:  %s\n", data.c_str());

    if (uninstall) {
        for (const target &t : targets) {
            DeleteFileA(t.plugin.c_str());
            remove_leftovers(t.plugins, data);
        }
        if (purge) {
            delete_tree(data);
            printf("\nRemoved the plugin and everything in the data folder.\n");
        } else {
            delete_tree(core_dir);
            printf("\nRemoved the plugin and the core. Kept config.ini and identity.key (your player key);\n"
                   "run with --uninstall --purge to delete those too.\n");
        }
        return finish(0);
    }

    // ---- built-in files, then maybe a newer build from the update server ----
    std::string plugin_dll, core_dll, config_template;
    if (!load_resource(IDR_PLUGIN, &plugin_dll) || !load_resource(IDR_CORE, &core_dll) || !load_resource(IDR_CONFIG, &config_template))
        return fail("this setup is damaged (built-in files missing)");
    std::string existing_config;
    bool fresh = !otupd::read_file(config_path.c_str(), &existing_config);
    std::vector<std::string> config = split_lines(fresh ? config_template : existing_config);
    if (url.empty()) url = embedded_url();
    bool url_given = !url.empty();  // --url or the tester key URL: replaces the one in config.ini
    if (url.empty()) url = ini_get(config, "update_url");
    if (url.empty()) url = ini_get(split_lines(config_template), "update_url");
    if (url.empty()) url = OT_DEFAULT_UPDATE_URL;
    if (!url.empty() && url.back() != '/') url += '/';
    std::string build = OT_GIT_REV;
    if (offline || url.empty()) {
        printf("Update check: %s\n", offline ? "skipped (--offline)" : "no update URL built in");
    } else if (!otupd::have_release_key()) {
        printf("Update check: skipped (this setup has no release key)\n");
    } else {
        printf("Update check: %smanifest.txt\n", url.c_str());
        char err[200] = "";
        std::string manifest_text;
        otupd::manifest release;
        const otupd::file *plugin_entry = nullptr, *core_entry = nullptr;
        if (!otupd::http_get(url + "manifest.txt", otupd::MAX_MANIFEST, &manifest_text, err, sizeof err) ||
            !otupd::parse(manifest_text, &release, err, sizeof err)) {
            printf("  %s; installing the built-in build\n", err);
        } else {
            for (const otupd::file &file : release.files) (strcmp(file.name, "opentruck.dll") ? core_entry : plugin_entry) = &file;
            if (!plugin_entry || !core_entry) {
                printf("  the manifest doesn't list both DLLs; installing the built-in build\n");
            } else if (otupd::matches(plugin_dll, *plugin_entry) && otupd::matches(core_dll, *core_entry)) {
                printf("  the built-in build is the current one (%s)\n", release.build);
                otupd::remember_serial((data + "\\").c_str(), release);
            } else if (otupd::too_old((data + "\\").c_str(), release)) {
                printf("  the server has an older build (%s); installing the built-in build\n", release.build);
            } else {
                printf("  the server has a different build (%s); downloading it\n", release.build);
                std::string new_plugin, new_core;
                if (!otupd::download(url, *plugin_entry, &new_plugin, err, sizeof err) ||
                    !otupd::download(url, *core_entry, &new_core, err, sizeof err)) {
                    printf("  %s; installing the built-in build\n", err);
                } else {
                    plugin_dll.swap(new_plugin);
                    core_dll.swap(new_core);
                    build = release.build;
                    otupd::remember_serial((data + "\\").c_str(), release);
                }
            }
        }
    }

    // ---- install ----
    CreateDirectoryA(data.c_str(), nullptr);
    CreateDirectoryA(core_dir.c_str(), nullptr);
    for (const target &t : targets) {
        CreateDirectoryA(t.plugins.c_str(), nullptr);
        remove_leftovers(t.plugins, data);
        if (!otupd::write_file(t.plugin.c_str(), plugin_dll))
            return fail("can't write %s (error %s)", t.plugin.c_str(), std::to_string(GetLastError()).c_str());
    }
    if (!otupd::write_file(core.c_str(), core_dll))
        return fail("can't write %s (error %s)", core.c_str(), std::to_string(GetLastError()).c_str());
    printf("\nInstalled build %s\n", build.c_str());
    for (const target &t : targets) printf("  %s\n", t.plugin.c_str());
    printf("  %s\n", core.c_str());

    // ---- config.ini: a fresh one from the built-in template; an existing one keeps its settings ----
    if (!url.empty() && (url_given || ini_get(config, "update_url").empty())) ini_set(config, "update_url", url);
    std::string current_name = ini_get(config, "name");
    if (!name.empty() && !name_ok(name)) return fail("the name must be 1 to 32 characters without spaces");
    if (name.empty() && (fresh || current_name.empty() || current_name == "ChangeMe")) {
        for (;;) {
            char input[128];
            printf("\nYour name above your truck (1-32 characters, no spaces): ");
            if (!fgets(input, sizeof input, stdin)) return fail("no name given (use --name)");
            name = input;
            while (!name.empty() && isspace((unsigned char)name.back())) name.pop_back();
            while (!name.empty() && isspace((unsigned char)name[0])) name.erase(0, 1);
            if (name_ok(name)) break;
            printf("Use 1 to 32 characters without spaces.\n");
        }
    }
    if (!name.empty()) ini_set(config, "name", name);
    std::string new_server = ini_get(split_lines(config_template), "server");
    if (!new_server.empty() && old_server(ini_get(config, "server"))) {
        ini_set(config, "server", new_server);
        printf("\nThe server moved, config.ini now joins %s\n", new_server.c_str());
    }
    if (!otupd::write_file(config_path.c_str(), join_lines(config))) return fail("can't write %s", config_path.c_str());

    printf("\nDone. Name: %s, server: %s\n", ini_get(config, "name").c_str(), ini_get(config, "server").c_str());
    printf("Start %s from Steam. It shows a message about the \"SDK\": click OK.\n",
           targets.size() > 1 ? "the game" : targets[0].game->name);
    printf("F2 opens the opentruck window. Updates install by themselves from now on.\n");
    return finish(0);
}
