#include "ProxyTunnelWin.hpp"

#include "ProxyTunnel.hpp"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#define CHECK(value) do { if (!(value)) { std::cerr << __LINE__ << ": " << #value << '\n'; std::exit(1); } } while (false)

namespace {

DWORD WINAPI fakeProcessId() { return 0x13579BDF; }

SOCKET openSocket(int type) {
    return ::socket(AF_INET, type, type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP);
}

sockaddr_in addressOf(const char* text, std::uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    const auto bytes = tunnel::parseIpv4(text);
    std::memcpy(&address.sin_addr, bytes->data(), bytes->size());
    return address;
}

bool tunnels(SOCKET socket, sockaddr_in const& address, tunnelwin::Proxy const& proxy) {
    const char* reason = "";
    return tunnelwin::shouldTunnel(socket, reinterpret_cast<const sockaddr*>(&address),
                                   sizeof(address), proxy, reason);
}

tunnel::Target ipv4(const char* text, std::uint16_t port) {
    auto parsed = tunnel::parseIpv4(text);
    CHECK(parsed.has_value());
    tunnel::Target target;
    target.port = port;
    for (int i = 0; i < 4; ++i) target.bytes[i] = (*parsed)[i];
    return target;
}

tunnel::Target ipv6(std::uint8_t first, std::uint8_t second, std::uint16_t port) {
    tunnel::Target target;
    target.family = tunnel::Family::IPv6;
    target.bytes[0] = first;
    target.bytes[1] = second;
    target.port = port;
    return target;
}

std::string feed(tunnel::HttpConnectParser& parser, std::string_view reply) {
    for (char c : reply) {
        auto result = parser.feed(static_cast<std::uint8_t>(c));
        if (result == tunnel::HttpHeader::Tunneled) return "tunneled";
        if (result == tunnel::HttpHeader::Refused) return "refused";
    }
    return "incomplete";
}

std::string hex(const std::vector<std::uint8_t>& bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    for (auto b : bytes) {
        out.push_back(kDigits[b >> 4]);
        out.push_back(kDigits[b & 0xF]);
    }
    return out;
}

} // namespace

int main() {
    // Dotted literals are parsed strictly: no shortcuts, no out-of-range octets.
    CHECK(tunnel::parseIpv4("201.8.87.101").has_value());
    CHECK((*tunnel::parseIpv4("138.201.21.106"))[0] == 138);
    CHECK((*tunnel::parseIpv4("138.201.21.106"))[3] == 106);
    CHECK(!tunnel::parseIpv4("138.201.21").has_value());
    CHECK(!tunnel::parseIpv4("138.201.21.256").has_value());
    CHECK(!tunnel::parseIpv4("138.201.21.106.1").has_value());
    CHECK(!tunnel::parseIpv4("138.201.21.10a").has_value());
    CHECK(!tunnel::parseIpv4("138..21.106").has_value());
    CHECK(!tunnel::parseIpv4("proxy.example.com").has_value());
    CHECK(!tunnel::parseIpv4("").has_value());

    // Only publicly routable destinations go through the proxy.
    CHECK(tunnel::isPublic(ipv4("138.201.21.106", 5401)));
    CHECK(tunnel::isPublic(ipv4("8.8.8.8", 53)));
    CHECK(!tunnel::isPublic(ipv4("127.0.0.1", 1080)));
    CHECK(!tunnel::isPublic(ipv4("192.168.1.105", 5401)));
    CHECK(!tunnel::isPublic(ipv4("10.0.0.1", 5401)));
    CHECK(!tunnel::isPublic(ipv4("172.16.0.1", 5401)));
    CHECK(!tunnel::isPublic(ipv4("172.31.255.254", 5401)));
    CHECK(tunnel::isPublic(ipv4("172.32.0.1", 5401)));
    CHECK(!tunnel::isPublic(ipv4("169.254.1.1", 5401)));
    CHECK(!tunnel::isPublic(ipv4("100.64.0.1", 5401)));
    CHECK(tunnel::isPublic(ipv4("100.63.255.255", 5401)));
    CHECK(!tunnel::isPublic(ipv4("0.0.0.0", 0)));

    tunnel::Target mapped;
    mapped.family = tunnel::Family::IPv6;
    mapped.bytes[10] = 0xff;
    mapped.bytes[11] = 0xff;
    mapped.bytes[12] = 138;
    mapped.bytes[13] = 201;
    mapped.bytes[14] = 21;
    mapped.bytes[15] = 106;
    CHECK(tunnel::isPublic(mapped));
    mapped.bytes[12] = 192;
    mapped.bytes[13] = 168;
    mapped.bytes[14] = 1;
    mapped.bytes[15] = 1;
    CHECK(!tunnel::isPublic(mapped));

    CHECK(!tunnel::isPublic(ipv6(0, 0, 5401)));            // ::
    tunnel::Target loopback = ipv6(0, 0, 5401);
    loopback.bytes[15] = 1;
    CHECK(!tunnel::isPublic(loopback));                     // ::1
    CHECK(!tunnel::isPublic(ipv6(0xfd, 0x12, 5401)));       // unique local
    CHECK(!tunnel::isPublic(ipv6(0xfe, 0x80, 5401)));       // link local
    CHECK(!tunnel::isPublic(ipv6(0xff, 0x02, 5401)));       // multicast
    CHECK(tunnel::isPublic(ipv6(0x2a, 0x01, 5401)));        // global unicast

    // Request targets.
    CHECK(tunnel::hostPort(ipv4("138.201.21.106", 5401)) == "138.201.21.106:5401");
    CHECK(tunnel::hostPort(ipv6(0x2a, 0x01, 5340)) == "[2a01:0:0:0:0:0:0:0]:5340");
    tunnel::Target mappedText;
    mappedText.family = tunnel::Family::IPv6;
    mappedText.bytes[10] = 0xff;
    mappedText.bytes[11] = 0xff;
    mappedText.bytes[12] = 0xc9;
    mappedText.bytes[13] = 0x08;
    mappedText.bytes[14] = 0x57;
    mappedText.bytes[15] = 0x65;
    CHECK(tunnel::formatIpv6(mappedText.bytes.data()) == "0:0:0:0:0:ffff:c908:5765");
    CHECK(tunnel::formatIpv6(ipv6(0xab, 0xcd, 0).bytes.data()) == "abcd:0:0:0:0:0:0:0");
    CHECK(tunnel::formatIpv6(ipv6(0x12, 0x34, 0).bytes.data()) == "1234:0:0:0:0:0:0:0");
    CHECK(tunnel::isIpv4Mapped(mappedText.bytes.data()));
    CHECK(!tunnel::isIpv4Mapped(ipv6(0x2a, 0x01, 0).bytes.data()));

    // Only proxies that can carry a raw stream qualify.
    CHECK(tunnel::kindFor(ProxyKind::HTTP) == tunnel::Kind::HttpConnect);
    CHECK(!tunnel::kindFor(ProxyKind::HTTPS).has_value());
    CHECK(!tunnel::kindFor(ProxyKind::HTTPS2).has_value());
    CHECK(!tunnel::kindFor(ProxyKind::SOCKS4).has_value());
    CHECK(!tunnel::kindFor(ProxyKind::SOCKS4A).has_value());
    CHECK(tunnel::kindFor(ProxyKind::SOCKS5) == tunnel::Kind::Socks5);
    CHECK(tunnel::kindFor(ProxyKind::SOCKS5H) == tunnel::Kind::Socks5);

    // HTTP CONNECT.
    CHECK(tunnel::base64("") == "");
    CHECK(tunnel::base64("f") == "Zg==");
    CHECK(tunnel::base64("fo") == "Zm8=");
    CHECK(tunnel::base64("foo") == "Zm9v");
    CHECK(tunnel::base64("user:pass") == "dXNlcjpwYXNz");
    CHECK(tunnel::buildHttpConnect(ipv4("138.201.21.106", 5401), "", "") ==
          "CONNECT 138.201.21.106:5401 HTTP/1.1\r\nHost: 138.201.21.106:5401\r\n\r\n");
    CHECK(tunnel::buildHttpConnect(ipv4("1.2.3.4", 443), "user", "pass") ==
          "CONNECT 1.2.3.4:443 HTTP/1.1\r\nHost: 1.2.3.4:443\r\n"
          "Proxy-Authorization: Basic dXNlcjpwYXNz\r\n\r\n");
    CHECK(tunnel::buildHttpConnect(ipv6(0x2a, 0x01, 5340), "", "secret") ==
          "CONNECT [2a01:0:0:0:0:0:0:0]:5340 HTTP/1.1\r\nHost: [2a01:0:0:0:0:0:0:0]:5340\r\n\r\n");

    tunnel::HttpConnectParser parser;
    CHECK(feed(parser, "HTTP/1.0 200 Connection established\r\n\r\n") == "tunneled");
    CHECK(parser.status() == 200);
    CHECK(parser.statusLine() == "HTTP/1.0 200 Connection established");

    parser.reset();
    CHECK(feed(parser, "HTTP/1.1 200 OK\r\nProxy-Agent: example\r\n\r\n") == "tunneled");
    CHECK(parser.status() == 200);

    // Stopping exactly at the end of the header leaves any following tunnel
    // bytes unread.
    parser.reset();
    CHECK(feed(parser, "HTTP/1.1 200 OK\r\nX: y\r\n\r") == "incomplete");
    CHECK(parser.feed('\n') == tunnel::HttpHeader::Tunneled);

    parser.reset();
    CHECK(feed(parser, "HTTP/1.1 403 Forbidden\r\n\r\n") == "refused");
    CHECK(parser.status() == 403);

    parser.reset();
    CHECK(feed(parser, "HTTP/1.1 502 Bad Gateway\r\n") == "refused");

    parser.reset();
    CHECK(feed(parser, "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n\r\n") == "tunneled");
    CHECK(parser.status() == 200);
    CHECK(parser.statusLine() == "HTTP/1.1 200 OK");

    parser.reset();
    CHECK(feed(parser, "garbage\r\n\r\n") == "refused");
    parser.reset();
    CHECK(feed(parser, "") == "incomplete");
    parser.reset();
    CHECK(feed(parser, "HTTP/1.1\n\n") == "refused");
    // Line feeds without carriage returns are accepted too.
    parser.reset();
    CHECK(feed(parser, "HTTP/1.0 200 OK\n\n") == "tunneled");
    CHECK(parser.status() == 200);
    // A long header is tolerated up to a limit and then cut off instead of
    // growing without bound.
    parser.reset();
    CHECK(feed(parser, "HTTP/1.1 200 OK\r\n" + std::string(8000, 'x') + "\r\n") == "incomplete");
    CHECK(parser.feed('\r') == tunnel::HttpHeader::Incomplete);
    CHECK(parser.feed('\n') == tunnel::HttpHeader::Tunneled);
    CHECK(!parser.tooLong());
    parser.reset();
    CHECK(feed(parser, "HTTP/1.1 200 OK\r\n" + std::string(9000, 'x') + "\r\n") == "refused");
    CHECK(parser.tooLong());

    // SOCKS5.
    CHECK(hex(tunnel::socks5Greeting(false)) == "050100");
    CHECK(hex(tunnel::socks5Greeting(true)) == "05020002");
    CHECK(tunnel::socks5MethodAllowed(0x00, false));
    CHECK(tunnel::socks5MethodAllowed(0x00, true));
    CHECK(tunnel::socks5MethodAllowed(0x02, true));
    CHECK(!tunnel::socks5MethodAllowed(0x02, false));
    CHECK(!tunnel::socks5MethodAllowed(0xff, true));

    CHECK(hex(tunnel::socks5Auth("ab", "cdef")) == "010261620463646566");
    CHECK(hex(tunnel::socks5Connect(ipv4("138.201.21.106", 5401))) ==
          "050100018ac9156a1519");
    CHECK(hex(tunnel::socks5Connect(ipv6(0x2a, 0x01, 5340))) == "05010004"
          "2a01000000000000000000000000000014dc");
    CHECK(tunnel::socks5ReplyTailSize(0x01) == 6);
    CHECK(tunnel::socks5ReplyTailSize(0x04) == 18);
    CHECK(!tunnel::socks5ReplyTailSize(0x03).has_value());
    CHECK(!tunnel::socks5ReplyTailSize(0x00).has_value());
    CHECK(tunnel::socks5ReplySucceeded(0x00));
    CHECK(!tunnel::socks5ReplySucceeded(0x05));

    // SOCKS5 UDP ASSOCIATE (RFC 1928 section 7).
    CHECK(hex(tunnel::socks5UdpAssociate()) == "05030001000000000000");

    const std::uint8_t replyV4[] = {0x05, 0x00, 0x00, 0x01, 0xc9, 0x08, 0x57, 0x65, 0x12, 0x34};
    CHECK(tunnel::socks5ReplyTailSize(replyV4[3]) == 6);
    const auto parsedReply4 = tunnel::parseSocks5Reply(replyV4, sizeof(replyV4));
    CHECK(parsedReply4 && parsedReply4->reply == 0 && parsedReply4->bound.family == tunnel::Family::IPv4);
    CHECK(tunnel::hostPort(parsedReply4->bound) == "201.8.87.101:4660");
    CHECK(!tunnel::parseSocks5Reply(replyV4, 9));
    CHECK(tunnel::parseSocks5Reply(replyV4, 9) == std::nullopt);
    CHECK(!tunnel::parseSocks5Reply(nullptr, 0));
    const std::uint8_t replyRefused[] = {0x05, 0x07, 0x00, 0x01, 0, 0, 0, 0, 0, 0};
    const auto refused = tunnel::parseSocks5Reply(replyRefused, sizeof(replyRefused));
    CHECK(refused && refused->reply == 0x07);
    std::uint8_t replyBadVersion[] = {0x04, 0x00, 0x00, 0x01, 1, 2, 3, 4, 0, 0};
    CHECK(!tunnel::parseSocks5Reply(replyBadVersion, sizeof(replyBadVersion)));

    // Datagram wrapping for an association.
    const std::uint8_t payload[] = {'o', 'k'};
    const auto wrapped = tunnel::socks5UdpWrap(ipv4("1.1.1.1", 53), payload, sizeof(payload));
    CHECK(hex(wrapped) == "000000010101010100356f6b");
    const auto unwrapped = tunnel::socks5UdpUnwrap(wrapped.data(), wrapped.size());
    CHECK(unwrapped && unwrapped->payloadOffset == 10);
    CHECK(tunnel::hostPort(unwrapped->sender) == "1.1.1.1:53");
    CHECK(wrapped[unwrapped->payloadOffset] == 'o' && wrapped[unwrapped->payloadOffset + 1] == 'k');

    const auto wrapped6 = tunnel::socks5UdpWrap(ipv6(0x2a, 0x01, 5401), payload, sizeof(payload));
    CHECK(wrapped6.size() == 22 + sizeof(payload));
    const auto unwrapped6 = tunnel::socks5UdpUnwrap(wrapped6.data(), wrapped6.size());
    CHECK(unwrapped6 && unwrapped6->payloadOffset == 22 &&
          unwrapped6->sender.family == tunnel::Family::IPv6 && unwrapped6->sender.port == 5401);

    // Only standalone datagrams with an IP address are accepted.
    const std::uint8_t fragment[] = {0, 0, 1, 1, 1, 2, 3, 4, 0, 53, 9};
    CHECK(!tunnel::socks5UdpUnwrap(fragment, sizeof(fragment)));
    const std::uint8_t domain[] = {0, 0, 0, 3, 3, 'a', 'b', 'c', 0, 53, 9};
    CHECK(!tunnel::socks5UdpUnwrap(domain, sizeof(domain)));
    CHECK(!tunnel::socks5UdpUnwrap(wrapped.data(), 9));
    CHECK(tunnel::socks5UdpUnwrap(wrapped.data(), wrapped.size() - 1).has_value());

    // Socket addresses and the proxy from settings.
    WSADATA data{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &data) == 0);

    sockaddr_in address = addressOf("138.201.21.106", 5401);
    const auto parsed = tunnelwin::targetFrom(reinterpret_cast<const sockaddr*>(&address),
                                              sizeof(address));
    CHECK(parsed && tunnelwin::sameTarget(*parsed, ipv4("138.201.21.106", 5401)));
    int length = 0;
    const sockaddr_storage back = tunnelwin::toSockaddr(*parsed, length);
    CHECK(length == sizeof(sockaddr_in));
    CHECK(std::memcmp(&back, &address, sizeof(address)) == 0);

    sockaddr_in6 address6{};
    address6.sin6_family = AF_INET6;
    address6.sin6_port = htons(5340);
    address6.sin6_addr.s6_addr[0] = 0x2a;
    address6.sin6_addr.s6_addr[1] = 0x01;
    const auto parsed6 = tunnelwin::targetFrom(reinterpret_cast<const sockaddr*>(&address6),
                                               sizeof(address6));
    CHECK(parsed6 && parsed6->family == tunnel::Family::IPv6 && parsed6->port == 5340);
    CHECK(parsed6->bytes[1] == 0x01 && parsed6->bytes[15] == 0);
    CHECK(tunnel::isPublic(*parsed6));

    // The same IPv4 address as seen through a dual-stack socket.
    sockaddr_in6 mapped6{};
    mapped6.sin6_family = AF_INET6;
    mapped6.sin6_port = htons(5401);
    mapped6.sin6_addr.s6_addr[10] = 0xff;
    mapped6.sin6_addr.s6_addr[11] = 0xff;
    mapped6.sin6_addr.s6_addr[12] = 138;
    mapped6.sin6_addr.s6_addr[13] = 201;
    mapped6.sin6_addr.s6_addr[14] = 21;
    mapped6.sin6_addr.s6_addr[15] = 106;
    const auto mappedTarget = tunnelwin::targetFrom(reinterpret_cast<const sockaddr*>(&mapped6),
                                                    sizeof(mapped6));
    CHECK(mappedTarget &&
          tunnelwin::sameTarget(*mappedTarget, ipv4("138.201.21.106", 5401)));
    CHECK(tunnel::hostPort(*mappedTarget) == "138.201.21.106:5401");

    sockaddr_in6 local6{}; // family 0: not an internet address
    CHECK(!tunnelwin::targetFrom(reinterpret_cast<const sockaddr*>(&local6), sizeof(local6)));
    CHECK(!tunnelwin::targetFrom(reinterpret_cast<const sockaddr*>(&address), 3));
    CHECK(!tunnelwin::targetFrom(nullptr, sizeof(address)));

    tunnelwin::Proxy proxy;
    std::string error;
    CHECK(tunnelwin::resolveProxyAddress(proxy, "201.8.87.101", 53, error));
    const auto proxyTarget = tunnelwin::targetFrom(
        reinterpret_cast<const sockaddr*>(&proxy.address), proxy.addressLength);
    CHECK(proxyTarget && tunnelwin::sameTarget(*proxyTarget, ipv4("201.8.87.101", 53)));

    // What goes through the proxy and what stays direct.
    const SOCKET stream = openSocket(SOCK_STREAM);
    const SOCKET datagram = openSocket(SOCK_DGRAM);
    CHECK(tunnels(stream, addressOf("138.201.21.106", 5401), proxy));
    CHECK(!tunnels(stream, addressOf("201.8.87.101", 53), proxy));
    // Another port on the proxy's host is an ordinary destination.
    CHECK(tunnels(stream, addressOf("201.8.87.101", 1080), proxy));
    CHECK(!tunnels(stream, addressOf("127.0.0.1", 1080), proxy));
    CHECK(!tunnels(stream, addressOf("192.168.1.105", 443), proxy));
    CHECK(!tunnels(datagram, addressOf("138.201.21.106", 5401), proxy));

    // Reasons matter: they end up in the log next to every direct connection.
    const char* reason = "";
    address = addressOf("201.8.87.101", 53);
    CHECK(!tunnelwin::shouldTunnel(stream, reinterpret_cast<const sockaddr*>(&address),
                                   sizeof(address), proxy, reason));
    CHECK(std::string_view(reason) == "the proxy itself");
    address = addressOf("192.168.1.105", 443);
    CHECK(!tunnelwin::shouldTunnel(stream, reinterpret_cast<const sockaddr*>(&address),
                                   sizeof(address), proxy, reason));
    CHECK(std::string_view(reason) == "a private address");
    // An address shorter than its family's structure is not trusted.
    CHECK(!tunnelwin::shouldTunnel(stream, reinterpret_cast<const sockaddr*>(&address6),
                                   sizeof(sockaddr_in), proxy, reason));
    CHECK(std::string_view(reason) == "not an internet socket");
    closesocket(stream);
    closesocket(datagram);

    // An IPv4 proxy is reached in mapped form from a dual-stack IPv6 socket.
    {
        const SOCKET stream4 = openSocket(SOCK_STREAM);
        const SOCKET stream6 = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_storage reachable{};
        int reachableLength = 0;
        CHECK(tunnelwin::proxyAddressFor(stream6, proxy, reachable, reachableLength));
        CHECK(reachableLength == sizeof(sockaddr_in6));
        CHECK(reachable.ss_family == AF_INET6);
        const auto* mapped = reinterpret_cast<const sockaddr_in6*>(&reachable);
        CHECK(mapped->sin6_port == htons(53));
        CHECK(mapped->sin6_addr.s6_addr[10] == 0xff && mapped->sin6_addr.s6_addr[11] == 0xff);
        CHECK(std::memcmp(&mapped->sin6_addr.s6_addr[12], "\xc9\x08\x57\x65", 4) == 0);

        // A public IPv6 destination on that socket is tunnelled.
        sockaddr_in6 public6{};
        public6.sin6_family = AF_INET6;
        public6.sin6_port = htons(5401);
        public6.sin6_addr.s6_addr[0] = 0x2a;
        public6.sin6_addr.s6_addr[1] = 0x01;
        CHECK(tunnelwin::shouldTunnel(stream6, reinterpret_cast<const sockaddr*>(&public6),
                                      sizeof(public6), proxy, reason));

        // An IPv6 proxy is out of reach for an IPv4 socket.
        tunnelwin::Proxy proxy6;
        CHECK(tunnelwin::resolveProxyAddress(proxy6, "::1", 1080, error));
        CHECK(!tunnelwin::proxyAddressFor(stream4, proxy6, reachable, reachableLength));
        address = addressOf("138.201.21.106", 5401);
        CHECK(!tunnelwin::shouldTunnel(stream4, reinterpret_cast<const sockaddr*>(&address),
                                       sizeof(address), proxy6, reason));
        CHECK(std::string_view(reason) == "the proxy has another address family");
        closesocket(stream4);
        closesocket(stream6);
    }

    // The import table of a loaded module can be redirected and restored.
    void* self = GetModuleHandleW(nullptr);
    auto* real = reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetCurrentProcessId"));
    void* const fake = reinterpret_cast<void*>(&fakeProcessId);
    const DWORD realPid = GetCurrentProcessId();
    CHECK(tunnelwin::findImportSlot(self, "kernel32.dll", "GetCurrentProcessId") != nullptr);
    CHECK(tunnelwin::findImportSlot(self, "KERNEL32.DLL", "GetCurrentProcessId") ==
          tunnelwin::findImportSlot(self, "kernel32.dll", "GetCurrentProcessId"));
    CHECK(tunnelwin::findImportSlotByValue(self, real) ==
          tunnelwin::findImportSlot(self, "kernel32.dll", "GetCurrentProcessId"));
    CHECK(!tunnelwin::findImportSlot(self, "kernel32.dll", "NoSuchFunctionAnywhere"));
    CHECK(!tunnelwin::findImportSlot(self, "nosuch.dll", "GetCurrentProcessId"));
    CHECK(!tunnelwin::findImportSlotByValue(self, reinterpret_cast<void*>(0x1)));
    CHECK(tunnelwin::imageHeaders(self) != nullptr);

    // By name.
    CHECK(tunnelwin::replaceImport(self, "kernel32.dll", "GetCurrentProcessId", 0, nullptr,
                                   fake) == tunnelwin::ImportPatch::Patched);
    CHECK(GetCurrentProcessId() == 0x13579BDF);
    CHECK(tunnelwin::replaceImport(self, "kernel32.dll", "GetCurrentProcessId", 0, nullptr,
                                   real) == tunnelwin::ImportPatch::Patched);
    CHECK(GetCurrentProcessId() == realPid);

    // By the address the slot holds, for a module whose table names nothing.
    CHECK(tunnelwin::replaceImport(self, "nosuch.dll", nullptr, 0, real, fake) ==
          tunnelwin::ImportPatch::Patched);
    CHECK(GetCurrentProcessId() == 0x13579BDF);
    CHECK(tunnelwin::replaceImport(self, "kernel32.dll", "GetCurrentProcessId", 0, nullptr,
                                   real) == tunnelwin::ImportPatch::Patched);
    CHECK(GetCurrentProcessId() == realPid);

    CHECK(tunnelwin::replaceImport(self, "kernel32.dll", "NoSuchFunctionAnywhere", 0, nullptr,
                                   fake) == tunnelwin::ImportPatch::NotFound);
    CHECK(tunnelwin::replaceImport(self, "nosuch.dll", nullptr, 0, reinterpret_cast<void*>(0x1),
                                   fake) == tunnelwin::ImportPatch::NotFound);
    CHECK(GetCurrentProcessId() == realPid);
    WSACleanup();

    std::cout << "All proxy tunnel tests passed\n";
}
