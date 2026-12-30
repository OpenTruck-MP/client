// Log bundle (logpack.h, docs/17): tools/alpha/collect_logs.ps1 in C++, plus a small zip writer (deflate with the fixed
// Huffman code: no library in the tree, and logs shrink 4-6x with it).
#include <windows.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <string>
#include <vector>
#include "logpack.h"
#include "../../common/otupd.h"  // sha256
#include "shared/games.h"
#include "../../common/ini.h"
#include "ot_rev.h"           // OT_GIT_REV

namespace logpack {

// ---- zip ----

uint32_t crc32(const void *data, size_t len) {
    static uint32_t table[256];
    if (!table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t crc = i;
            for (int bit = 0; bit < 8; bit++) crc = crc & 1 ? 0xEDB88320u ^ (crc >> 1) : crc >> 1;
            table[i] = crc;
        }
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ ((const uint8_t *)data)[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

namespace {

struct bit_writer {
    std::string out;
    uint32_t pending = 0;  // bits not yet written out, LSB first
    int pending_bits = 0;
    void put(uint32_t value, int bits) {  // LSB first
        pending |= value << pending_bits;
        pending_bits += bits;
        while (pending_bits >= 8) {
            out += (char)(pending & 0xFF);
            pending >>= 8;
            pending_bits -= 8;
        }
    }
    void code(uint32_t code, int len) {  // Huffman codes go MSB first
        uint32_t reversed = 0;
        for (int i = 0; i < len; i++) reversed |= ((code >> i) & 1) << (len - 1 - i);
        put(reversed, len);
    }
    void flush() {
        if (pending_bits) {
            out += (char)(pending & 0xFF);
            pending = 0;
            pending_bits = 0;
        }
    }
};

void put_literal(bit_writer &bits, int value) {  // fixed literal/length code (RFC 1951 3.2.6)
    if (value < 144) bits.code(0x30 + value, 8);
    else if (value < 256) bits.code(0x190 + value - 144, 9);
    else if (value < 280) bits.code(value - 256, 7);
    else bits.code(0xC0 + value - 280, 8);
}

const uint16_t LENGTH_BASE[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                  31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t LENGTH_EXTRA[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t DIST_BASE[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,    65,    97,    129,
                                193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t DIST_EXTRA[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

void put_match(bit_writer &bits, int len, int dist) {
    int len_code = 28;
    while (LENGTH_BASE[len_code] > len) len_code--;
    put_literal(bits, 257 + len_code);
    if (LENGTH_EXTRA[len_code]) bits.put(len - LENGTH_BASE[len_code], LENGTH_EXTRA[len_code]);
    int dist_code = 29;
    while (DIST_BASE[dist_code] > dist) dist_code--;
    bits.code(dist_code, 5);
    if (DIST_EXTRA[dist_code]) bits.put(dist - DIST_BASE[dist_code], DIST_EXTRA[dist_code]);
}

}  // namespace

std::string deflate_fixed(const uint8_t *data, size_t len) {
    const int HASH_BITS = 15, WINDOW = 32768, MAX_MATCH = 258, MAX_CHAIN = 32;
    std::vector<int32_t> head(1 << HASH_BITS, -1), prev(len ? len : 1);  // hash chains of earlier positions
    auto hash = [&](size_t i) { return ((data[i] << 10) ^ (data[i + 1] << 5) ^ data[i + 2]) & ((1 << HASH_BITS) - 1); };
    auto insert = [&](size_t i) {
        if (i + 3 > len) return;
        int h = hash(i);
        prev[i] = head[h];
        head[h] = (int32_t)i;
    };
    bit_writer bits;
    bits.put(1, 1);  // BFINAL
    bits.put(1, 2);  // BTYPE 01: fixed Huffman
    for (size_t i = 0; i < len;) {
        int best_len = 0, best_dist = 0;
        if (i + 3 <= len) {
            int max_len = len - i < (size_t)MAX_MATCH ? (int)(len - i) : MAX_MATCH;
            int32_t candidate = head[hash(i)];
            for (int steps = 0; candidate >= 0 && i - candidate <= (size_t)WINDOW && steps < MAX_CHAIN; steps++, candidate = prev[candidate]) {
                if (data[candidate + best_len] != data[i + best_len]) continue;  // can't beat the best so far
                int match_len = 0;
                while (match_len < max_len && data[candidate + match_len] == data[i + match_len]) match_len++;
                if (match_len > best_len) {
                    best_len = match_len;
                    best_dist = (int)(i - candidate);
                    if (match_len == max_len) break;
                }
            }
        }
        if (best_len >= 3) {
            put_match(bits, best_len, best_dist);
            for (int k = 0; k < best_len; k++) insert(i + k);
            i += best_len;
        } else {
            put_literal(bits, data[i]);
            insert(i);
            i++;
        }
    }
    put_literal(bits, 256);  // end of block
    bits.flush();
    return bits.out;
}

static void put_le16(std::string &out, uint32_t value) {
    out += (char)(value & 0xFF);
    out += (char)(value >> 8 & 0xFF);
}
static void put_le32(std::string &out, uint32_t value) {
    put_le16(out, value & 0xFFFF);
    put_le16(out, value >> 16);
}

void zip_writer::add(const char *name, const std::string &data) {
    std::string packed = deflate_fixed((const uint8_t *)data.data(), data.size());
    bool stored = packed.size() >= data.size();
    const std::string &body = stored ? data : packed;
    uint32_t crc = crc32(data.data(), data.size());
    SYSTEMTIME now;
    GetLocalTime(&now);
    uint16_t dos_time = (uint16_t)(now.wHour << 11 | now.wMinute << 5 | now.wSecond / 2);
    uint16_t dos_date = (uint16_t)((now.wYear - 1980) << 9 | now.wMonth << 5 | now.wDay);
    uint32_t header_offset = (uint32_t)out.size(), name_len = (uint32_t)strlen(name);
    // local file header
    put_le32(out, 0x04034b50);
    put_le16(out, 20);  // version needed
    put_le16(out, 0);   // flags
    put_le16(out, stored ? 0 : 8);
    put_le16(out, dos_time);
    put_le16(out, dos_date);
    put_le32(out, crc);
    put_le32(out, (uint32_t)body.size());
    put_le32(out, (uint32_t)data.size());
    put_le16(out, name_len);
    put_le16(out, 0);  // extra field length
    out += name;
    out += body;
    // central directory entry
    put_le32(central_dir, 0x02014b50);
    put_le16(central_dir, 20);  // version made by
    put_le16(central_dir, 20);  // version needed
    put_le16(central_dir, 0);   // flags
    put_le16(central_dir, stored ? 0 : 8);
    put_le16(central_dir, dos_time);
    put_le16(central_dir, dos_date);
    put_le32(central_dir, crc);
    put_le32(central_dir, (uint32_t)body.size());
    put_le32(central_dir, (uint32_t)data.size());
    put_le16(central_dir, name_len);
    put_le16(central_dir, 0);  // extra field length
    put_le16(central_dir, 0);  // comment length
    put_le16(central_dir, 0);  // disk number
    put_le16(central_dir, 0);  // internal attributes
    put_le32(central_dir, 0);  // external attributes
    put_le32(central_dir, header_offset);
    central_dir += name;
    count++;
}

std::string zip_writer::finish() {
    uint32_t central_dir_offset = (uint32_t)out.size();
    out += central_dir;
    // end of central directory
    put_le32(out, 0x06054b50);
    put_le16(out, 0);  // this disk
    put_le16(out, 0);  // central directory disk
    put_le16(out, count);
    put_le16(out, count);
    put_le32(out, (uint32_t)central_dir.size());
    put_le32(out, central_dir_offset);
    put_le16(out, 0);  // comment length
    return out;
}

// ---- collecting ----

namespace {

// Reads a file another process may be writing (the host log, ATS's logs). At most the last `max` bytes.
bool read_shared(const wchar_t *path, size_t max, std::string *out) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    bool ok = GetFileSizeEx(file, &size) != 0;
    if (ok) {
        long long start = size.QuadPart > (long long)max ? size.QuadPart - (long long)max : 0;
        LARGE_INTEGER seek_to;
        seek_to.QuadPart = start;
        SetFilePointerEx(file, seek_to, nullptr, FILE_BEGIN);
        out->resize((size_t)(size.QuadPart - start));
        DWORD got = 0;
        size_t done = 0;
        while (done < out->size() && ReadFile(file, &(*out)[done], (DWORD)(out->size() - done), &got, nullptr) && got) done += got;
        out->resize(done);
    }
    CloseHandle(file);
    return ok;
}

std::wstring widen(const char *text) {
    wchar_t wide[MAX_PATH * 2];
    if (!MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, MAX_PATH * 2) && !MultiByteToWideChar(CP_ACP, 0, text, -1, wide, MAX_PATH * 2))
        wide[0] = 0;
    return wide;
}

std::wstring game_docs() {  // Documents\<game name>\ (the game follows a redirected Documents folder)
    PWSTR documents = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents)))
        result = std::wstring(documents) + L"\\" + widen(games::running().steam_dir) + L"\\";
    CoTaskMemFree(documents);
    return result;
}

// An environment variable in both the UTF-8 and the ANSI spelling (logs may be written either way); "" if unset.
void env_both(const wchar_t *name, std::string *utf8, std::string *ansi) {
    wchar_t wide[MAX_PATH];
    DWORD len = GetEnvironmentVariableW(name, wide, MAX_PATH);
    utf8->clear(), ansi->clear();
    if (!len || len >= MAX_PATH) return;
    char narrow[MAX_PATH * 4];
    if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, narrow, sizeof narrow, nullptr, nullptr)) *utf8 = narrow;
    BOOL lossy = FALSE;
    if (WideCharToMultiByte(CP_ACP, 0, wide, -1, narrow, sizeof narrow, nullptr, &lossy) && !lossy) *ansi = narrow;
}

void replace_ci(std::string &text, const std::string &what, const char *with) {
    if (what.size() < 3) return;  // a 1-2 letter user name would shred the log
    std::string text_lower = text, what_lower = what;
    for (char &c : text_lower) c = (char)tolower((unsigned char)c);
    for (char &c : what_lower) c = (char)tolower((unsigned char)c);
    std::string result;
    result.reserve(text.size());
    size_t copied = 0;
    for (size_t found; (found = text_lower.find(what_lower, copied)) != std::string::npos; copied = found + what_lower.size()) {
        result.append(text, copied, found - copied);
        result += with;
    }
    result.append(text, copied, std::string::npos);
    text.swap(result);
}

bool is_hex_lower(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }
bool is_word(char c) { return isalnum((unsigned char)c) || c == '_'; }

}  // namespace

std::string redact(const std::string &text) {
    std::string result = text, utf8, ansi;
    env_both(L"USERPROFILE", &utf8, &ansi);
    for (const std::string &profile : {utf8, ansi}) {
        if (profile.empty()) continue;
        std::string forward = profile;
        for (char &c : forward)
            if (c == '\\') c = '/';
        replace_ci(result, profile, "%USERPROFILE%");
        replace_ci(result, forward, "%USERPROFILE%");
    }
    env_both(L"USERNAME", &utf8, &ansi);
    replace_ci(result, utf8, "<user>");
    replace_ci(result, ansi, "<user>");
    env_both(L"COMPUTERNAME", &utf8, &ansi);
    replace_ci(result, utf8, "<pc>");
    replace_ci(result, ansi, "<pc>");
    // player key ids: "key " + 16 lowercase hex digits (then not a word character) -> first 4 + "...."
    for (size_t at = 0; (at = result.find("key ", at)) != std::string::npos; at += 4) {
        size_t hex = at + 4;
        if (hex + 16 > result.size()) break;
        bool ok = true;
        for (size_t i = 0; i < 16 && ok; i++) ok = is_hex_lower(result[hex + i]);
        if (!ok || (hex + 16 < result.size() && is_word(result[hex + 16]))) continue;
        result.replace(hex + 4, 12, "....");
    }
    return result;
}

namespace {

// The last session of opentruck.log: from the last "[host] ---- init" line, at most 20000 lines.
std::string session_log(const char *data_dir, int *lines, std::string *game_version) {
    std::string all;
    *lines = 0;
    if (!read_shared((widen(data_dir) + L"opentruck.log").c_str(), 16u << 20, &all)) return std::string();
    size_t start = all.rfind("[host] ---- init");
    start = start == std::string::npos ? 0 : all.rfind('\n', start);
    start = start == std::string::npos ? 0 : start + 1;
    std::string log = all.substr(start);
    size_t line_count = 0;
    for (char c : log) line_count += c == '\n';
    if (line_count > 20000) {  // keep the last 20000
        size_t skip = line_count - 20000, at = 0;
        while (skip-- && (at = log.find('\n', at)) != std::string::npos) at++;
        log.erase(0, at);
        line_count = 20000;
    }
    *lines = (int)line_count + (!log.empty() && log.back() != '\n');
    std::string first = log.substr(0, log.find('\n'));  // the init line names the game: "game 'ats' (American Truck Simulator 1.61.3.1s)"
    size_t open = first.find(std::string("(") + games::running().name + " ");
    size_t close = open == std::string::npos ? open : first.find(')', open);
    if (close != std::string::npos) *game_version = first.substr(open + 1, close - open - 1);
    return log;
}

std::string info_file(const char *data_dir, const std::string &game_version, bool with_time) {
    std::string result;
    char buf[256];
    if (with_time) {
        SYSTEMTIME now;
        GetLocalTime(&now);
        snprintf(buf, sizeof buf, "collected: %04d-%02d-%02d %02d:%02d\r\n", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute);
        result += buf;
    }
    result += "opentruck build: " OT_GIT_REV "\r\n";
    result += "game: " + (game_version.empty() ? std::string("?") : game_version) + "\r\n";
    FILE *config = fopen((std::string(data_dir) + "config.ini").c_str(), "rt");
    if (!config) return result;
    char line[256];
    while (fgets(line, sizeof line, config)) {  // only the settings that change behaviour (not server or name)
        char *setting = line;
        while (*setting == ' ' || *setting == '\t') setting++;
        setting[strcspn(setting, "\r\n")] = 0;
        static const char *const keys[] = {"remote_mode", "sync", "traffic", "autoconnect", "upload_logs", "auto_update", "public_map"};
        for (const char *key : keys) {
            if (ini::match_key(setting, key)) {
                result += setting;
                result += "\r\n";
            }
        }
    }
    fclose(config);
    return result;
}

}  // namespace

std::string info_text(const char *data_dir) {
    int lines;
    std::string game_version;
    session_log(data_dir, &lines, &game_version);
    return info_file(data_dir, game_version, true);
}

void collect(const char *data_dir, bundle *out) {
    std::string game_version, summary;
    int lines;
    std::string log = session_log(data_dir, &lines, &game_version);
    std::vector<std::pair<const char *, std::string>> files;
    char buf[64];
    if (!log.empty()) {
        files.push_back({"opentruck.log", redact(log)});
        snprintf(buf, sizeof buf, "opentruck.log (%d lines)", lines);
        summary = buf;
    } else {
        summary = "no opentruck.log";
    }

    std::wstring docs = game_docs();
    std::string game_log;
    if (!docs.empty() && read_shared((docs + L"game.log.txt").c_str(), 8u << 20, &game_log)) {  // rewritten at every ATS start
        files.push_back({"game.log.txt", redact(game_log)});
        summary += ", game.log.txt";
    }
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    std::wstring crash = docs + L"game.crash.txt";
    if (!docs.empty() && GetFileAttributesExW(crash.c_str(), GetFileExInfoStandard, &attributes)) {
        FILETIME now_ft;
        GetSystemTimeAsFileTime(&now_ft);
        ULARGE_INTEGER now, written;
        now.LowPart = now_ft.dwLowDateTime, now.HighPart = now_ft.dwHighDateTime;
        written.LowPart = attributes.ftLastWriteTime.dwLowDateTime, written.HighPart = attributes.ftLastWriteTime.dwHighDateTime;
        if (now.QuadPart - written.QuadPart < 24ull * 3600 * 10000000 && read_shared(crash.c_str(), 8u << 20, &game_log)) {
            files.push_back({"game.crash.txt", redact(game_log)});
            summary += ", game.crash.txt";
        }
    }
    std::string info = info_file(data_dir, game_version, false);
    files.push_back({"info.txt", info});
    summary += ", info.txt";

    std::string hash_input;  // every file without the collection time
    for (auto &file : files) {
        hash_input += file.first;
        hash_input += '\0';
        hash_input += file.second;
        hash_input += '\0';
    }
    otupd::sha256(hash_input.data(), hash_input.size(), out->hash);

    files.back().second = info_file(data_dir, game_version, true);
    zip_writer zip;
    for (auto &file : files) zip.add(file.first, file.second);
    out->zip = zip.finish();
    snprintf(out->summary, sizeof out->summary, "%s", summary.c_str());
}

}  // namespace logpack
