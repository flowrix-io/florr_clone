// The `discoveredAreas` table's encoding (shared/game/discovery.h).

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
// n bounds the size of each input or loop range, including nested ranges.
#include "shared/game/discovery.h"
#include "shared/game/section_key.h"

#include <algorithm>
#include <array>
#include <tuple>

namespace flix {

namespace {

constexpr const char* kPrefix = "d1.";
constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
// One bit per discovered biome in each zone.
constexpr int kMaxBiomes = 64;

// Encode a signed integer using ZigZag encoding.
// Time O(1), space O(1).
std::uint64_t zigzag(std::int64_t v) {
    return (static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63);
}
// Decode a ZigZag integer.
// Time O(1), space O(1).
std::int64_t unzigzag(std::uint64_t v) {
    return static_cast<std::int64_t>(v >> 1) ^ -static_cast<std::int64_t>(v & 1);
}

// Write a variable-length integer.
// Time O(digits), space O(bytes) (amortized).
void putVarint(std::string& out, std::uint64_t v) {
    while (v >= 0x80) {
        out.push_back(static_cast<char>((v & 0x7f) | 0x80));
        v >>= 7;
    }
    out.push_back(static_cast<char>(v));
}

// Get the varint.
// Time O(1), space O(1).
bool getVarint(const std::string& in, std::size_t& at, std::uint64_t& v) {
    v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (at >= in.size()) return false;
        const std::uint8_t byte = static_cast<std::uint8_t>(in[at++]);
        v |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
        if ((byte & 0x80) == 0) return true;
    }
    return false;
}

// Convert the value to base64.
// Time O(bytes), space O(bytes) (amortized).
std::string toBase64(const std::string& bytes) {
    std::string out;
    out.reserve((bytes.size() * 4 + 2) / 3);
    std::size_t i = 0;
    for (; i + 2 < bytes.size(); i += 3) {
        const std::uint32_t n = (static_cast<std::uint8_t>(bytes[i]) << 16) |
                                (static_cast<std::uint8_t>(bytes[i + 1]) << 8) |
                                static_cast<std::uint8_t>(bytes[i + 2]);
        out.push_back(kAlphabet[(n >> 18) & 63]);
        out.push_back(kAlphabet[(n >> 12) & 63]);
        out.push_back(kAlphabet[(n >> 6) & 63]);
        out.push_back(kAlphabet[n & 63]);
    }
    const std::size_t left = bytes.size() - i;
    if (left == 1) {
        const std::uint32_t n = static_cast<std::uint8_t>(bytes[i]) << 16;
        out.push_back(kAlphabet[(n >> 18) & 63]);
        out.push_back(kAlphabet[(n >> 12) & 63]);
    } else if (left == 2) {
        const std::uint32_t n = (static_cast<std::uint8_t>(bytes[i]) << 16) |
                                (static_cast<std::uint8_t>(bytes[i + 1]) << 8);
        out.push_back(kAlphabet[(n >> 18) & 63]);
        out.push_back(kAlphabet[(n >> 12) & 63]);
        out.push_back(kAlphabet[(n >> 6) & 63]);
    }
    return out;
}

// Read the value from base64.
// Time O(bytes), space O(bytes) (amortized).
bool fromBase64(const std::string& text, std::size_t from, std::string& out) {
    std::array<int, 256> value;
    value.fill(-1);
    for (int k = 0; k < 64; ++k)
        value[static_cast<std::uint8_t>(kAlphabet[k])] = k;
    const std::size_t n = text.size() - from;
    if (n % 4 == 1) return false;
    out.clear();
    out.reserve(n * 3 / 4);
    std::uint32_t bits = 0;
    int held = 0;
    for (std::size_t k = from; k < text.size(); ++k) {
        const int v = value[static_cast<std::uint8_t>(text[k])];
        if (v < 0) return false;
        bits = (bits << 6) | static_cast<std::uint32_t>(v);
        held += 6;
        if (held >= 8) {
            held -= 8;
            out.push_back(static_cast<char>((bits >> held) & 0xffu));
        }
    }
    return true;
}

} // namespace

// Encode the discovered areas.
// Time O(n^2), space O(keys + zones + bytes) (amortized).
std::string encodeDiscoveredAreas(std::vector<std::uint64_t> keys) {
    // (j, i, mask) per zone, in row order.
    struct Zone {
        int j, i;
        std::uint64_t mask;
    };
    std::vector<Zone> zones;
    zones.reserve(keys.size());
    for (const std::uint64_t key : keys) {
        const int biome = static_cast<int>(key & 0xffu) - 1;
        if (biome < 0 || biome >= kMaxBiomes) continue;
        int i, j;
        sectionKeyZone(key, i, j);
        zones.push_back({j, i, std::uint64_t{1} << biome});
    }
    std::sort(zones.begin(), zones.end(),
              // Compare zones by coordinates.
              // Callback time O(1), space O(1).
              [](const Zone& a, const Zone& b) { return std::tie(a.j, a.i) < std::tie(b.j, b.i); });
    std::string bytes;
    bytes.reserve(zones.size() * 3);
    bool first = true;
    int lastJ = 0, lastI = 0;
    for (std::size_t k = 0; k < zones.size();) {
        const int j = zones[k].j, i = zones[k].i;
        std::uint64_t mask = 0;
        for (; k < zones.size() && zones[k].j == j && zones[k].i == i; ++k)
            mask |= zones[k].mask;
        putVarint(bytes, zigzag(static_cast<std::int64_t>(j) - lastJ));
        if (!first && j == lastJ)
            putVarint(bytes, static_cast<std::uint64_t>(static_cast<std::int64_t>(i) - lastI - 1));
        else
            putVarint(bytes, zigzag(i));
        putVarint(bytes, mask);
        first = false;
        lastJ = j;
        lastI = i;
    }
    return kPrefix + toBase64(bytes);
}

// Decode the discovered areas.
// Time O(bytes), space O(bytes) (amortized).
bool decodeDiscoveredAreas(const std::string& text, std::vector<std::uint64_t>& out) {
    out.clear();
    const std::string prefix = kPrefix;
    if (text.compare(0, prefix.size(), prefix) != 0) return false;
    std::string bytes;
    if (!fromBase64(text, prefix.size(), bytes)) return false;
    // A zone axis is 28 bits signed: anything past that is not a key.
    constexpr std::int64_t kAxisLo = -(std::int64_t{1} << 27), kAxisHi = (std::int64_t{1} << 27) - 1;
    std::size_t at = 0;
    bool first = true;
    std::int64_t lastJ = 0, lastI = 0;
    while (at < bytes.size()) {
        std::uint64_t dj = 0, iv = 0, mask = 0;
        if (!getVarint(bytes, at, dj) || !getVarint(bytes, at, iv) || !getVarint(bytes, at, mask))
            return false;
        const std::int64_t j = lastJ + unzigzag(dj);
        const bool sameRow = !first && j == lastJ;
        if (sameRow && iv > static_cast<std::uint64_t>(kAxisHi - kAxisLo)) return false;
        const std::int64_t i = sameRow ? lastI + 1 + static_cast<std::int64_t>(iv) : unzigzag(iv);
        if (j < kAxisLo || j > kAxisHi || i < kAxisLo || i > kAxisHi || mask == 0) return false;
        for (int biome = 0; biome < kMaxBiomes; ++biome)
            if ((mask >> biome) & 1u)
                out.push_back(sectionKey(static_cast<int>(i), static_cast<int>(j), biome));
        first = false;
        lastJ = j;
        lastI = i;
    }
    return true;
}

} // namespace flix
