#pragma once

#include <arpa/inet.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ProxyTunnel.hpp"

/// POSIX side of the proxy tunnel (Android). Same exchange as the Windows one,
/// with the differences of the socket API: errno instead of WSAGetLastError,
/// EINPROGRESS for an unfinished non-blocking connect, and a socket number
/// that doubles as the select() file descriptor.
namespace tunnelposix {

using tunnel::Deadline;

using Socket = int;

struct Proxy {
    tunnel::Kind kind = tunnel::Kind::HttpConnect;
    sockaddr_storage address{};
    socklen_t addressLength = 0;
    std::string username;
    std::string password;
};

inline bool sameTarget(tunnel::Target const& a, tunnel::Target const& b) {
    const std::size_t length = a.family == tunnel::Family::IPv4 ? 4 : 16;
    return a.family == b.family && a.port == b.port &&
           std::memcmp(a.bytes.data(), b.bytes.data(), length) == 0;
}

/// The destination of a `connect` call, when it is an internet address.
inline std::optional<tunnel::Target> targetFrom(const sockaddr* name, socklen_t namelen) {
    if (!name || namelen < sizeof(name->sa_family)) return std::nullopt;

    tunnel::Target target;
    if (name->sa_family == AF_INET && namelen >= sizeof(sockaddr_in)) {
        const auto* address = reinterpret_cast<const sockaddr_in*>(name);
        std::memcpy(target.bytes.data(), &address->sin_addr, 4);
        target.port = ntohs(address->sin_port);
        return target;
    }
    if (name->sa_family == AF_INET6 && namelen >= sizeof(sockaddr_in6)) {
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
inline sockaddr_storage toSockaddr(tunnel::Target const& target, socklen_t& length) {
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
        error = "cannot resolve the proxy address (" + std::string(gai_strerror(result)) + ")";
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

/// Address family the socket was created with.
inline int socketFamily(Socket socket) {
    int family = AF_UNSPEC;
    socklen_t length = sizeof(family);
    if (getsockopt(socket, SOL_SOCKET, SO_DOMAIN, &family, &length) != 0) return AF_UNSPEC;
    return family;
}

/// Socket type (SOCK_STREAM or SOCK_DGRAM), or 0 on failure.
inline int socketType(Socket socket) {
    int type = 0;
    socklen_t length = sizeof(type);
    if (getsockopt(socket, SOL_SOCKET, SO_TYPE, &type, &length) != 0) return 0;
    return type;
}

/// The proxy's address as seen from `socket`: an IPv4 proxy is expressed in
/// IPv4-mapped form on a dual-stack IPv6 socket. False when the socket cannot
/// reach the proxy at all.
inline bool proxyAddressFor(Socket socket, Proxy const& proxy, sockaddr_storage& address,
                            socklen_t& length) {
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

inline void closeSocket(Socket socket) { ::close(socket); }

/// A new TCP socket of the given address family (AF_INET or AF_INET6), or -1.
inline Socket createTcpSocket(int family) {
    return ::socket(family, SOCK_STREAM, IPPROTO_TCP);
}

inline bool setNonBlocking(Socket socket, bool on) {
    const int flags = fcntl(socket, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(socket, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
}

/// Calls `connect` once and reports the error text on failure.
inline bool connectRaw(Socket socket, const sockaddr* address, socklen_t length,
                       std::string& error) {
    if (::connect(socket, address, length) < 0) {
        error = "cannot connect (errno " + std::to_string(errno) + ")";
        return false;
    }
    return true;
}

/// Maps a sockaddr for a socket: an IPv4 address on a dual-stack IPv6 socket
/// is turned into IPv4-mapped form, which is what such a socket accepts.
inline bool mapAddressForSocket(Socket socket, sockaddr_storage const& in, socklen_t inLength,
                                sockaddr_storage& out, socklen_t& outLength) {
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
inline bool mapTargetForSocket(Socket socket, tunnel::Target const& target,
                               sockaddr_storage& out, socklen_t& outLength) {
    socklen_t rawLength = 0;
    const sockaddr_storage raw = toSockaddr(target, rawLength);
    return mapAddressForSocket(socket, raw, rawLength, out, outLength);
}

/// Whether a `connect`/`sendto` call with these arguments should go through
/// the proxy. `requiredType` is SOCK_STREAM or SOCK_DGRAM.
inline bool shouldTunnel(Socket socket, const sockaddr* name, socklen_t namelen,
                         Proxy const& proxy, char const*& reason,
                         int requiredType = SOCK_STREAM) {
    const auto target = targetFrom(name, namelen);
    if (!target) {
        reason = "not an internet socket";
        return false;
    }

    int type = 0;
    socklen_t typeLength = sizeof(type);
    if (getsockopt(socket, SOL_SOCKET, SO_TYPE, &type, &typeLength) < 0 || type != requiredType) {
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
    socklen_t length = 0;
    if (!proxyAddressFor(socket, proxy, address, length)) {
        reason = "the proxy has another address family";
        return false;
    }
    return true;
}

/// Waits until the socket can be read or written, or a pending connection
/// attempt on it has finished either way. False when nothing happened before
/// the deadline.
inline bool waitSocket(Socket socket, bool write, Deadline& deadline) {
    for (;;) {
        if (deadline.expired()) return false;
        const int remaining = deadline.remainingMs();
        timeval timeout{};
        timeout.tv_sec = remaining / 1000;
        timeout.tv_usec = (remaining % 1000) * 1000;

        fd_set ready;
        fd_set failed;
        FD_ZERO(&ready);
        FD_ZERO(&failed);
        FD_SET(socket, &ready);
        FD_SET(socket, &failed);
        const int count = select(socket + 1, write ? nullptr : &ready, write ? &ready : nullptr,
                                 &failed, &timeout);
        if (count < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        return count > 0;
    }
}

inline int socketError(Socket socket) {
    int error = 0;
    socklen_t length = sizeof(error);
    if (getsockopt(socket, SOL_SOCKET, SO_ERROR, &error, &length) < 0) return errno;
    return error;
}

/// `send` without raising SIGPIPE where the platform allows it.
inline constexpr int kSendFlags =
#ifdef MSG_NOSIGNAL
    MSG_NOSIGNAL;
#else
    0;
#endif

inline bool wouldBlock(int error) {
    return error == EAGAIN || error == EWOULDBLOCK;
}

/// Sends everything, waiting for the socket to take more when it is full.
inline bool sendAll(Socket socket, const std::uint8_t* data, std::size_t size,
                    Deadline& deadline) {
    std::size_t sent = 0;
    while (sent < size) {
        if (!waitSocket(socket, true, deadline)) return false;
        const ssize_t result = send(socket, data + sent, size - sent, kSendFlags);
        if (result == 0) return false;
        if (result > 0) {
            sent += static_cast<std::size_t>(result);
        } else if (!wouldBlock(errno)) {
            return false;
        }
    }
    return true;
}

inline bool sendAll(Socket socket, const std::vector<std::uint8_t>& data, Deadline& deadline) {
    return sendAll(socket, data.data(), data.size(), deadline);
}

inline bool sendAll(Socket socket, std::string_view data, Deadline& deadline) {
    return sendAll(socket, reinterpret_cast<const std::uint8_t*>(data.data()), data.size(),
                   deadline);
}

/// Reads what is available and returns the amount, or 0 when the peer closed
/// the connection or nothing arrived before the deadline.
inline std::size_t receiveSome(Socket socket, std::uint8_t* buffer, std::size_t size,
                               Deadline& deadline) {
    for (;;) {
        if (!waitSocket(socket, false, deadline)) return 0;
        const ssize_t result = recv(socket, buffer, size, 0);
        if (result > 0) return static_cast<std::size_t>(result);
        if (result < 0 && (wouldBlock(errno) || errno == EINTR)) continue;
        return 0; // Closed by the peer or failed.
    }
}

inline bool receiveExact(Socket socket, std::uint8_t* buffer, std::size_t size,
                         Deadline& deadline) {
    std::size_t total = 0;
    while (total < size) {
        const std::size_t got = receiveSome(socket, buffer + total, size - total, deadline);
        if (got == 0) return false;
        total += got;
    }
    return true;
}

inline bool exchangeHttpConnect(Socket socket, tunnel::Target const& target, Proxy const& proxy,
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
inline bool connectSocketToProxy(Socket socket, sockaddr_storage const& address, socklen_t length,
                                 Deadline& deadline, std::string& error) {
    if (::connect(socket, reinterpret_cast<const sockaddr*>(&address), length) < 0) {
        // A non-blocking socket reports an unfinished connection this way.
        const int code = errno;
        if (code != EINPROGRESS && code != EALREADY && !wouldBlock(code)) {
            error = "cannot connect to the proxy (errno " + std::to_string(code) + ")";
            return false;
        }
        for (;;) {
            if (!waitSocket(socket, true, deadline)) {
                error = "timed out connecting to the proxy";
                return false;
            }
            const int pending = socketError(socket);
            if (pending == EINPROGRESS || pending == EALREADY || wouldBlock(pending)) continue;
            if (pending != 0) {
                error = "cannot connect to the proxy (errno " + std::to_string(pending) + ")";
                return false;
            }
            break;
        }
    }
    return true;
}

/// Performs the greeting and authentication of a SOCKS5 connection. The same
/// exchange precedes CONNECT and UDP ASSOCIATE.
inline bool socks5Handshake(Socket socket, Proxy const& proxy, Deadline& deadline,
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
inline bool socks5ReadReply(Socket socket, Deadline& deadline, tunnel::Socks5Reply& reply,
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

inline bool exchangeSocks5(Socket socket, tunnel::Target const& target, Proxy const& proxy,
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
/// the proxy) and returns the address the proxy relays datagrams to. The
/// control socket has to stay open for as long as the association is used.
inline bool startUdpAssociation(Socket control, Proxy const& proxy, tunnel::Socks5Reply& reply,
                                std::string& error) {
    Deadline deadline(kExchangeTimeoutMs);
    if (!socks5Handshake(control, proxy, deadline, error)) return false;
    if (!sendAll(control, tunnel::socks5UdpAssociate(), deadline)) {
        error = "the proxy stopped accepting the UDP ASSOCIATE request";
        return false;
    }
    return socks5ReadReply(control, deadline, reply, error);
}

/// Connects `socket` to the proxy and makes it relay to `target`. Returns false
/// with a reason when the proxy could not be reached or refused; the socket is
/// then unusable and should be closed by the caller.
inline bool connectThroughProxy(Socket socket, tunnel::Target const& target, Proxy const& proxy,
                                std::string& error) {
    sockaddr_storage proxyAddress{};
    socklen_t proxyLength = 0;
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

// Import table patching. A mod is an ELF shared object here, so instead of
// Windows' import address table its global offset table is redirected: one
// pointer changes, no code is patched, and only the given module is affected.

#if defined(__LP64__)
inline std::size_t relocationSymbol(ElfW(Xword) info) { return ELF64_R_SYM(info); }
inline unsigned relocationType(ElfW(Xword) info) { return ELF64_R_TYPE(info); }
constexpr unsigned kJumpSlot = R_AARCH64_JUMP_SLOT;
constexpr unsigned kGlobalData = R_AARCH64_GLOB_DAT;
constexpr unsigned kAbsolute = R_AARCH64_ABS64;
#else
inline std::size_t relocationSymbol(ElfW(Xword) info) { return ELF32_R_SYM(info); }
inline unsigned relocationType(ElfW(Xword) info) { return ELF32_R_TYPE(info); }
constexpr unsigned kJumpSlot = R_ARM_JUMP_SLOT;
constexpr unsigned kGlobalData = R_ARM_GLOB_DAT;
constexpr unsigned kAbsolute = R_ARM_ABS32;
#endif

/// The loaded module whose path ends with `name`, as the dynamic linker sees
/// it, or null.
inline void* findLoadedModule(std::string const& name) {
    if (name.empty()) return nullptr;
    struct State {
        std::string const& suffix;
        void* base = nullptr;
    } state{name};

    dl_iterate_phdr(
        +[](dl_phdr_info* info, std::size_t, void* data) -> int {
            auto& state = *static_cast<State*>(data);
            const std::string_view path(info->dlpi_name ? info->dlpi_name : "");
            if (path.size() >= state.suffix.size() &&
                path.compare(path.size() - state.suffix.size(), state.suffix.size(),
                             state.suffix) == 0) {
                state.base = reinterpret_cast<void*>(info->dlpi_addr);
                return 1;
            }
            return 0;
        },
        &state);
    return state.base;
}

/// Raw value of a dynamic section entry of a loaded module. The pointer
/// entries still hold their link-time addresses; the caller adds the module
/// base, as the dynamic linker does for its own fields.
inline std::uintptr_t dynamicEntry(void* module, std::intptr_t tag) {
    const auto* base = static_cast<const std::uint8_t*>(module);
    const auto* header = reinterpret_cast<const ElfW(Ehdr)*>(base);
    const auto* programHeaders = reinterpret_cast<const ElfW(Phdr)*>(base + header->e_phoff);
    for (int i = 0; i < header->e_phnum; ++i) {
        if (programHeaders[i].p_type != PT_DYNAMIC) continue;
        const auto* dynamic = reinterpret_cast<const ElfW(Dyn)*>(base + programHeaders[i].p_vaddr);
        for (; dynamic->d_tag != DT_NULL; ++dynamic) {
            if (dynamic->d_tag == tag) return dynamic->d_un.d_ptr;
        }
    }
    return 0;
}

/// Points the calls of `module` to `symbol` (for example "connect") at
/// `replacement` and returns the previous target, or null when the module does
/// not import it. Only a global offset table entry changes.
inline void* patchImport(void* module, const char* symbol, void* replacement) {
    // No symbol table is anywhere near this big; a larger index is garbage.
    constexpr std::size_t kMaxSymbols = 100000;

    if (!module) return nullptr;
    const auto base = reinterpret_cast<std::uintptr_t>(module);
    const auto symbols = reinterpret_cast<const ElfW(Sym)*>(
        base + dynamicEntry(module, DT_SYMTAB));
    const auto strings = reinterpret_cast<const char*>(
        base + dynamicEntry(module, DT_STRTAB));
    const auto stringsSize = dynamicEntry(module, DT_STRSZ);
    if (!symbols || !strings || !stringsSize) return nullptr;

#if defined(__LP64__)
    using Relocation = ElfW(Rela);
    constexpr std::intptr_t kRelocations = DT_RELA;
    constexpr std::intptr_t kRelocationSize = DT_RELASZ;
#else
    using Relocation = ElfW(Rel);
    constexpr std::intptr_t kRelocations = DT_REL;
    constexpr std::intptr_t kRelocationSize = DT_RELSZ;
#endif

    constexpr std::intptr_t tables[][2] = {{DT_JMPREL, DT_PLTRELSZ},
                                          {kRelocations, kRelocationSize}};
    for (const auto& table : tables) {
        // The PLT relocations are Rela or Rel depending on the architecture.
        if (table[0] == DT_JMPREL &&
            dynamicEntry(module, DT_PLTREL) != static_cast<std::uintptr_t>(kRelocations)) {
            continue;
        }
        const auto entries = base + dynamicEntry(module, table[0]);
        const auto size = dynamicEntry(module, table[1]);
        if (entries == base || !size) continue;

        for (std::uintptr_t offset = 0; offset + sizeof(Relocation) <= size;
             offset += sizeof(Relocation)) {
            const auto* relocation = reinterpret_cast<const Relocation*>(entries + offset);
            const unsigned type = relocationType(relocation->r_info);
            if (type != kJumpSlot && type != kGlobalData && type != kAbsolute) continue;
            const std::size_t index = relocationSymbol(relocation->r_info);
            if (index > kMaxSymbols) continue;
            const ElfW(Sym)& imported = symbols[index];
            if (imported.st_name >= stringsSize) continue;
            if (std::strcmp(strings + imported.st_name, symbol) != 0) continue;

            auto** slot = reinterpret_cast<void**>(base + relocation->r_offset);
            void* previous = *slot;
            const long pageSize = sysconf(_SC_PAGESIZE);
            void* page = reinterpret_cast<void*>(
                reinterpret_cast<std::uintptr_t>(slot) &
                ~static_cast<std::uintptr_t>(pageSize - 1));
            if (mprotect(page, static_cast<std::size_t>(pageSize), PROT_READ | PROT_WRITE) != 0) {
                return nullptr;
            }
            *slot = replacement;
            // The page stays writable: with lazy binding the linker fills in
            // other symbols of the same page later.
            return previous;
        }
    }
    return nullptr;
}

} // namespace tunnelposix
