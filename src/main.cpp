#include "GlobedConfig.hpp"
#include "ProxyConfig.hpp"
#include "ProxyEnv.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/web.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>

using namespace geode::prelude;

namespace {

constexpr std::string_view kGlobedId = "dankmeme.globed2";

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
        return true;
    }
};

$on_mod(Loaded) {
    publishEnvironment(resolveProxy(Mod::get()));
    applyGlobedProtocol();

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
