// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/net/admin_db.h"

#include <algorithm>

#include "shared/game/rarity.h"

namespace flix::net {

// Check the order admin database inventory.
// Time O(n log n), space O(items + keys).
bool orderAdminDbInventory(Json& value, const AdminDbPath& path) {
    if (path.size() > 2 || (!path.empty() && path[0] != "progress") ||
        (path.size() == 2 && path[1] != "inventory"))
        return false;
    Json* inventory = &value;
    if (path.empty()) {
        if (!inventory->contains("progress")) return false;
        inventory = &(*inventory)["progress"];
    }
    if (path.size() < 2) {
        if (!inventory->contains("inventory")) return false;
        inventory = &(*inventory)["inventory"];
    }
    if (!inventory->isObject()) return false;

    auto keys = inventory->keys();
    // Rank the entry by rarity.
    // Callback time O(bytes), space O(1).
    const auto rank = [](const std::string& key) {
        Rarity rarity = Rarity::Common;
        return tryParseRarity(key, rarity) ? rarityIndex(rarity) : kRarityCount;
    };
    std::stable_sort(keys.begin(), keys.end(),
                     // Compare keys for sorting.
                     // Callback time O(1), space O(1).
                     [&](const auto& a, const auto& b) { return rank(a) < rank(b); });
    if (keys == inventory->keys()) return false;

    Json sorted = Json::object();
    for (const auto& key : keys)
        sorted.set(key, std::move((*inventory)[key]));
    *inventory = std::move(sorted);
    return true;
}

namespace {

/// Deeper than any document the database holds. A bound only so a malformed
/// frame cannot recurse the reader off the end of the stack.
constexpr int kMaxDepth = 64;

/// `loadDepth` is how many more container levels to send loaded: negative is
/// all of them, zero sends this node unloaded.
/// Write the node.
/// Time O(nodes + bytes + T), space O(depth + bytes + S) (including nested values).
void writeNode(ByteWriter& w, const Json& value, int loadDepth) {
    w.u8(static_cast<std::uint8_t>(value.type()));
    switch (value.type()) {
        case Json::Type::Null:
            break;
        case Json::Type::Bool:
            w.boolean(value.asBool());
            break;
        case Json::Type::Number:
            w.f64(value.asDouble());
            break;
        case Json::Type::String: {
            const std::string& text = value.stringRef();
            const bool fits = text.size() <= kAdminDbMaxString;
            w.boolean(fits);
            if (fits)
                w.str(text);
            else
                w.u32(static_cast<std::uint32_t>(text.size()));
            break;
        }
        case Json::Type::Array:
        case Json::Type::Object: {
            w.u32(static_cast<std::uint32_t>(value.size()));
            const bool load = loadDepth != 0;
            w.boolean(load);
            if (!load) break;
            const int next = loadDepth < 0 ? -1 : loadDepth - 1;
            if (value.isArray()) {
                for (const Json& item : value.items())
                    writeNode(w, item, next);
            } else {
                for (const std::string& key : value.keys()) {
                    w.str(key);
                    writeNode(w, value[key], next);
                }
            }
            break;
        }
    }
}

// Read the node.
// Time O(nodes + bytes + T), space O(depth + bytes + S) (including nested values).
bool readNode(ByteReader& r, AdminDbNode& out, int depth) {
    if (depth > kMaxDepth) return false;
    const std::uint8_t type = r.u8();
    if (type > static_cast<std::uint8_t>(Json::Type::Object)) return false;
    out = AdminDbNode{};
    out.type = static_cast<Json::Type>(type);
    switch (out.type) {
        case Json::Type::Null:
            break;
        case Json::Type::Bool:
            out.boolean = r.boolean();
            break;
        case Json::Type::Number:
            out.number = r.f64();
            break;
        case Json::Type::String:
            if (r.boolean()) {
                out.text = r.str();
                out.size = static_cast<std::uint32_t>(out.text.size());
            } else {
                out.unloaded = true;
                out.size = r.u32();
            }
            break;
        case Json::Type::Array:
        case Json::Type::Object: {
            out.size = r.u32();
            out.unloaded = !r.boolean();
            if (out.unloaded) break;
            // Every child costs at least its type byte, so a count past what
            // is left in the frame is a lie -- refused before it is reserved.
            if (out.size > r.remaining()) return false;
            out.keys.reserve(out.size);
            out.children.reserve(out.size);
            for (std::uint32_t i = 0; i < out.size; ++i) {
                out.keys.push_back(out.type == Json::Type::Object ? r.str() : std::to_string(i));
                out.children.emplace_back();
                if (!readNode(r, out.children.back(), depth + 1)) return false;
            }
            break;
        }
    }
    return r.ok();
}

} // namespace

// Write the admin database path.
// Time O(steps * bytes), space O(bytes).
void writeAdminDbPath(ByteWriter& w, const AdminDbPath& path) {
    const std::size_t steps = path.size() > 255 ? 255 : path.size();
    w.u8(static_cast<std::uint8_t>(steps));
    for (std::size_t i = 0; i < steps; ++i)
        w.str(path[i]);
}

// Read the admin database path.
// Time O(steps), space O(1).
AdminDbPath readAdminDbPath(ByteReader& r) {
    AdminDbPath path;
    const std::uint8_t steps = r.u8();
    path.reserve(steps);
    for (std::uint8_t i = 0; i < steps && r.ok(); ++i)
        path.push_back(r.str());
    return path;
}

// Write the admin database text.
// Time O(bytes), space O(bytes).
void writeAdminDbText(ByteWriter& w, const std::string& text) {
    w.u32(static_cast<std::uint32_t>(text.size()));
    w.raw(text.data(), text.size());
}

// Read the admin database text.
// Time O(items + bytes), space O(1).
std::string readAdminDbText(ByteReader& r) {
    const std::uint32_t size = r.u32();
    if (size > kAdminDbMaxText || size > r.remaining()) {
        // Read past the end on purpose: it is what fails the reader.
        const std::size_t left = r.remaining();
        for (std::size_t i = 0; i <= left; ++i)
            r.u8();
        return {};
    }
    std::string text(size, '\0');
    for (std::uint32_t i = 0; i < size; ++i)
        text[i] = static_cast<char>(r.u8());
    return text;
}

// Get the child.
// Time O(keys * bytes), space O(1).
AdminDbNode* AdminDbNode::child(const std::string& key) {
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (keys[i] == key) return &children[i];
    }
    return nullptr;
}

// Get the child.
// Time O(keys * bytes), space O(1).
const AdminDbNode* AdminDbNode::child(const std::string& key) const {
    return const_cast<AdminDbNode*>(this)->child(key);
}

// Find the matching entry in the admin database node.
// Time O(n^3), space O(1).
AdminDbNode* AdminDbNode::find(const AdminDbPath& path) {
    AdminDbNode* node = this;
    for (const std::string& step : path) {
        node = node->child(step);
        if (node == nullptr) return nullptr;
    }
    return node;
}

// Write the admin database node.
// Time O(T), space O(S) (including writeNode() and raw()).
void writeAdminDbNode(ByteWriter& w, const Json& value) {
    // Encoded into a scratch writer first, because the budget is a question
    // about the RESULT: a document's size is not known until it is written.
    // The account documents always pass the first attempt; only a large table
    // ever falls through to the shallow one.
    for (const int loadDepth : {-1, 1}) {
        ByteWriter trial(4096);
        writeNode(trial, value, loadDepth);
        if (trial.size() <= kAdminDbNodeBudget) {
            w.raw(trial.data(), trial.size());
            return;
        }
    }
    writeNode(w, value, 0);
}

// Read the admin database node.
// Time O(T), space O(S) (including readNode()).
bool readAdminDbNode(ByteReader& r, AdminDbNode& out) {
    return readNode(r, out, 0);
}

// Get the admin database scalar text.
// Time O(bytes + nodes * log fields), space O(bytes + depth).
std::string adminDbScalarText(const AdminDbNode& node) {
    switch (node.type) {
        case Json::Type::Null:
            return "null";
        case Json::Type::Bool:
            return node.boolean ? "true" : "false";
        case Json::Type::Number:
            return Json(node.number).dump();
        case Json::Type::String:
            return node.text;
        case Json::Type::Array:
        case Json::Type::Object:
            break;
    }
    return {};
}

// Check the admin database node JSON.
// Time O(nodes + bytes + T), space O(depth + bytes + S) (including nested values).
bool adminDbNodeJson(const AdminDbNode& node, Json& out) {
    if (node.unloaded) return false;
    switch (node.type) {
        case Json::Type::Null:
            out = Json();
            return true;
        case Json::Type::Bool:
            out = Json(node.boolean);
            return true;
        case Json::Type::Number:
            out = Json(node.number);
            return true;
        case Json::Type::String:
            out = Json(node.text);
            return true;
        case Json::Type::Array:
            out = Json::array();
            for (const AdminDbNode& child : node.children) {
                Json item;
                if (!adminDbNodeJson(child, item)) return false;
                out.push(std::move(item));
            }
            return true;
        case Json::Type::Object:
            out = Json::object();
            for (std::size_t i = 0; i < node.children.size(); ++i) {
                if (!adminDbNodeJson(node.children[i], out[node.keys[i]])) return false;
            }
            return true;
    }
    return false;
}

} // namespace flix::net
