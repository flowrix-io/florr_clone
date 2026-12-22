#pragma once

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <algorithm>
#include <array>
#include <cstddef>
#include <type_traits>
#include <vector>

namespace flix {

// A stable byte pass only needs a histogram and a second buffer. Reuse the
// buffer across ticks and skip bytes that are identical in every key.
// A caller whose low bytes are already in order can start above them.
// Sort unsigned keys one byte at a time.
// Time O(keys), space O(keys) (fixed-width radix passes).
template <unsigned OrderedBytes = 0, class Key>
void sortUnsigned(std::vector<Key>& keys, std::vector<Key>& scratch) {
    static_assert(std::is_unsigned_v<Key> && OrderedBytes < sizeof(Key));
    if (keys.size() < 128) {
        std::sort(keys.begin(), keys.end());
        return;
    }
    Key varying = 0;
    bool ordered = true;
    for (std::size_t i = 1; i < keys.size(); ++i) {
        varying |= keys.front() ^ keys[i];
        ordered &= keys[i - 1] <= keys[i];
    }
    if (ordered) return;

    scratch.resize(keys.size());
    for (unsigned shift = OrderedBytes * 8; shift < sizeof(Key) * 8; shift += 8) {
        // Extract the current byte of the sort key.
        // Callback time O(1), space O(1).
        const auto digit = [shift](Key key) { return (key >> shift) & 0xffu; };
        if (!digit(varying)) continue;

        std::array<std::size_t, 256> offsets{};
        for (Key key : keys)
            ++offsets[digit(key)];
        std::size_t start = 0;
        for (auto& offset : offsets) {
            const auto count = offset;
            offset = start;
            start += count;
        }
        for (Key key : keys)
            scratch[offsets[digit(key)]++] = key;
        keys.swap(scratch);
    }
}

} // namespace flix
