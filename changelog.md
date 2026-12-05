# v0.2.0

* Propagates the selected proxy to the Geometry Dash process environment, so native libcurl consumers such as music downloads can use it without a separate launcher.
* Added proxy-scheme tests for all supported proxy types.

# v0.1.0

* Initial release with HTTP, HTTPS and SOCKS proxy types, optional authentication, CONNECT tunneling, certificate verification and forced HTTP/1.1.
* Uses Geode's supported WebRequestInterceptEvent rather than binary patches.
