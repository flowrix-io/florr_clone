#include "server/cluster/replication_codec.h"

#include <algorithm>
#include <zlib.h>

#include "server/cluster/link.h"

namespace flix::cluster {
namespace {

constexpr std::uint32_t kPacked = 1u << 31;
// Small edits, including the usual change to XP, should never start a deflater.
constexpr std::size_t kCompressFrom = 2048;

} // namespace

void writeBlock(ByteWriter& w, std::string_view text, bool compress) {
    if (compress && text.size() >= kCompressFrom && text.size() <= kLinkMaxFrame) {
        // Give zlib only enough room for a useful saving. Incompressible data
        // falls back to the original bytes, with no extra wire overhead.
        uLongf length = text.size() - text.size() / 16;
        const auto at = w.size();
        auto& bytes = w.buffer();
        bytes.resize(at + 8 + length);
        const int result = compress2(reinterpret_cast<Bytef*>(bytes.data() + at + 8), &length,
                                     reinterpret_cast<const Bytef*>(text.data()), text.size(),
                                     Z_BEST_SPEED);
        if (result == Z_OK) {
            const auto packed = kPacked | static_cast<std::uint32_t>(length);
            const auto original = static_cast<std::uint32_t>(text.size());
            std::memcpy(bytes.data() + at, &packed, sizeof packed);
            std::memcpy(bytes.data() + at + 4, &original, sizeof original);
            bytes.resize(at + 8 + length);
            return;
        }
        bytes.resize(at);
    }
    w.u32(static_cast<std::uint32_t>(text.size()));
    w.raw(text.data(), text.size());
}

bool readBlock(ByteReader& r, std::string& text) {
    const std::uint32_t header = r.u32();
    const bool packed = (header & kPacked) != 0;
    const std::uint32_t length = header & ~kPacked;
    const std::uint32_t original = packed ? r.u32() : length;
    if (!r.ok() || original > kLinkMaxFrame) return false;
    const auto* data = r.take(length);
    if (!data) return false;
    if (!packed) {
        text.assign(reinterpret_cast<const char*>(data), length);
        return true;
    }
    if (length == 0 || length >= original) return false;
    text.resize(original);
    uLongf output = original;
    uLong input = length;
    return uncompress2(reinterpret_cast<Bytef*>(text.data()), &output,
                       reinterpret_cast<const Bytef*>(data), &input) == Z_OK &&
           output == original && input == length;
}

void writeRowDelta(ByteWriter& w, const std::string& base, const std::string& row, bool compress) {
    const auto common = std::min(base.size(), row.size());
    std::size_t prefix = 0, suffix = 0;
    while (prefix < common && base[prefix] == row[prefix]) ++prefix;
    while (suffix < common - prefix && base[base.size() - 1 - suffix] == row[row.size() - 1 - suffix])
        ++suffix;
    w.varU32(static_cast<std::uint32_t>(prefix));
    w.varU32(static_cast<std::uint32_t>(suffix));
    writeBlock(w, std::string_view(row).substr(prefix, row.size() - prefix - suffix), compress);
}

bool readRowDelta(ByteReader& r, const std::string& base, std::string& row) {
    const auto prefix = r.varU32();
    const auto suffix = r.varU32();
    if (!r.ok() || prefix > base.size() || suffix > base.size() - prefix) return false;
    std::string middle;
    if (!readBlock(r, middle) || base.size() > kLinkMaxFrame ||
        middle.size() > kLinkMaxFrame - prefix - suffix) {
        return false;
    }
    if (!prefix && !suffix) {
        row = std::move(middle);
        return true;
    }
    row.reserve(prefix + middle.size() + suffix);
    row.assign(base, 0, prefix);
    row += middle;
    row.append(base, base.size() - suffix, suffix);
    return true;
}

} // namespace flix::cluster
