#include "ProxyEnv.hpp"

#include <cstdlib>
#include <iostream>

#define CHECK(value) do { if (!(value)) { std::cerr << __LINE__ << ": " << #value << '\n'; std::exit(1); } } while (false)

int main() {
    // Start from a clean state.
    proxyenv::apply("");
    CHECK(proxyenv::get("http_proxy").empty());
    CHECK(proxyenv::get("HTTPS_PROXY").empty());

    // A value is published to every variable curl may look at.
    proxyenv::apply("socks5h://127.0.0.1:1080");
    CHECK(proxyenv::isApplied("socks5h://127.0.0.1:1080"));
    CHECK(proxyenv::get("http_proxy") == "socks5h://127.0.0.1:1080");
    CHECK(proxyenv::get("ALL_PROXY") == "socks5h://127.0.0.1:1080");

    // Unrelated variables must never be touched.
    proxyenv::set("NO_PROXY", "localhost");
    proxyenv::apply("http://example.com:8080");
    CHECK(proxyenv::get("NO_PROXY") == "localhost");

    // Disabling removes the variables instead of setting them to an empty
    // string, so a previously set system value is not shadowed by junk.
    proxyenv::apply("");
    CHECK(proxyenv::get("http_proxy").empty());
    CHECK(proxyenv::get("HTTP_PROXY").empty());
    CHECK(proxyenv::get("NO_PROXY") == "localhost");

    std::cout << "All proxy environment tests passed\n";
}
