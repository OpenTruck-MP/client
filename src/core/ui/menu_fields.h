// What the player typed and chose on a plugin's F2 page (docs/18 "Menus"), and what happens to it when the plugin sends the page again: it
// stays, unless the plugin gave the field another value than before or asked for a reset. No game and no ImGui: test/menu_selftest.cpp.
#pragma once
#include <map>
#include <string>

#include "shared/menu_page.h"

namespace menu_fields {
struct value {
    menu_page::item_type type = menu_page::INPUT;
    char text[menu_page::MAX_INPUT_TEXT + 1] = "";     // INPUT
    std::string choice;                           // SELECT
    double number = 0;                            // NUMBER, TOGGLE
    std::string sent_text;                        // what the plugin gave it last
    double sent_number = 0;
    unsigned generation = 0;  // +1 when the plugin changed it: the input box has to let go of its own copy
    double changed = 0;       // a live field the player changed: since when, 0 = nothing to tell
};
struct fields {
    uint32_t version = 0;
    std::map<std::string, value> values;

    static void set_text(value *v, const std::string &text) {
        size_t size = text.size() < sizeof v->text - 1 ? text.size() : sizeof v->text - 1;
        memcpy(v->text, text.data(), size);
        v->text[size] = 0;
    }
    static void cut(value *v, size_t max) {  // not in the middle of a letter
        size_t size = strlen(v->text);
        if (size <= max) return;
        while (max && ((uint8_t)v->text[max] & 0xc0) == 0x80) max--;
        v->text[max] = 0;
        v->generation++;
    }
    void take(const menu_page::page &page, uint32_t new_version) {
        if (new_version == version) return;
        version = new_version;
        std::map<std::string, value> now;
        for (const menu_page::item &i : page.items) {
            if (!i.has_value()) continue;
            auto was = values.find(i.id);
            bool known = was != values.end() && was->second.type == i.type;
            value v = known ? was->second : value();
            if (!known || page.reset || v.sent_text != i.value || v.sent_number != i.number) {
                set_text(&v, i.type == menu_page::INPUT ? i.value : "");
                v.choice = i.type == menu_page::SELECT ? i.value : "";
                v.number = i.number;
                v.generation++;
                v.changed = 0;
            }
            v.type = i.type;
            v.sent_text = i.value, v.sent_number = i.number;
            if (i.type == menu_page::INPUT) cut(&v, i.max);
            if (i.type == menu_page::NUMBER) v.number = clamp(i, v.number);
            if (i.type == menu_page::SELECT && !option(i, v.choice)) v.choice.clear();
            now[i.id] = std::move(v);
        }
        values.swap(now);
    }
    static double clamp(const menu_page::item &i, double number) {
        return number < i.lo ? i.lo : number > i.hi ? i.hi : number == number ? number : i.number;
    }
    static const menu_page::option *option(const menu_page::item &i, const std::string &id) {
        for (auto &o : i.options)
            if (o.id == id) return &o;
        return nullptr;
    }
    menu_page::event event(const menu_page::page &page, menu_page::event_kind kind, const std::string &id, const std::string &row = "") const {
        menu_page::event e;
        e.kind = kind, e.id = id, e.row = row;
        for (const menu_page::item &i : page.items) {
            auto it = values.find(i.id);
            if (!i.has_value() || it == values.end()) continue;
            const value &v = it->second;
            e.fields.push_back({i.id, i.type == menu_page::INPUT ? std::string(v.text) : v.choice, i.type == menu_page::NUMBER ? clamp(i, v.number) : v.number});
        }
        return e;
    }
};
// Is `find` in it, no matter the case of A-Z?
inline bool contains(const std::string &text, const char *find) {
    size_t size = strlen(find);
    auto low = [](char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; };
    for (size_t i = 0; i + size <= text.size(); i++) {
        size_t k = 0;
        while (k < size && low(text[i + k]) == low(find[k])) k++;
        if (k == size) return true;
    }
    return false;
}
}  // namespace menu_fields
