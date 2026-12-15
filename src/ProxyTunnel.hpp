#pragma once

#include "ProxyConfig.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Protocol logic for sending one TCP connection through an HTTP or SOCKS5
/// proxy. Everything here is independent of sockets and the game, so it can be
/// unit tested; `ProxyTunnelWin.hpp` performs the actual exchange.
namespace tunnel {

enum class Family {
    IPv4,
    IPv6,
};

struct Target {
    Family family = Family::IPv4;
    /// Network byte order: the first 4 bytes for IPv4, all 16 for IPv6.
    std::array<std::uint8_t, 16> bytes{};
    /// Host byte order.
    std::uint16_t port = 0;
};

/// Parses a dotted IPv4 literal into network byte order.
inline std::optional<std::array<std::uint8_t, 4>> parseIpv4(std::string_view text) {
    std::array<std::uint8_t, 4> out{};
    std::size_t octet = 0;
    unsigned value = 0;
    std::size_t digits = 0;

    for (std::size_t i = 0; i <= text.size(); ++i) {
        const char c = i < text.size() ? text[i] : '.';
        if (c >= '0' && c <= '9') {
            value = value * 10 + static_cast<unsigned>(c - '0');
            if (++digits > 3 || value > 255) return std::nullopt;
        } else if (c == '.') {
            if (digits == 0 || octet == 4) return std::nullopt;
            out[octet++] = static_cast<std::uint8_t>(value);
            value = 0;
            digits = 0;
        } else {
            return std::nullopt;
        }
    }

    if (octet != 4) return std::nullopt;
    return out;
}

namespace detail {

inline bool isPrivateV4(const std::uint8_t* a) {
    if (a[0] == 0 || a[0] == 10 || a[0] == 127) return true;
    if (a[0] == 100 && (a[1] & 0xC0) == 64) return true;          // 100.64.0.0/10
    if (a[0] == 169 && a[1] == 254) return true;                   // 169.254.0.0/16
    if (a[0] == 172 && (a[1] & 0xF0) == 16) return true;           // 172.16.0.0/12
    if (a[0] == 192 && a[1] == 168) return true;                   // 192.168.0.0/16
    return false;
}

} // namespace detail

/// Whether the bytes hold an IPv4 address in the IPv6-mapped form
/// (`::ffff:a.b.c.d`).
inline bool isIpv4Mapped(const std::uint8_t* a) {
    for (int i = 0; i < 10; ++i) {
        if (a[i] != 0) return false;
    }
    return a[10] == 0xff && a[11] == 0xff;
}

/// Loopback, private and link-local destinations must stay local: the proxy
/// itself is usually one of them, and a proxy can never reach them anyway.
inline bool isPublic(Target const& target) {
    const auto& a = target.bytes;
    if (target.family == Family::IPv4) return !detail::isPrivateV4(a.data());
    if (isIpv4Mapped(a.data())) return !detail::isPrivateV4(a.data() + 12);

    const bool allButLastSixZero = a[0] == 0 && a[1] == 0 && a[2] == 0 && a[3] == 0 && a[4] == 0 &&
                                   a[5] == 0 && a[6] == 0 && a[7] == 0 && a[8] == 0 && a[9] == 0 &&
                                   a[10] == 0 && a[11] == 0;
    if (allButLastSixZero && a[12] == 0 && a[13] == 0 && a[14] == 0 &&
        (a[15] == 0 || a[15] == 1)) {
        return false; // unspecified and loopback
    }
    if ((a[0] & 0xFE) == 0xFC) return false; // fc00::/7 unique local
    if (a[0] == 0xFE && (a[1] & 0xC0) == 0x80) return false; // fe80::/10 link local
    if (a[0] == 0xFF) return false; // multicast
    return true;
}

inline std::string formatIpv4(const std::uint8_t* a) {
    std::string out;
    for (int i = 0; i < 4; ++i) {
        if (i) out.push_back('.');
        out += std::to_string(a[i]);
    }
    return out;
}

inline std::string formatIpv6(const std::uint8_t* a) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (int group = 0; group < 8; ++group) {
        if (group) out.push_back(':');
        const unsigned value = (a[group * 2] << 8) | a[group * 2 + 1];
        if (value >= 0x1000) out.push_back(kHex[value >> 12]);
        if (value >= 0x100) out.push_back(kHex[(value >> 8) & 0xF]);
        if (value >= 0x10) out.push_back(kHex[(value >> 4) & 0xF]);
        out.push_back(kHex[value & 0xF]);
    }
    return out;
}

/// `host:port` as written in an HTTP CONNECT request; IPv6 in brackets.
inline std::string hostPort(Target const& target) {
    std::string out;
    if (target.family == Family::IPv6) {
        out.push_back('[');
        out += formatIpv6(target.bytes.data());
        out.push_back(']');
    } else {
        out = formatIpv4(target.bytes.data());
    }
    out.push_back(':');
    out += std::to_string(target.port);
    return out;
}

/// A time limit for one connection attempt. Waiting on a socket is left to
/// the platform headers, which own the actual socket types.
class Deadline {
public:
    explicit Deadline(int milliseconds)
      : m_end(std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds)) {}

    bool expired() const { return std::chrono::steady_clock::now() >= m_end; }

    int remainingMs() const {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            m_end - std::chrono::steady_clock::now());
        return left.count() > 0 ? static_cast<int>(left.count()) : 0;
    }

private:
    std::chrono::steady_clock::time_point m_end;
};

enum class Kind {
    HttpConnect,
    Socks5,
};

/// Only proxies that can carry an arbitrary TCP stream are usable. HTTPS
/// proxies would need a TLS client, SOCKS4 cannot reach IPv6 destinations.
inline std::optional<Kind> kindFor(ProxyKind kind) {
    if (kind == ProxyKind::HTTP) return Kind::HttpConnect;
    if (kind == ProxyKind::SOCKS5 || kind == ProxyKind::SOCKS5H) return Kind::Socks5;
    return std::nullopt;
}

inline std::string base64(std::string_view input) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((input.size() + 2) / 3 * 4);
    std::size_t i = 0;
    while (i + 2 < input.size()) {
        const unsigned value = (static_cast<unsigned char>(input[i]) << 16) |
                               (static_cast<unsigned char>(input[i + 1]) << 8) |
                               static_cast<unsigned char>(input[i + 2]);
        out.push_back(kAlphabet[(value >> 18) & 63]);
        out.push_back(kAlphabet[(value >> 12) & 63]);
        out.push_back(kAlphabet[(value >> 6) & 63]);
        out.push_back(kAlphabet[value & 63]);
        i += 3;
    }
    if (i < input.size()) {
        const auto a = static_cast<unsigned char>(input[i]);
        const auto b = i + 1 < input.size() ? static_cast<unsigned char>(input[i + 1]) : 0;
        const unsigned value = (a << 16) | (b << 8);
        out.push_back(kAlphabet[(value >> 18) & 63]);
        out.push_back(kAlphabet[(value >> 12) & 63]);
        out.push_back(i + 1 < input.size() ? kAlphabet[(value >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

inline std::string buildHttpConnect(Target const& target, std::string_view user,
                                    std::string_view pass) {
    const auto authority = hostPort(target);
    std::string out = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n";
    if (!user.empty()) {
        std::string credentials(user);
        credentials.push_back(':');
        credentials.append(pass);
        out += "Proxy-Authorization: Basic " + base64(credentials) + "\r\n";
    }
    out += "\r\n";
    return out;
}

enum class HttpHeader {
    Incomplete,
    Tunneled,
    Refused,
};

/// Consumes the proxy's reply to CONNECT one byte at a time. Bytes after the
/// empty line belong to the tunnel, so the caller reads the header a byte at a
/// time and never over-reads.
class HttpConnectParser {
public:
    void reset() { *this = HttpConnectParser{}; }

    HttpHeader feed(std::uint8_t byte) {
        if (++m_fed > kMaxBytes) {
            m_tooLong = true;
            return HttpHeader::Refused;
        }
        if (byte == '\n') {
            const HttpHeader result = finishLine();
            m_line.clear();
            return result;
        }
        if (byte != '\r' && m_line.size() < kMaxLine) m_line.push_back(static_cast<char>(byte));
        return HttpHeader::Incomplete;
    }

    unsigned status() const { return m_status; }
    std::string_view statusLine() const { return m_statusLine; }
    /// The reply exceeded `kMaxBytes` without ending.
    bool tooLong() const { return m_tooLong; }

private:
    static constexpr std::size_t kMaxLine = 256;
    static constexpr std::size_t kMaxBytes = 8192;

    enum class State {
        Status,
        Headers,
        InterimBlank,
    };

    HttpHeader finishLine() {
        if (m_state == State::InterimBlank) {
            m_state = State::Status;
            return HttpHeader::Incomplete;
        }

        if (m_state == State::Status) {
            m_statusLine = m_line;
            if (m_line.size() < 12 || m_line.compare(0, 7, "HTTP/1.") != 0) {
                return HttpHeader::Refused;
            }
            const char hundreds = m_line[9];
            const char tens = m_line[10];
            const char ones = m_line[11];
            if (hundreds < '1' || hundreds > '5' || tens < '0' || tens > '9' || ones < '0' ||
                ones > '9') {
                return HttpHeader::Refused;
            }
            m_status = static_cast<unsigned>((hundreds - '0') * 100 + (tens - '0') * 10 +
                                             (ones - '0'));
            if (m_status >= 200 && m_status < 300) {
                m_state = State::Headers;
                return HttpHeader::Incomplete;
            }
            if (m_status >= 100 && m_status < 200) {
                m_state = State::InterimBlank;
                return HttpHeader::Incomplete;
            }
            return HttpHeader::Refused;
        }

        if (m_line.empty()) return HttpHeader::Tunneled;
        return HttpHeader::Incomplete;
    }

    std::string m_line;
    std::string m_statusLine;
    State m_state = State::Status;
    unsigned m_status = 0;
    std::size_t m_fed = 0;
    bool m_tooLong = false;
};

// SOCKS5 (RFC 1928), optionally with username/password authentication (RFC 1929).

/// Offers no-authentication and, when credentials exist, username/password.
inline std::vector<std::uint8_t> socks5Greeting(bool withAuth) {
    if (withAuth) return {0x05, 0x02, 0x00, 0x02};
    return {0x05, 0x01, 0x00};
}

/// A method the server picks that we did not offer ends the exchange.
inline bool socks5MethodAllowed(std::uint8_t method, bool withAuth) {
    if (method == 0x00) return true;
    return method == 0x02 && withAuth;
}

inline std::vector<std::uint8_t> socks5Auth(std::string_view user, std::string_view pass) {
    std::vector<std::uint8_t> out;
    out.push_back(0x01);
    out.push_back(static_cast<std::uint8_t>(user.size()));
    out.insert(out.end(), user.begin(), user.end());
    out.push_back(static_cast<std::uint8_t>(pass.size()));
    out.insert(out.end(), pass.begin(), pass.end());
    return out;
}

inline std::vector<std::uint8_t> socks5Connect(Target const& target) {
    std::vector<std::uint8_t> out{0x05, 0x01, 0x00};
    const std::size_t length = target.family == Family::IPv4 ? 4 : 16;
    out.push_back(target.family == Family::IPv4 ? 0x01 : 0x04);
    out.insert(out.end(), target.bytes.begin(), target.bytes.begin() + length);
    out.push_back(static_cast<std::uint8_t>(target.port >> 8));
    out.push_back(static_cast<std::uint8_t>(target.port & 0xFF));
    return out;
}

/// Size of the reply that follows the 4-byte header (version, reply, reserved,
/// address type), including the port. Domain names need their length byte
/// first and are not something a reply to an IP request should contain.
inline std::optional<std::size_t> socks5ReplyTailSize(std::uint8_t addressType) {
    if (addressType == 0x01) return 4 + 2;
    if (addressType == 0x04) return 16 + 2;
    return std::nullopt;
}

inline bool socks5ReplySucceeded(std::uint8_t reply) { return reply == 0x00; }

// SOCKS5 UDP ASSOCIATE (RFC 1928 section 7).

/// The UDP ASSOCIATE request. The client sends no destination, so all fields
/// are zero; the association is created with the address type the reply uses.
inline std::vector<std::uint8_t> socks5UdpAssociate() {
    return {0x05, 0x03, 0x00, 0x01, 0, 0, 0, 0, 0, 0};
}

/// A parsed SOCKS5 reply with an IP address (UDP ASSOCIATE and replies to it).
struct Socks5Reply {
    std::uint8_t reply = 0;
    std::uint8_t addressType = 0;
    Target bound{};
};

/// Parses the reply that follows the 2-byte version and reply codes.
/// Returns std::nullopt on a malformed or domain-typed reply.
inline std::optional<Socks5Reply> parseSocks5Reply(const std::uint8_t* data, std::size_t size) {
    if (size < 4) return std::nullopt;
    if (data[0] != 0x05) return std::nullopt;
    Socks5Reply out;
    out.reply = data[1];
    out.addressType = data[3];
    if (data[3] == 0x01 && size >= 10) {
        out.bound.family = Family::IPv4;
        std::copy(data + 4, data + 8, out.bound.bytes.begin());
        out.bound.port = static_cast<std::uint16_t>((data[8] << 8) | data[9]);
        return out;
    }
    if (data[3] == 0x04 && size >= 22) {
        out.bound.family = Family::IPv6;
        std::copy(data + 4, data + 20, out.bound.bytes.begin());
        out.bound.port = static_cast<std::uint16_t>((data[20] << 8) | data[21]);
        return out;
    }
    return std::nullopt;
}

/// Wraps one datagram for a SOCKS5 UDP association. The header is the RFC 1928
/// UDP request header: reserved (two zero bytes), fragment (zero, no
/// fragmentation), address type and destination, then the payload.
inline std::vector<std::uint8_t> socks5UdpWrap(Target const& destination,
                                                const std::uint8_t* payload,
                                                std::size_t size) {
    std::vector<std::uint8_t> out;
    const std::size_t addressSize = destination.family == Family::IPv4 ? 4 : 16;
    out.reserve(4 + addressSize + 2 + size);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0); // fragment: standalone
    out.push_back(destination.family == Family::IPv4 ? 0x01 : 0x04);
    out.insert(out.end(), destination.bytes.begin(), destination.bytes.begin() + addressSize);
    out.push_back(static_cast<std::uint8_t>(destination.port >> 8));
    out.push_back(static_cast<std::uint8_t>(destination.port & 0xFF));
    out.insert(out.end(), payload, payload + size);
    return out;
}

/// A datagram read from a SOCKS5 UDP association: the sender and its payload.
/// The payload points into the buffer passed to unwrap.
struct Socks5Datagram {
    Target sender{};
    std::size_t payloadOffset = 0;
};

/// Reads the header of a datagram from the association. Fragments and domain
/// addresses are rejected: the client never sends them and cannot reassemble.
inline std::optional<Socks5Datagram> socks5UdpUnwrap(const std::uint8_t* data, std::size_t size) {
    if (size < 4 || data[0] != 0 || data[1] != 0 || data[2] != 0) return std::nullopt;
    Socks5Datagram out;
    if (data[3] == 0x01) {
        if (size < 10) return std::nullopt;
        out.sender.family = Family::IPv4;
        std::copy(data + 4, data + 8, out.sender.bytes.begin());
        out.sender.port = static_cast<std::uint16_t>((data[8] << 8) | data[9]);
        out.payloadOffset = 10;
        return out;
    }
    if (data[3] == 0x04) {
        if (size < 22) return std::nullopt;
        out.sender.family = Family::IPv6;
        std::copy(data + 4, data + 20, out.sender.bytes.begin());
        out.sender.port = static_cast<std::uint16_t>((data[20] << 8) | data[21]);
        out.payloadOffset = 22;
        return out;
    }
    return std::nullopt;
}

} // namespace tunnel
