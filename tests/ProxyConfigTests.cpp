#include "ProxyConfig.hpp"

#include <cstdlib>
#include <iostream>

#define CHECK(value) do { if (!(value)) { std::cerr << __LINE__ << ": " << #value << '\n'; std::exit(1); } } while (false)

int main() {
    CHECK(proxyKindFromString("HTTP") == ProxyKind::HTTP);
    CHECK(proxyKindFromString("HTTPS") == ProxyKind::HTTPS);
    CHECK(proxyKindFromString("HTTPS2") == ProxyKind::HTTPS2);
    CHECK(proxyKindFromString("SOCKS4") == ProxyKind::SOCKS4);
    CHECK(proxyKindFromString("SOCKS4A") == ProxyKind::SOCKS4A);
    CHECK(proxyKindFromString("SOCKS5") == ProxyKind::SOCKS5);
    CHECK(proxyKindFromString("SOCKS5H") == ProxyKind::SOCKS5H);
    CHECK(!proxyKindFromString("SOCKS6").has_value());
    CHECK(!proxyKindFromString("").has_value());
    std::cout << "All Geode proxy configuration tests passed\n";
}
