// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/ui/menus.h"
#include "client/ui/admin_tools_ui.h"
#include "client/ui/text.h"
#include "client/ui/text_input.h"
#include "client/ui/menu_theme.h"
#include "shared/game/hosted_teams.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <sstream>
namespace flix {
using namespace ui;
namespace {
struct Field {
    std::string text;
    TextFieldState state;
};
struct Forms {
    std::string account;
    bool codesLoaded = false, eventLoaded = false;
    int eventView = 0, banRarity = -1, banOffset = 0, teamOffset = 0;
    std::string banId, banSelectedName;
    int codeOffset = 0, eventIndex = 0, kitRarity = 0;
    Field eventName{"event_name"}, kitItem{"basic"}, kitAmount{"1"}, kitSlot{"1"};
    Field code{}, reward{"100"}, uses{"1"}, bannedIds{};
} forms;
// Look up the account.
// Time O(bytes), space O(bytes).
void account(MenuContext& ctx) {
    if (forms.account != ctx.net.profile().username) {
        forms = Forms{};
        forms.account = ctx.net.profile().username;
    }
}
// Get the style.
// Time O(1), space O(1).
TextStyle style(double size = 13, std::uint32_t color = 0xFFFFFFu) {
    TextStyle t;
    t.size = size;
    t.fill = color;
    t.baseline = Baseline::Middle;
    return t;
}
// Get the money.
// Time O(1), space O(1).
std::string money(double v) {
    std::ostringstream s;
    s << std::fixed << std::setprecision(std::floor(v) == v ? 0 : 1) << v;
    return s.str();
}
// Build the field.
// Time O(T), space O(S) (including inputField() and trackTextMouse()).
void field(MenuContext& ctx, Field& f, Rect r, const std::string& placeholder, std::size_t max = 32) {
    inputField(ctx.canvas, r, f.text, placeholder, f.state.focused, ctx.timeSeconds, &f.state);
    if (!ctx.pointerBlocked)
        trackTextMouse(ctx.window, f.state, r, inputFieldRun(r, f.text, f.state), f.text,
                       ctx.timeSeconds);
    if (f.state.focused) {
        ctx.wantsText = true;
        TextEditOptions options;
        options.maxBytes = max;
        options.asciiOnly = false;
        editText(ctx.window, f.text, f.state, ctx.timeSeconds, options);
    }
}
// Render a button.
// Time O(bytes + pixels), space O(bytes + pixels).
bool button(MenuContext& ctx, Rect r, const std::string& label) {
    chip(ctx.canvas, r, label, r.contains(ctx.mouse()), ChipStyle{0x7473B0u});
    return ctx.clicked(r);
}
// Get the number.
// Time O(bytes), space O(1).
int number(const std::string& s) {
    if (s.empty() || s.size() > 9 || s.find_first_not_of("0123456789") != std::string::npos) return -1;
    try {
        return std::stoi(s);
    } catch (...) {
        return -1;
    }
}
// Send the message.
// Time O(log fields + T), space O(S).
void send(MenuContext& ctx, const char* kind, const char* action, Json q = Json::object()) {
    q["kind"] = kind;
    q["action"] = action;
    ctx.net.requestAdminTools(q);
}
// Build the result.
// Time O(log fields + pixels + width * bytes), space O(bytes + pixels).
void result(MenuContext& ctx, const char* kind, Rect r) {
    const auto& reply = ctx.net.adminTools(kind);
    text(ctx.canvas, ellipsize(reply["message"].asString(), 12, r.w), r.x, r.y + r.h / 2,
         style(12, reply["ok"].asBool(true) ? 0xF1E8FFu : 0xFFAAAAu));
}
}
// Reset the admin tools UI.
// Time O(1), space O(1).
void resetAdminToolsUi() {
    forms = Forms{};
}
// Render the star codes.
// Time O(n^2 + T), space O(bytes + nodes + S).
void renderStarCodes(MenuContext& ctx, Rect p) {
    account(ctx);
    // Build the browse.
    // Callback time O(log fields + nodes + T), space O(nodes + S) (including send()).
    const auto browse = [&](const char* action = "list", Json q = Json::object()) {
        q["offset"] = forms.codeOffset;
        send(ctx, "codes", action, q);
    };
    if (!forms.codesLoaded) {
        forms.codesLoaded = true;
        browse();
    }
    text(ctx.canvas, "Active star codes (full tier 1-2 admins)", p.x, p.y + 12, style());
    if (button(ctx, {p.right() - 230, p.y, 90, 30}, "Refresh")) browse();
    if (button(ctx, {p.right() - 130, p.y, 55, 30}, "<")) {
        forms.codeOffset = std::max(0, forms.codeOffset - 12);
        browse();
    }
    if (button(ctx, {p.right() - 65, p.y, 55, 30}, ">")) {
        if (forms.codeOffset + 12 < ctx.net.adminTools("codes")["total"].asDouble())
            forms.codeOffset += 12;
        browse();
    }
    double y = p.y + 40;
    const auto& rows = ctx.net.adminTools("codes")["rows"];
    if (rows.isArray())
        for (const auto& row : rows.items()) {
            text(ctx.canvas,
                 row["name"].asString() + " : " + money(row["stars"].asDouble()) + " stars / uses " +
                     money(row["uses"].asDouble()) + " / " +
                     (row["maxUses"].asDouble() > 0 ? money(row["maxUses"].asDouble()) : "unlimited"),
                 p.x, y + 12, style(12));
            if (button(ctx, {p.right() - 86, y, 76, 24}, "Delete")) {
                Json q = Json::object();
                q["name"] = row["name"];
                browse("delete", q);
            }
            y += 25;
        }
    y = p.bottom() - 82;
    text(ctx.canvas, "Custom name", p.x, y, style(12));
    text(ctx.canvas, "Stars", p.x + 270, y, style(12));
    text(ctx.canvas, "Max uses (0 unlimited)", p.x + 390, y, style(12));
    field(ctx, forms.code, {p.x, y + 12, 260, 32}, "EVENT_NAME", 32);
    field(ctx, forms.reward, {p.x + 270, y + 12, 110, 32}, "100", 9);
    field(ctx, forms.uses, {p.x + 390, y + 12, 150, 32}, "1", 7);
    if (button(ctx, {p.right() - 170, y + 12, 160, 32}, "Create named code")) {
        Json q = Json::object();
        q["name"] = forms.code.text;
        q["stars"] = number(forms.reward.text);
        q["uses"] = number(forms.uses.text);
        browse("create", q);
    }
    result(ctx, "codes", {p.x, p.bottom() - 26, p.w, 24});
}
// Render the event rules.
// Time O(n^2 + T), space O(nodes + bytes + S).
void renderEventRules(MenuContext& ctx, Rect p) {
    account(ctx);
    const auto& reply = ctx.net.adminTools("event");
    // Send the event.
    // Callback time O(nodes + T), space O(nodes + S) (including send()).
    const auto sendEvent = [&](const char* action, Json q = Json::object()) {
        send(ctx, "event", action, q);
    };
    Json rules = reply["rules"].isObject() ? reply["rules"] : Json::object();
    if (!rules["maxRarity"].isNumber()) rules["maxRarity"] = kRarityCount - 1;
    if (!rules["activeSlots"].isNumber()) rules["activeSlots"] = int(kLoadoutActiveSlots);
    if (!rules["bannedPetals"].isArray()) rules["bannedPetals"] = Json::array();
    if (!rules["bannedRarities"].isArray()) rules["bannedRarities"] = Json::array();
    if (!rules["petalBans"].isArray()) rules["petalBans"] = Json::array();
    // Apply the pending change.
    // Callback time O(log fields + nodes + T), space O(nodes + S).
    const auto apply = [&] {
        Json q = Json::object();
        q["rules"] = rules;
        sendEvent("rules", q);
    };
    text(ctx.canvas, "Event rules: server enforced, autosaved, included in named presets", p.x,
         p.y + 12, style(14));
    if (button(ctx, {p.x, p.y + 40, 210, 30},
               rules["lockLoadout"].asBool() ? "Loadout: LOCKED" : "Loadout: editable")) {
        rules["lockLoadout"] = !rules["lockLoadout"].asBool();
        apply();
    }
    const int active = rules["activeSlots"].asInt();
    text(ctx.canvas, "Active slots: " + std::to_string(active), p.x + 230, p.y + 55, style());
    if (button(ctx, {p.x + 360, p.y + 40, 32, 30}, "-")) {
        rules["activeSlots"] = std::max(1, active - 1);
        apply();
    }
    if (button(ctx, {p.x + 398, p.y + 40, 32, 30}, "+")) {
        rules["activeSlots"] = std::min(int(kLoadoutActiveSlots), active + 1);
        apply();
    }
    int max = rules["maxRarity"].asInt();
    text(ctx.canvas, "Max rarity: " + std::string(rarityLabel(Rarity(max))), p.x, p.y + 93, style());
    if (button(ctx, {p.x + 240, p.y + 78, 32, 30}, "-")) {
        rules["maxRarity"] = std::max(0, max - 1);
        apply();
    }
    if (button(ctx, {p.x + 278, p.y + 78, 32, 30}, "+")) {
        rules["maxRarity"] = std::min(kRarityCount - 1, max + 1);
        apply();
    }
    const char* keys[]{"noHealing", "noProjectiles", "noSummons", "noAdmin"};
    const char* labels[]{"Healing / revive", "Projectiles", "Egg summons", "Admin gear"};
    for (int i = 0; i < 4; ++i) {
        const bool banned = rules[keys[i]].asBool();
        if (button(ctx, {p.x + i * (p.w / 4), p.y + 122, p.w / 4 - 6, 30},
                   std::string(banned ? "Banned: " : "Allow: ") + labels[i])) {
            rules[keys[i]] = !banned;
            apply();
        }
    }
    text(ctx.canvas, "Toggle exact rarity bans", p.x, p.y + 177, style());
    for (int r = 0; r < kRarityCount; ++r) {
        bool banned = false;
        for (const auto& v : rules["bannedRarities"].items())
            if (v.asInt() == r) banned = true;
        if (button(ctx, {p.x + (r % 6) * (p.w / 6), p.y + 194 + (r / 6) * 34, p.w / 6 - 6, 28},
                   std::string(banned ? "X " : "OK ") + rarityLabel(Rarity(r)))) {
            Json selected = Json::array();
            for (const auto& v : rules["bannedRarities"].items())
                if (v.asInt() != r) selected.push(v);
            if (!banned) selected.push(r);
            rules["bannedRarities"] = selected;
            apply();
        }
    }
    text(ctx.canvas, "Use Petal bans to restrict a named petal at one rarity or every rarity.", p.x,
         p.y + 304, style(12));
    text(ctx.canvas, "Changes affect temporary bags and both loadout rows immediately.", p.x, p.y + 330,
         style(12));
    result(ctx, "event", {p.x, p.bottom() - 28, p.w, 24});
}
// Render the petal bans.
// Time O(n^2 + T), space O(bytes + items + S) (amortized).
void renderPetalBans(MenuContext& ctx, Rect p) {
    account(ctx);
    const auto& rules = ctx.net.adminTools("event")["rules"];
    text(ctx.canvas, "Choose a petal by name, then one rarity or all rarities.", p.x, p.y + 12,
         style(14));
    field(ctx, forms.bannedIds, {p.x, p.y + 34, p.w - 250, 32}, "Search petal name", 128);
    if (forms.bannedIds.text != forms.banSelectedName) forms.banId.clear();
    if (button(ctx, {p.right() - 240, p.y + 34, 28, 32}, "<"))
        forms.banRarity = forms.banRarity < 0 ? kRarityCount - 1 : forms.banRarity - 1;
    text(ctx.canvas, forms.banRarity < 0 ? "All rarities" : rarityLabel(Rarity(forms.banRarity)),
         p.right() - 204, p.y + 50, style());
    if (button(ctx, {p.right() - 32, p.y + 34, 28, 32}, ">"))
        forms.banRarity = forms.banRarity + 1 >= kRarityCount ? -1 : forms.banRarity + 1;
    // Convert the character to lowercase.
    // Callback time O(bytes), space O(1).
    const auto lower = [](std::string value) {
        for (char& c : value)
            c = char(std::tolower(static_cast<unsigned char>(c)));
        return value;
    };
    const auto search = lower(forms.bannedIds.text);
    int found = 0;
    if (!search.empty())
        for (std::uint16_t i = 0; i < content().petalCount() && found < 4; ++i) {
            const auto& petal = content().petal(i);
            if (lower(petal.name).find(search) == std::string::npos &&
                lower(petal.id).find(search) == std::string::npos)
                continue;
            if (button(ctx, {p.x, p.y + 76 + found * 27, p.w, 25}, petal.name)) {
                forms.bannedIds.text = petal.name;
                forms.banSelectedName = petal.name;
                forms.banId = petal.id;
            }
            ++found;
        }
    // Send the item and rarity change.
    // Callback time O(n + T), space O(bytes + nodes + S) (including send()).
    const auto update = [&](const std::string& id, int rarity, bool remove) {
        Json q = Json::object();
        q["item"] = id;
        q["rarity"] = rarity;
        q["remove"] = remove;
        send(ctx, "event", "petal_ban", q);
    };
    if (button(ctx, {p.x, p.y + 190, 150, 30}, "Ban petal"))
        update(forms.banId.empty() ? forms.bannedIds.text : forms.banId, forms.banRarity, false);
    if (button(ctx, {p.x + 160, p.y + 190, 150, 30}, "Unban petal"))
        update(forms.banId.empty() ? forms.bannedIds.text : forms.banId, forms.banRarity, true);
    std::vector<Json> bans;
    for (const auto& id : rules["bannedPetals"].items()) {
        Json ban = Json::object();
        ban["id"] = id;
        ban["rarity"] = -1;
        bans.push_back(ban);
    }
    for (const auto& ban : rules["petalBans"].items())
        bans.push_back(ban);
    const int page = std::max(1, int((p.h - 302) / 28));
    forms.banOffset = std::clamp(forms.banOffset, 0, std::max(0, int(bans.size()) - 1));
    text(ctx.canvas, "Banned petals: " + std::to_string(bans.size()), p.x, p.y + 245, style());
    if (button(ctx, {p.right() - 82, p.y + 230, 36, 26}, "<"))
        forms.banOffset = std::max(0, forms.banOffset - page);
    if (button(ctx, {p.right() - 40, p.y + 230, 36, 26}, ">"))
        if (forms.banOffset + page < int(bans.size())) forms.banOffset += page;
    for (int j = forms.banOffset; j < int(bans.size()) && j < forms.banOffset + page; ++j) {
        const auto& ban = bans[j];
        const auto index = content().petalIndex(ban["id"].asString());
        if (index == kInvalidIndex) continue;
        const int r = ban["rarity"].asInt(-1);
        const double y = p.y + 264 + (j - forms.banOffset) * 28;
        text(ctx.canvas,
             ellipsize(content().petal(index).name + " / " +
                           (r < 0 ? std::string("All rarities") : std::string(rarityLabel(Rarity(r)))),
                       13, p.w - 100),
             p.x, y + 13, style());
        if (button(ctx, {p.right() - 90, y, 86, 25}, "Remove")) update(ban["id"].asString(), r, true);
    }
    result(ctx, "event", {p.x, p.bottom() - 26, p.w, 24});
}
// Render the event teams.
// Time O(n^2 + T), space O(bytes + nodes + S).
void renderEventTeams(MenuContext& ctx, Rect p) {
    account(ctx);
    const auto& reply = ctx.net.adminTools("event");
    // Send the team.
    // Callback time O(log fields + nodes + T), space O(nodes + S) (including send()).
    const auto sendTeam = [&](const char* action, Json q = Json::object()) {
        q["offset"] = forms.teamOffset;
        send(ctx, "event", action, q);
    };
    text(ctx.canvas, "Arena teams: teammates cannot damage each other, pets or projectiles.", p.x,
         p.y + 12, style(14));
    const char* labels[]{"No teams (normal)", "Free for all", "Me vs Everyone", "Admins vs Players",
                         "Manual teams"};
    const char* modes[]{"none", "ffa", "solo", "admins", "manual"};
    for (int i = 0; i < 5; ++i)
        if (button(ctx, {p.x + i * p.w / 5, p.y + 36, p.w / 5 - 6, 32}, labels[i])) {
            Json q = Json::object();
            q["mode"] = modes[i];
            sendTeam("team_mode", q);
        }
    const auto mode = reply["teams"]["mode"].asString("none");
    std::string label = "No teams (normal)";
    for (int i = 0; i < 5; ++i)
        if (mode == modes[i]) label = labels[i];
    text(ctx.canvas, "Current: " + label, p.x, p.y + 91, style());
    const int page = std::clamp(int((p.h - 235) / 38), 1, 6);
    if (button(ctx, {p.right() - 200, p.y + 76, 100, 28}, "Refresh")) sendTeam("list");
    if (button(ctx, {p.right() - 90, p.y + 76, 38, 28}, "<")) {
        forms.teamOffset = std::max(0, forms.teamOffset - page);
        sendTeam("list");
    }
    if (button(ctx, {p.right() - 44, p.y + 76, 38, 28}, ">")) {
        if (forms.teamOffset + page < reply["playerCount"].asInt()) forms.teamOffset += page;
        sendTeam("list");
    }
    text(ctx.canvas, "Arena participants: " + std::to_string(reply["playerCount"].asInt()), p.x,
         p.y + 124, style());
    int row = 0;
    for (const auto& player : reply["players"].items()) {
        if (row >= page) break;
        const double y = p.y + 146 + row * 38;
        const int team = std::clamp(player["team"].asInt(), 0, 4);
        text(ctx.canvas,
             ellipsize(player["name"].asString() + " / " + kHostedTeamNames[team], 13, p.w - 330), p.x,
             y + 16, style());
        for (int n = 1; n <= 4; ++n)
            if (button(ctx, {p.right() - 320 + (n - 1) * 80, y, 74, 30}, kHostedTeamNames[n])) {
                Json q = Json::object();
                q["player"] = player["id"];
                q["team"] = n;
                sendTeam("team_assign", q);
            }
        ++row;
    }
    text(ctx.canvas, "Me vs Everyone puts only you on Blue; current and future guests join Red.", p.x,
         p.bottom() - 62, style(12));
    text(ctx.canvas, "Manual assignments survive respawning, reconnecting and saved events.", p.x,
         p.bottom() - 42, style(12));
    result(ctx, "event", {p.x, p.bottom() - 26, p.w, 24});
}
// Render the event setup.
// Time O(n^2 + T), space O(bytes + nodes + S).
void renderEventSetup(MenuContext& ctx, Rect p) {
    account(ctx);
    // Send the event.
    // Callback time O(nodes + T), space O(nodes + S) (including send()).
    const auto sendEvent = [&](const char* action, Json q = Json::object()) {
        send(ctx, "event", action, q);
    };
    if (!forms.eventLoaded) {
        forms.eventLoaded = true;
        sendEvent("list");
    }
    const auto& reply = ctx.net.adminTools("event");
    const auto& events = reply["events"];
    const char* tabs[]{"Inventory / presets", "General rules", "Petal bans", "Teams"};
    for (int i = 0; i < 4; ++i)
        if (button(ctx, {p.x + i * p.w / 4, p.y, p.w / 4 - 6, 30}, tabs[i])) forms.eventView = i;
    p.y += 40;
    p.h -= 40;
    if (forms.eventView == 1) {
        renderEventRules(ctx, p);
        return;
    }
    if (forms.eventView == 2) {
        renderPetalBans(ctx, p);
        return;
    }
    if (forms.eventView == 3) {
        renderEventTeams(ctx, p);
        return;
    }
    text(ctx.canvas, "Saved events include the map, themes, PvP setting and temporary kit.", p.x,
         p.y + 10, style());
    field(ctx, forms.eventName, {p.x, p.y + 30, 230, 32}, "Event name");
    for (int i = 0; i < 3; ++i) {
        const char* labels[]{"Save event", "Load event", "Delete event"};
        const char* actions[]{"save", "load", "delete"};
        if (button(ctx, {p.x + 240 + i * 140, p.y + 30, 130, 32}, labels[i])) {
            Json q = Json::object();
            q["name"] = forms.eventName.text;
            sendEvent(actions[i], q);
        }
    }
    if (events.isArray() && !events.items().empty()) {
        forms.eventIndex = std::clamp(forms.eventIndex, 0, int(events.size()) - 1);
        if (button(ctx, {p.x, p.y + 72, 32, 28}, "<"))
            forms.eventIndex = (forms.eventIndex + int(events.size()) - 1) % events.size();
        if (button(ctx, {p.x + 280, p.y + 72, 32, 28}, ">"))
            forms.eventIndex = (forms.eventIndex + 1) % events.size();
        if (button(ctx, {p.x + 42, p.y + 72, 228, 28}, events[forms.eventIndex].asString()))
            forms.eventName.text = events[forms.eventIndex].asString();
    }
    text(ctx.canvas,
         reply["kitEnabled"].asBool() ? "Temporary event kit enabled"
                                      : "Personal gear copied into temporary event bags",
         p.x, p.y + 126, style(15));
    if (button(ctx, {p.x, p.y + 148, 190, 32}, "Copy my bag + loadout")) sendEvent("capture");
    if (button(ctx, {p.x + 200, p.y + 148, 170, 32}, "Empty temporary kit")) sendEvent("clear");
    if (button(ctx, {p.x + 380, p.y + 148, 200, 32}, "Use personal gear")) sendEvent("off");
    text(ctx.canvas, "Petal ID", p.x, p.y + 202, style(12));
    text(ctx.canvas, "Rarity", p.x + 170, p.y + 202, style(12));
    text(ctx.canvas, "Amount", p.x + 344, p.y + 202, style(12));
    text(ctx.canvas, "Slot (1-20)", p.x + 430, p.y + 202, style(12));
    field(ctx, forms.kitItem, {p.x, p.y + 214, 160, 30}, "basic");
    if (button(ctx, {p.x + 170, p.y + 214, 28, 30}, "<"))
        forms.kitRarity = std::max(0, forms.kitRarity - 1);
    text(ctx.canvas, rarityLabel(Rarity(forms.kitRarity)), p.x + 204, p.y + 229, style(12));
    if (button(ctx, {p.x + 306, p.y + 214, 28, 30}, ">"))
        forms.kitRarity = std::min(kRarityCount - 1, forms.kitRarity + 1);
    field(ctx, forms.kitAmount, {p.x + 344, p.y + 214, 76, 30}, "1", 7);
    field(ctx, forms.kitSlot, {p.x + 430, p.y + 214, 76, 30}, "1", 2);
    // Get the item request.
    // Callback time O(log fields + bytes), space O(bytes).
    const auto itemRequest = [&] {
        Json q = Json::object();
        q["item"] = forms.kitItem.text;
        q["rarity"] = forms.kitRarity;
        q["amount"] = number(forms.kitAmount.text);
        q["slot"] = number(forms.kitSlot.text) - 1;
        return q;
    };
    if (button(ctx, {p.x + 516, p.y + 214, 94, 30}, "Add stack")) sendEvent("add", itemRequest());
    if (button(ctx, {p.x + 620, p.y + 214, p.w - 630, 30}, "Set slot"))
        sendEvent("slot", itemRequest());
    if (button(ctx, {p.x + 516, p.y + 250, 94, 26}, "Remove")) sendEvent("remove", itemRequest());
    if (button(ctx, {p.x + 620, p.y + 250, p.w - 630, 26}, "Clear slot"))
        sendEvent("clear_slot", itemRequest());
    text(ctx.canvas, "Configured loadout", p.x, p.y + 270, style(12));
    const auto& slots = reply["kit"]["loadout"];
    if (slots.isArray())
        for (std::size_t i = 0; i < slots.size() && i < 20; ++i) {
            const double x = p.x + (i % 10) * (p.w / 10),
                         y = p.y + (p.h < 430 ? 274 : 285) + (i / 10) * (p.h < 430 ? 18 : 40);
            const std::string item = slots[i]["petalType"].asString();
            text(ctx.canvas, std::to_string(i + 1) + ": " + (item.empty() ? "-" : item.substr(0, 7)), x,
                 y + 14, style(10));
        }
    double bagCount =
        reply["kit"]["inventory"][raritySaveKey(Rarity(forms.kitRarity))]["petal_" + forms.kitItem.text]
            .asDouble();
    if (reply["kit"]["loadoutInInventory"].asBool())
        for (const auto& slot : slots.items())
            if (slot["petalType"].asString() == forms.kitItem.text &&
                slot["rarity"].asString() == raritySaveKey(Rarity(forms.kitRarity)))
                bagCount = std::max(0.0, bagCount - 1);
    if (p.h >= 430)
        text(ctx.canvas,
             "Bag: " + money(bagCount) + " x " + rarityLabel(Rarity(forms.kitRarity)) + " " +
                 forms.kitItem.text,
             p.x, p.bottom() - 70, style(12));
    text(ctx.canvas, "Event gear and event earnings are discarded on exit. Normal gear stays saved.",
         p.x, p.bottom() - 46, style(12));
    result(ctx, "event", {p.x, p.bottom() - 28, p.w, 24});
}

}
