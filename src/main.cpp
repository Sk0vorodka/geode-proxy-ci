#include "ProxyConfig.hpp"

#include <Geode/Geode.hpp>
#include <Geode/utils/web.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace geode::prelude;

namespace {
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

void applyProcessEnvironment(Mod* mod) {
#ifdef _WIN32
    const bool enabled = mod->getSettingValue<bool>("enabled");
    const auto address = mod->getSettingValue<std::string>("proxy-address");
    std::string url;
    if (enabled && !address.empty()) {
        const auto kind = proxyKindFromString(mod->getSettingValue<std::string>("proxy-type"))
            .value_or(ProxyKind::HTTP);
        if (address.find("://") != std::string::npos) {
            url = address;
        } else {
            url = std::string(proxyScheme(kind)) + "://" + address + ":" +
                std::to_string(mod->getSettingValue<int>("proxy-port"));
        }
    }
    // Native cURL (including music downloads) reads these variables for each
    // request. WebRequest additionally receives explicit ProxyOpts below.
    SetEnvironmentVariableA("HTTP_PROXY", url.c_str());
    SetEnvironmentVariableA("HTTPS_PROXY", url.c_str());
    SetEnvironmentVariableA("ALL_PROXY", url.c_str());
    SetEnvironmentVariableA("NO_PROXY", "");
#endif
}

void configureRequest(web::WebRequest& request) {
    auto mod = Mod::get();
    applyProcessEnvironment(mod);
    if (!mod->getSettingValue<bool>("enabled")) return;
    if (mod->getSettingValue<bool>("force-http1")) {
        request.version(web::HttpVersion::VERSION_1_1);
    }

    web::ProxyOpts options;
    options.address = mod->getSettingValue<std::string>("proxy-address");
    const auto port = mod->getSettingValue<int>("proxy-port");
    if (port > 0 && port <= 65535) options.port = static_cast<std::uint16_t>(port);
    options.type = toGeode(proxyKindFromString(mod->getSettingValue<std::string>("proxy-type"))
        .value_or(ProxyKind::HTTP));
    options.tunneling = mod->getSettingValue<bool>("tunneling");
    options.certVerification = mod->getSettingValue<bool>("certificate-verification");
    options.username = mod->getSettingValue<std::string>("proxy-username");
    options.password = mod->getSettingValue<std::string>("proxy-password");
    if (!options.address.empty()) request.proxyOpts(std::move(options));
}
}

$on_mod(Loaded) {
    applyProcessEnvironment(Mod::get());
    // This is Geode's supported interception point for requests made by the
    // loader and other mods. Settings are read per request, so changes apply
    // immediately without restarting the game.
    web::WebRequestInterceptEvent().listen([](std::string_view, web::WebRequest& request) {
        configureRequest(request);
        return ListenerResult::Propagate;
    }, Priority::VeryEarly).leak();
}
