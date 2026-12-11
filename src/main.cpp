#ifdef _WIN32
// winsock2.h has to come before anything that pulls in the older winsock.h.
#include "ProxyTunnelWin.hpp"
#elif defined(__ANDROID__)
#include "ProxyTunnelPosix.hpp"
#include <dlfcn.h>
#endif

#include "GlobedConfig.hpp"
#include "ProxyConfig.hpp"
#include "ProxyEnv.hpp"

#include <Geode/Geode.hpp>
#include <Geode/loader/ModEvent.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/web.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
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
#else
namespace tunnelsock = tunnelposix;
using TunnelSocket = tunnelposix::Socket;
using TunnelLength = socklen_t;
#define TUNNEL_CALL
#endif

using TunnelProxy = tunnelsock::Proxy;

/// What the `connect` detour uses, rebuilt whenever the settings are read.
struct TunnelState {
    bool active = false;
    TunnelProxy proxy;
    /// The proxy failed recently: connections go direct until this moment,
    /// so a broken proxy does not take the game down with it.
    std::chrono::steady_clock::time_point retryAfter{};
};

std::mutex g_tunnelMutex;
TunnelState g_tunnelState;
bool g_tunnelInstalled = false;
/// Set while the detour itself opens the proxy connection.
thread_local bool g_insideConnect = false;

#ifdef _WIN32
constexpr int kShutdownBoth = SD_BOTH;
constexpr int kConnectFailed = SOCKET_ERROR;
inline void setConnectFailedError() { WSASetLastError(WSAECONNREFUSED); }

/// ws2_32's `connect`, reached through this mod's own import of it.
int callDirect(TunnelSocket socket, const sockaddr* name, TunnelLength namelen) {
    return ::connect(socket, name, namelen);
}
#else
constexpr int kShutdownBoth = SHUT_RDWR;
constexpr int kConnectFailed = -1;
inline void setConnectFailedError() { errno = ECONNREFUSED; }

/// libc's `connect`, saved before this mod hooked it.
int (*g_directConnect)(int, const sockaddr*, socklen_t) = nullptr;

int callDirect(TunnelSocket socket, const sockaddr* name, TunnelLength namelen) {
    if (g_directConnect) return g_directConnect(socket, name, namelen);
    return ::connect(socket, name, namelen);
}
#endif

/// Stands in for `connect`. On Windows it replaces Globed's import of it, on
/// Android it is hooked over libc's own function.
int TUNNEL_CALL tunneledConnect(TunnelSocket socket, const sockaddr* name, TunnelLength namelen) {
    if (g_insideConnect) return callDirect(socket, name, namelen);
    struct Guard {
        Guard() { g_insideConnect = true; }
        ~Guard() { g_insideConnect = false; }
    } guard;

    TunnelProxy proxy;
    bool wanted = false;
    {
        std::lock_guard<std::mutex> lock(g_tunnelMutex);
        wanted = g_tunnelState.active && std::chrono::steady_clock::now() >= g_tunnelState.retryAfter;
        if (wanted) proxy = g_tunnelState.proxy;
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

            log::warn("Tunnel to {} failed in {} ms: {}; connecting directly for a while",
                      tunnel::hostPort(*target), milliseconds, error);
            {
                std::lock_guard<std::mutex> lock(g_tunnelMutex);
                g_tunnelState.retryAfter =
                    std::chrono::steady_clock::now() + std::chrono::minutes(1);
            }
            // The socket leads to the proxy or nowhere, so it cannot become a
            // direct connection: report a failure and let the caller retry.
            ::shutdown(socket, kShutdownBoth);
            setConnectFailedError();
            return kConnectFailed;
        }
    }

    if (wanted) log::debug("Connecting directly ({})", reason);
    return callDirect(socket, name, namelen);
}

#ifdef _WIN32
/// Points Globed's `connect` import at `tunneledConnect`. That single pointer
/// in Globed's import table is all that changes: no code is patched, and the
/// game's own and other mods' sockets are not affected.
bool installTunnelHook() {
    if (g_tunnelInstalled) return true;
    // Only a loaded binary has an import table; until then the loaded event
    // calls this again.
    auto globed = Loader::get()->getLoadedMod(kGlobedId);
    if (!globed) return false;

    const auto path = globed->getBinaryPath().native();
    const HMODULE module = GetModuleHandleW(path.c_str());
    const HMODULE winsock = GetModuleHandleW(L"ws2_32.dll");
    FARPROC current = winsock ? GetProcAddress(winsock, "connect") : nullptr;
    const auto result =
        module && current
            ? tunnelwin::replaceImport(module, "ws2_32.dll", "connect", 4,
                                       reinterpret_cast<void*>(current),
                                       reinterpret_cast<void*>(&tunneledConnect))
            : tunnelwin::ImportPatch::NotFound;
    if (result == tunnelwin::ImportPatch::NotFound) {
        log::warn("Globed does not import connect the usual way, its TCP connections stay direct");
        return false;
    }
    g_tunnelInstalled = true;
    log::info("Globed's TCP connections to public addresses go through the proxy");
    return true;
}
#else
/// Hooks libc's `connect`, which every TCP connection in the process goes
/// through. The detour still leaves private addresses and the proxy alone.
bool installTunnelHook() {
    if (g_tunnelInstalled) return true;
    g_directConnect =
        reinterpret_cast<int (*)(int, const sockaddr*, socklen_t)>(dlsym(RTLD_NEXT, "connect"));
    if (!g_directConnect) {
        log::warn("libc's connect was not found, TCP connections stay direct");
        return false;
    }
    auto result = Mod::get()->hook(reinterpret_cast<void*>(g_directConnect), &tunneledConnect,
                                   "proxy TCP tunnel");
    if (result.isErr()) {
        log::warn("Could not hook connect: {}", result.unwrapErr());
        return false;
    }
    g_tunnelInstalled = true;
    log::info("TCP connections to public addresses go through the proxy");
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

ResolvedProxy resolveProxy(Mod* mod) {
    ResolvedProxy resolved;

    const auto raw = mod->getSettingValue<std::string>("proxy-address");
    if (proxy_detail::trimView(raw).empty()) {
        // Documented way to switch the proxy off without losing other settings.
        return resolved;
    }

    resolved.enabled = mod->getSettingValue<bool>("enabled");
    if (!resolved.enabled) return resolved;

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

    resolved.url = buildProxyUrl(*endpoint, resolved.scheme, resolved.port);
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
    const auto resolved = resolveProxy(mod);
    const bool wanted =
        resolved.enabled && resolved.valid && mod->getSettingValue<bool>("tunnel-tcp");

    tunnelwin::Proxy proxy;
    std::string problem;
    if (wanted) {
        const auto kind = tunnel::kindFor(resolved.kind);
        if (!kind) {
            problem = "it needs an HTTP or SOCKS5 proxy";
        } else {
            proxy.kind = *kind;
            proxy.username = resolved.username;
            proxy.password = resolved.password;
            tunnelwin::resolveProxyAddress(proxy, resolved.host, resolved.port, problem);
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_tunnelMutex);
        g_tunnelState.active = wanted && problem.empty();
        g_tunnelState.proxy = std::move(proxy);
    }
    if (wanted && !problem.empty()) log::warn("TCP tunnelling is off: {}", problem);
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
#endif
#ifdef _WIN32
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
