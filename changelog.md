# v0.5.0

* The TCP tunnel now also works on Android: there `connect` is hooked in libc through Geode's hook API, so every TCP connection of the game to a public address goes through the configured HTTP or SOCKS5 proxy. Private addresses and the proxy itself stay direct, and a failing proxy falls back to direct connections for a minute. On Windows only Globed's own connections are redirected, as before.
* Shared the time limit of one connection attempt between the Windows and POSIX tunnel code.

# v0.4.0

* Added the opt-in setting "Tunnel Globed's TCP through the proxy" (Windows only): Globed's direct TCP connections to public addresses are relayed through the configured HTTP (CONNECT) or SOCKS5 proxy, with username/password authentication when credentials are set. Only the `connect` entry in Globed's own import table is redirected; no code is patched and no other socket in the game is touched. Private addresses and the proxy itself stay direct, and when the proxy fails, connections go direct again for a minute. Requires Globed's Preferred Protocol set to TCP.
* Added unit tests for the tunnel protocol, the address selection and the import table patch.

# v0.3.3

* Use Globed's actual `setting.core.dev.net-prefer-proto` save-slot key, confirmed from a slot written by Globed itself, instead of inserting a separate ineffective key.

# v0.3.2

* Removed the non-persisted Globed title setting that caused a loader error, and added the missing mod logo.
* Globed save backups must succeed before patching; save replacement now uses a complete temporary file and atomic rename instead of truncating the original.

# v0.3.1

* Load with Geode's early mods so process-local proxy configuration is ready before other mods start their requests, without persistent Windows environment variables.

# v0.3.0

* Fixed `NO_PROXY` being overwritten: the mod now only owns `HTTP_PROXY`, `HTTPS_PROXY` and `ALL_PROXY` (both cases), and removes them when the proxy is disabled instead of setting them to an empty string.
* Fixed proxy addresses with a scheme (`http://...`, `socks5h://...`) producing a broken `http://host:port:port` URL and an ignored port. Addresses are now parsed into host, port and credentials; the scheme in the address wins over the proxy type.
* Fixed the port not being validated for the libcurl environment variables.
* Added SOCKS scheme parsing, IPv6 literals (`[::1]:9050`), userinfo with percent-encoding and clearer diagnostics for invalid addresses.
* Added an Android build (`arm64-v8a`, `armeabi-v7a`) and a cross-platform environment helper (`SetEnvironmentVariable`/`_putenv_s` on Windows, `setenv`/`unsetenv` elsewhere).
* Added the Globed integration: rewrites Globed's `core.dev.net-prefer-proto` in its save slots (with `.proxy-backup` copies) so its Preferred Protocol can be switched without opening its settings. Globed's own socket traffic is still not proxied by an HTTP proxy.
* Added unit tests for proxy endpoint parsing, URL building, environment handling and Globed save patching. Tests run on the Windows job only.
* Rewrote `verify-package.py` with explicit failures, per-platform binary checks (PE x64, aarch64, arm) and `mod.json` platform validation.
* AppVeyor now builds Windows, Android arm64 and Android arm32 packages from one matrix.

# v0.2.0

* Propagates the selected proxy to the Geometry Dash process environment, so native libcurl consumers such as music downloads can use it without a separate launcher.
* Added proxy-scheme tests for all supported proxy types.

# v0.1.0

* Initial release with HTTP, HTTPS and SOCKS proxy types, optional authentication, CONNECT tunneling, certificate verification and forced HTTP/1.1.
* Uses Geode's supported WebRequestInterceptEvent rather than binary patches.
