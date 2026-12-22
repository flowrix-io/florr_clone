#pragma once

#include <cstdint>

namespace flix {

// Saved discoveries store two signed 28-bit zone coordinates and a biome.
// The low byte starts at 1 so that a zero key always means "no section".
// Time O(1), space O(1).
inline constexpr std::uint64_t sectionKey(int i, int j, int biome) {
    constexpr std::uint64_t mask = (1u << 28) - 1;
    return ((i & mask) << 36) | ((j & mask) << 8) | static_cast<std::uint64_t>(biome + 1);
}

// Time O(1), space O(1).
inline void sectionKeyZone(std::uint64_t key, int& i, int& j) {
    // Callback time O(1), space O(1).
    const auto axis = [](std::uint64_t bits) {
        int value = static_cast<int>(bits & 0xfffffffu);
        if (value & 0x8000000) value -= 0x10000000;
        return value;
    };
    i = axis(key >> 36);
    j = axis(key >> 8);
}

} // namespace flix
