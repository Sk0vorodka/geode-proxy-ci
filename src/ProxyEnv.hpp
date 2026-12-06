#pragma once

#include <cstdlib>
#include <string>
#include <string_view>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

/// Process environment helpers used to make the game's own libcurl (music
/// downloads, thumbnails and so on) use the configured proxy.
///
/// The variables published here are owned by this mod: an empty URL removes
/// them instead of setting them to an empty string, and unrelated variables
/// (such as NO_PROXY) are never touched.
namespace proxyenv {

inline std::string get(std::string_view name) {
    const std::string key(name);
#ifdef _WIN32
    const DWORD size = GetEnvironmentVariableA(key.c_str(), nullptr, 0);
    if (size == 0) return {};
    std::string buffer(size, '\0');
    const DWORD written = GetEnvironmentVariableA(key.c_str(), buffer.data(), size);
    if (written == 0 || written >= size) return {};
    buffer.resize(written);
    return buffer;
#else
    if (const char* value = std::getenv(key.c_str())) return std::string(value);
    return {};
#endif
}

inline void set(std::string_view name, std::string_view value) {
    const std::string key(name);
    const std::string text(value);
#ifdef _WIN32
    // The CRT keeps its own copy of the environment, so both have to be updated
    // for getenv() inside the game and for Win32 consumers.
    _putenv_s(key.c_str(), text.empty() ? "" : text.c_str());
    SetEnvironmentVariableA(key.c_str(), text.empty() ? nullptr : text.c_str());
#else
    if (text.empty()) {
        unsetenv(key.c_str());
    } else {
        setenv(key.c_str(), text.c_str(), 1);
    }
#endif
}

/// Publishes `url` to every variable libcurl looks at, or removes them all when
/// `url` is empty. Lowercase variants are the ones curl prefers, uppercase ones
/// are kept for other tools.
inline void apply(std::string_view url) {
    for (std::string_view name : {"http_proxy", "HTTP_PROXY", "https_proxy", "HTTPS_PROXY",
                                  "all_proxy", "ALL_PROXY"}) {
        set(name, url);
    }
}

inline bool isApplied(std::string_view url) {
    return get("https_proxy") == url && get("HTTPS_PROXY") == url;
}

} // namespace proxyenv
