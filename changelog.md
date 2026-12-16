# v0.6.1

* The SOCKS5 UDP association's control connection is now non-blocking, so a lost connection attempt to the proxy fails within the 7 second limit instead of blocking the calling Globed worker for about 21 seconds. That stall could time out Geode's own web requests (including mod loading) and Globed's DNS while the tunnel was set up.

# v0.6.0

* The tunnel now covers UDP as well as TCP: with a SOCKS5 or SOCKS5H proxy, Globed's datagrams to public addresses (the official client's game transport, server pings) go through a SOCKS5 UDP association, and while the tunnel is on they never fall back to direct. UDP cannot go through an HTTP proxy; with an HTTP proxy type, UDP to public addresses fails while the tunnel is on.
* On Android the UDP detours redirect Globed's `sendto`/`recvfrom`/`close` entries in its global offset table as well (bionic implements `send`/`recv` on top of `sendto`/`recvfrom`); on Windows `send`, `recv`, `sendto`, `recvfrom` and `closesocket` are redirected alongside `connect`.

# v0.5.1

* The TCP tunnel no longer falls back to direct connections when the proxy fails: while it is on, a connection either goes through the proxy or fails, and the reason is logged.
* "Tunnel Globed's TCP through the proxy" now has its own switch, independent of "Enable proxy": the tunnel keeps working while the web proxy is off, and the other way round.
* The proxy address is empty by default, so a fresh installation has no proxy configured.

# v0.5.0

* The proxy URL exported to the environment now carries the configured username and password, so libcurl inside the game itself (for example level downloads) authenticates when the proxy asks for it, not only Geode's own web requests. Credentials written into the proxy address still win.
* The TCP tunnel now also works on Android: there the `connect` entry in Globed's global offset table is redirected, the ELF counterpart of the Windows import table patch. Only that one pointer changes, no code is patched, and nothing else in the process is affected. Private addresses and the proxy itself stay direct, and a failing proxy falls back to direct connections for a minute.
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
