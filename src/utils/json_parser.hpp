#pragma once

// ─── Minimal recursive-descent JSON parser (header-only, zero deps) ───────────
// Supports: null, bool, number (integer + float), string, array, object.
// Error handling: throws std::runtime_error on malformed input.

#include <string>
#include <vector>
#include <unordered_map>
#include <variant>
#include <stdexcept>
#include <cctype>
#include <sstream>
#include <optional>

struct JsonValue {
    using Array  = std::vector<JsonValue>;
    using Object = std::unordered_map<std::string, JsonValue>;

    enum Type { Null_, Bool_, Number_, String_, Array_, Object_ } type = Null_;

    std::variant<
        std::monostate,   // Null
        bool,             // Bool
        double,           // Number
        std::string,      // String
        Array,            // Array
        Object            // Object
    > data;

    // ── Accessors ────────────────────────────────────────────────────────────
    bool        is_null()   const { return type == Null_;   }
    bool        is_bool()   const { return type == Bool_;   }
    bool        is_number() const { return type == Number_; }
    bool        is_string() const { return type == String_; }
    bool        is_array()  const { return type == Array_;  }
    bool        is_object() const { return type == Object_; }

    bool        as_bool()   const { return std::get<bool>(data); }
    double      as_double() const { return std::get<double>(data); }
    int         as_int()    const { return static_cast<int>(std::get<double>(data)); }
    const std::string& as_string() const { return std::get<std::string>(data); }
    const Array&       as_array()  const { return std::get<Array>(data); }
    const Object&      as_object() const { return std::get<Object>(data); }

    // operator[] for objects — returns ref or throws
    const JsonValue& operator[](const std::string& key) const {
        auto& obj = std::get<Object>(data);
        auto it = obj.find(key);
        if (it == obj.end())
            throw std::runtime_error("JSON key not found: " + key);
        return it->second;
    }
    // operator[] for arrays
    const JsonValue& operator[](size_t idx) const {
        return std::get<Array>(data).at(idx);
    }

    bool has(const std::string& key) const {
        if (!is_object()) return false;
        return std::get<Object>(data).count(key) > 0;
    }

    // Optional access (returns std::nullopt if key missing)
    std::optional<JsonValue> get(const std::string& key) const {
        if (!is_object()) return std::nullopt;
        auto& obj = std::get<Object>(data);
        auto it = obj.find(key);
        if (it == obj.end()) return std::nullopt;
        return it->second;
    }
};

// ─── Parser implementation ───────────────────────────────────────────────────
class JsonParser {
public:
    static JsonValue parse(const std::string& src) {
        JsonParser p(src);
        p.skip_ws();
        auto val = p.parse_value();
        p.skip_ws();
        if (p.pos_ < p.src_.size())
            throw std::runtime_error("Trailing garbage in JSON");
        return val;
    }

private:
    const std::string& src_;
    size_t pos_ = 0;

    explicit JsonParser(const std::string& s) : src_(s) {}

    char peek() const {
        if (pos_ >= src_.size()) return '\0';
        return src_[pos_];
    }
    char consume() {
        if (pos_ >= src_.size())
            throw std::runtime_error("Unexpected end of JSON");
        return src_[pos_++];
    }
    void expect(char c) {
        char got = consume();
        if (got != c) {
            std::ostringstream os;
            os << "Expected '" << c << "' got '" << got << "' at pos " << pos_;
            throw std::runtime_error(os.str());
        }
    }
    void skip_ws() {
        while (pos_ < src_.size() && std::isspace((unsigned char)src_[pos_]))
            ++pos_;
    }

    JsonValue parse_value() {
        skip_ws();
        char c = peek();
        if (c == '"')  return parse_string_val();
        if (c == '{')  return parse_object();
        if (c == '[')  return parse_array();
        if (c == 't' || c == 'f') return parse_bool();
        if (c == 'n')  return parse_null();
        if (c == '-' || std::isdigit((unsigned char)c)) return parse_number();
        throw std::runtime_error(std::string("Unexpected char '") + c + "' in JSON");
    }

    JsonValue parse_null() {
        for (char ch : std::string("null")) expect(ch);
        JsonValue v; v.type = JsonValue::Null_; return v;
    }

    JsonValue parse_bool() {
        JsonValue v; v.type = JsonValue::Bool_;
        if (peek() == 't') {
            for (char ch : std::string("true")) expect(ch);
            v.data = true;
        } else {
            for (char ch : std::string("false")) expect(ch);
            v.data = false;
        }
        return v;
    }

    JsonValue parse_number() {
        size_t start = pos_;
        if (peek() == '-') ++pos_;
        while (pos_ < src_.size() && std::isdigit((unsigned char)src_[pos_])) ++pos_;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            ++pos_;
            while (pos_ < src_.size() && std::isdigit((unsigned char)src_[pos_])) ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            while (pos_ < src_.size() && std::isdigit((unsigned char)src_[pos_])) ++pos_;
        }
        JsonValue v; v.type = JsonValue::Number_;
        v.data = std::stod(src_.substr(start, pos_ - start));
        return v;
    }

    std::string parse_raw_string() {
        expect('"');
        std::string result;
        while (true) {
            char c = consume();
            if (c == '"') break;
            if (c == '\\') {
                char esc = consume();
                switch (esc) {
                    case '"': result += '"'; break;
                    case '\\': result += '\\'; break;
                    case '/':  result += '/'; break;
                    case 'n':  result += '\n'; break;
                    case 'r':  result += '\r'; break;
                    case 't':  result += '\t'; break;
                    default:   result += esc; break;
                }
            } else {
                result += c;
            }
        }
        return result;
    }

    JsonValue parse_string_val() {
        JsonValue v; v.type = JsonValue::String_;
        v.data = parse_raw_string();
        return v;
    }

    JsonValue parse_array() {
        expect('[');
        JsonValue v; v.type = JsonValue::Array_;
        v.data = JsonValue::Array{};
        auto& arr = std::get<JsonValue::Array>(v.data);
        skip_ws();
        if (peek() == ']') { consume(); return v; }
        while (true) {
            arr.push_back(parse_value());
            skip_ws();
            if (peek() == ']') { consume(); break; }
            expect(',');
        }
        return v;
    }

    JsonValue parse_object() {
        expect('{');
        JsonValue v; v.type = JsonValue::Object_;
        v.data = JsonValue::Object{};
        auto& obj = std::get<JsonValue::Object>(v.data);
        skip_ws();
        if (peek() == '}') { consume(); return v; }
        while (true) {
            skip_ws();
            std::string key = parse_raw_string();
            skip_ws();
            expect(':');
            obj[key] = parse_value();
            skip_ws();
            if (peek() == '}') { consume(); break; }
            expect(',');
        }
        return v;
    }
};
