#pragma once

#include <charconv>
#include <string_view>

namespace pulsebench::http_wire {
inline char lower_ascii(char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

inline bool equals_ci(std::string_view text, std::string_view lowercase) noexcept {
    if (text.size() != lowercase.size()) return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (lower_ascii(text[i]) != lowercase[i]) return false;
    }
    return true;
}

inline std::string_view trim(std::string_view value) noexcept {
    const auto start = value.find_first_not_of(" \t");
    if (start == std::string_view::npos) return {};
    return value.substr(start, value.find_last_not_of(" \t") - start + 1);
}

inline bool contains_token(std::string_view list, std::string_view token) noexcept {
    for (;;) {
        const auto comma = list.find(',');
        if (equals_ci(trim(list.substr(0, comma)), token)) return true;
        if (comma == std::string_view::npos) return false;
        list.remove_prefix(comma + 1);
    }
}

inline bool field_text(std::string_view text) noexcept {
    for (const unsigned char c : text) {
        if ((c < 32 && c != '\t') || c == 127) return false;
    }
    return true;
}

inline bool token(std::string_view text) noexcept {
    if (text.empty()) return false;
    for (const char c : text) {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) continue;
        if (std::string_view("!#$%&'*+-.^_\x60|~").find(c) == std::string_view::npos) return false;
    }
    return true;
}

inline bool split_field(std::string_view line, std::string_view& name, std::string_view& value) noexcept {
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) return false;
    name = line.substr(0, colon);
    value = trim(line.substr(colon + 1));
    return token(name) && field_text(value);
}

template<class Number>
bool parse_number(std::string_view text, Number& out) noexcept {
    if (text.empty()) return false;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, out);
    return result.ec == std::errc{} && result.ptr == end;
}
} // namespace pulsebench::http_wire
