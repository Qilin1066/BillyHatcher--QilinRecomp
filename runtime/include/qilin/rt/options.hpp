// Checked numeric values for runtime options and diagnostic arguments.
#pragma once

#include <cerrno>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace qilin::rt {
// An option set in the environment whose value isn't what it takes: said in the log (`expected`, as
// "a whole number"), and the option left at its default. (runtime/src/file.cpp)
void option_ignored(const char* name, const char* text, const char* expected);

inline std::string_view trim_number(std::string_view text) {
    constexpr std::string_view whitespace = " \t\n\r\f\v";
    const auto first = text.find_first_not_of(whitespace);
    if (first == text.npos) return {};
    return text.substr(first, text.find_last_not_of(whitespace) - first + 1);
}

template <std::integral T>
std::optional<T> parse_integer(std::string_view text, int base = 10) {
    text = trim_number(text);
    if (text.starts_with('+')) {
        text.remove_prefix(1);
        if (text.starts_with('-')) return std::nullopt;
    }
    if (base == 16 && (text.starts_with("0x") || text.starts_with("0X"))) text.remove_prefix(2);
    if (text.empty()) return std::nullopt;
    T value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

inline std::optional<double> parse_finite_real(std::string_view text) {
    const std::string number(trim_number(text));
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(number.c_str(), &end);
    if (errno == ERANGE || end == number.c_str() || end != number.c_str() + number.size() || !std::isfinite(value))
        return std::nullopt;
    return value;
}

// (A value that doesn't read is said, not passed over in silence as if the option weren't set: a
// "BILLY_DUMP_EVERY=10s" or "BILLY_SCALE=2x" used the default and nothing told why.) Empty is unset.
template <std::integral T>
std::optional<T> env_integer(const char* name) {
    const char* text = std::getenv(name);
    if (!text || !*text) return std::nullopt;
    const auto value = parse_integer<T>(text);
    if (!value) option_ignored(name, text, std::is_signed_v<T> ? "a whole number" : "a whole number from 0");
    return value;
}

inline std::optional<uint32_t> parse_hex_offset(std::string_view text) {
    text = trim_number(text);
    if (!text.starts_with('-')) return parse_integer<uint32_t>(text, 16);
    const auto digits = text.substr(1);
    if (digits.starts_with('+') || digits.size() != trim_number(digits).size()) return std::nullopt;
    const auto offset = parse_integer<uint32_t>(digits, 16);
    if (!offset) return std::nullopt;
    return 0u - *offset;
}

inline std::optional<double> env_finite_real(const char* name) {
    const char* text = std::getenv(name);
    if (!text || !*text) return std::nullopt;
    const auto value = parse_finite_real(text);
    if (!value) option_ignored(name, text, "a number");
    return value;
}

}  // namespace qilin::rt
