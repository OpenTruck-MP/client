#include <windows.h>
#include <dpapi.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <new>
#include <vector>

#include "server_password.h"
#include "shared/hex.h"
#include "shared/password.h"

#pragma comment(lib, "crypt32")

namespace server_password {

struct entry {
    std::string address, text;
    bool keep, saved;  // keep: the player wants it in the file. saved: it's there
};
static SRWLOCK g_lock = SRWLOCK_INIT;
static std::vector<entry> g_entries;
static std::string g_path;

struct locked {
    locked() { AcquireSRWLockExclusive(&g_lock); }
    ~locked() { ReleaseSRWLockExclusive(&g_lock); }
};
static void wipe(std::string *text) {
    if (!text->empty()) SecureZeroMemory(&(*text)[0], text->size());
    text->clear();
}
static DATA_BLOB purpose() {
    static const char text[] = "opentruck server password";
    return {(DWORD)sizeof text, (BYTE *)text};
}
static entry *find(const std::string &address) {
    for (auto &known : g_entries)
        if (known.address == address) return &known;
    return nullptr;
}

std::string address_of(const char *host, uint16_t port) {
    char address[160];
    snprintf(address, sizeof address, "%s:%u", host, port);
    for (char *c = address; *c; c++)
        if (*c >= 'A' && *c <= 'Z') *c += 'a' - 'A';
    return address;
}

static bool unprotect(const char *digits, std::string *text) {
    size_t len = strlen(digits);
    if (!len || len % 2) return false;
    std::vector<uint8_t> blob(len / 2);
    if (!hex::decode_strict(digits, blob.size(), blob.data())) return false;
    DATA_BLOB in = {(DWORD)blob.size(), blob.data()}, extra = purpose(), out = {};
    if (!CryptUnprotectData(&in, nullptr, &extra, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    text->assign((const char *)out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return password::text_ok(*text);
}
static bool protect(const std::string &text, std::string *digits) {
    DATA_BLOB in = {(DWORD)text.size(), (BYTE *)text.data()}, extra = purpose(), out = {};
    if (!CryptProtectData(&in, L"opentruck server password", &extra, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    digits->assign(out.cbData * 2 + 1, 0);
    hex::encode(out.pbData, out.cbData, &(*digits)[0]);
    digits->pop_back();
    LocalFree(out.pbData);
    return true;
}
static bool save() {
    if (g_path.empty()) return false;
    std::string next = g_path + ".new", digits;
    FILE *out = fopen(next.c_str(), "w");
    if (!out) return false;
    fprintf(out, "# Passwords of servers you joined. Only this Windows account can open them.\n");
    bool ok = true;
    for (auto &known : g_entries)
        if (known.saved) {
            if (protect(known.text, &digits)) fprintf(out, "%s %s\n", known.address.c_str(), digits.c_str());
            else ok = false;
        }
    ok = !ferror(out) && ok;
    ok = !fclose(out) && ok;
    ok = ok && MoveFileExA(next.c_str(), g_path.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileA(next.c_str());
    return ok;
}

void load(const char *path) {
    locked hold;
    g_path = path;
    for (auto &known : g_entries) wipe(&known.text);
    g_entries.clear();
    FILE *in = fopen(path, "r");
    if (!in) return;
    char line[2400], address[160], digits[2200];
    while (fgets(line, sizeof line, in)) {
        entry known = {"", "", true, true};
        if (line[0] == '#' || sscanf(line, "%159s %2199s", address, digits) != 2 || find(address) || !unprotect(digits, &known.text)) continue;
        known.address = address;
        g_entries.push_back(known);
    }
    fclose(in);
}
void set(const std::string &address, const std::string &text, bool keep) {
    if (!password::text_ok(text)) return;
    locked hold;
    entry *known = find(address);
    if (!known) {
        g_entries.push_back({address, "", false, false});
        known = &g_entries.back();
    }
    bool was_saved = known->saved;
    wipe(&known->text);
    known->text = text;
    known->keep = keep;
    known->saved = false;
    if (was_saved) save();  // the old one is out of the file, this one goes in when it worked
}
bool get(const std::string &address, std::string *text) {
    locked hold;
    entry *known = find(address);
    if (!known) return false;
    if (text) *text = known->text;
    return true;
}
void worked(const std::string &address) {
    locked hold;
    entry *known = find(address);
    if (!known || !known->keep || known->saved) return;
    known->saved = true;
    known->saved = save();
}
void forget(const std::string &address) {
    locked hold;
    for (size_t i = g_entries.size(); i-- > 0;)
        if (g_entries[i].address == address) {
            bool was_saved = g_entries[i].saved;
            wipe(&g_entries[i].text);
            g_entries.erase(g_entries.begin() + (ptrdiff_t)i);
            if (was_saved) save();
        }
}

struct slow_key::state {
    std::string text;
    uint8_t salt[otp::AUTH_SALT_SIZE], key[password::KEY_SIZE];
    uint32_t kb, passes;
    HMODULE module;  // the DLL stays loaded until the thread is done
    bool ok;
    std::atomic<bool> done;
    ~state() {
        wipe(&text);
        SecureZeroMemory(key, sizeof key);
    }
};
static DWORD WINAPI key_thread(void *arg) {
    auto *held = (std::shared_ptr<slow_key::state> *)arg;
    HMODULE module = (*held)->module;
    {
        slow_key::state &work = **held;
        try {
            password::make_key(work.text, work.salt, work.key, work.kb, work.passes);
            work.ok = true;
        } catch (const std::bad_alloc &) {
            work.ok = false;
        }
        work.done = true;
    }
    delete held;
    FreeLibraryAndExitThread(module, 0);
}
bool slow_key::start(const std::string &text, const uint8_t salt[otp::AUTH_SALT_SIZE], uint32_t kb, uint32_t passes) {
    cancel();
    auto made = std::make_shared<state>();
    made->text = text;
    memcpy(made->salt, salt, sizeof made->salt);
    made->kb = kb;
    made->passes = passes;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&key_thread, &made->module)) return false;
    auto *held = new std::shared_ptr<state>(made);
    HANDLE thread = CreateThread(nullptr, 0, key_thread, held, 0, nullptr);
    if (!thread) {
        FreeLibrary(made->module);
        delete held;
        return false;
    }
    SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
    CloseHandle(thread);
    shared_ = made;
    return true;
}
bool slow_key::poll(uint8_t key[32], bool *ok) {
    if (!shared_ || !shared_->done) return false;
    memcpy(key, shared_->key, password::KEY_SIZE);
    *ok = shared_->ok;
    shared_.reset();
    return true;
}

}  // namespace server_password
