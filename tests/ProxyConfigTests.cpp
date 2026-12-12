#include "ProxyConfig.hpp"

#include <cstdlib>
#include <iostream>

#define CHECK(value) do { if (!(value)) { std::cerr << __LINE__ << ": " << #value << '\n'; std::exit(1); } } while (false)

static void checkEndpoints() {
    {
        auto ep = parseProxyEndpoint("201.8.87.101:53");
        CHECK(ep.has_value());
        CHECK(ep->host == "201.8.87.101");
        CHECK(ep->port == 53);
        CHECK(ep->scheme.empty());
        CHECK(ep->username.empty());
    }
    {
        auto ep = parseProxyEndpoint("  proxy.example.com  ");
        CHECK(ep.has_value());
        CHECK(ep->host == "proxy.example.com");
        CHECK(ep->port == 0);
    }
    {
        auto ep = parseProxyEndpoint("http://user:p%40ss@example.com:8080/ignored");
        CHECK(ep.has_value());
        CHECK(ep->scheme == "http");
        CHECK(ep->host == "example.com");
        CHECK(ep->port == 8080);
        CHECK(ep->username == "user");
        CHECK(ep->password == "p%40ss");
    }
    {
        auto ep = parseProxyEndpoint("SOCKS5://example.com:1080");
        CHECK(ep.has_value());
        CHECK(ep->scheme == "socks5");
        CHECK(ep->port == 1080);
    }
    {
        auto ep = parseProxyEndpoint("[::1]:9050");
        CHECK(ep.has_value());
        CHECK(ep->host == "::1");
        CHECK(ep->port == 9050);
    }
    {
        auto ep = parseProxyEndpoint("[2001:db8::1]");
        CHECK(ep.has_value());
        CHECK(ep->host == "2001:db8::1");
        CHECK(ep->port == 0);
    }
    {
        auto ep = parseProxyEndpoint("user:pass@host");
        CHECK(ep.has_value());
        CHECK(ep->username == "user");
        CHECK(ep->password == "pass");
        CHECK(ep->host == "host");
    }
    // Invalid input must be rejected instead of producing a broken proxy URL.
    CHECK(!parseProxyEndpoint("").has_value());
    CHECK(!parseProxyEndpoint("   ").has_value());
    CHECK(!parseProxyEndpoint("ftp://example.com:21").has_value());
    CHECK(!parseProxyEndpoint("host:0").has_value());
    CHECK(!parseProxyEndpoint("host:70000").has_value());
    CHECK(!parseProxyEndpoint("[::1").has_value());
    CHECK(!parseProxyEndpoint(":8080").has_value());
}

static void checkUrls() {
    auto ep = parseProxyEndpoint("example.com") ;
    CHECK(ep.has_value());
    CHECK(buildProxyUrl(*ep, "http", 53) == "http://example.com:53");
    CHECK(buildProxyUrl(*ep, "socks5h", 1080) == "socks5h://example.com:1080");

    auto auth = parseProxyEndpoint("bob:p@ss word@example.com");
    CHECK(auth.has_value());
    CHECK(auth->username == "bob");
    CHECK(auth->password == "p@ss word");
    CHECK(buildProxyUrl(*auth, "http", 3128) == "http://bob:p%40ss%20word@example.com:3128");

    auto ipv6 = parseProxyEndpoint("[::1]");
    CHECK(ipv6.has_value());
    CHECK(buildProxyUrl(*ipv6, "socks5", 9050) == "socks5://[::1]:9050");

    CHECK(encodeUserinfo("a:b") == "a%3Ab");
    CHECK(encodeUserinfo("plain.user-name_1~") == "plain.user-name_1~");

    // The environment URL carries the credentials, because the game's own
    // libcurl has no separate place for them.
    CHECK(buildEnvironmentUrl(*ep, "http", 53, "bob", "p@ss word") ==
          "http://bob:p%40ss%20word@example.com:53");
    CHECK(buildEnvironmentUrl(*ep, "http", 53, "", "") == "http://example.com:53");
    // Credentials already in the address win, the same as in the settings.
    CHECK(buildEnvironmentUrl(*auth, "socks5h", 1080, "other", "secret") ==
          "socks5h://bob:p%40ss%20word@example.com:1080");
}

static void checkPorts() {
    CHECK(clampPort(-1) == 0);
    CHECK(clampPort(0) == 0);
    CHECK(clampPort(1) == 1);
    CHECK(clampPort(65535) == 65535);
    CHECK(clampPort(70000) == 65535);
}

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
    CHECK(proxyScheme(ProxyKind::HTTP) == "http");
    CHECK(proxyScheme(ProxyKind::HTTPS) == "https");
    CHECK(proxyScheme(ProxyKind::HTTPS2) == "https");
    CHECK(proxyScheme(ProxyKind::SOCKS4) == "socks4");
    CHECK(proxyScheme(ProxyKind::SOCKS4A) == "socks4a");
    CHECK(proxyScheme(ProxyKind::SOCKS5) == "socks5");
    CHECK(proxyScheme(ProxyKind::SOCKS5H) == "socks5h");
    CHECK(proxyKindFromScheme("socks5h") == ProxyKind::SOCKS5H);
    CHECK(!proxyKindFromScheme("ftp").has_value());

    checkEndpoints();
    checkUrls();
    checkPorts();

    std::cout << "All Geode proxy configuration tests passed\n";
}
