#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

/// Integration with the Globed mod (dankmeme.globed2).
///
/// Globed stores its "Preferred Protocol" option as the integer setting
/// `setting.core.dev.net-prefer-proto` inside its save slots. This header only knows how
/// to read and rewrite that single value inside the JSON text, so it can be
/// unit tested without Geode and without Globed being installed.
namespace globed {

inline constexpr std::string_view kProtocolKey = "\"setting.core.dev.net-prefer-proto\"";

enum class Protocol : int {
    Auto = 0,
    Tcp = 1,
    Udp = 2,
    Quic = 3,
    WebSocket = 4,
};

inline std::optional<int> protocolFromString(std::string_view name) {
    if (name == "Auto") return static_cast<int>(Protocol::Auto);
    if (name == "TCP") return static_cast<int>(Protocol::Tcp);
    if (name == "UDP") return static_cast<int>(Protocol::Udp);
    if (name == "QUIC") return static_cast<int>(Protocol::Quic);
    if (name == "WebSocket") return static_cast<int>(Protocol::WebSocket);
    return std::nullopt;
}

inline std::string_view protocolName(int value) {
    switch (value) {
        case static_cast<int>(Protocol::Auto): return "Auto";
        case static_cast<int>(Protocol::Tcp): return "TCP";
        case static_cast<int>(Protocol::Udp): return "UDP";
        case static_cast<int>(Protocol::Quic): return "QUIC";
        case static_cast<int>(Protocol::WebSocket): return "WebSocket";
        default: return "unknown";
    }
}

namespace detail {

inline bool isSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/// Position right after the closing quote of the key, or npos.
inline std::size_t findKey(std::string_view json) {
    return json.find(kProtocolKey);
}

inline std::size_t skipSpaces(std::string_view json, std::size_t pos) {
    while (pos < json.size() && isSpace(json[pos])) ++pos;
    return pos;
}

/// Finds the value that follows the key, returns {begin, end} of the token.
inline std::optional<std::pair<std::size_t, std::size_t>> findValueRange(
    std::string_view json, std::size_t keyPos) {
    auto pos = skipSpaces(json, keyPos + kProtocolKey.size());
    if (pos >= json.size() || json[pos] != ':') return std::nullopt;
    pos = skipSpaces(json, pos + 1);
    const auto begin = pos;

    auto digits = pos;
    if (digits < json.size() && (json[digits] == '-' || json[digits] == '+')) ++digits;
    auto digitsStart = digits;
    while (digits < json.size() && json[digits] >= '0' && json[digits] <= '9') ++digits;
    if (digits > digitsStart) return std::make_pair(begin, digits);

    // Allow replacing `null` or a quoted number with our integer.
    if (json.substr(begin, 4) == "null") return std::make_pair(begin, begin + 4);
    if (begin < json.size() && json[begin] == '"') {
        auto close = json.find('"', begin + 1);
        if (close != std::string_view::npos) return std::make_pair(begin, close + 1);
    }
    return std::nullopt;
}

inline std::optional<int> parseInt(std::string_view json, std::size_t begin, std::size_t end) {
    auto token = json.substr(begin, end - begin);
    if (token.size() > 1 && token.front() == '"' && token.back() == '"') {
        token = token.substr(1, token.size() - 2);
    }
    if (token.empty() || token.size() > 11) return std::nullopt;
    bool negative = false;
    std::size_t i = 0;
    if (token[0] == '-') {
        negative = true;
        i = 1;
    }
    if (i >= token.size()) return std::nullopt;
    long long value = 0;
    for (; i < token.size(); ++i) {
        if (token[i] < '0' || token[i] > '9') return std::nullopt;
        value = value * 10 + (token[i] - '0');
        if (value > 2147483647LL) return std::nullopt;
    }
    return static_cast<int>(negative ? -value : value);
}

} // namespace detail

/// Returns the stored preferred protocol, if the key is present and numeric.
inline std::optional<int> readProtocol(std::string_view json) {
    auto keyPos = detail::findKey(json);
    if (keyPos == std::string_view::npos) return std::nullopt;
    auto range = detail::findValueRange(json, keyPos);
    if (!range) return std::nullopt;
    return detail::parseInt(json, range->first, range->second);
}

/// Rewrites the preferred protocol inside the JSON text.
/// Returns std::nullopt when the document cannot be patched safely.
inline std::optional<std::string> writeProtocol(std::string_view json, int value) {
    auto number = std::to_string(value);

    if (auto keyPos = detail::findKey(json); keyPos != std::string_view::npos) {
        auto range = detail::findValueRange(json, keyPos);
        if (!range) return std::nullopt;
        std::string out(json);
        out.replace(range->first, range->second - range->first, number);
        return out;
    }

    auto brace = json.find('{');
    if (brace == std::string_view::npos) return std::nullopt;

    std::string out;
    out.reserve(json.size() + kProtocolKey.size() + number.size() + 4);
    out.append(json.substr(0, brace + 1));
    out += kProtocolKey;
    out.push_back(':');
    out += number;

    auto next = detail::skipSpaces(json, brace + 1);
    if (next < json.size() && json[next] != '}') {
        out.push_back(',');
    }
    out.append(json.substr(brace + 1));
    return out;
}

} // namespace globed
