// See menu_pages.h. The fields' contents: menu_fields.h. What the player does goes to server_menu::send.
#define IMGUI_DEFINE_MATH_OPERATORS
#include <math.h>
#include <stdio.h>

#include "imgui_internal.h"
#include "menu_draw.h"
#include "menu_fields.h"
#include "menu_pages.h"

using menu_page::item;
using menu_page::option;

static std::vector<server_menu::shown> g_pages;
static unsigned g_pages_seq;
static std::map<std::string, menu_fields::fields> g_fields;  // by plugin
static std::map<std::string, std::string> g_found;           // what's in the search fields, by plugin and item

const std::vector<server_menu::shown> &menu_pages() {
    if (server_menu::read(&g_pages, &g_pages_seq)) {
        std::map<std::string, menu_fields::fields> fields;
        for (auto &p : g_pages) {
            auto it = g_fields.find(p.plugin);
            if (it != g_fields.end()) fields[p.plugin] = std::move(it->second);
            fields[p.plugin].take(*p.page, p.version);
        }
        g_fields.swap(fields);
        if (g_pages.empty()) g_found.clear();
    }
    return g_pages;
}

static ImU32 style_color(uint8_t style) {
    switch (style) {
    case menu_page::ST_DIM: return ui_col::DIM;
    case menu_page::ST_GOOD: return ui_col::GOOD;
    case menu_page::ST_BAD: return ui_col::BAD;
    case menu_page::ST_WARN: return ui_col::WARN;
    case menu_page::ST_ACCENT: return ui_col::ACCENT_HI;
    default: return ui_col::TEXT;
    }
}
static void text(const std::string &s, ImFont *font, float px, ImU32 color) {  // the server's text is never a format
    ImGui::PushFont(font, px);
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(s.data(), s.data() + s.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
}
static std::string &search_field(const std::string &key, float width) {
    std::string &find = g_found[key];
    char buffer[64];
    snprintf(buffer, sizeof buffer, "%s", find.c_str());
    ImGui::SetNextItemWidth(width);
    if (ImGui::InputTextWithHint("##find", "Search", buffer, sizeof buffer)) find = buffer;
    return find;
}

// True when the player chose something else
static bool draw_select(const item &i, menu_fields::value &v, const std::string &key, float width) {
    const option *now = menu_fields::fields::option(i, v.choice);
    bool changed = false;
    ImGui::SetNextItemWidth(width);
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, scaled(400)));
    if (!ImGui::BeginCombo("##select", now ? now->text.c_str() : i.hint.empty() ? "Choose" : i.hint.c_str(), ImGuiComboFlags_HeightLargest)) return false;
    const char *find = "";
    if (i.options.size() > 10) {
        if (ImGui::IsWindowAppearing()) g_found[key].clear(), ImGui::SetKeyboardFocusHere();
        find = search_field(key, -1).c_str();
    }
    ImGui::BeginChild("options", ImVec2(0, i.options.size() > 10 ? scaled(250) : 0), i.options.size() > 10 ? 0 : ImGuiChildFlags_AutoResizeY);
    bool any = false;
    for (size_t k = 0; k < i.options.size(); k++) {
        const option &o = i.options[k];
        if (*find && !menu_fields::contains(o.text, find)) continue;
        any = true;
        ImGui::PushID((int)k);
        bool chosen = o.id == v.choice;
        ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::Selectable("##option", chosen)) {
            changed = !chosen;
            v.choice = o.id;
            ImGui::CloseCurrentPopup();
        }
        if (chosen && ImGui::IsWindowAppearing()) ImGui::SetScrollHereY();
        ImGui::GetWindowDrawList()->AddText(at, ui_col::TEXT, o.text.data(), o.text.data() + o.text.size());
        ImGui::PopID();
    }
    if (!any) text("Nothing found", ui_font().regular, 15, ui_col::DIM);
    ImGui::EndChild();
    ImGui::EndCombo();
    return changed;
}

// The id of the pressed row, or nullptr
static const option *draw_list(const item &i, const std::string &key) {
    const ui_fonts &fonts = ui_font();
    const char *find = i.flags & menu_page::IF_SEARCH ? search_field(key, scaled(300)).c_str() : "";
    const option *pressed = nullptr;
    bool any = false;
    for (size_t k = 0; k < i.options.size(); k++) {
        const option &row = i.options[k];
        if (*find && !menu_fields::contains(row.text, find) && !menu_fields::contains(row.detail, find)) continue;
        any = true;
        ImVec2 pos = ImGui::GetCursorScreenPos();
        float width = ImGui::GetContentRegionAvail().x, height = scaled(row.detail.empty() ? 46.0f : 58.0f);
        if (!ImGui::IsRectVisible(ImVec2(width, height))) {
            ImGui::Dummy(ImVec2(width, height));
            continue;
        }
        ImDrawList *draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(pos, pos + ImVec2(width, height), ui_col::CARD, scaled(10));
        float button_w = row.button.empty() ? 0 : text_size(fonts.semibold, 16, row.button.c_str()).x + scaled(32), text_w = width - button_w - scaled(40);
        text_fit(draw, fonts.semibold, 17, pos + scaled_vec(16, row.detail.empty() ? 12.0f : 9.0f), row.disabled ? ui_col::MUTED : ui_col::TEXT, row.text.c_str(), text_w);
        if (!row.detail.empty()) text_fit(draw, fonts.regular, 15, pos + scaled_vec(16, 31), ui_col::MUTED, row.detail.c_str(), text_w);
        if (button_w) {
            ImGui::PushID((int)k);
            ImGui::SetCursorScreenPos(pos + ImVec2(width - button_w - scaled(12), (height - scaled(34)) * 0.5f));
            if (button((row.button + "###row").c_str(), ImVec2(button_w, scaled(34)), BUTTON_ACCENT, !row.disabled && !(i.flags & menu_page::IF_DISABLED))) pressed = &row;
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(pos);
        ImGui::Dummy(ImVec2(width, height));
    }
    if (!any) text(*find ? "Nothing found" : i.hint, fonts.regular, 15, ui_col::DIM);
    return pressed;
}

// A field whose label stands above its box: what's beside it without one goes down to the box
static bool has_label(const item &i) { return !i.text.empty() && (i.type == menu_page::LIST || (i.has_value() && i.type != menu_page::TOGGLE)); }

static bool whole(double v) { return v == floor(v) && fabs(v) < 1e15; }

// A field with its label above it. True when the player changed it (for a live one: when they're done for now).
static bool draw_field(const item &i, menu_fields::value &v, const std::string &key, float width) {
    bool changed = false;
    ImGui::PushID((int)v.generation);
    if (i.type == menu_page::TOGGLE) {
        bool on = v.number != 0;
        changed = ImGui::Checkbox("##toggle", &on);
        v.number = on;
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        text(i.text, ui_font().regular, 17, ui_col::TEXT);
        if (ImGui::IsItemClicked() && !(i.flags & menu_page::IF_DISABLED)) v.number = !on, changed = true;
        ImGui::PopID();
        return changed;
    }
    if (!i.text.empty()) text(i.text, ui_font().regular, 15, ui_col::MUTED);
    if (i.type == menu_page::SELECT) changed = draw_select(i, v, key, width);
    else {
        bool edited, enter = false;
        ImGui::SetNextItemWidth(width);
        if (i.type == menu_page::INPUT) edited = ImGui::InputTextWithHint("##input", i.hint.c_str(), v.text, (size_t)i.max + 1);
        else edited = ImGui::InputDouble("##number", &v.number, i.step, i.step * 10, whole(i.step) && whole(i.lo) && whole(i.hi) ? "%.0f" : "%.2f");
        if (ImGui::IsItemDeactivatedAfterEdit()) v.number = i.type == menu_page::NUMBER ? menu_fields::fields::clamp(i, v.number) : v.number, enter = true;
        if (edited) v.changed = ImGui::GetTime();
        if (v.changed && (enter || ImGui::GetTime() - v.changed > 0.4)) v.changed = 0, changed = true;
    }
    ImGui::PopID();
    return changed;
}

bool menu_pages_draw(const std::string &plugin) {
    const server_menu::shown *shown = nullptr;
    for (auto &p : menu_pages())
        if (p.plugin == plugin) shown = &p;
    if (!shown) return false;
    const menu_page::page &page = *shown->page;
    menu_fields::fields &fields = g_fields[plugin];
    ImGui::PushID(plugin.c_str());
    page_header(page.title.c_str(), nullptr);
    ImGui::BeginChild("plugin_page", ImVec2(0, 0));
    bool labels = false;  // on this line
    for (size_t n = 0; n < page.items.size(); n++) {
        const item &i = page.items[n];
        bool beside = n && (i.flags & menu_page::IF_SAME_LINE), next = n + 1 < page.items.size() && (page.items[n + 1].flags & menu_page::IF_SAME_LINE);
        if (beside) ImGui::SameLine(0, scaled(12));
        else {
            labels = false;
            for (size_t k = n; k == n || (k < page.items.size() && (page.items[k].flags & menu_page::IF_SAME_LINE)); k++) labels = labels || has_label(page.items[k]);
        }
        ImGui::PushID(i.id.empty() ? (int)n : 0);
        ImGui::PushID(i.id.c_str());
        ImGui::BeginDisabled((i.flags & menu_page::IF_DISABLED) != 0 && i.type != menu_page::LIST && i.type != menu_page::BUTTON);
        ImGui::BeginGroup();
        ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset = 0;  // or a label would line up with the text in the box before it
        if (labels && !has_label(i)) ImGui::Dummy(ImVec2(1, scaled(9) + ImGui::GetStyle().ItemSpacing.y - scaled(4)));
        float room = ImGui::GetContentRegionAvail().x, width = scaled(beside || next ? 220.0f : 440.0f);
        std::string key = plugin + "/" + i.id;
        switch (i.type) {
        case menu_page::TEXT:
            if (i.style == menu_page::ST_TITLE) text(i.text, ui_font().semibold, 20, ui_col::TEXT);
            else if ((beside || next) && !has_label(i)) ImGui::AlignTextToFramePadding(), text(i.text, ui_font().regular, 16, style_color(i.style));
            else text(i.text, ui_font().regular, 16, style_color(i.style));
            break;
        case menu_page::LINE: {
            ImVec2 at = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(room, scaled(13)));
            ImGui::GetWindowDrawList()->AddLine(at + ImVec2(0, scaled(6)), at + ImVec2(room, scaled(6)), ui_col::LINE);
            break;
        }
        case menu_page::BUTTON: {
            float need = text_size(ui_font().semibold, 16, i.text.c_str()).x + scaled(36);
            button_style look = i.style == menu_page::ST_ACCENT || i.style == menu_page::ST_GOOD ? BUTTON_ACCENT : i.style == menu_page::ST_BAD ? BUTTON_DANGER : BUTTON_GHOST;
            if (button((i.text + "###press").c_str(), ImVec2(need < scaled(90) ? scaled(90) : need, scaled(36)), look, !(i.flags & menu_page::IF_DISABLED)))
                server_menu::send(plugin, fields.event(page, menu_page::CLICK, i.id));
            break;
        }
        case menu_page::LIST:
            if (!i.text.empty()) text(i.text, ui_font().regular, 15, ui_col::MUTED);
            if (const option *row = draw_list(i, key)) server_menu::send(plugin, fields.event(page, menu_page::CLICK, i.id, row->id));
            break;
        default:
            if (draw_field(i, fields.values[i.id], key, width < room ? width : room) && (i.flags & menu_page::IF_LIVE))
                server_menu::send(plugin, fields.event(page, menu_page::CHANGE, i.id));
        }
        ImGui::EndGroup();
        ImGui::EndDisabled();
        ImGui::PopID();
        ImGui::PopID();
    }
    ImGui::Dummy(scaled_vec(0, 8));
    ImGui::EndChild();
    ImGui::PopID();
    return true;
}
