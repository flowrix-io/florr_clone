#pragma once
// What the skin studio's Create tab keeps between page loads: the board, the
// name, and -- while a published skin is being edited -- which one, with the
// new-skin draft set aside for it.
//
// Render-free and input-free, so the file can be tested without a window. The
// file sits beside the settings file, which in a browser means localStorage
// (client/web/persist.h).

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// T sums the work of helper and callback calls. S is their peak extra space.
#include <array>
#include <string>
#include <vector>

#include "shared/game/skin_format.h"

namespace flix {

/// One kind's board while another kind's is open in the studio: what the
/// open board's fields below hold for it, as they were left.
struct SkinBoard {
    /// False for a kind never opened, which starts from its own starter.
    bool used = false;
    std::vector<SkinShape> shapes;
    std::string name;
    int selected = 0;
    CreationStats stats;
    std::string editingId;
    std::vector<SkinShape> asideShapes;
    std::string asideName;
    CreationStats asideStats;
};

struct SkinDraft {
    std::vector<SkinShape> shapes;
    std::string name;
    /// The selected shape's index, -1 for none.
    int selected = -1;
    /// The published skin being edited, "" while making a new one.
    std::string editingId;
    std::vector<SkinShape> asideShapes;
    std::string asideName;
    /// The Text editor, when it is the one open: its text as typed, which may
    /// not parse and may hold comments the shapes cannot.
    bool textMode = false;
    std::string text;
    /// Which kind the board above is: a skin, a petal design or a mob design
    /// (SkinKind). A file from before there were kinds holds a skin.
    SkinKind kind = SkinKind::Skin;
    /// A Petal or a Mob's numbers, and the set-aside draft's while editing.
    CreationStats stats;
    CreationStats asideStats;
    /// The other kinds' boards, by SkinKind; the open kind's slot is unused.
    std::array<SkinBoard, kSkinKindCount> parked;
};

/// The draft as the file holds it.
/// Get the skin draft text.
/// Time O(log fields + bytes + T), space O(bytes + S).
std::string skinDraftText(const SkinDraft&);

/// Reads one back, every shape clamped as any untrusted one is. False, with
/// `out` untouched, for text that is not a draft: an empty file, as a first
/// run has, or a damaged one.
/// Parse the skin draft.
/// Time O(log fields + bytes + T), space O(bytes + S) (including parse() and readBoard()).
bool parseSkinDraft(const std::string& text, SkinDraft& out);

/// Replaces the file at `path`, in one write: the browser's storage behind it
/// re-encodes the whole file per write.
/// Write the skin draft file.
/// Time O(bytes), space O(1).
bool writeSkinDraftFile(const std::string& path, const std::string& text);

} // namespace flix
