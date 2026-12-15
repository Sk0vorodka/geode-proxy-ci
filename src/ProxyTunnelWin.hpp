#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include <Windows.h>

#include "ProxyTunnel.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Windows side of the proxy tunnel. A stream socket is connected to the
/// proxy instead of its destination and the proxy is asked to relay, so the
/// caller keeps the same socket handle and notices nothing but the extra round
/// trips. Works for blocking and non-blocking sockets alike and never changes
/// the blocking mode: every read and write is preceded by a timed `select`.
namespace tunnelwin {

using tunnel::Deadline;

struct Proxy {
    tunnel::Kind kind = tunnel::Kind::HttpConnect;
    sockaddr_storage address{};
    int addressLength = 0;
    std::string username;
    std::string password;
};

inline bool sameTarget(tunnel::Target const& a, tunnel::Target const& b) {
    const std::size_t length = a.family == tunnel::Family::IPv4 ? 4 : 16;
    return a.family == b.family && a.port == b.port &&
           std::memcmp(a.bytes.data(), b.bytes.data(), length) == 0;
}

/// The destination of a `connect` call, when it is an internet address.
inline std::optional<tunnel::Target> targetFrom(const sockaddr* name, int namelen) {
    if (!name || namelen < static_cast<int>(sizeof(name->sa_family))) return std::nullopt;

    tunnel::Target target;
    if (name->sa_family == AF_INET && namelen >= static_cast<int>(sizeof(sockaddr_in))) {
        const auto* address = reinterpret_cast<const sockaddr_in*>(name);
        std::memcpy(target.bytes.data(), &address->sin_addr, 4);
        target.port = ntohs(address->sin_port);
        return target;
    }
    if (name->sa_family == AF_INET6 && namelen >= static_cast<int>(sizeof(sockaddr_in6))) {
        const auto* address = reinterpret_cast<const sockaddr_in6*>(name);
        std::memcpy(target.bytes.data(), &address->sin6_addr, 16);
        target.port = ntohs(address->sin6_port);

        // An IPv4 address reached over a dual-stack socket is reported as
        // plain IPv4: proxies do not all accept the mapped form.
        if (tunnel::isIpv4Mapped(target.bytes.data())) {
            std::memmove(target.bytes.data(), target.bytes.data() + 12, 4);
            std::memset(target.bytes.data() + 4, 0, 12);
            return target;
        }
        target.family = tunnel::Family::IPv6;
        return target;
    }
    return std::nullopt;
}

/// The inverse of `targetFrom`.
inline sockaddr_storage toSockaddr(tunnel::Target const& target, int& length) {
    sockaddr_storage storage{};
    if (target.family == tunnel::Family::IPv4) {
        auto* address = reinterpret_cast<sockaddr_in*>(&storage);
        address->sin_family = AF_INET;
        address->sin_port = htons(target.port);
        std::memcpy(&address->sin_addr, target.bytes.data(), 4);
        length = sizeof(sockaddr_in);
    } else {
        auto* address = reinterpret_cast<sockaddr_in6*>(&storage);
        address->sin6_family = AF_INET6;
        address->sin6_port = htons(target.port);
        std::memcpy(&address->sin6_addr, target.bytes.data(), 16);
        length = sizeof(sockaddr_in6);
    }
    return storage;
}

/// Fills in the proxy's address from an IP literal or a host name. Resolving a
/// name blocks, so this belongs where the settings are read, not in the
/// `connect` detour.
inline bool resolveProxyAddress(Proxy& proxy, std::string const& host, std::uint16_t port,
                                std::string& error) {
    std::memset(&proxy.address, 0, sizeof(proxy.address));
    proxy.addressLength = 0;

    if (const auto literal = tunnel::parseIpv4(host)) {
        auto* address = reinterpret_cast<sockaddr_in*>(&proxy.address);
        address->sin_family = AF_INET;
        address->sin_port = htons(port);
        std::memcpy(&address->sin_addr, literal->data(), literal->size());
        proxy.addressLength = sizeof(sockaddr_in);
        return true;
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* list = nullptr;
    const int result = getaddrinfo(host.c_str(), nullptr, &hints, &list);
    if (result != 0) {
        error = "cannot resolve the proxy address (getaddrinfo " + std::to_string(result) + ")";
        return false;
    }

    // IPv4 is preferred: it is what most proxies listen on.
    for (int attempt = 0; attempt < 2 && proxy.addressLength == 0; ++attempt) {
        for (const addrinfo* entry = list; entry; entry = entry->ai_next) {
            if (entry->ai_family != (attempt == 0 ? AF_INET : AF_INET6)) continue;
            if (!entry->ai_addr || entry->ai_addrlen > sizeof(proxy.address)) continue;
            std::memcpy(&proxy.address, entry->ai_addr, entry->ai_addrlen);
            proxy.addressLength = entry->ai_addrlen;
            break;
        }
    }
    freeaddrinfo(list);

    if (proxy.addressLength == 0) {
        error = "the proxy address has no IP addresses";
        return false;
    }
    if (proxy.address.ss_family == AF_INET) {
        reinterpret_cast<sockaddr_in*>(&proxy.address)->sin_port = htons(port);
    } else {
        reinterpret_cast<sockaddr_in6*>(&proxy.address)->sin6_port = htons(port);
    }
    return true;
}

/// Address family the socket was created with. `getsockname` cannot be used:
/// it fails on a socket that was neither bound nor connected.
inline int socketFamily(SOCKET socket) {
    WSAPROTOCOL_INFOW info{};
    int length = sizeof(info);
    if (getsockopt(socket, SOL_SOCKET, SO_PROTOCOL_INFOW, reinterpret_cast<char*>(&info),
                   &length) == SOCKET_ERROR) {
        return AF_UNSPEC;
    }
    return info.iAddressFamily;
}

/// Address family of a stream or datagram socket.
inline int socketType(SOCKET socket) {
    int type = 0;
    int length = sizeof(type);
    if (getsockopt(socket, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &length) ==
        SOCKET_ERROR) {
        return 0;
    }
    return type;
}

/// The proxy's address as seen from `socket`: an IPv4 proxy is expressed in
/// IPv4-mapped form on a dual-stack IPv6 socket. False when the socket cannot
/// reach the proxy at all.
inline bool proxyAddressFor(SOCKET socket, Proxy const& proxy, sockaddr_storage& address,
                            int& length) {
    const int family = socketFamily(socket);
    if (family == AF_UNSPEC) return false;

    if (family == proxy.address.ss_family) {
        address = proxy.address;
        length = proxy.addressLength;
        return true;
    }
    if (family == AF_INET6 && proxy.address.ss_family == AF_INET) {
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(&proxy.address);
        auto* mapped = reinterpret_cast<sockaddr_in6*>(&address);
        std::memset(&address, 0, sizeof(address));
        mapped->sin6_family = AF_INET6;
        mapped->sin6_port = v4->sin_port;
        mapped->sin6_addr.s6_addr[10] = 0xff;
        mapped->sin6_addr.s6_addr[11] = 0xff;
        std::memcpy(&mapped->sin6_addr.s6_addr[12], &v4->sin_addr, 4);
        length = sizeof(sockaddr_in6);
        return true;
    }
    return false;
}

/// Whether a `connect`/`sendto` call with these arguments should go through
/// the proxy. `requiredType` is SOCK_STREAM or SOCK_DGRAM.
inline bool shouldTunnel(SOCKET socket, const sockaddr* name, int namelen, Proxy const& proxy,
                         char const*& reason, int requiredType = SOCK_STREAM) {
    const auto target = targetFrom(name, namelen);
    if (!target) {
        reason = "not an internet socket";
        return false;
    }

    int type = 0;
    int typeLength = sizeof(type);
    if (getsockopt(socket, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &typeLength) ==
            SOCKET_ERROR ||
        type != requiredType) {
        reason = requiredType == SOCK_STREAM ? "not a stream socket" : "not a datagram socket";
        return false;
    }

    if (proxy.addressLength != 0) {
        const auto own = targetFrom(reinterpret_cast<const sockaddr*>(&proxy.address),
                                    proxy.addressLength);
        if (own && sameTarget(*target, *own)) {
            reason = "the proxy itself";
            return false;
        }
    }

    // Loopback and private addresses are unreachable for a remote proxy.
    if (!tunnel::isPublic(*target)) {
        reason = "a private address";
        return false;
    }

    sockaddr_storage address{};
    int length = 0;
    if (!proxyAddressFor(socket, proxy, address, length)) {
        reason = "the proxy has another address family";
        return false;
    }
    return true;
}

inline void closeSocket(SOCKET socket) { ::closesocket(socket); }

/// A new TCP socket of the given address family (AF_INET or AF_INET6), or
/// INVALID_SOCKET.
inline SOCKET createTcpSocket(int family) {
    return ::socket(family, SOCK_STREAM, IPPROTO_TCP);
}

inline bool setNonBlocking(SOCKET socket, bool on) {
    u_long mode = on ? 1 : 0;
    return ioctlsocket(socket, FIONBIO, &mode) == 0;
}

/// Calls `connect` once and reports the error text on failure.
inline bool connectRaw(SOCKET socket, const sockaddr* address, int length, std::string& error) {
    if (::connect(socket, address, length) == SOCKET_ERROR) {
        error = "cannot connect (WSA " + std::to_string(WSAGetLastError()) + ")";
        return false;
    }
    return true;
}

/// Maps a sockaddr for a socket of `socket`: an IPv4 address on a dual-stack
/// IPv6 socket is turned into IPv4-mapped form, which is what such a socket
/// accepts. False when the socket cannot reach that address family.
inline bool mapAddressForSocket(SOCKET socket, sockaddr_storage const& in, int inLength,
                                sockaddr_storage& out, int& outLength) {
    const int family = socketFamily(socket);
    if (family == AF_UNSPEC) return false;
    if (family == in.ss_family) {
        out = in;
        outLength = inLength;
        return true;
    }
    if (family == AF_INET6 && in.ss_family == AF_INET) {
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(&in);
        auto* mapped = reinterpret_cast<sockaddr_in6*>(&out);
        std::memset(&out, 0, sizeof(out));
        mapped->sin6_family = AF_INET6;
        mapped->sin6_port = v4->sin_port;
        mapped->sin6_addr.s6_addr[10] = 0xff;
        mapped->sin6_addr.s6_addr[11] = 0xff;
        std::memcpy(&mapped->sin6_addr.s6_addr[12], &v4->sin_addr, 4);
        outLength = sizeof(sockaddr_in6);
        return true;
    }
    return false;
}

/// A tunnel target as a sockaddr for `socket` (mapped when needed).
inline bool mapTargetForSocket(SOCKET socket, tunnel::Target const& target,
                               sockaddr_storage& out, int& outLength) {
    int rawLength = 0;
    const sockaddr_storage raw = toSockaddr(target, rawLength);
    return mapAddressForSocket(socket, raw, rawLength, out, outLength);
}

/// Waits until the socket can be read or written, or a pending connection
/// attempt on it has finished either way. False when nothing happened before
/// the deadline.
inline bool waitSocket(SOCKET socket, bool write, Deadline& deadline) {
    for (;;) {
        if (deadline.expired()) return false;
        const int remaining = deadline.remainingMs();
        timeval timeout{};
        timeout.tv_sec = static_cast<long>(remaining / 1000);
        timeout.tv_usec = static_cast<long>((remaining % 1000) * 1000);

        fd_set ready;
        fd_set failed;
        FD_ZERO(&ready);
        FD_ZERO(&failed);
        FD_SET(socket, &ready);
        FD_SET(socket, &failed);
        const int count =
            select(0, write ? nullptr : &ready, write ? &ready : nullptr, &failed, &timeout);
        if (count == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEINTR) continue;
            return false;
        }
        return count > 0;
    }
}

inline int socketError(SOCKET socket) {
    int error = 0;
    int length = sizeof(error);
    if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) ==
        SOCKET_ERROR) {
        return WSAGetLastError();
    }
    return error;
}

/// Sends everything, waiting for the socket to take more when it is full.
inline bool sendAll(SOCKET socket, const std::uint8_t* data, std::size_t size, Deadline& deadline) {
    std::size_t sent = 0;
    while (sent < size) {
        if (!waitSocket(socket, true, deadline)) return false;
        const int result = send(socket, reinterpret_cast<const char*>(data + sent),
                                static_cast<int>(size - sent), 0);
        if (result == 0) return false;
        if (result > 0) {
            sent += static_cast<std::size_t>(result);
        } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
            return false;
        }
    }
    return true;
}

inline bool sendAll(SOCKET socket, const std::vector<std::uint8_t>& data, Deadline& deadline) {
    return sendAll(socket, data.data(), data.size(), deadline);
}

inline bool sendAll(SOCKET socket, std::string_view data, Deadline& deadline) {
    return sendAll(socket, reinterpret_cast<const std::uint8_t*>(data.data()), data.size(),
                   deadline);
}

/// Reads what is available and returns the amount, or 0 when the peer closed
/// the connection or nothing arrived before the deadline.
inline std::size_t receiveSome(SOCKET socket, std::uint8_t* buffer, std::size_t size,
                               Deadline& deadline) {
    for (;;) {
        if (!waitSocket(socket, false, deadline)) return 0;
        const int result = recv(socket, reinterpret_cast<char*>(buffer), static_cast<int>(size), 0);
        if (result > 0) return static_cast<std::size_t>(result);

        // Readable and still "try again" is rare; the data is simply late.
        if (result == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) continue;
        return 0; // Closed by the peer or failed.
    }
}

inline bool receiveExact(SOCKET socket, std::uint8_t* buffer, std::size_t size, Deadline& deadline) {
    std::size_t total = 0;
    while (total < size) {
        const std::size_t got = receiveSome(socket, buffer + total, size - total, deadline);
        if (got == 0) return false;
        total += got;
    }
    return true;
}

inline bool exchangeHttpConnect(SOCKET socket, tunnel::Target const& target, Proxy const& proxy,
                                Deadline& deadline, std::string& error) {
    if (!sendAll(socket, tunnel::buildHttpConnect(target, proxy.username, proxy.password),
                 deadline)) {
        error = "the proxy stopped accepting the CONNECT request";
        return false;
    }

    // One byte at a time: anything after the header belongs to the tunnel.
    tunnel::HttpConnectParser parser;
    while (!deadline.expired()) {
        std::uint8_t byte = 0;
        if (!receiveExact(socket, &byte, 1, deadline)) {
            error = "the proxy closed the connection instead of replying to CONNECT";
            return false;
        }
        switch (parser.feed(byte)) {
            case tunnel::HttpHeader::Tunneled:
                return true;
            case tunnel::HttpHeader::Refused:
                error = parser.tooLong() ? "the proxy's reply to CONNECT never ended"
                                         : "the proxy refused CONNECT: " +
                                               std::string(parser.statusLine());
                return false;
            case tunnel::HttpHeader::Incomplete:
                break;
        }
    }
    error = "the proxy did not finish replying to CONNECT in time";
    return false;
}

/// Connects `socket` to the proxy's address. Works for blocking and
/// non-blocking sockets; one attempt is bounded by `deadline`.
inline bool connectSocketToProxy(SOCKET socket, sockaddr_storage const& address, int length,
                                 Deadline& deadline, std::string& error) {
    if (::connect(socket, reinterpret_cast<const sockaddr*>(&address), length) == SOCKET_ERROR) {
        // A non-blocking socket reports an unfinished connection this way.
        const int code = WSAGetLastError();
        if (code != WSAEWOULDBLOCK) {
            error = "cannot connect to the proxy (WSA " + std::to_string(code) + ")";
            return false;
        }
        for (;;) {
            if (!waitSocket(socket, true, deadline)) {
                error = "timed out connecting to the proxy";
                return false;
            }
            const int pending = socketError(socket);
            // Windows reports a socket as writable before its connection is
            // finished, so keep waiting instead of trusting `select`.
            if (pending == WSAEWOULDBLOCK) {
                ::Sleep(2);
                continue;
            }
            if (pending != 0) {
                error = "cannot connect to the proxy (WSA " + std::to_string(pending) + ")";
                return false;
            }
            break;
        }
    }
    return true;
}

/// Performs the greeting and authentication of a SOCKS5 connection. The same
/// exchange precedes CONNECT and UDP ASSOCIATE.
inline bool socks5Handshake(SOCKET socket, Proxy const& proxy, Deadline& deadline,
                            std::string& error) {
    const bool withAuth = !proxy.username.empty();
    if (!sendAll(socket, tunnel::socks5Greeting(withAuth), deadline)) {
        error = "the proxy stopped accepting the SOCKS5 greeting";
        return false;
    }

    std::uint8_t greeting[2] = {};
    if (!receiveExact(socket, greeting, sizeof(greeting), deadline)) {
        error = "the proxy closed the connection instead of replying to the SOCKS5 greeting";
        return false;
    }
    if (greeting[0] != 0x05) {
        error = "the proxy is not speaking SOCKS5";
        return false;
    }
    if (!tunnel::socks5MethodAllowed(greeting[1], withAuth)) {
        error = "the proxy asked for a SOCKS5 authentication method that was not offered (" +
                std::to_string(greeting[1]) + ")";
        return false;
    }
    if (greeting[1] == 0x02) {
        if (!sendAll(socket, tunnel::socks5Auth(proxy.username, proxy.password), deadline) ||
            !receiveExact(socket, greeting, sizeof(greeting), deadline) || greeting[0] != 0x01) {
            error = "the SOCKS5 username/password exchange failed";
            return false;
        }
        if (greeting[1] != 0x00) {
            error = "the proxy rejected the SOCKS5 username or password";
            return false;
        }
    }
    return true;
}

/// Reads the reply to a SOCKS5 request (CONNECT or UDP ASSOCIATE) and returns
/// the bound address. A refusal is reported as an error.
inline bool socks5ReadReply(SOCKET socket, Deadline& deadline, tunnel::Socks5Reply& reply,
                            std::string& error) {
    std::uint8_t header[4] = {};
    if (!receiveExact(socket, header, sizeof(header), deadline)) {
        error = "the proxy closed the connection instead of replying to the SOCKS5 request";
        return false;
    }
    if (header[0] != 0x05) {
        error = "malformed SOCKS5 reply from the proxy";
        return false;
    }
    const auto tail = tunnel::socks5ReplyTailSize(header[3]);
    if (!tail) {
        error = "unexpected address type in the SOCKS5 reply";
        return false;
    }
    std::vector<std::uint8_t> rest(4 + *tail);
    std::copy(header, header + 4, rest.begin());
    if (!receiveExact(socket, rest.data() + 4, *tail, deadline)) {
        error = "the proxy closed the connection before finishing its SOCKS5 reply";
        return false;
    }
    const auto parsed = tunnel::parseSocks5Reply(rest.data(), rest.size());
    if (!parsed) {
        error = "malformed SOCKS5 reply from the proxy";
        return false;
    }
    reply = *parsed;
    if (!tunnel::socks5ReplySucceeded(reply.reply)) {
        error = "the proxy refused the SOCKS5 request (reply " + std::to_string(reply.reply) + ")";
        return false;
    }
    return true;
}

inline bool exchangeSocks5(SOCKET socket, tunnel::Target const& target, Proxy const& proxy,
                           Deadline& deadline, std::string& error) {
    if (!socks5Handshake(socket, proxy, deadline, error)) return false;
    if (!sendAll(socket, tunnel::socks5Connect(target), deadline)) {
        error = "the proxy stopped accepting the SOCKS5 connect request";
        return false;
    }
    tunnel::Socks5Reply reply;
    if (!socks5ReadReply(socket, deadline, reply, error)) {
        error = "the proxy could not connect to the target (" + error + ")";
        return false;
    }
    return true;
}

constexpr int kConnectTimeoutMs = 7000;
constexpr int kExchangeTimeoutMs = 7000;

/// Opens a SOCKS5 UDP association on `control` (a socket already connected to
/// the proxy) and returns the address the proxy relayed datagrams to. The
/// control socket has to stay open for as long as the association is used.
inline bool startUdpAssociation(SOCKET control, Proxy const& proxy, tunnel::Socks5Reply& reply,
                                std::string& error) {
    Deadline deadline(kExchangeTimeoutMs);
    if (!socks5Handshake(control, proxy, deadline, error)) return false;
    if (!sendAll(control, tunnel::socks5UdpAssociate(), deadline)) {
        error = "the proxy stopped accepting the UDP ASSOCIATE request";
        return false;
    }
    if (!socks5ReadReply(control, deadline, reply, error)) return false;
    // A proxy may report 0.0.0.0 as the relay when it expects the address the
    // client used to reach it; the caller substitutes it.
    return true;
}

/// Connects `socket` to the proxy and makes it relay to `target`. Returns false
/// with a reason when the proxy could not be reached or refused; the socket is
/// then unusable and should be closed by the caller.
inline bool connectThroughProxy(SOCKET socket, tunnel::Target const& target, Proxy const& proxy,
                                std::string& error) {
    sockaddr_storage proxyAddress{};
    int proxyLength = 0;
    if (!proxyAddressFor(socket, proxy, proxyAddress, proxyLength)) {
        error = "the proxy has another address family than this socket";
        return false;
    }

    Deadline connectDeadline(kConnectTimeoutMs);
    if (!connectSocketToProxy(socket, proxyAddress, proxyLength, connectDeadline, error)) {
        return false;
    }

    Deadline exchangeDeadline(kExchangeTimeoutMs);
    if (proxy.kind == tunnel::Kind::Socks5) {
        return exchangeSocks5(socket, target, proxy, exchangeDeadline, error);
    }
    return exchangeHttpConnect(socket, target, proxy, exchangeDeadline, error);
}

/// The headers of a loaded 32/64-bit image, or null when `module` is not one.
inline IMAGE_NT_HEADERS const* imageHeaders(void* module) {
    const auto* base = static_cast<const std::uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    if (nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress == 0) {
        return nullptr;
    }
    return nt;
}

/// Slot in the import address table of `module` through which it calls
/// `functionName` (or `ordinal`, when the name is null) from `dllName`.
inline void** findImportSlot(void* module, char const* dllName, char const* functionName,
                             unsigned short ordinal = 0) {
    auto* base = static_cast<std::uint8_t*>(module);
    const auto* nt = imageHeaders(module);
    if (!nt) return nullptr;

    for (auto* descriptor = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
             base + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
         descriptor->FirstThunk; ++descriptor) {
        if (_stricmp(reinterpret_cast<const char*>(base + descriptor->Name), dllName) != 0) {
            continue;
        }
        // The lookup table names the imports. Without it only the current
        // addresses are left to go by, which `findImportSlotByValue` does.
        if (descriptor->OriginalFirstThunk == 0) continue;

        void** const addresses = reinterpret_cast<void**>(base + descriptor->FirstThunk);
        const auto* lookup =
            reinterpret_cast<const IMAGE_THUNK_DATA*>(base + descriptor->OriginalFirstThunk);
        for (std::size_t i = 0; addresses[i]; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL(lookup[i].u1.Ordinal)) {
                if (!functionName && IMAGE_ORDINAL(lookup[i].u1.Ordinal) == ordinal) {
                    return &addresses[i];
                }
            } else if (functionName) {
                const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                    base + lookup[i].u1.AddressOfData);
                if (std::strcmp(reinterpret_cast<const char*>(byName->Name), functionName) == 0) {
                    return &addresses[i];
                }
            }
        }
    }
    return nullptr;
}

/// Slot in the import address table of `module` that currently holds `target`.
inline void** findImportSlotByValue(void* module, void* target) {
    auto* base = static_cast<std::uint8_t*>(module);
    const auto* nt = imageHeaders(module);
    if (!nt) return nullptr;

    for (auto* descriptor = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
             base + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
         descriptor->FirstThunk; ++descriptor) {
        for (void** slot = reinterpret_cast<void**>(base + descriptor->FirstThunk); *slot;
             ++slot) {
            if (*slot == target) return slot;
        }
    }
    return nullptr;
}

enum class ImportPatch {
    Patched,
    NotFound,
};

/// Makes `module` call `replacement` where it called the named import. When
/// the import table does not name it, the slot holding `current` is used
/// instead. Only a pointer in the module's import table changes; no code is
/// patched, and the store is atomic.
inline ImportPatch replaceImport(void* module, char const* dllName, char const* functionName,
                                 unsigned short ordinal, void* current, void* replacement) {
    void** slot = findImportSlot(module, dllName, functionName, ordinal);
    if (!slot && current) slot = findImportSlotByValue(module, current);
    if (!slot) return ImportPatch::NotFound;

    DWORD oldProtection = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtection)) {
        return ImportPatch::NotFound;
    }
    *slot = replacement;
    DWORD unused = 0;
    VirtualProtect(slot, sizeof(void*), oldProtection, &unused);
    return ImportPatch::Patched;
}

} // namespace tunnelwin
