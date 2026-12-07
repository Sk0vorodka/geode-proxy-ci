#include "GlobedConfig.hpp"

#include <cstdlib>
#include <iostream>

#define CHECK(value) do { if (!(value)) { std::cerr << __LINE__ << ": " << #value << '\n'; std::exit(1); } } while (false)

int main() {
    using namespace globed;

    CHECK(protocolFromString("WebSocket") == 4);
    CHECK(protocolFromString("UDP") == 2);
    CHECK(!protocolFromString("Carrier pigeon").has_value());
    CHECK(protocolName(3) == "QUIC");

    // Values written by Globed itself (compact JSON, as matjson dumps it).
    const std::string globedJson =
        R"({"_saveslot-name":"Slot 1","setting.core.dev.net-prefer-proto":0,"core.general.autoconnect":true})";
    CHECK(readProtocol(globedJson) == 0);

    auto patched = writeProtocol(globedJson, 4);
    CHECK(patched.has_value());
    CHECK(*patched ==
          R"({"_saveslot-name":"Slot 1","setting.core.dev.net-prefer-proto":4,"core.general.autoconnect":true})");
    CHECK(readProtocol(*patched) == 4);

    // Writing the same value again is a no-op, which keeps the mod from
    // touching the file on every launch.
    auto again = writeProtocol(*patched, 4);
    CHECK(again.has_value());
    CHECK(*again == *patched);

    // Whitespace and multi-digit values.
    const std::string spaced = R"({ "setting.core.dev.net-prefer-proto" : 12 })";
    CHECK(readProtocol(spaced) == 12);
    auto spacedPatched = writeProtocol(spaced, 2);
    CHECK(spacedPatched.has_value());
    CHECK(readProtocol(*spacedPatched) == 2);

    // Missing key: inserted as the first entry and the document stays valid.
    const std::string withoutKey = R"({"core.general.autoconnect":true})";
    CHECK(!readProtocol(withoutKey).has_value());
    auto inserted = writeProtocol(withoutKey, 4);
    CHECK(inserted.has_value());
    CHECK(*inserted == R"({"setting.core.dev.net-prefer-proto":4,"core.general.autoconnect":true})");
    CHECK(readProtocol(*inserted) == 4);

    // Empty object.
    auto insertedEmpty = writeProtocol("{}", 1);
    CHECK(insertedEmpty.has_value());
    CHECK(*insertedEmpty == R"({"setting.core.dev.net-prefer-proto":1})");

    // Null value gets replaced instead of being ignored.
    auto fromNull = writeProtocol(R"({"setting.core.dev.net-prefer-proto":null})", 3);
    CHECK(fromNull.has_value());
    CHECK(readProtocol(*fromNull) == 3);

    // A key inside a string value must not be treated as the setting.
    const std::string decoy = R"({"note":"setting.core.dev.net-prefer-proto"})";
    CHECK(!readProtocol(decoy).has_value());

    // The unscoped key from v0.3.0 is not the setting written by Globed.
    CHECK(!readProtocol(R"({"core.dev.net-prefer-proto":4})").has_value());

    // Broken documents are rejected instead of being overwritten.
    CHECK(!writeProtocol("not json", 4).has_value());
    CHECK(!writeProtocol(R"({"setting.core.dev.net-prefer-proto":})", 4).has_value());

    std::cout << "All Globed configuration tests passed\n";
}
