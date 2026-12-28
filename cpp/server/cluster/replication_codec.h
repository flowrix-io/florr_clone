#pragma once

#include <string>
#include <string_view>

#include "shared/net/bytebuffer.h"

namespace flix::cluster {

/// Only for database data inside an authenticated link. A plain block has
/// the same layout as blob(). A packed one sets bit 31 of the wire length,
/// followed by the original length and one independent zlib stream.
void writeBlock(ByteWriter& w, std::string_view text, bool compress = true);
bool readBlock(ByteReader& r, std::string& text);

/// Exact text relative to the last row on this lease. Two lengths say how
/// much to keep at either end. Only the replacement middle crosses the link.
void writeRowDelta(ByteWriter& w, const std::string& base, const std::string& row, bool compress);
bool readRowDelta(ByteReader& r, const std::string& base, std::string& row);

} // namespace flix::cluster
