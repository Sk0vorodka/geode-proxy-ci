#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

enum class ProxyKind {
    HTTP,
    HTTPS,
    HTTPS2,
    SOCKS4,
    SOCKS4A,
    SOCKS5,
    SOCKS5H,
};

inline std::optional<ProxyKind> proxyKindFromString(std::string_view type) {
    if (type == "HTTP") return ProxyKind::HTTP;
    if (type == "HTTPS") return ProxyKind::HTTPS;
    if (type == "HTTPS2") return ProxyKind::HTTPS2;
    if (type == "SOCKS4") return ProxyKind::SOCKS4;
    if (type == "SOCKS4A") return ProxyKind::SOCKS4A;
    if (type == "SOCKS5") return ProxyKind::SOCKS5;
    if (type == "SOCKS5H") return ProxyKind::SOCKS5H;
    return std::nullopt;
}

inline std::string_view proxyScheme(ProxyKind kind) {
    switch (kind) {
        case ProxyKind::HTTP: return "http";
        case ProxyKind::HTTPS:
        case ProxyKind::HTTPS2: return "https";
        case ProxyKind::SOCKS4: return "socks4";
        case ProxyKind::SOCKS4A: return "socks4a";
        case ProxyKind::SOCKS5: return "socks5";
        case ProxyKind::SOCKS5H: return "socks5h";
    }
    return "http";
}

/// Parses a URL scheme as understood by libcurl for proxy addresses.
inline std::optional<ProxyKind> proxyKindFromScheme(std::string_view scheme) {
    if (scheme == "http") return ProxyKind::HTTP;
    if (scheme == "https") return ProxyKind::HTTPS;
    if (scheme == "socks4") return ProxyKind::SOCKS4;
    if (scheme == "socks4a") return ProxyKind::SOCKS4A;
    if (scheme == "socks5") return ProxyKind::SOCKS5;
    if (scheme == "socks5h") return ProxyKind::SOCKS5H;
    return std::nullopt;
}

/// A proxy address typed by the user, split into the parts that libcurl and
/// Geode's ProxyOpts expect separately.
///
/// Accepted forms (all optional parts are optional):
///   host
///   host:port
///   [::1]:port
///   scheme://host:port
///   scheme://user:password@host:port
struct ProxyEndpoint {
    std::string host;
    /// 0 when the address itself does not contain a port.
    std::uint16_t port = 0;
    std::string username;
    std::string password;
    /// Lowercase URL scheme when the user typed one, empty otherwise.
    std::string scheme;
};

namespace proxy_detail {

inline std::string_view trimView(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' ||
                              value.front() == '\r' || value.front() == '\n')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                              value.back() == '\r' || value.back() == '\n')) {
        value.remove_suffix(1);
    }
    return value;
}

inline bool isAllDigits(std::string_view value) {
    if (value.empty()) return false;
    for (char c : value) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

inline std::optional<std::uint16_t> parsePort(std::string_view value) {
    if (!isAllDigits(value) || value.size() > 5) return std::nullopt;
    unsigned long parsed = 0;
    for (char c : value) parsed = parsed * 10 + static_cast<unsigned long>(c - '0');
    if (parsed < 1 || parsed > 65535) return std::nullopt;
    return static_cast<std::uint16_t>(parsed);
}

inline std::string toLower(std::string_view value) {
    std::string out(value);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

} // namespace proxy_detail

inline std::optional<ProxyEndpoint> parseProxyEndpoint(std::string_view raw) {
    using namespace proxy_detail;

    auto rest = trimView(raw);
    if (rest.empty()) return std::nullopt;

    ProxyEndpoint endpoint;

    if (auto schemeEnd = rest.find("://"); schemeEnd != std::string_view::npos) {
        endpoint.scheme = toLower(rest.substr(0, schemeEnd));
        if (!proxyKindFromScheme(endpoint.scheme)) return std::nullopt;
        rest = rest.substr(schemeEnd + 3);
    }

    // A trailing path or query is not meaningful for a proxy, drop it.
    if (auto pathStart = rest.find_first_of("/?#"); pathStart != std::string_view::npos) {
        rest = rest.substr(0, pathStart);
    }

    if (auto at = rest.rfind('@'); at != std::string_view::npos) {
        auto userinfo = rest.substr(0, at);
        rest = rest.substr(at + 1);
        if (auto colon = userinfo.find(':'); colon != std::string_view::npos) {
            endpoint.username = std::string(userinfo.substr(0, colon));
            endpoint.password = std::string(userinfo.substr(colon + 1));
        } else {
            endpoint.username = std::string(userinfo);
        }
    }

    if (!rest.empty() && rest.front() == '[') {
        auto close = rest.find(']');
        if (close == std::string_view::npos) return std::nullopt;
        endpoint.host = std::string(rest.substr(1, close - 1));
        auto tail = rest.substr(close + 1);
        if (!tail.empty()) {
            if (tail.front() != ':') return std::nullopt;
            auto port = parsePort(tail.substr(1));
            if (!port) return std::nullopt;
            endpoint.port = *port;
        }
    } else {
        const auto colonCount = static_cast<std::size_t>(
            std::count(rest.begin(), rest.end(), ':'));
        auto colon = rest.rfind(':');
        if (colonCount > 1) {
            // Bare IPv6 literal such as 2001:db8::1, brackets are optional.
            endpoint.host = std::string(rest);
        } else if (colon != std::string_view::npos) {
            auto tail = rest.substr(colon + 1);
            if (tail.empty()) {
                endpoint.host = std::string(rest.substr(0, colon));
            } else {
                auto port = parsePort(tail);
                if (!port) return std::nullopt;
                endpoint.host = std::string(rest.substr(0, colon));
                endpoint.port = *port;
            }
        } else {
            endpoint.host = std::string(rest);
        }
    }

    if (endpoint.host.empty()) return std::nullopt;
    return endpoint;
}

/// Percent-encodes the characters that are not allowed in the userinfo part of
/// a URL, so passwords with '@', ':' or '/' still produce a valid proxy URL.
inline std::string encodeUserinfo(std::string_view value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        const bool unreserved =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '.' || c == '_' || c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

/// Builds the URL that libcurl understands, e.g. `socks5h://user:pass@host:1080`.
inline std::string buildProxyUrl(ProxyEndpoint const& endpoint, std::string_view scheme,
                                 std::uint16_t port) {
    std::string url;
    url += scheme;
    url += "://";
    if (!endpoint.username.empty()) {
        url += encodeUserinfo(endpoint.username);
        if (!endpoint.password.empty()) {
            url.push_back(':');
            url += encodeUserinfo(endpoint.password);
        }
        url.push_back('@');
    }
    if (endpoint.host.find(':') != std::string::npos) {
        url.push_back('[');
        url += endpoint.host;
        url.push_back(']');
    } else {
        url += endpoint.host;
    }
    url.push_back(':');
    url += std::to_string(port);
    return url;
}

/// The URL exported to the environment: the game's own libcurl reads it and
/// has no separate place for credentials, unlike Geode's proxy options.
/// Credentials written into the address win over the separate ones, as they
/// do for the settings themselves.
inline std::string buildEnvironmentUrl(ProxyEndpoint const& endpoint, std::string_view scheme,
                                      std::uint16_t port, std::string_view username,
                                      std::string_view password) {
    ProxyEndpoint withCredentials = endpoint;
    if (withCredentials.username.empty()) {
        withCredentials.username = std::string(username);
        withCredentials.password = std::string(password);
    }
    return buildProxyUrl(withCredentials, scheme, port);
}

/// Clamps a user supplied port from the settings to a usable value.
inline std::uint16_t clampPort(int value) {
    if (value < 1) return 0;
    if (value > 65535) return 65535;
    return static_cast<std::uint16_t>(value);
}
