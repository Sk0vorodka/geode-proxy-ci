#ifdef _WIN32
// winsock2.h has to come before anything that pulls in the older winsock.h.
#include "ProxyTunnelWin.hpp"
#elif defined(__ANDROID__)
#include "ProxyTunnelPosix.hpp"
#include <fcntl.h>
#endif

#include "GlobedConfig.hpp"
#include "ProxyConfig.hpp"
#include "ProxyEnv.hpp"

#include <Geode/Geode.hpp>
#include <Geode/loader/ModEvent.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/web.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

using namespace geode::prelude;

namespace {

constexpr std::string_view kGlobedId = "dankmeme.globed2";

#if defined(_WIN32) || defined(__ANDROID__)
#ifdef _WIN32
namespace tunnelsock = tunnelwin;
using TunnelSocket = SOCKET;
using TunnelLength = int;
#define TUNNEL_CALL WINAPI
constexpr int kUdpFlagsPeek = MSG_PEEK;
#else
namespace tunnelsock = tunnelposix;
using TunnelSocket = tunnelposix::Socket;
using TunnelLength = socklen_t;
#define TUNNEL_CALL
#ifndef MSG_PEEK
#define MSG_PEEK 0x02
#endif
constexpr int kUdpFlagsPeek = MSG_PEEK;
#endif

using TunnelProxy = tunnelsock::Proxy;

/// What the `connect` detour uses, rebuilt whenever the settings are read.
struct TunnelState {
    bool active = false;
    TunnelProxy proxy;
};

std::mutex g_tunnelMutex;
TunnelState g_tunnelState;
bool g_tunnelInstalled = false;

#ifdef _WIN32
constexpr int kShutdownBoth = SD_BOTH;
constexpr int kConnectFailed = SOCKET_ERROR;
constexpr TunnelSocket kInvalidTunnelSocket = INVALID_SOCKET;
inline void setConnectFailedError() { WSASetLastError(WSAECONNREFUSED); }
#else
constexpr int kShutdownBoth = SHUT_RDWR;
constexpr int kConnectFailed = -1;
constexpr TunnelSocket kInvalidTunnelSocket = -1;
inline void setConnectFailedError() { errno = ECONNREFUSED; }
#endif

#ifdef _WIN32
inline long long rawSend(TunnelSocket s, const void* data, std::size_t len, int flags) {
    return ::send(s, static_cast<const char*>(data), static_cast<int>(len), flags);
}
inline long long rawRecv(TunnelSocket s, void* data, std::size_t len, int flags) {
    return ::recv(s, static_cast<char*>(data), static_cast<int>(len), flags);
}
inline long long rawSendTo(TunnelSocket s, const void* data, std::size_t len, int flags,
                           const sockaddr* to, TunnelLength tolen) {
    return ::sendto(s, static_cast<const char*>(data), static_cast<int>(len), flags, to, tolen);
}
inline long long rawRecvFrom(TunnelSocket s, void* data, std::size_t len, int flags, sockaddr* from,
                             TunnelLength* fromlen) {
    return ::recvfrom(s, static_cast<char*>(data), static_cast<int>(len), flags, from, fromlen);
}
#else
inline long long rawSend(TunnelSocket s, const void* data, std::size_t len, int flags) {
    return ::send(s, data, len, flags);
}
inline long long rawRecv(TunnelSocket s, void* data, std::size_t len, int flags) {
    return ::recv(s, data, len, flags);
}
inline long long rawSendTo(TunnelSocket s, const void* data, std::size_t len, int flags,
                           const sockaddr* to, TunnelLength tolen) {
    return ::sendto(s, data, len, flags, to, tolen);
}
inline long long rawRecvFrom(TunnelSocket s, void* data, std::size_t len, int flags, sockaddr* from,
                             TunnelLength* fromlen) {
    return ::recvfrom(s, data, len, flags, from, fromlen);
}
#endif

/// Snapshot of the tunnel settings for one call from the detours.
inline bool tunnelWanted(TunnelProxy& proxy) {
    std::lock_guard<std::mutex> lock(g_tunnelMutex);
    if (!g_tunnelState.active) return false;
    proxy = g_tunnelState.proxy;
    return true;
}

/// One UDP socket connected to a SOCKS5 proxy relay. The association lives as
/// long as the socket: the control connection that created it must stay open.
struct UdpAssociation {
    TunnelSocket control = kInvalidTunnelSocket;
    tunnel::Target relay{};
    /// The socket was connected to the relay by `connect`; datagrams travel
    /// with `send`/`recv`. Otherwise the socket is unconnected and datagrams
    /// use the relay's sockaddr with `sendto`/`recvfrom`.
    bool connectedMode = false;
    std::optional<tunnel::Target> defaultTarget;

    UdpAssociation() = default;
    UdpAssociation(UdpAssociation const&) = delete;
    UdpAssociation& operator=(UdpAssociation const&) = delete;
    ~UdpAssociation() {
        if (control != kInvalidTunnelSocket) {
            tunnelsock::closeSocket(control);
            control = kInvalidTunnelSocket;
        }
    }
};

std::mutex g_udpMutex;
std::unordered_map<TunnelSocket, std::shared_ptr<UdpAssociation>> g_udpAssociations;

/// Throttled warning so a broken proxy does not flood the log.
void warnUdpThrottled(std::string const& message) {
    static std::mutex mutex;
    static auto last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex);
    if (last.time_since_epoch().count() != 0 && now - last < std::chrono::seconds(5)) return;
    last = now;
    log::warn("{}", message);
}

bool isZeroAddress(tunnel::Target const& target) {
    const std::size_t length = target.family == tunnel::Family::IPv4 ? 4 : 16;
    for (std::size_t i = 0; i < length; ++i) {
        if (target.bytes[i] != 0) return false;
    }
    return true;
}

/// Proxy's own address as a target, for comparing and as a relay fallback.
std::optional<tunnel::Target> proxyTargetOf(TunnelProxy const& proxy) {
    if (proxy.addressLength == 0) return std::nullopt;
    return tunnelsock::targetFrom(reinterpret_cast<const sockaddr*>(&proxy.address),
                                  static_cast<TunnelLength>(proxy.addressLength));
}

/// Whether a datagram destination is one the proxy should carry. Private
/// addresses and the proxy itself stay direct.
bool shouldTunnelUdp(tunnel::Target const& target, TunnelProxy const& proxy) {
    if (!tunnel::isPublic(target)) return false;
    const auto own = proxyTargetOf(proxy);
    if (own && tunnelsock::sameTarget(target, *own)) return false;
    return true;
}

std::shared_ptr<UdpAssociation> findUdpAssociation(TunnelSocket socket) {
    std::lock_guard<std::mutex> lock(g_udpMutex);
    auto it = g_udpAssociations.find(socket);
    return it == g_udpAssociations.end() ? nullptr : it->second;
}

void closeUdpAssociation(TunnelSocket socket) {
    std::shared_ptr<UdpAssociation> association;
    {
        std::lock_guard<std::mutex> lock(g_udpMutex);
        auto it = g_udpAssociations.find(socket);
        if (it == g_udpAssociations.end()) return;
        association = std::move(it->second);
        g_udpAssociations.erase(it);
    }
    if (association && association->control != kInvalidTunnelSocket) {
        tunnelsock::closeSocket(association->control);
        association->control = kInvalidTunnelSocket;
    }
}

/// Opens the control connection, asks the proxy for a UDP association and
/// optionally connects the data socket to the relay.
std::shared_ptr<UdpAssociation> openUdpAssociation(
    TunnelSocket data, TunnelProxy const& proxy,
    std::optional<tunnel::Target> const& defaultTarget, bool connectData, std::string& error) {
    if (proxy.kind != tunnel::Kind::Socks5) {
        error = "UDP tunnelling needs a SOCKS5 proxy (SOCKS5 or SOCKS5H), the configured one is HTTP";
        return nullptr;
    }

    const auto started = std::chrono::steady_clock::now();
    const TunnelSocket control = tunnelsock::createTcpSocket(proxy.address.ss_family);
    if (control == kInvalidTunnelSocket) {
        error = "cannot create the control socket";
        return nullptr;
    }
    // Non-blocking: a lost SYN must not pin the caller (and with it an arc
    // worker thread that also runs the game's HTTP requests) until the
    // operating system gives up after about twenty seconds.
    if (!tunnelsock::setNonBlocking(control, true)) {
        tunnelsock::closeSocket(control);
        error = "cannot make the control socket non-blocking";
        return nullptr;
    }
    auto fail = [&](std::string const& why) -> std::shared_ptr<UdpAssociation> {
        tunnelsock::closeSocket(control);
        error = why;
        return nullptr;
    };

    {
        tunnel::Deadline deadline(tunnelsock::kConnectTimeoutMs);
        if (!tunnelsock::connectSocketToProxy(
                control, proxy.address, static_cast<TunnelLength>(proxy.addressLength), deadline,
                error)) {
            return fail(error);
        }
    }

    tunnel::Socks5Reply reply;
    if (!tunnelsock::startUdpAssociation(control, proxy, reply, error)) {
        return fail(error);
    }

    tunnel::Target relay = reply.bound;
    if (isZeroAddress(relay)) {
        // Some proxies report 0.0.0.0 and expect the client to use the address
        // it reached the proxy by.
        const auto own = proxyTargetOf(proxy);
        if (!own) return fail("the proxy returned an empty relay address");
        relay = *own;
    }

    if (connectData) {
        // The data socket has to talk to the relay. Re-map the relay address
        // to the socket's family the same way the TCP tunnel maps the proxy.
        sockaddr_storage relayAddress{};
        TunnelLength relayLength = 0;
        if (!tunnelsock::mapTargetForSocket(data, relay, relayAddress, relayLength)) {
            return fail("the proxy's relay address has another address family than the UDP socket");
        }
        if (!tunnelsock::connectRaw(data, reinterpret_cast<const sockaddr*>(&relayAddress),
                                    relayLength, error)) {
            return fail("cannot connect the UDP socket to the proxy relay: " + error);
        }
    }

    auto association = std::make_shared<UdpAssociation>();
    association->control = control;
    association->relay = relay;
    association->connectedMode = connectData;
    association->defaultTarget = defaultTarget;
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - started)
                                  .count();
    log::info("UDP tunnel through the proxy established in {} ms (relay {})", milliseconds,
              tunnel::hostPort(relay));
    return association;
}

/// Sends one datagram through an existing association. Returns the number of
/// payload bytes on success or a negative OS error code.
long long sendThroughAssociation(TunnelSocket socket, UdpAssociation const& association,
                                 void const* data, std::size_t len, int flags,
                                 tunnel::Target const& target) {
    const auto wrapped = tunnel::socks5UdpWrap(target, static_cast<const std::uint8_t*>(data), len);
    if (association.connectedMode) {
        const long long sent = rawSend(socket, wrapped.data(), wrapped.size(), flags);
        return sent < 0 ? sent : static_cast<long long>(len);
    }
    sockaddr_storage relayAddress{};
    TunnelLength relayLength = 0;
    if (!tunnelsock::mapTargetForSocket(socket, association.relay, relayAddress, relayLength)) {
        setConnectFailedError();
        return kConnectFailed;
    }
    const long long sent = rawSendTo(socket, wrapped.data(), wrapped.size(), flags,
                                     reinterpret_cast<const sockaddr*>(&relayAddress), relayLength);
    return sent < 0 ? sent : static_cast<long long>(len);
}

/// Receives one datagram, unwrapping the SOCKS5 header. `from`/`fromlen` are
/// the caller's `recvfrom` outputs and may be null for connected sockets.
long long recvThroughAssociation(TunnelSocket socket, UdpAssociation const& association,
                                 void* buffer, std::size_t len, int flags, sockaddr* from,
                                 TunnelLength* fromlen) {
    const bool wantSender = from != nullptr && fromlen != nullptr;
    const bool peek = (flags & kUdpFlagsPeek) != 0;
    std::vector<std::uint8_t> datagram(65536 + 64);
    for (;;) {
        long long got = 0;
        if (wantSender) {
            sockaddr_storage rawFrom{};
            TunnelLength rawFromLength = sizeof(rawFrom);
            got = rawRecvFrom(socket, datagram.data(), datagram.size(), flags,
                              reinterpret_cast<sockaddr*>(&rawFrom), &rawFromLength);
        } else {
            got = rawRecv(socket, datagram.data(), datagram.size(), flags);
        }
        if (got <= 0) return got;

        const auto parsed =
            tunnel::socks5UdpUnwrap(datagram.data(), static_cast<std::size_t>(got));
        if (!parsed) {
            // A peek cannot discard a stray datagram, so it has to fail.
            if (peek) return -1;
            continue; // not a datagram from the relay; drop it
        }

        const std::size_t payload = static_cast<std::size_t>(got) - parsed->payloadOffset;
        const std::size_t copyLen = std::min(payload, len);
        if (copyLen > 0) std::memcpy(buffer, datagram.data() + parsed->payloadOffset, copyLen);

        if (wantSender) {
            sockaddr_storage mapped{};
            TunnelLength mappedLength = 0;
            if (tunnelsock::mapTargetForSocket(socket, parsed->sender, mapped, mappedLength)) {
                const TunnelLength copySize =
                    std::min<TunnelLength>(*fromlen, mappedLength);
                std::memcpy(from, &mapped, static_cast<std::size_t>(copySize));
                *fromlen = mappedLength;
            } else {
                *fromlen = 0;
            }
        }
        return static_cast<long long>(copyLen);
    }
}

/// Handles `connect` for UDP sockets: opens the association and points the
/// socket at the relay. Returns a non-negative value on success.
long long udpConnect(TunnelSocket socket, const sockaddr* name, TunnelLength namelen,
                     TunnelProxy const& proxy) {
    // Disconnect (AF_UNSPEC) or an address that is not an internet target.
    const auto target = tunnelsock::targetFrom(name, namelen);
    if (!target) {
        closeUdpAssociation(socket);
        return ::connect(socket, name, namelen);
    }

    if (!shouldTunnelUdp(*target, proxy)) {
        closeUdpAssociation(socket);
        return ::connect(socket, name, namelen);
    }

    if (proxy.kind != tunnel::Kind::Socks5) {
        warnUdpThrottled(
            "UDP cannot be tunnelled: it needs a SOCKS5 or SOCKS5H proxy; the configured proxy is "
            "HTTP, so UDP connections to public addresses fail while tunnelling is on");
        closeUdpAssociation(socket);
        setConnectFailedError();
        return kConnectFailed;
    }

    if (auto existing = findUdpAssociation(socket)) {
        if (existing->connectedMode && existing->defaultTarget &&
            tunnelsock::sameTarget(*existing->defaultTarget, *target)) {
            return 0; // already connected to the relay for this destination
        }
        closeUdpAssociation(socket);
    }

    std::string error;
    auto association = openUdpAssociation(socket, proxy, *target, true, error);
    if (!association) {
        log::warn("UDP tunnel to {} failed: {}", tunnel::hostPort(*target), error);
        setConnectFailedError();
        return kConnectFailed;
    }
    {
        std::lock_guard<std::mutex> lock(g_udpMutex);
        g_udpAssociations[socket] = std::move(association);
    }
    return 0;
}

/// Handles `send` (to == null) and `sendto`.
long long udpSend(TunnelSocket socket, void const* data, std::size_t len, int flags,
                  const sockaddr* to, TunnelLength tolen) {
    if (auto association = findUdpAssociation(socket)) {
        std::optional<tunnel::Target> target;
        if (to && tolen > 0) target = tunnelsock::targetFrom(to, tolen);
        if (!target) {
            if (!association->defaultTarget) return rawSend(socket, data, len, flags);
            target = *association->defaultTarget;
        }
        return sendThroughAssociation(socket, *association, data, len, flags, *target);
    }

    const bool hasDestination = to && tolen > 0;
    TunnelProxy proxy;
    const bool wanted = tunnelWanted(proxy);
    const bool canTunnel = wanted && hasDestination && proxy.kind == tunnel::Kind::Socks5;
    const auto target = canTunnel ? tunnelsock::targetFrom(to, tolen) : std::nullopt;

    if (!canTunnel || !target || !shouldTunnelUdp(*target, proxy)) {
        if (wanted && hasDestination && proxy.kind != tunnel::Kind::Socks5) {
            const auto dest = tunnelsock::targetFrom(to, tolen);
            if (dest && tunnel::isPublic(*dest)) {
                warnUdpThrottled(
                    "UDP cannot be tunnelled: it needs a SOCKS5 or SOCKS5H proxy; the configured "
                    "proxy is HTTP, so UDP connections to public addresses fail while tunnelling "
                    "is on");
                setConnectFailedError();
                return kConnectFailed;
            }
        }
        if (!hasDestination) return rawSend(socket, data, len, flags);
        return rawSendTo(socket, data, len, flags, to, tolen);
    }

    std::string error;
    auto created = openUdpAssociation(socket, proxy, std::nullopt, false, error);
    if (!created) {
        log::warn("UDP tunnel to {} failed: {}", tunnel::hostPort(*target), error);
        setConnectFailedError();
        return kConnectFailed;
    }
    std::shared_ptr<UdpAssociation> association;
    {
        std::lock_guard<std::mutex> lock(g_udpMutex);
        auto [it, inserted] = g_udpAssociations.emplace(socket, created);
        association = it->second;
    }
    return sendThroughAssociation(socket, *association, data, len, flags, *target);
}

/// Handles `recv` (from == null) and `recvfrom`.
long long udpRecv(TunnelSocket socket, void* buffer, std::size_t len, int flags, sockaddr* from,
                  TunnelLength* fromlen) {
    if (auto association = findUdpAssociation(socket)) {
        return recvThroughAssociation(socket, *association, buffer, len, flags, from, fromlen);
    }
    return (from && fromlen) ? rawRecvFrom(socket, buffer, len, flags, from, fromlen)
                             : rawRecv(socket, buffer, len, flags);
}

/// Stands in for `connect`: on Windows Globed's import of it is redirected,
/// on Android its global offset table entry.
int TUNNEL_CALL tunneledConnect(TunnelSocket socket, const sockaddr* name, TunnelLength namelen) {
    TunnelProxy proxy;
    const bool wanted = tunnelWanted(proxy);
    if (wanted) {
        try {
            if (tunnelsock::socketType(socket) == SOCK_DGRAM) {
                const long long result = udpConnect(socket, name, namelen, proxy);
                if (result < 0) return kConnectFailed;
                return static_cast<int>(result);
            }
        } catch (std::exception const& e) {
            log::warn("UDP tunnel error: {}", e.what());
            setConnectFailedError();
            return kConnectFailed;
        } catch (...) {
            setConnectFailedError();
            return kConnectFailed;
        }
    }

    std::optional<tunnel::Target> target;
    const char* reason = "tunnelling is off";
    if (wanted) {
        target = tunnelsock::targetFrom(name, namelen);
        if (!target) {
            reason = "not an internet socket";
        } else if (tunnelsock::shouldTunnel(socket, name, namelen, proxy, reason)) {
            std::string error;
            bool connected = false;
            const auto started = std::chrono::steady_clock::now();
            try {
                connected = tunnelsock::connectThroughProxy(socket, *target, proxy, error);
            } catch (std::exception const& e) {
                error = e.what();
            } catch (...) {
                error = "unknown error";
            }
            const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - started)
                                          .count();

            if (connected) {
                log::info("Tunnel to {} through the proxy established in {} ms",
                          tunnel::hostPort(*target), milliseconds);
                return 0;
            }

            log::warn("Tunnel to {} failed in {} ms: {}", tunnel::hostPort(*target),
                      milliseconds, error);
            // The socket leads to the proxy or nowhere, so it cannot become a
            // direct connection: report a failure and let the caller retry.
            ::shutdown(socket, kShutdownBoth);
            setConnectFailedError();
            return kConnectFailed;
        }
    }

    if (wanted) log::debug("Connecting directly ({})", reason);
    return ::connect(socket, name, namelen);
}

#ifdef _WIN32
int WINAPI tunneledSend(SOCKET s, const char* buf, int len, int flags) {
    try {
        return static_cast<int>(udpSend(s, buf, len > 0 ? static_cast<std::size_t>(len) : 0, flags,
                                        nullptr, 0));
    } catch (...) {
        WSASetLastError(WSAENOBUFS);
        return SOCKET_ERROR;
    }
}

int WINAPI tunneledRecv(SOCKET s, char* buf, int len, int flags) {
    try {
        return static_cast<int>(udpRecv(s, buf, len > 0 ? static_cast<std::size_t>(len) : 0, flags,
                                        nullptr, nullptr));
    } catch (...) {
        WSASetLastError(WSAENOBUFS);
        return SOCKET_ERROR;
    }
}

int WINAPI tunneledSendTo(SOCKET s, const char* buf, int len, int flags, const sockaddr* to,
                          int tolen) {
    try {
        return static_cast<int>(udpSend(s, buf, len > 0 ? static_cast<std::size_t>(len) : 0, flags,
                                        to, tolen));
    } catch (...) {
        WSASetLastError(WSAENOBUFS);
        return SOCKET_ERROR;
    }
}

int WINAPI tunneledRecvFrom(SOCKET s, char* buf, int len, int flags, sockaddr* from,
                            int* fromlen) {
    try {
        return static_cast<int>(udpRecv(s, buf, len > 0 ? static_cast<std::size_t>(len) : 0, flags,
                                        from, fromlen));
    } catch (...) {
        WSASetLastError(WSAENOBUFS);
        return SOCKET_ERROR;
    }
}

int WINAPI tunneledCloseSocket(SOCKET s) {
    try {
        closeUdpAssociation(s);
    } catch (...) {
    }
    return ::closesocket(s);
}

/// Points Globed's imports at the detours. Those pointers in Globed's import
/// table are all that change: no code is patched, and the game's own and other
/// mods' sockets are not affected.
bool installTunnelHook() {
    if (g_tunnelInstalled) return true;
    // Only a loaded binary has an import table; until then the loaded event
    // calls this again.
    auto globed = Loader::get()->getLoadedMod(kGlobedId);
    if (!globed) return false;

    const auto path = globed->getBinaryPath().native();
    const HMODULE module = GetModuleHandleW(path.c_str());
    const HMODULE winsock = GetModuleHandleW(L"ws2_32.dll");
    if (!module || !winsock) return false;

    auto patch = [&](const char* name, unsigned short ordinal, void* replacement) {
        FARPROC current = GetProcAddress(winsock, name);
        return tunnelwin::replaceImport(module, "ws2_32.dll", nullptr, ordinal,
                                        reinterpret_cast<void*>(current), replacement) ==
               tunnelwin::ImportPatch::Patched;
    };

    if (!patch("connect", 4, reinterpret_cast<void*>(&tunneledConnect))) {
        log::warn("Globed does not import connect the usual way, its connections stay direct");
        return false;
    }
    const bool sendPatched = patch("send", 19, reinterpret_cast<void*>(&tunneledSend));
    const bool recvPatched = patch("recv", 16, reinterpret_cast<void*>(&tunneledRecv));
    const bool sendToPatched = patch("sendto", 20, reinterpret_cast<void*>(&tunneledSendTo));
    const bool recvFromPatched =
        patch("recvfrom", 17, reinterpret_cast<void*>(&tunneledRecvFrom));
    patch("closesocket", 3, reinterpret_cast<void*>(&tunneledCloseSocket));

    g_tunnelInstalled = true;
    log::info("Globed's connections to public addresses go through the proxy");
    if (!(sendPatched && recvPatched && sendToPatched && recvFromPatched)) {
        log::warn("Some UDP hooks could not be installed; UDP tunnelling may not work");
    }
    return true;
}
#else
ssize_t tunneledSendTo(int s, const void* buf, std::size_t len, int flags, const sockaddr* to,
                       socklen_t tolen) {
    try {
        return static_cast<ssize_t>(udpSend(s, buf, len, flags, to, tolen));
    } catch (...) {
        errno = ENOBUFS;
        return -1;
    }
}

ssize_t tunneledRecvFrom(int s, void* buf, std::size_t len, int flags, sockaddr* from,
                         socklen_t* fromlen) {
    try {
        return static_cast<ssize_t>(udpRecv(s, buf, len, flags, from, fromlen));
    } catch (...) {
        errno = ENOBUFS;
        return -1;
    }
}

int tunneledClose(int s) {
    try {
        closeUdpAssociation(s);
    } catch (...) {
    }
    return ::close(s);
}

/// Points Globed's global offset table entries at the detours. As on Windows
/// only those pointers change, no code is patched, and no other module in the
/// process is affected.
bool installTunnelHook() {
    if (g_tunnelInstalled) return true;
    // Only a loaded library has a table; until then the loaded event calls
    // this again.
    auto globed = Loader::get()->getLoadedMod(kGlobedId);
    if (!globed) return false;

    const std::string path = globed->getBinaryPath().native();
    const auto slash = path.find_last_of("/\\");
    const std::string fileName = slash == std::string::npos ? path : path.substr(slash + 1);
    void* module = tunnelposix::findLoadedModule(fileName);
    if (!module) {
        log::warn("The loaded Globed library '{}' was not found", fileName);
        return false;
    }

    if (!tunnelposix::patchImport(module, "connect",
                                  reinterpret_cast<void*>(&tunneledConnect))) {
        log::warn("Globed does not import connect the usual way, its connections stay direct");
        return false;
    }
    const bool sendToPatched = tunnelposix::patchImport(
        module, "sendto", reinterpret_cast<void*>(&tunneledSendTo));
    const bool recvFromPatched = tunnelposix::patchImport(
        module, "recvfrom", reinterpret_cast<void*>(&tunneledRecvFrom));
    tunnelposix::patchImport(module, "close", reinterpret_cast<void*>(&tunneledClose));

    g_tunnelInstalled = true;
    log::info("Globed's connections to public addresses go through the proxy");
    if (!(sendToPatched && recvFromPatched)) {
        log::warn("Some UDP hooks could not be installed; UDP tunnelling may not work");
    }
    return true;
}
#endif
#undef TUNNEL_CALL
#endif // _WIN32 || __ANDROID__

web::ProxyType toGeode(ProxyKind kind) {
    switch (kind) {
        case ProxyKind::HTTP: return web::ProxyType::HTTP;
        case ProxyKind::HTTPS: return web::ProxyType::HTTPS;
        case ProxyKind::HTTPS2: return web::ProxyType::HTTPS2;
        case ProxyKind::SOCKS4: return web::ProxyType::SOCKS4;
        case ProxyKind::SOCKS4A: return web::ProxyType::SOCKS4A;
        case ProxyKind::SOCKS5: return web::ProxyType::SOCKS5;
        case ProxyKind::SOCKS5H: return web::ProxyType::SOCKS5H;
    }
    return web::ProxyType::HTTP;
}

/// Everything needed for one request, resolved from the current settings.
struct ResolvedProxy {
    bool enabled = false;
    bool valid = true;
    ProxyKind kind = ProxyKind::HTTP;
    std::string host;
    std::uint16_t port = 0;
    std::string scheme;
    std::string username;
    std::string password;
    /// Full URL used for libcurl environment variables.
    std::string url;
};

/// `requireEnabled` is false for the tunnel, which has its own switch.
ResolvedProxy resolveProxy(Mod* mod, bool requireEnabled = true) {
    ResolvedProxy resolved;

    const auto raw = mod->getSettingValue<std::string>("proxy-address");
    if (proxy_detail::trimView(raw).empty()) {
        // Documented way to switch the proxy off without losing other settings.
        return resolved;
    }

    resolved.enabled = mod->getSettingValue<bool>("enabled");
    if (requireEnabled && !resolved.enabled) return resolved;

    const auto endpoint = parseProxyEndpoint(raw);
    if (!endpoint) {
        resolved.valid = false;
        log::warn("Proxy address '{}' cannot be parsed, requests are sent without a proxy", raw);
        return resolved;
    }

    resolved.kind = proxyKindFromString(mod->getSettingValue<std::string>("proxy-type"))
                        .value_or(ProxyKind::HTTP);
    resolved.scheme = endpoint->scheme.empty() ? std::string(proxyScheme(resolved.kind))
                                               : endpoint->scheme;
    if (!endpoint->scheme.empty()) {
        resolved.kind = proxyKindFromScheme(endpoint->scheme).value_or(resolved.kind);
    }

    resolved.port = endpoint->port != 0
                        ? endpoint->port
                        : clampPort(mod->getSettingValue<int>("proxy-port"));
    if (resolved.port == 0) {
        resolved.valid = false;
        log::warn("Proxy port is not in 1..65535, requests are sent without a proxy");
        return resolved;
    }

    resolved.host = endpoint->host;
    if (!endpoint->username.empty()) {
        resolved.username = endpoint->username;
        resolved.password = endpoint->password;
    } else {
        resolved.username = mod->getSettingValue<std::string>("proxy-username");
        resolved.password = mod->getSettingValue<std::string>("proxy-password");
    }

    resolved.url = buildEnvironmentUrl(*endpoint, resolved.scheme, resolved.port,
                                       resolved.username, resolved.password);
    return resolved;
}

/// Publishes the proxy to the process environment for libcurl consumers such as
/// music downloads. Called on every intercepted request, but only touches the
/// environment when the resolved URL actually changed.
void publishEnvironment(ResolvedProxy const& resolved) {
    static std::mutex mutex;
    static std::string lastValue;
    static bool initialized = false;

    const std::string desired = resolved.enabled && resolved.valid ? resolved.url : std::string();

    std::lock_guard<std::mutex> lock(mutex);
    if (initialized && lastValue == desired) return;
    initialized = true;
    lastValue = desired;
    proxyenv::apply(desired);
    log::info("Proxy environment updated: {}", desired.empty() ? "(disabled)" : desired);
}

void configureRequest(web::WebRequest& request) {
    auto mod = Mod::get();
    const auto resolved = resolveProxy(mod);
    publishEnvironment(resolved);

    if (!resolved.enabled || !resolved.valid) return;

    if (mod->getSettingValue<bool>("force-http1")) {
        request.version(web::HttpVersion::VERSION_1_1);
    }

    web::ProxyOpts options;
    options.address = resolved.host;
    options.port = resolved.port;
    options.type = toGeode(resolved.kind);
    options.tunneling = mod->getSettingValue<bool>("tunneling");
    options.certVerification = mod->getSettingValue<bool>("certificate-verification");
    options.username = resolved.username;
    options.password = resolved.password;
    request.proxyOpts(std::move(options));
}

#if defined(_WIN32) || defined(__ANDROID__)
/// Reads the settings into the `connect` detour. Runs when the mod loads, when
/// Globed loads and whenever the menu is shown, since the settings may have
/// changed in between.
void refreshTunnel() {
    auto mod = Mod::get();
    const bool wanted = mod->getSettingValue<bool>("tunnel-tcp");
    // The tunnel has its own switch: it works even when the web proxy is off.
    const auto resolved = resolveProxy(mod, false);

    TunnelProxy proxy;
    std::string problem;
    if (wanted) {
        const auto kind = tunnel::kindFor(resolved.kind);
        if (resolved.host.empty() || resolved.port == 0 || !resolved.valid) {
            problem = "no usable proxy address is set";
        } else if (!kind) {
            problem = "it needs an HTTP or SOCKS5 proxy";
        } else {
            proxy.kind = *kind;
            proxy.username = resolved.username;
            proxy.password = resolved.password;
            tunnelsock::resolveProxyAddress(proxy, resolved.host, resolved.port, problem);
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_tunnelMutex);
        g_tunnelState.active = wanted && problem.empty();
        g_tunnelState.proxy = std::move(proxy);
    }
    if (wanted && !problem.empty()) log::warn("Tunnelling is off: {}", problem);
    if (wanted && problem.empty()) installTunnelHook();
}
#endif

std::vector<std::filesystem::path> globedSaveDirs(Mod* globed) {
    const std::filesystem::path base{globed->getSaveDir().string()};
    return {base / "save-slots-v2", base / "saveslots"};
}

enum class PatchResult {
    Unchanged,
    Changed,
    Failed,
};

PatchResult patchGlobedFile(std::filesystem::path const& path, int value) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return PatchResult::Failed;

    const std::string text((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>());
    input.close();

    const auto patched = globed::writeProtocol(text, value);
    if (!patched) return PatchResult::Failed;
    if (*patched == text) return PatchResult::Unchanged;

    std::error_code ec;
    auto backup = path;
    backup += ".proxy-backup";
    const bool backupExists = std::filesystem::exists(backup, ec);
    if (ec) return PatchResult::Failed;
    if (!backupExists) {
        std::filesystem::copy_file(path, backup, std::filesystem::copy_options::none, ec);
        if (ec) {
            log::warn("Could not back up Globed save {}: {}", path.string(), ec.message());
            return PatchResult::Failed;
        }
    }

    auto temporary = path;
    temporary += ".proxy-tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) return PatchResult::Failed;
        output.write(patched->data(), static_cast<std::streamsize>(patched->size()));
        output.close();
        if (!output) {
            std::filesystem::remove(temporary, ec);
            return PatchResult::Failed;
        }
    }

#ifdef _WIN32
    const bool replaced = MoveFileExW(temporary.c_str(), path.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::filesystem::rename(temporary, path, ec);
    const bool replaced = !ec;
#endif
    if (!replaced) {
        std::filesystem::remove(temporary, ec);
        return PatchResult::Failed;
    }
    return PatchResult::Changed;
}

struct PendingNotification {
    std::string text;
    NotificationIcon icon;
};

std::vector<PendingNotification> g_pendingNotifications;

/// Notifications need a running scene, which does not exist yet when mods are
/// loaded. They are queued here and flushed from MenuLayer::init.
void flushNotifications() {
    if (g_pendingNotifications.empty()) return;
    if (!CCDirector::get()->getRunningScene()) return;

    for (auto const& item : g_pendingNotifications) {
        Notification::create(item.text, item.icon)->show();
    }
    g_pendingNotifications.clear();
}

void notify(std::string const& text, NotificationIcon icon) {
    g_pendingNotifications.push_back({text, icon});
    flushNotifications();
}

/// Sets Globed's "Preferred Protocol" option by rewriting its save slots, so the
/// user does not have to dig through Globed's settings. Globed caches settings
/// in memory and writes them back on its own, therefore the change takes effect
/// after the next launch.
void applyGlobedProtocol() {
    auto mod = Mod::get();
    const auto mode = mod->getSettingValue<std::string>("globed-protocol");
    if (mode == "Off") return;

    const auto value = globed::protocolFromString(mode);
    if (!value) {
        log::warn("Unknown Globed protocol '{}'", mode);
        return;
    }

    auto globed = Loader::get()->getInstalledMod(kGlobedId);
    if (!globed) {
        log::warn("Globed is not installed, skipping the protocol override");
        return;
    }

    std::size_t changed = 0;
    std::size_t files = 0;
    std::size_t failed = 0;
    std::size_t already = 0;

    for (auto const& dir : globedSaveDirs(globed)) {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) continue;
        for (auto const& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() != ".json") continue;
            ++files;
            switch (patchGlobedFile(entry.path(), *value)) {
                case PatchResult::Changed: ++changed; break;
                case PatchResult::Unchanged: ++already; break;
                case PatchResult::Failed: ++failed; break;
            }
        }
    }

    log::info("Globed protocol {}: {} file(s), {} changed, {} already set, {} failed",
              globed::protocolName(*value), files, changed, already, failed);

    if (changed == 0) return;

    notify(fmt::format("Globed: {}. Перезапустите игру, чтобы применить.",
                       globed::protocolName(*value)),
           NotificationIcon::Info);
}

} // namespace

class $modify(ProxyMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        flushNotifications();
#if defined(_WIN32) || defined(__ANDROID__)
        // The settings can only change while the menu is not shown.
        refreshTunnel();
#endif
        return true;
    }
};

$on_mod(Loaded) {
    publishEnvironment(resolveProxy(Mod::get()));
    applyGlobedProtocol();

#if defined(_WIN32) || defined(__ANDROID__)
    refreshTunnel();
    // Globed may load after this mod, in which case its import table is not
    // there to redirect yet. Its loaded event is the earliest moment it is.
    auto globed = Loader::get()->getInstalledMod(kGlobedId);
    if (globed && !globed->isLoaded()) {
        geode::ModStateEvent(geode::ModEventType::Loaded, globed)
            .listen(+[](geode::ModEventType, Mod*) { refreshTunnel(); })
            .leak();
    }
#endif

    // Geode's supported interception point for requests made by the loader and
    // other mods. Settings are read per request, so changes apply immediately.
    web::WebRequestInterceptEvent()
        .listen(
            [](std::string_view, web::WebRequest& request) {
                configureRequest(request);
                return ListenerResult::Propagate;
            },
            Priority::VeryEarly)
        .leak();
}
