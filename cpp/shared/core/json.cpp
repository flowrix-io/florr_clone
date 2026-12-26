// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include "json.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>

#include "shared/core/file.h"
#include "shared/core/text.h"

namespace flix {

// Access the shared JSON null value.
// Time O(1), space O(1).
const Json& Json::nullValue() {
    static const Json kNull;
    return kNull;
}

// Remove a member from the object.
// Time O(fields * keyBytes), space O(1) (including key order).
void Json::erase(const std::string& key) {
    if (fields_.erase(key) == 0) return;
    for (auto it = order_.begin(); it != order_.end(); ++it) {
        if (*it == key) {
            order_.erase(it);
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------

// Escape a string for JSON.
// Time O(bytes), space O(bytes).
std::string jsonEscape(const std::string& in) {
    std::string out;
    jsonEscapeTo(out, in);
    return out;
}

// Append an escaped JSON string.
// Time O(bytes), space O(bytes).
void jsonEscapeTo(std::string& out, const std::string& in) {
    // Nearly every key and string in the database needs no escape at all,
    // and appending it in one piece is most of what writing a row costs.
    bool plain = true;
    for (const unsigned char c : in) {
        if (c < 0x20 || c == '"' || c == '\\') {
            plain = false;
            break;
        }
    }
    if (plain) {
        out += '"';
        out += in;
        out += '"';
        return;
    }
    out += '"';
    for (const unsigned char c : in) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    // UTF-8 bytes pass through unescaped, which is valid JSON
                    // and keeps player names readable in the database file.
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
}

namespace {

/// Shortest representation that round-trips exactly, and never in exponent
/// form for values a game actually stores. Integers print without a ".0" tail
/// so an XP total reads as `12500`, matching what the JS writer produced.
/// Appended to `out` rather than returned: a dump writes one of these per
/// number, and a string per number was most of what a large row cost.
/// Append the formatted number to the output.
/// Time O(1), space O(1) (fixed precision).
void formatNumberTo(std::string& out, double v) {
    if (std::isnan(v) || std::isinf(v)) {
        out += '0';
        return;
    }
    // Range first: casting a double outside int64 is undefined, and an XP
    // total passes 9.2e18 just after level 500.
    if (std::abs(v) < 9.2e18 && v == static_cast<double>(static_cast<std::int64_t>(v))) {
        char digits[24];
        const auto end = std::to_chars(digits, digits + sizeof digits, static_cast<std::int64_t>(v));
        out.append(digits, end.ptr);
        return;
    }
    // The text "%.*g" writes at the shortest precision, never below 6, that
    // reads back identically -- found by counting the digits of the shortest
    // round-trip form rather than by trying precisions one at a time. The
    // search ran snprintf and strtod up to twelve times per number, and in
    // wasm both go through 128-bit soft-float long doubles: a save that had
    // to re-dump the custom skins table spent ~185 ms of its tick in here.
    // Byte-identical to the search's output (checked over 4M doubles).
    char buf[40];
    const auto shortest = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::scientific);
    int digits = 0;
    for (const char* c = buf; c != shortest.ptr && *c != 'e'; ++c) {
        if (*c >= '0' && *c <= '9') ++digits;
    }
    const auto end =
        std::to_chars(buf, buf + sizeof buf, v, std::chars_format::general, std::max(6, digits));
    out.append(buf, end.ptr);
}

// Indent the next line of JSON.
// Time O(indent * depth), space O(indent * depth).
void writeIndent(std::string& out, int indent, int depth) {
    if (indent <= 0) return;
    out += '\n';
    out.append(static_cast<std::size_t>(indent * depth), ' ');
}

} // namespace

// Append the formatted JSON to the output.
// Time O(bytes + nodes * log fields), space O(depth + bytes) (including formatted output).
void Json::dumpTo(std::string& out, int indent, int depth) const {
    switch (type_) {
        case Type::Null:
            out += "null";
            return;
        case Type::Bool:
            out += bool_ ? "true" : "false";
            return;
        case Type::Number:
            formatNumberTo(out, number_);
            return;
        case Type::String:
            jsonEscapeTo(out, string_);
            return;

        case Type::Array: {
            if (array_.empty()) {
                out += "[]";
                return;
            }
            out += '[';
            for (std::size_t i = 0; i < array_.size(); ++i) {
                if (i) out += ',';
                writeIndent(out, indent, depth + 1);
                array_[i].dumpTo(out, indent, depth + 1);
            }
            writeIndent(out, indent, depth);
            out += ']';
            return;
        }

        case Type::Object: {
            if (order_.empty()) {
                out += "{}";
                return;
            }
            out += '{';
            bool first = true;
            for (const std::string& key : order_) {
                auto it = fields_.find(key);
                if (it == fields_.end()) continue;
                if (!first) out += ',';
                first = false;
                writeIndent(out, indent, depth + 1);
                jsonEscapeTo(out, key);
                out += ':';
                if (indent > 0) out += ' ';
                it->second.dumpTo(out, indent, depth + 1);
            }
            writeIndent(out, indent, depth);
            out += '}';
            return;
        }
    }
}

// Format the JSON value as text.
// Time O(bytes + nodes * log fields), space O(depth + bytes) (including formatted output).
std::string Json::dump(int indent) const {
    std::string out;
    dumpTo(out, indent, 0);
    return out;
}

// ---------------------------------------------------------------------------
// Parsing
// ---------------------------------------------------------------------------

namespace {

class Parser {
  public:
    // Initialize the parser.
    // Time O(1), space O(1).
    Parser(const std::string& text) : s_(text) {}

    // Read a JSON document.
    // Time O(bytes * log fields), space O(bytes + depth) (fields per object).
    bool parse(Json& out, std::string& error) {
        skipWhitespace();
        if (!parseValue(out)) {
            error = error_;
            return false;
        }
        skipWhitespace();
        if (pos_ != s_.size()) {
            error = fail("trailing data after top-level value");
            return false;
        }
        return true;
    }

  private:
    const std::string& s_;
    std::size_t pos_ = 0;
    std::string error_;
    // Bounds recursion so a hostile or corrupt file cannot blow the C stack.
    int depth_ = 0;
    static constexpr int kMaxDepth = 200;

    // Record the location and cause of a parse error.
    // Time O(bytes), space O(bytes).
    std::string fail(const std::string& what) {
        error_ = what + " at offset " + std::to_string(pos_);
        return error_;
    }

    // Skip whitespace before the next token.
    // Time O(bytes), space O(1).
    void skipWhitespace() {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
                ++pos_;
            else
                break;
        }
    }

    // Match a JSON literal.
    // Time O(bytes), space O(1).
    bool literal(const char* text) {
        const std::size_t n = std::strlen(text);
        if (s_.compare(pos_, n, text) != 0) return false;
        pos_ += n;
        return true;
    }

    // Parse the value.
    // Time O(bytes * log fields), space O(bytes + depth) (fields per object).
    bool parseValue(Json& out) {
        if (depth_ >= kMaxDepth) {
            fail("nesting too deep");
            return false;
        }
        if (pos_ >= s_.size()) {
            fail("unexpected end of input");
            return false;
        }

        switch (s_[pos_]) {
            case 'n':
                if (literal("null")) {
                    out = Json();
                    return true;
                }
                break;
            case 't':
                if (literal("true")) {
                    out = Json(true);
                    return true;
                }
                break;
            case 'f':
                if (literal("false")) {
                    out = Json(false);
                    return true;
                }
                break;
            case '"': {
                std::string str;
                if (!parseString(str)) return false;
                out = Json(std::move(str));
                return true;
            }
            case '[':
                return parseArray(out);
            case '{':
                return parseObject(out);
            default:
                return parseNumber(out);
        }
        fail("invalid literal");
        return false;
    }

    // Parse the number.
    // Time O(bytes), space O(bytes).
    bool parseNumber(Json& out) {
        const char* begin = s_.c_str() + pos_;
        // Inventory stacks and timestamps are mostly short decimal integers.
        // Up to 15 digits are exact in a double. Leave all other syntax,
        // including fractions and exponents, to the existing converter.
        const bool negative = *begin == '-';
        const char* digits = begin + negative;
        const char* p = digits;
        std::uint64_t integer = 0;
        while (*p >= '0' && *p <= '9' && p - digits < 15) {
            integer = integer * 10 + static_cast<unsigned>(*p++ - '0');
        }
        if (p != digits && (*p == ',' || *p == '}' || *p == ']' || *p == '\0')) {
            const double value = static_cast<double>(integer);
            out = Json(negative ? -value : value);
            pos_ += static_cast<std::size_t>(p - begin);
            return true;
        }
        char* end = nullptr;
        const double v = std::strtod(begin, &end);
        if (end == begin) {
            fail("expected a value");
            return false;
        }
        pos_ += static_cast<std::size_t>(end - begin);
        out = Json(v);
        return true;
    }

    // Parse the string.
    // Time O(bytes), space O(bytes).
    bool parseString(std::string& out) {
        if (s_[pos_] != '"') {
            fail("expected '\"'");
            return false;
        }
        ++pos_;
        out.clear();
        while (true) {
            const auto first = pos_;
            while (pos_ < s_.size() && s_[pos_] != '"' && s_[pos_] != '\\') ++pos_;
            if (pos_ >= s_.size()) {
                fail("unterminated string");
                return false;
            }
            out.append(s_, first, pos_ - first);
            if (s_[pos_++] == '"') return true;
            if (pos_ >= s_.size()) {
                fail("unterminated escape");
                return false;
            }
            const char esc = s_[pos_++];
            switch (esc) {
                case '"':
                    out += '"';
                    break;
                case '\\':
                    out += '\\';
                    break;
                case '/':
                    out += '/';
                    break;
                case 'b':
                    out += '\b';
                    break;
                case 'f':
                    out += '\f';
                    break;
                case 'n':
                    out += '\n';
                    break;
                case 'r':
                    out += '\r';
                    break;
                case 't':
                    out += '\t';
                    break;
                case 'u': {
                    unsigned int cp = 0;
                    if (!parseHex4(cp)) return false;
                    // A high surrogate must be joined with the low one that
                    // follows, or the re-encoded UTF-8 is mojibake. A half
                    // with no partner is encoded as it stands (appendUtf8).
                    if (cp >= 0xD800 && cp <= 0xDBFF && s_.compare(pos_, 2, "\\u") == 0) {
                        const std::size_t save = pos_;
                        pos_ += 2;
                        unsigned int low = 0;
                        if (parseHex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        } else {
                            pos_ = save;
                        }
                    }
                    appendUtf8(out, cp);
                    break;
                }
                default:
                    fail("invalid escape");
                    return false;
            }
        }
    }

    // Decode four hexadecimal digits.
    // Time O(1), space O(1).
    bool parseHex4(unsigned int& out) {
        if (pos_ + 4 > s_.size()) {
            fail("truncated \\u escape");
            return false;
        }
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const int digit = hexDigit(s_[pos_++]);
            out <<= 4;
            if (digit < 0) {
                fail("invalid hex in \\u escape");
                return false;
            }
            out |= static_cast<unsigned>(digit);
        }
        return true;
    }

    // Parse the array.
    // Time O(bytes * log fields), space O(bytes + depth) (fields per object).
    bool parseArray(Json& out) {
        ++pos_; // '['
        ++depth_;
        out = Json::array();
        skipWhitespace();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            --depth_;
            return true;
        }
        while (true) {
            skipWhitespace();
            Json element;
            if (!parseValue(element)) return false;
            out.push(std::move(element));
            skipWhitespace();
            if (pos_ >= s_.size()) {
                fail("unterminated array");
                return false;
            }
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == ']') {
                ++pos_;
                --depth_;
                return true;
            }
            fail("expected ',' or ']'");
            return false;
        }
    }

    // Parse the object.
    // Time O(bytes * log fields), space O(bytes + depth) (fields per object).
    bool parseObject(Json& out) {
        ++pos_; // '{'
        ++depth_;
        out = Json::object();
        skipWhitespace();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            --depth_;
            return true;
        }
        while (true) {
            skipWhitespace();
            std::string key;
            if (!parseString(key)) return false;
            skipWhitespace();
            if (pos_ >= s_.size() || s_[pos_] != ':') {
                fail("expected ':'");
                return false;
            }
            ++pos_;
            skipWhitespace();
            Json value;
            if (!parseValue(value)) return false;
            out[key] = std::move(value);
            skipWhitespace();
            if (pos_ >= s_.size()) {
                fail("unterminated object");
                return false;
            }
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == '}') {
                ++pos_;
                --depth_;
                return true;
            }
            fail("expected ',' or '}'");
            return false;
        }
    }
};

} // namespace

// Parse a JSON document.
// Time O(bytes * log fields), space O(bytes + depth) (fields per object).
bool Json::parse(const std::string& text, Json& out, std::string& error) {
    Parser parser(text);
    Json parsed;
    if (!parser.parse(parsed, error)) return false;
    out = std::move(parsed);
    return true;
}

// Parse the JSON or return null on failure.
// Time O(bytes * log fields), space O(bytes + depth) (fields per object).
Json Json::parseOrNull(const std::string& text) {
    Json out;
    std::string error;
    if (!parse(text, out, error)) return Json();
    return out;
}

// Load JSON from a file.
// Time O(bytes * log fields), space O(bytes + depth) (fields per object).
bool Json::parseFile(const std::string& path, Json& out, std::string& error) {
    std::string text;
    if (!readFile(path, text)) {
        error = "cannot open " + path;
        return false;
    }
    return parse(text, out, error);
}

// Write the JSON document to a file.
// Time O(bytes + nodes * log fields), space O(depth + bytes).
bool Json::writeFile(const std::string& path, int indent) const {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    const std::string text = dump(indent);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return out.good();
}

} // namespace flix
