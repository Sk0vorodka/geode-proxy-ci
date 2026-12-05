# Geode Internet Proxy

Applies a configurable HTTP, HTTPS or SOCKS proxy to requests made through Geode's `WebRequest` API. The interception covers loader and mod traffic such as mod downloads and logos.

Settings are read for every request, so changes apply immediately. HTTP/1.1 can be forced independently of the proxy. The selected proxy is also exported to the game process environment for native libcurl consumers such as music downloads.
