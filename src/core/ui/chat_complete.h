// Fills in chat commands while you type (COMMANDS, docs/14 "Chat"): which words fit next, and what a command takes. No game and no
// drawing code in here, so test/complete_selftest.cpp can run it.
#pragma once
#include <ctype.h>
#include <stdint.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "shared/otp.h"

namespace chat_complete {

using words = std::vector<std::string>;

struct command {
    words usage;  // "zone", "ghost", "<zone>", "on|off"
    std::string help;
};
struct command_list {
    std::vector<command> commands;
    std::map<std::string, words> values;  // "<zone>" -> the names
};
struct named_player {
    std::string name;
    uint16_t id;
    bool operator==(const named_player &o) const { return name == o.name && id == o.id; }
};
struct suggestion {
    std::string text, shown, help;  // text = goes into the line, shown = in the list
    bool more;                      // something comes after it
};
struct answer {
    size_t from = 0;  // where the word starts that a suggestion replaces
    std::vector<suggestion> suggestions;
    words usage;      // nothing to fill in: what the commands that fit take
};

inline bool is_value(const std::string &word) { return !word.empty() && (word[0] == '<' || word[0] == '['); }
inline bool same(const std::string &a, const std::string &b) { return !_stricmp(a.c_str(), b.c_str()); }
inline bool starts(const std::string &word, const std::string &typed) {
    return word.size() >= typed.size() && !_strnicmp(word.c_str(), typed.c_str(), typed.size());
}
// Splits at spaces, but not inside <> and []
inline words split_usage(const std::string &text) {
    words out;
    std::string word;
    char close = 0;
    for (char c : text) {
        if (c == ' ' && !close) {
            if (!word.empty()) out.push_back(word);
            word.clear();
            continue;
        }
        if (!close && (c == '<' || c == '[')) close = c == '<' ? '>' : ']';
        else if (c == close) close = 0;
        word += c;
    }
    if (!word.empty()) out.push_back(word);
    return out;
}
inline words split_at(const std::string &text, char by) {
    words out(1);
    for (char c : text)
        if (c == by) out.emplace_back();
        else out.back() += c;
    return out;
}

// COMMANDS, in pages: a list counts once all of its pages are here.
struct receiver {
    command_list now;

    void clear() { *this = receiver(); }
    // true = `now` changed
    bool take(const uint8_t *body, int len) {
        otp::commands_head head;
        if (len < (int)sizeof head) return false;
        memcpy(&head, body, sizeof head);
        if (!head.pages || head.pages > MAX_PAGES || head.page >= head.pages || (have_ && head.version == version_)) return false;
        words lines;
        int at = sizeof head;
        for (int i = 0; i < head.count; i++) {
            if (at >= len || at + 1 + body[at] > len) return false;
            std::string line((const char *)body + at + 1, body[at]);
            for (char &c : line)
                if (((uint8_t)c < 0x20 && c != '\t') || c == 0x7f) c = ' ';
            lines.push_back(line);
            at += 1 + body[at];
        }
        if (head.version != coming_ || pages_.size() != head.pages) {
            coming_ = head.version;
            pages_.assign(head.pages, {});
            got_.assign(head.pages, false);
        }
        pages_[head.page] = lines;
        got_[head.page] = true;
        if (std::count(got_.begin(), got_.end(), true) != head.pages) return false;
        now = {};
        for (auto &page : pages_)
            for (auto &line : page) add(line);
        version_ = head.version;
        have_ = true;
        pages_.clear();
        got_.clear();
        return true;
    }

private:
    static constexpr int MAX_PAGES = 16;
    bool have_ = false;
    uint32_t version_ = 0, coming_ = 0;
    std::vector<words> pages_;
    std::vector<bool> got_;

    void add(const std::string &line) {
        words parts = split_at(line, '\t');
        if (is_value(parts[0])) {  // "<zone>", then its names
            words &names = now.values[parts[0]];
            names.insert(names.end(), parts.begin() + 1, parts.end());
            return;
        }
        command made = {split_usage(parts[0]), parts.size() > 1 ? parts[1] : ""};
        if (!made.usage.empty()) now.commands.push_back(made);
    }
};

inline answer complete(const command_list &list, const std::vector<named_player> &players, const std::string &line) {
    answer out;
    if (line.empty() || line[0] != '/') return out;
    words typed;
    size_t start = 1;
    for (size_t i = 1; i <= line.size(); i++)
        if (i == line.size() || line[i] == ' ') {
            if (i > start || i == line.size()) typed.push_back(line.substr(start, i - start)), out.from = start;
            start = i + 1;
        }
    const std::string &last = typed.back();
    size_t at = typed.size() - 1;
    auto add = [&](const std::string &text, const std::string &shown, const std::string &help, bool more) {
        for (auto &s : out.suggestions)
            if (same(s.text, text)) {
                s.more |= more;
                if (s.help != help) s.help.clear();  // "zone" is the start of many commands
                return;
            }
        out.suggestions.push_back({text, shown, help, more});
    };
    for (const command &c : list.commands) {
        bool fits = true, text = is_value(c.usage.back());  // a value at the end takes the rest of the line
        if (at >= c.usage.size() && !text) continue;
        for (size_t i = 0; i < at && i < c.usage.size() && fits; i++) {
            if (is_value(c.usage[i])) continue;
            fits = false;
            for (auto &word : split_at(c.usage[i], '|')) fits |= same(word, typed[i]);
        }
        if (!fits) continue;
        size_t before = out.suggestions.size();
        bool known = false;  // there is a list for this word
        if (at < c.usage.size()) {
            const std::string &want = c.usage[at];
            bool more = at + 1 < c.usage.size();
            if (!is_value(want)) {
                known = true;
                for (auto &word : split_at(want, '|'))
                    if (starts(word, last)) add(word, word, c.help, more);
                if (out.suggestions.size() == before && !std::any_of(out.suggestions.begin(), out.suggestions.end(), [&](const suggestion &s) { return starts(want, last) && same(s.text, want); })) continue;
            } else if (want == "<player>" || want == "[player]") {
                for (auto &p : players)
                    if (starts(p.name, last)) {
                        bool spaces = p.name.find(' ') != std::string::npos;  // the server cuts at a space, their number works
                        add(spaces ? std::to_string(p.id) : p.name, p.name, "", more);
                    }
            } else if (auto values = list.values.find(want); values != list.values.end()) {
                for (auto &value : values->second)
                    if (starts(value, last)) add(value, value, "", more);
            }
        }
        if (known && at == 0 && last.empty()) continue;  // only a "/": the list says enough
        std::string usage = "/";
        for (auto &word : c.usage) usage += (usage.size() > 1 ? " " : "") + word;
        out.usage.push_back(usage + (c.help.empty() ? "" : "   " + c.help));
    }
    std::stable_sort(out.suggestions.begin(), out.suggestions.end(), [](const suggestion &a, const suggestion &b) { return _stricmp(a.shown.c_str(), b.shown.c_str()) < 0; });
    if (out.suggestions.size() == 1 && out.suggestions[0].text == last) {  // it's all there
        if (!out.suggestions[0].more || !out.usage.empty()) out.suggestions.clear();
    }
    return out;
}

}  // namespace chat_complete
