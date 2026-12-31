#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace openmoq::publisher::transport {

// The authority that names the relay, in the SETUP AUTHORITY of raw QUIC and in
// the WebTransport CONNECT. Port 443, the default, is left out (RFC 3986 section
// 3.2.3), as browsers do: a relay can route on the exact value, so a publisher
// and its viewers must send the same one. An IPv6 address goes in brackets.
inline std::string relay_authority(std::string_view host, std::uint16_t port) {
    std::string authority(host);
    if (host.find(':') != std::string_view::npos && !host.starts_with('[')) {
        authority = "[" + authority + "]";
    }
    if (port != 443) {
        authority += ':';
        authority += std::to_string(port);
    }
    return authority;
}

}  // namespace openmoq::publisher::transport
