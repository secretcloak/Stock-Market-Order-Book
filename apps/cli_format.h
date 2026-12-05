// cli_format.h
//
// Parsing and formatting helpers for apps/orderbook_cli.cpp. Header-only so
// tests/unit_tests.cpp can test them directly.
//
// Everything here works on integer ticks (cents) and plain ASCII text:
// prices never go through a double, so every value in the engines' price
// domain prints exactly, and every parser rejects (rather than truncates or
// wraps) anything that is not a well-formed number in range.

#pragma once

#include "orderbook/order_book.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace orderbook::cli {

// Integer ticks (cents) to dollars with exactly two decimals: 0 -> "0.00",
// 5 -> "0.05", -1 -> "-0.01", 123456 -> "1234.56". Integer arithmetic only,
// so it is exact for every int64_t, including INT64_MIN (its magnitude is
// computed in uint64_t, where it fits).
inline std::string formatTicks(Price ticks) {
    const bool negative = ticks < 0;
    const uint64_t magnitude = negative ? uint64_t{0} - static_cast<uint64_t>(ticks) : static_cast<uint64_t>(ticks);
    const uint64_t cents = magnitude % 100;
    std::string out = negative ? "-" : "";
    out += std::to_string(magnitude / 100);
    out += '.';
    out += static_cast<char>('0' + static_cast<int>(cents / 10));
    out += static_cast<char>('0' + static_cast<int>(cents % 10));
    return out;
}

inline bool allAsciiDigits(std::string_view s) {
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

// A non-negative decimal integer that fits in uint64_t: one or more ASCII
// digits and nothing else -- no sign, no spaces, no trailing characters.
// "-1", "2xyz", "1.2", "" and anything above 18446744073709551615 are
// rejected.
inline std::optional<uint64_t> parseUnsigned(std::string_view s) {
    if (s.empty() || !allAsciiDigits(s)) return std::nullopt;
    uint64_t value = 0;
    const char* const end = s.data() + s.size();
    const auto [ptr, ec] = std::from_chars(s.data(), end, value);
    if (ec != std::errc() || ptr != end) return std::nullopt; // overflow
    return value;
}

// Order ids: any uint64_t, 0 included (whether it names a resting order is
// the engine's business).
inline std::optional<OrderId> parseId(std::string_view s) { return parseUnsigned(s); }

// Quantities: any uint64_t, 0 included -- callers decide whether 0 is
// meaningful.
inline std::optional<Quantity> parseQuantity(std::string_view s) { return parseUnsigned(s); }

// A count argument such as 'book [depth]': at least 1.
inline std::optional<size_t> parseCount(std::string_view s) {
    const auto value = parseUnsigned(s);
    if (!value || *value == 0) return std::nullopt;
    if constexpr (sizeof(size_t) < sizeof(uint64_t)) {
        if (*value > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) return std::nullopt;
    }
    return static_cast<size_t>(*value);
}

// A dollar amount like "100", "100.", "100.5" or "100.50" into integer cents.
// Rejects anything finer than one cent, signs, exponents, and anything above
// INT64_MAX cents. (Whether the price is inside an engine's domain or ladder
// is checked by the engine.)
inline std::optional<Price> parsePrice(std::string_view s) {
    const size_t dot = s.find('.');
    const std::string_view intPart = s.substr(0, dot);
    const std::string_view fracPart = (dot == std::string_view::npos) ? std::string_view{} : s.substr(dot + 1);
    if (fracPart.size() > 2 || !allAsciiDigits(fracPart)) return std::nullopt; // sub-cent or junk
    const auto whole = parseUnsigned(intPart);
    if (!whole) return std::nullopt;

    uint64_t cents = 0;
    for (char c : fracPart) cents = cents * 10 + static_cast<uint64_t>(c - '0');
    if (fracPart.size() == 1) cents *= 10;

    constexpr uint64_t kMaxTicks = static_cast<uint64_t>(std::numeric_limits<Price>::max());
    if (*whole > (kMaxTicks - cents) / 100) return std::nullopt;
    return static_cast<Price>(*whole * 100 + cents);
}

inline std::string toLower(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// Empty means "not specified" and defaults to GoodTillCancel.
inline std::optional<TimeInForce> parseTif(std::string_view s) {
    if (s.empty()) return TimeInForce::GoodTillCancel;
    const std::string lower = toLower(std::string(s));
    if (lower == "gtc") return TimeInForce::GoodTillCancel;
    if (lower == "fak" || lower == "ioc") return TimeInForce::FillAndKill;
    if (lower == "fok") return TimeInForce::FillOrKill;
    if (lower == "gfd") return TimeInForce::GoodForDay;
    return std::nullopt;
}

inline const char* tifName(TimeInForce tif) {
    switch (tif) {
        case TimeInForce::GoodTillCancel: return "gtc";
        case TimeInForce::FillAndKill:    return "fak";
        case TimeInForce::FillOrKill:     return "fok";
        case TimeInForce::GoodForDay:     return "gfd";
    }
    return "?";
}

// "gtc", or "gtc+post" for a post-only order (the orders view's TIF column).
inline std::string orderTifLabel(const Order& o) {
    return std::string(tifName(o.tif)) + (o.postOnly ? "+post" : "");
}

inline const char* executionStatusName(ExecutionStatus status) {
    switch (status) {
        case ExecutionStatus::None:             return "none";
        case ExecutionStatus::Resting:          return "resting";
        case ExecutionStatus::PartiallyFilled:  return "partially filled";
        case ExecutionStatus::Filled:           return "filled";
        case ExecutionStatus::Canceled:         return "canceled";
        case ExecutionStatus::Killed:           return "killed";
        case ExecutionStatus::RejectedPostOnly: return "rejected (post-only)";
    }
    return "?";
}

// Right-aligns s in a column of the given width; never truncates, so a
// value wider than the column just widens that row.
inline std::string padLeft(std::string_view s, size_t width) {
    std::string out;
    if (s.size() < width) out.assign(width - s.size(), ' ');
    out += s;
    return out;
}

} // namespace orderbook::cli
