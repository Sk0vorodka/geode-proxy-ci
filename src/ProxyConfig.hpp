#pragma once

#include <optional>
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
