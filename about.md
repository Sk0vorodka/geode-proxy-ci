# Geode Internet Proxy

Applies a configurable HTTP, HTTPS or SOCKS proxy to requests made through Geode's `WebRequest` API. The interception covers loader and mod traffic such as mod downloads and logos. The selected proxy is also published to the game process environment for native libcurl consumers such as music downloads.

Settings are read for every request, so changes apply immediately. HTTP/1.1 can be forced independently of the proxy. The proxy address accepts `host`, `host:port` or a full URL such as `socks5h://user:pass@host:1080`.

Available for Windows and Android (arm64-v8a, armeabi-v7a).

## Globed

Globed uses its own raw-socket transport (TCP, UDP, QUIC or WebSocket), which an HTTP proxy cannot intercept. The mod can only rewrite Globed's own `Preferred Protocol` option in its save slots, with a backup next to each touched file; that is useful when the traffic is tunnelled by a system-wide VPN/TUN proxy, and it never routes UDP or QUIC through an HTTP proxy.
