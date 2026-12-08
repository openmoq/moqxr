// EndpointConfig::congestion_control picks the congestion controller of the
// connection, over raw QUIC and over WebTransport.
#include "openmoq/publisher/transport/picoquic_client.h"
#include "openmoq/publisher/transport/webtransport_client.h"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <string>

#include <picoquic.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using openmoq::publisher::transport::EndpointConfig;
using openmoq::publisher::transport::PicoquicClient;
using openmoq::publisher::transport::TlsConfig;
using openmoq::publisher::transport::TransportKind;
using openmoq::publisher::transport::TransportStatus;
using openmoq::publisher::transport::WebTransportClient;

bool expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

// newreno under another name, counting the paths it starts on.
std::atomic<int> probe_paths{0};
picoquic_congestion_algorithm_t const* newreno = nullptr;
picoquic_congestion_algorithm_t probe;

void probe_init(picoquic_path_t* path, char const* options, uint64_t current_time) {
    ++probe_paths;
    newreno->alg_init(path, options, current_time);
}

// A UDP port that never answers: the controller starts with the connection, so
// the handshake does not have to finish.
class SilentPort {
public:
    SilentPort() : fd_(socket(AF_INET, SOCK_DGRAM, 0)) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(addr);
        if (fd_ >= 0 && bind(fd_, reinterpret_cast<sockaddr*>(&addr), size) == 0 &&
            getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &size) == 0) {
            port_ = ntohs(addr.sin_port);
        }
    }
    ~SilentPort() {
        if (fd_ >= 0) {
            close(fd_);
        }
    }
    std::uint16_t port() const { return port_; }

private:
    int fd_ = -1;
    std::uint16_t port_ = 0;
};

template <typename Client>
TransportStatus connect_with(const std::string& congestion_control, TransportKind transport, std::uint16_t port) {
    EndpointConfig endpoint;
    endpoint.transport = transport;
    endpoint.host = "127.0.0.1";
    endpoint.port = port;
    endpoint.alpn = transport == TransportKind::kWebTransport ? "h3" : "moq-00";
    endpoint.path = "/moq";
    endpoint.idle_timeout_ms = 1000;
    endpoint.congestion_control = congestion_control;
    Client client;
    const TransportStatus configured = client.configure(endpoint, TlsConfig{.insecure_skip_verify = true});
    return configured.ok ? client.connect() : configured;
}

template <typename Client>
bool endpoint_picks_controller(TransportKind transport, const std::string& label) {
    const SilentPort silent;
    bool ok = expect(silent.port() != 0, label + ": expected a UDP port");

    probe_paths = 0;
    static_cast<void>(connect_with<Client>("probe", transport, silent.port()));
    ok &= expect(probe_paths > 0, label + ": expected the connection to use the named controller");

    probe_paths = 0;
    static_cast<void>(connect_with<Client>("", transport, silent.port()));
    ok &= expect(probe_paths == 0, label + ": expected the picoquic default without a name");

    const TransportStatus unknown = connect_with<Client>("nosuch", transport, silent.port());
    ok &= expect(!unknown.ok && unknown.message.find("\"nosuch\"") != std::string::npos,
                 label + ": expected an unknown name to fail the connection, got: " + unknown.message);
    return ok;
}

}  // namespace

int main() {
    bool ok = true;
    for (const char* name : {"newreno", "cubic", "dcubic", "fast", "bbr", "bbr1", "prague", "c4"}) {
        ok &= expect(picoquic_get_congestion_algorithm(name) != nullptr,
                     std::string("expected picoquic to have ") + name);
    }

    newreno = picoquic_get_congestion_algorithm("newreno");
    if (newreno == nullptr) {
        return 1;
    }
    probe = *newreno;
    probe.congestion_algorithm_id = "probe";
    probe.alg_init = probe_init;
    static picoquic_congestion_algorithm_t const* algorithms[] = {&probe};
    picoquic_register_congestion_control_algorithms(algorithms, 1);

    ok &= endpoint_picks_controller<PicoquicClient>(TransportKind::kRawQuic, "raw QUIC");
    ok &= endpoint_picks_controller<WebTransportClient>(TransportKind::kWebTransport, "WebTransport");
    return ok ? 0 : 1;
}
