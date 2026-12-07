// The `discoveredAreas` table's encoding (shared/game/discovery.h).

#include "shared/game/discovery.h"

#include <algorithm>
#include <array>
#include <tuple>

namespace flix {

namespace {

constexpr const char* kPrefix = "d1.";
constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
/// A section key's low byte is its biome plus one (sectionKey,
/// generated_map.cpp); a mask has a bit for each.
constexpr int kMaxBiomes = 64;

// The key's layout, as sectionKey writes it: zone i in bits 36-63 and zone j
// in bits 8-35, each 28 bits signed, and the biome plus one in bits 0-7.
int zoneAxis(std::uint64_t bits) {
    std::int32_t v = static_cast<std::int32_t>(bits & 0xfffffffu);
    if ((v & 0x8000000) != 0) v -= 0x10000000;
    return static_cast<int>(v);
}

std::uint64_t keyOf(int i, int j, int biome) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(i) & 0xfffffffu) << 36) |
           (static_cast<std::uint64_t>(static_cast<std::uint32_t>(j) & 0xfffffffu) << 8) |
           static_cast<std::uint64_t>(biome + 1);
}

std::uint64_t zigzag(std::int64_t v) {
    return (static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63);
}
std::int64_t unzigzag(std::uint64_t v) {
    return static_cast<std::int64_t>(v >> 1) ^ -static_cast<std::int64_t>(v & 1);
}

void putVarint(std::string& out, std::uint64_t v) {
    while (v >= 0x80) {
        out.push_back(static_cast<char>((v & 0x7f) | 0x80));
        v >>= 7;
    }
    out.push_back(static_cast<char>(v));
}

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

bool fromBase64(const std::string& text, std::size_t from, std::string& out) {
    std::array<int, 256> value;
    value.fill(-1);
    for (int k = 0; k < 64; ++k) value[static_cast<std::uint8_t>(kAlphabet[k])] = k;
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
        zones.push_back({zoneAxis(key >> 8), zoneAxis(key >> 36), std::uint64_t{1} << biome});
    }
    std::sort(zones.begin(), zones.end(),
              [](const Zone& a, const Zone& b) { return std::tie(a.j, a.i) < std::tie(b.j, b.i); });
    std::string bytes;
    bytes.reserve(zones.size() * 3);
    bool first = true;
    int lastJ = 0, lastI = 0;
    for (std::size_t k = 0; k < zones.size();) {
        const int j = zones[k].j, i = zones[k].i;
        std::uint64_t mask = 0;
        for (; k < zones.size() && zones[k].j == j && zones[k].i == i; ++k) mask |= zones[k].mask;
        putVarint(bytes, zigzag(static_cast<std::int64_t>(j) - lastJ));
        if (!first && j == lastJ) putVarint(bytes, static_cast<std::uint64_t>(static_cast<std::int64_t>(i) - lastI - 1));
        else putVarint(bytes, zigzag(i));
        putVarint(bytes, mask);
        first = false;
        lastJ = j;
        lastI = i;
    }
    return kPrefix + toBase64(bytes);
}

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
        if (!getVarint(bytes, at, dj) || !getVarint(bytes, at, iv) || !getVarint(bytes, at, mask)) return false;
        const std::int64_t j = lastJ + unzigzag(dj);
        const bool sameRow = !first && j == lastJ;
        if (sameRow && iv > static_cast<std::uint64_t>(kAxisHi - kAxisLo)) return false;
        const std::int64_t i = sameRow ? lastI + 1 + static_cast<std::int64_t>(iv) : unzigzag(iv);
        if (j < kAxisLo || j > kAxisHi || i < kAxisLo || i > kAxisHi || mask == 0) return false;
        for (int biome = 0; biome < kMaxBiomes; ++biome)
            if ((mask >> biome) & 1u) out.push_back(keyOf(static_cast<int>(i), static_cast<int>(j), biome));
        first = false;
        lastJ = j;
        lastI = i;
    }
    return true;
}

} // namespace flix
