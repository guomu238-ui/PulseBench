#pragma once

#include <charconv>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulsebench::report_json {
enum class Kind { Null, Boolean, Number, String, Array, Object };
struct Value {
    Kind kind = Kind::Null;
    std::string text;
    std::vector<Value> items;
    std::vector<std::pair<std::string, Value>> fields;

    static Value object() { Value v; v.kind = Kind::Object; return v; }
    static Value array() { Value v; v.kind = Kind::Array; return v; }
    static Value string(std::string_view s) { Value v; v.kind = Kind::String; v.text = s; return v; }
    static Value boolean(bool b) { Value v; v.kind = Kind::Boolean; v.text = b ? "true" : "false"; return v; }
    static Value number(std::uint64_t n) {
        Value v; v.kind = Kind::Number;
        char buffer[32];
        const auto r = std::to_chars(buffer, buffer + sizeof(buffer), n);
        v.text.assign(buffer, r.ptr);
        return v;
    }
    static Value number(double n) {
        Value v; v.kind = Kind::Number;
        if (!std::isfinite(n)) n = 0.0;
        char buffer[384];
        const auto r = std::to_chars(buffer, buffer + sizeof(buffer), n, std::chars_format::general, 15);
        if (r.ec != std::errc{}) throw std::runtime_error("Cannot format JSON number");
        v.text.assign(buffer, r.ptr);
        return v;
    }
    void add(std::string name, Value v) { fields.emplace_back(std::move(name), std::move(v)); }
    const Value* find(std::string_view name) const {
        for (const auto& field : fields) if (field.first == name) return &field.second;
        return nullptr;
    }
};

inline void append_utf8(std::string& out, std::uint32_t code) {
    if (code < 0x80) out.push_back(static_cast<char>(code));
    else if (code < 0x800) {
        out.push_back(static_cast<char>(0xc0 | (code >> 6)));
        out.push_back(static_cast<char>(0x80 | (code & 63)));
    } else if (code < 0x10000) {
        out.push_back(static_cast<char>(0xe0 | (code >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 63)));
        out.push_back(static_cast<char>(0x80 | (code & 63)));
    } else {
        out.push_back(static_cast<char>(0xf0 | (code >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code >> 12) & 63)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 63)));
        out.push_back(static_cast<char>(0x80 | (code & 63)));
    }
}

// Returns zero for malformed or truncated UTF-8.
inline std::size_t utf8_length(std::string_view s) {
    const auto first = static_cast<unsigned char>(s.front());
    if (first < 0x80) return 1;
    unsigned length = 0;
    std::uint32_t code = 0;
    if (first >= 0xc2 && first <= 0xdf) { length = 2; code = first & 31; }
    else if (first >= 0xe0 && first <= 0xef) { length = 3; code = first & 15; }
    else if (first >= 0xf0 && first <= 0xf4) { length = 4; code = first & 7; }
    else return 0;
    if (s.size() < length) return 0;
    for (unsigned i = 1; i < length; ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        if ((c & 0xc0) != 0x80) return 0;
        code = (code << 6) | (c & 63);
    }
    if ((length == 3 && code < 0x800) || (length == 4 && code < 0x10000) ||
        code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff)) return 0;
    return length;
}

inline void quote(std::string& out, std::string_view s, bool html) {
    constexpr char hex[] = "0123456789abcdef";
    out += '"';
    while (!s.empty()) {
        const auto c = static_cast<unsigned char>(s.front());
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 32 || (html && (c == '<' || c == '>' || c == '&'))) {
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 15];
        } else if (html && (s.starts_with("\xe2\x80\xa8") || s.starts_with("\xe2\x80\xa9"))) {
            out += s[2] == '\xa8' ? "\\u2028" : "\\u2029";
            s.remove_prefix(3);
            continue;
        } else if (c >= 128) {
            const auto length = utf8_length(s);
            if (length) {
                out.append(s.substr(0, length));
                s.remove_prefix(length);
                continue;
            }
            out += "\\ufffd";
        } else out += static_cast<char>(c);
        s.remove_prefix(1);
    }
    out += '"';
}

inline void append(std::string& out, const Value& value, bool html) {
    switch (value.kind) {
    case Kind::Null: out += "null"; break;
    case Kind::String: quote(out, value.text, html); break;
    case Kind::Boolean:
    case Kind::Number: out += value.text; break;
    case Kind::Array:
        out += '[';
        for (std::size_t i = 0; i < value.items.size(); ++i) {
            if (i) out += ',';
            append(out, value.items[i], html);
        }
        out += ']';
        break;
    case Kind::Object:
        out += '{';
        for (std::size_t i = 0; i < value.fields.size(); ++i) {
            if (i) out += ',';
            quote(out, value.fields[i].first, html);
            out += ':';
            append(out, value.fields[i].second, html);
        }
        out += '}';
        break;
    }
}
inline std::string stringify(const Value& value, bool html = false) {
    std::string out;
    append(out, value, html);
    return out;
}

class Parser {
public:
    explicit Parser(std::string_view input) : input_(input) {}
    Value parse() {
        auto result = value(0);
        whitespace();
        if (!input_.empty()) bad();
        return result;
    }
private:
    [[noreturn]] static void bad() { throw std::invalid_argument("Invalid history JSON"); }
    void whitespace() {
        while (!input_.empty() && std::string_view(" \t\r\n").find(input_.front()) != std::string_view::npos) input_.remove_prefix(1);
    }
    bool take(char c) {
        if (input_.empty() || input_.front() != c) return false;
        input_.remove_prefix(1);
        return true;
    }
    void expect(char c) { if (!take(c)) bad(); }
    std::uint32_t hex4() {
        if (input_.size() < 4) bad();
        std::uint32_t result = 0;
        const auto r = std::from_chars(input_.data(), input_.data() + 4, result, 16);
        if (r.ec != std::errc{} || r.ptr != input_.data() + 4) bad();
        input_.remove_prefix(4);
        return result;
    }
    std::string string() {
        expect('"');
        std::string out;
        while (!input_.empty()) {
            if (take('"')) return out;
            if (take('\\')) {
                if (input_.empty()) bad();
                const char c = input_.front();
                input_.remove_prefix(1);
                switch (c) {
                case '"': case '\\': case '/': out += c; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    auto code = hex4();
                    if (code >= 0xd800 && code <= 0xdbff) {
                        expect('\\'); expect('u');
                        const auto low = hex4();
                        if (low < 0xdc00 || low > 0xdfff) bad();
                        code = 0x10000 + ((code - 0xd800) << 10) + low - 0xdc00;
                    } else if (code >= 0xdc00 && code <= 0xdfff) bad();
                    append_utf8(out, code);
                    break;
                }
                default: bad();
                }
            } else {
                if (static_cast<unsigned char>(input_.front()) < 32) bad();
                const auto length = utf8_length(input_);
                if (!length) bad();
                out.append(input_.substr(0, length));
                input_.remove_prefix(length);
            }
        }
        bad();
    }
    void digits() {
        const auto original = input_.size();
        while (!input_.empty() && input_.front() >= '0' && input_.front() <= '9') input_.remove_prefix(1);
        if (input_.size() == original) bad();
    }
    Value value(unsigned depth) {
        if (depth > 64) bad();
        whitespace();
        if (input_.empty()) bad();
        if (input_.front() == '"') return Value::string(string());
        if (take('{')) {
            auto out = Value::object();
            whitespace();
            if (take('}')) return out;
            do {
                whitespace();
                auto key = string();
                if (out.find(key)) bad();
                whitespace(); expect(':');
                out.add(std::move(key), value(depth + 1));
                whitespace();
                if (take('}')) return out;
                expect(',');
            } while (true);
        }
        if (take('[')) {
            auto out = Value::array();
            whitespace();
            if (take(']')) return out;
            do {
                out.items.push_back(value(depth + 1));
                whitespace();
                if (take(']')) return out;
                expect(',');
            } while (true);
        }
        for (const auto literal : {"true", "false", "null"}) {
            if (input_.starts_with(literal)) {
                input_.remove_prefix(std::string_view(literal).size());
                return std::string_view(literal) == "null" ? Value{} : Value::boolean(std::string_view(literal) == "true");
            }
        }
        const auto original = input_;
        take('-');
        if (!take('0')) digits();
        if (take('.')) digits();
        if (take('e') || take('E')) {
            if (!take('+')) take('-');
            digits();
        }
        Value out;
        out.kind = Kind::Number;
        out.text = original.substr(0, original.size() - input_.size());
        return out;
    }
    std::string_view input_;
};
} // namespace pulsebench::report_json
