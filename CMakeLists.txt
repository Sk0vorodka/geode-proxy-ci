cmake_minimum_required(VERSION 3.25)
project(GeodeProxy VERSION 0.5.0 LANGUAGES CXX)

include(CTest)

# The unit tests cover pure C++ logic (address parsing, Globed save patching,
# environment handling, proxy tunnelling) and only run on the host, never
# inside the mod package.
if(BUILD_TESTING AND NOT ANDROID)
    add_executable(proxy-config-tests tests/ProxyConfigTests.cpp)
    target_include_directories(proxy-config-tests PRIVATE src)
    target_compile_features(proxy-config-tests PRIVATE cxx_std_20)
    add_test(NAME proxy-config COMMAND proxy-config-tests)

    add_executable(globed-config-tests tests/GlobedConfigTests.cpp)
    target_include_directories(globed-config-tests PRIVATE src)
    target_compile_features(globed-config-tests PRIVATE cxx_std_20)
    add_test(NAME globed-config COMMAND globed-config-tests)

    add_executable(proxy-env-tests tests/ProxyEnvTests.cpp)
    target_include_directories(proxy-env-tests PRIVATE src)
    target_compile_features(proxy-env-tests PRIVATE cxx_std_20)
    add_test(NAME proxy-env COMMAND proxy-env-tests)

    if(WIN32)
        add_executable(proxy-tunnel-tests tests/ProxyTunnelTests.cpp)
        target_include_directories(proxy-tunnel-tests PRIVATE src)
        target_compile_features(proxy-tunnel-tests PRIVATE cxx_std_20)
        target_link_libraries(proxy-tunnel-tests PRIVATE ws2_32)
        add_test(NAME proxy-tunnel COMMAND proxy-tunnel-tests)
    endif()
endif()

if(NOT DEFINED GEODE_SDK)
    set(GEODE_SDK "$ENV{GEODE_SDK}")
endif()
if(NOT EXISTS "${GEODE_SDK}/CMakeLists.txt")
    message(FATAL_ERROR "Set GEODE_SDK to the Geode 6.0.0 SDK directory")
endif()
set(GEODE_DONT_INSTALL_MODS ON CACHE BOOL "" FORCE)
add_subdirectory("${GEODE_SDK}" "${CMAKE_BINARY_DIR}/geode-sdk")

add_library(GeodeProxy SHARED src/main.cpp)
target_compile_features(GeodeProxy PRIVATE cxx_std_23)
target_include_directories(GeodeProxy PRIVATE src)
if(MSVC)
    target_compile_options(GeodeProxy PRIVATE /W4 /permissive- /utf-8)
endif()
if(WIN32)
    # The proxy tunnel speaks winsock directly. WIN32_LEAN_AND_MEAN keeps
    # <Windows.h> from pulling in the old winsock.h, which cannot coexist with
    # winsock2.h; this matters with the precompiled header, where Geode's
    # headers are compiled before anything written in main.cpp.
    target_compile_definitions(GeodeProxy PRIVATE WIN32_LEAN_AND_MEAN)
    # Geode links the mod with the plain signature, so this one must be plain too.
    target_link_libraries(GeodeProxy ws2_32)
endif()
setup_geode_mod(GeodeProxy DONT_INSTALL)
