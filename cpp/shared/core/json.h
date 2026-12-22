#pragma once
// A dependency-free JSON value, parser and writer.
//
// Object keys keep INSERTION ORDER rather than being sorted or hashed. The
// account database is a JSON file that humans read and that backups diff, so a
// load/save round trip must not reshuffle it.

// Costs assume average hash lookups and amortized growth. Space includes new buffers and results.
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace flix {

class Json {
  public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    // Time O(1), space O(1).
    Json() = default;
    // Time O(1), space O(1).
    Json(std::nullptr_t) {}
    // Time O(1), space O(1).
    Json(bool v) : type_(Type::Bool), bool_(v) {}
    // Time O(1), space O(1).
    Json(double v) : type_(Type::Number), number_(v) {}
    // Time O(1), space O(1).
    Json(int v) : type_(Type::Number), number_(v) {}
    // Time O(1), space O(1).
    Json(long long v) : type_(Type::Number), number_(static_cast<double>(v)) {}
    // Time O(1), space O(1).
    Json(std::uint64_t v) : type_(Type::Number), number_(static_cast<double>(v)) {}
    // Time O(bytes), space O(bytes).
    Json(const char* v) : type_(Type::String), string_(v) {}
    // Time O(1), space O(1) (after argument construction).
    Json(std::string v) : type_(Type::String), string_(std::move(v)) {}

    // Time O(1), space O(1).
    static Json array() {
        Json j;
        j.type_ = Type::Array;
        return j;
    }
    // Time O(1), space O(1).
    static Json object() {
        Json j;
        j.type_ = Type::Object;
        return j;
    }

    // Time O(1), space O(1).
    Type type() const { return type_; }
    // Time O(1), space O(1).
    bool isNull() const { return type_ == Type::Null; }
    // Time O(1), space O(1).
    bool isBool() const { return type_ == Type::Bool; }
    // Time O(1), space O(1).
    bool isNumber() const { return type_ == Type::Number; }
    // Time O(1), space O(1).
    bool isString() const { return type_ == Type::String; }
    // Time O(1), space O(1).
    bool isArray() const { return type_ == Type::Array; }
    // Time O(1), space O(1).
    bool isObject() const { return type_ == Type::Object; }

    // -- scalar access; each returns `fallback` on a type mismatch, so reading
    // a hand-edited or older database never throws, it degrades to defaults.
    // Time O(1), space O(1).
    bool asBool(bool fallback = false) const { return type_ == Type::Bool ? bool_ : fallback; }
    // Time O(1), space O(1).
    double asDouble(double fallback = 0) const { return type_ == Type::Number ? number_ : fallback; }
    // Time O(1), space O(1).
    int asInt(int fallback = 0) const {
        return type_ == Type::Number ? static_cast<int>(number_) : fallback;
    }
    // Time O(1), space O(1).
    std::int64_t asInt64(std::int64_t fallback = 0) const {
        return type_ == Type::Number ? static_cast<std::int64_t>(number_) : fallback;
    }
    // Time O(bytes), space O(bytes).
    std::string asString(const std::string& fallback = {}) const {
        return type_ == Type::String ? string_ : fallback;
    }
    // Time O(1), space O(1).
    const std::string& stringRef() const { return string_; }

    // -- arrays
    // Time O(1), space O(1).
    std::size_t size() const {
        if (type_ == Type::Array) return array_.size();
        if (type_ == Type::Object) return order_.size();
        return 0;
    }
    // Time O(1), space O(1).
    Json& operator[](std::size_t i) { return array_[i]; }
    // Time O(1), space O(1).
    const Json& operator[](std::size_t i) const { return array_[i]; }
    // Time O(1), space O(1) (amortized).
    void push(Json v) {
        if (type_ != Type::Array) {
            type_ = Type::Array;
            array_.clear();
        }
        array_.push_back(std::move(v));
    }
    // Time O(1), space O(1).
    const std::vector<Json>& items() const { return array_; }
    // Time O(1), space O(1).
    std::vector<Json>& items() { return array_; }

    // -- objects
    // Time O(keyBytes * log fields), space O(1) (ordered object keys).
    bool contains(const std::string& key) const { return fields_.count(key) != 0; }

    /// Read-only lookup. Returns a shared null value when absent, so chained
    /// reads like `db["users"]["bob"]["admin"].asBool()` are safe on a partial
    /// document instead of needing a guard at every level.
    /// Time O(keyBytes * log fields), space O(1) (ordered object keys).
    const Json& operator[](const std::string& key) const {
        auto it = fields_.find(key);
        return it == fields_.end() ? nullValue() : it->second;
    }

    /// Inserting lookup. Creates the key (as null) when absent.
    /// Time O(keyBytes * log fields), space O(keyBytes) (ordered object keys).
    Json& operator[](const std::string& key) {
        if (type_ != Type::Object) {
            type_ = Type::Object;
            fields_.clear();
            order_.clear();
        }
        auto it = fields_.find(key);
        if (it == fields_.end()) {
            order_.push_back(key);
            it = fields_.emplace(key, Json{}).first;
        }
        return it->second;
    }

    // Time O(keyBytes * log fields), space O(1) (ordered object keys).
    void set(const std::string& key, Json value) { (*this)[key] = std::move(value); }
    // Time O(fields * keyBytes), space O(1) (including key order).
    void erase(const std::string& key);

    /// Object keys in insertion order.
    /// Time O(1), space O(1).
    const std::vector<std::string>& keys() const { return order_; }
    /// Object members in KEY order, for a scan that reads every value and does
    /// not care which comes first: going through keys() costs a lookup each.
    /// Time O(1), space O(1).
    const std::map<std::string, Json>& members() const { return fields_; }

    // -- serialisation
    /// `indent` of 0 writes compact JSON with no whitespace.
    /// Time O(bytes + nodes * log fields), space O(depth + bytes) (including formatted output).
    std::string dump(int indent = 0) const;

    /// Parses `text`. On failure returns false and fills `error`; `out` is
    /// left untouched, so a caller can keep whatever it already had.
    /// Time O(bytes * log fields), space O(bytes + depth) (fields per object).
    static bool parse(const std::string& text, Json& out, std::string& error);

    /// Convenience for callers with nothing to do about a parse failure.
    /// Time O(bytes * log fields), space O(bytes + depth) (fields per object).
    static Json parseOrNull(const std::string& text);

    // Time O(bytes * log fields), space O(bytes + depth) (fields per object).
    static bool parseFile(const std::string& path, Json& out, std::string& error);
    // Time O(bytes + nodes * log fields), space O(depth + bytes).
    bool writeFile(const std::string& path, int indent = 0) const;

    /// dump(), appended to `out`: what a writer assembling a larger document
    /// uses, so the pieces are not each built as a string of their own first.
    /// Time O(bytes + nodes * log fields), space O(depth + bytes) (including formatted output).
    void dumpTo(std::string& out, int indent, int depth) const;

  private:
    // Time O(1), space O(1).
    static const Json& nullValue();

    Type type_ = Type::Null;
    bool bool_ = false;
    double number_ = 0;
    std::string string_;
    std::vector<Json> array_;
    std::map<std::string, Json> fields_;
    std::vector<std::string> order_;
};

/// Escapes `in` as a JSON string body, including the surrounding quotes.
/// Time O(bytes), space O(bytes).
std::string jsonEscape(const std::string& in);
/// jsonEscape, appended to `out` instead of returned.
/// Time O(bytes), space O(bytes).
void jsonEscapeTo(std::string& out, const std::string& in);

} // namespace flix
