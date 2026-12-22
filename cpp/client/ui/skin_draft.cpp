// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "client/ui/skin_draft.h"

#include <algorithm>
#include <cstdio>
#include <utility>

#include "shared/core/json.h"

namespace flix {

namespace {

/// The same spelling the database keeps a skin's shapes in.
/// Serialize the shapes as JSON.
/// Time O(nodes + log fields + T), space O(nodes + S) (including skinToJson()).
Json shapesToJson(const std::vector<SkinShape>& shapes) {
    CustomSkin skin;
    skin.shapes = shapes;
    return skinToJson(skin)["shapes"];
}

// Read the shapes from JSON.
// Time O(n^2 + T), space O(n + S) (including skinFromJson()).
std::vector<SkinShape> shapesFromJson(const Json& shapes) {
    std::vector<SkinShape> out;
    if (!shapes.isArray()) return out;
    for (const Json& value : shapes.items()) {
        if (static_cast<int>(out.size()) >= kMaxSkinShapes) break;
        // One shape at a time, so a shape the format drops cannot put the
        // rest out of step with their own colours below.
        Json one = Json::object();
        Json list = Json::array();
        list.push(value);
        one["shapes"] = std::move(list);
        CustomSkin skin = skinFromJson(one);
        if (skin.shapes.empty()) continue;
        SkinShape& shape = skin.shapes[0];
        // The format paints a colourless shape black, as publishing does. On
        // the board "none" is a colour still being chosen, and stays.
        if (value["fill"].asString().empty()) shape.fill.clear();
        if (value["stroke"].asString().empty()) shape.stroke.clear();
        out.push_back(std::move(shape));
    }
    return out;
}

/// One board's keys, the open one's and each parked one's alike. The stats
/// are written for a Petal or a Mob only, so a skin's board -- and so a skin
/// draft as a whole -- is spelled exactly as it was before there were kinds.
/// Store the board.
/// Time O(log fields + bytes + T), space O(bytes + S).
void putBoard(Json& out, SkinKind kind, const std::vector<SkinShape>& shapes, const std::string& name,
              int selected, const CreationStats& stats, const std::string& editingId,
              const std::vector<SkinShape>& asideShapes, const std::string& asideName,
              const CreationStats& asideStats) {
    out["name"] = name;
    out["selected"] = selected;
    out["shapes"] = shapesToJson(shapes);
    if (kind != SkinKind::Skin) out["stats"] = creationStatsToJson(stats);
    if (!editingId.empty()) {
        out["editing"] = editingId;
        out["asideName"] = asideName;
        out["asideShapes"] = shapesToJson(asideShapes);
        if (kind != SkinKind::Skin) out["asideStats"] = creationStatsToJson(asideStats);
    }
}

// Read the board.
// Time O(bytes + log fields + T), space O(bytes + S).
SkinBoard readBoard(SkinKind kind, const Json& in) {
    SkinBoard board;
    board.used = true;
    board.name = sanitizeSkinName(in["name"].asString());
    board.shapes = shapesFromJson(in["shapes"]);
    const int last = static_cast<int>(board.shapes.size()) - 1;
    board.selected = std::min(std::max(in["selected"].asInt(last < 0 ? -1 : 0), -1), last);
    board.stats = creationStatsFromJson(kind, in["stats"]);
    board.editingId = in["editing"].asString();
    if (!board.editingId.empty()) {
        board.asideName = sanitizeSkinName(in["asideName"].asString());
        board.asideShapes = shapesFromJson(in["asideShapes"]);
        board.asideStats = creationStatsFromJson(kind, in["asideStats"]);
    }
    return board;
}

} // namespace

// Get the skin draft text.
// Time O(log fields + bytes + T), space O(bytes + S).
std::string skinDraftText(const SkinDraft& draft) {
    Json out = Json::object();
    putBoard(out, draft.kind, draft.shapes, draft.name, draft.selected, draft.stats, draft.editingId,
             draft.asideShapes, draft.asideName, draft.asideStats);
    if (draft.textMode) out["text"] = draft.text;
    if (draft.kind != SkinKind::Skin) out["kind"] = skinKindName(draft.kind);
    Json parked = Json::object();
    for (int k = 0; k < kSkinKindCount; ++k) {
        const auto kind = static_cast<SkinKind>(k);
        const SkinBoard& board = draft.parked[static_cast<std::size_t>(k)];
        if (kind == draft.kind || !board.used) continue;
        Json one = Json::object();
        putBoard(one, kind, board.shapes, board.name, board.selected, board.stats, board.editingId,
                 board.asideShapes, board.asideName, board.asideStats);
        parked[skinKindName(kind)] = std::move(one);
    }
    if (parked.size() > 0) out["parked"] = std::move(parked);
    return out.dump();
}

// Parse the skin draft.
// Time O(log fields + bytes + T), space O(bytes + S) (including parse() and readBoard()).
bool parseSkinDraft(const std::string& text, SkinDraft& out) {
    Json json;
    std::string error;
    if (!Json::parse(text, json, error) || !json.isObject()) return false;
    const Json& in = json;
    if (!in["shapes"].isArray()) return false;

    SkinDraft draft;
    if (!parseSkinKind(in["kind"].asString(), draft.kind)) draft.kind = SkinKind::Skin;
    SkinBoard open = readBoard(draft.kind, in);
    draft.name = std::move(open.name);
    draft.shapes = std::move(open.shapes);
    draft.selected = open.selected;
    draft.stats = open.stats;
    draft.editingId = std::move(open.editingId);
    draft.asideName = std::move(open.asideName);
    draft.asideShapes = std::move(open.asideShapes);
    draft.asideStats = open.asideStats;
    draft.textMode = in["text"].isString();
    draft.text = in["text"].asString();
    const Json& parked = in["parked"];
    for (int k = 0; k < kSkinKindCount; ++k) {
        const auto kind = static_cast<SkinKind>(k);
        const Json& board = parked[skinKindName(kind)];
        if (kind == draft.kind || !board.isObject() || !board["shapes"].isArray()) continue;
        draft.parked[static_cast<std::size_t>(k)] = readBoard(kind, board);
    }
    out = std::move(draft);
    return true;
}

// Write the skin draft file.
// Time O(bytes), space O(1).
bool writeSkinDraftFile(const std::string& path, const std::string& text) {
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) return false;
    // Unbuffered: a buffer would hand the bytes over a few KB at a time.
    std::setvbuf(file, nullptr, _IONBF, 0);
    const bool wrote = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    return std::fclose(file) == 0 && wrote;
}

} // namespace flix
