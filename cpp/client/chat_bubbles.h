#pragma once
// A chat message names its speaker by net ID. Attach it to that flower
// on this client and push older lines up. Each line expires on its own
// timer, and the oldest drops off when we exceed kRows.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <string>
#include <vector>

namespace flix {

struct ChatBubble {
    /// The flower this bubble is anchored to. The bubble is drawn only while
    /// that entity is on screen; it keeps ageing either way, so a speaker who
    /// wanders off and comes back does not bring a stale line with them.
    std::uint32_t speakerNetId = 0;
    std::string text;
    double ageSeconds = 0;
    /// How many lines the same speaker has said since this one. Zero is the
    /// newest, and each step is one row higher above the flower.
    int row = 0;
    std::uint64_t messageId = 0;
};

class ChatBubbles {
  public:
    /// How long a bubble stays up, and how many one speaker can stack before
    /// the oldest is pushed off the top. Both are the reference's: a ten
    /// second despawn (entity_set_despawn_tick(chat, 10 * TPS)) and CHAT_SIZE.
    static constexpr double kLifetimeSeconds = 10.0;
    static constexpr int kRows = 5;
    /// The shrink-and-fade the reference plays a bubble out with, taken off
    /// the tail of its life rather than from a separate death timer -- there
    /// is no server to tell this client the bubble is going.
    static constexpr double kFadeSeconds = 0.3;

    /// Records a line. Ignored when `speakerNetId` is zero: that is the server
    /// talking in its own voice, and it has no body to talk over.
    /// Add an entry to the chat bubbles.
    /// Time O(items + bytes), space O(bytes) (amortized).
    void add(std::uint32_t speakerNetId, std::string text, std::uint64_t messageId = 0);
    // Remove an entry from the chat bubbles.
    // Time O(items), space O(1).
    void remove(std::uint64_t messageId);

    /// Ages every bubble and retires the expired ones. Call once per frame.
    /// Update the chat bubbles.
    /// Time O(items), space O(1).
    void update(double dtSeconds);

    // Clear the chat bubbles.
    // Time O(items), space O(1).
    void clear() { bubbles_.clear(); }

    // Access all active chat bubbles.
    // Time O(1), space O(1).
    const std::vector<ChatBubble>& all() const { return bubbles_; }

    /// 1 for a bubble in the body of its life, easing to 0 over the last
    /// kFadeSeconds. Both the alpha and the scale are driven by it.
    /// Get the fade.
    /// Time O(1), space O(1).
    static double fade(const ChatBubble& bubble);

  private:
    std::vector<ChatBubble> bubbles_;
};

} // namespace flix
