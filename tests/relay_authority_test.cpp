#include "relay_authority.h"

#include <cstdint>
#include <iostream>
#include <string>

int main() {
    using openmoq::publisher::transport::relay_authority;
    struct Case {
        std::string host;
        std::uint16_t port;
        std::string expected;
    };
    const Case cases[] = {
        {"relay.example.com", 443, "relay.example.com"},
        {"relay.example.com", 4433, "relay.example.com:4433"},
        {"192.0.2.1", 443, "192.0.2.1"},
        {"2001:db8::1", 443, "[2001:db8::1]"},
        {"2001:db8::1", 4433, "[2001:db8::1]:4433"},
        {"[2001:db8::1]", 4433, "[2001:db8::1]:4433"},
    };
    bool ok = true;
    for (const auto& item : cases) {
        const std::string actual = relay_authority(item.host, item.port);
        if (actual != item.expected) {
            std::cerr << "FAIL: " << item.host << " port " << item.port << ": expected " << item.expected << ", got "
                      << actual << '\n';
            ok = false;
        }
    }
    if (ok) {
        std::cout << "relay authority tests passed\n";
    }
    return ok ? 0 : 1;
}
