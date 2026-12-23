#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "openmoq/publisher/transport/publisher_transport.h"

namespace openmoq::publisher::transport {

// MoQT transport over the quicst QUIC library, for both raw QUIC and
// WebTransport. One I/O thread per connection owns the quicst endpoint; the
// public methods queue work for it and wait on what it reports.
class QuicstClient final : public PublisherTransport {
public:
    QuicstClient();
    ~QuicstClient() override;

    TransportStatus configure(const EndpointConfig& endpoint, const TlsConfig& tls) override;
    TransportStatus connect() override;
    ConnectionState state() const override;
    TransportStatus open_stream(StreamDirection direction, std::uint64_t& stream_id) override;
    TransportStatus accept_stream(StreamDirection direction,
                                  std::uint64_t& stream_id,
                                  std::chrono::milliseconds timeout) override;
    TransportStatus write_stream(std::uint64_t stream_id,
                                 std::span<const std::uint8_t> bytes,
                                 bool fin) override;
    TransportStatus set_reliable_stream_priority(std::uint64_t stream_id, std::uint8_t priority) override;
    ObjectWriteResult try_write_object(std::uint64_t stream_id,
                                       std::span<const std::uint8_t> bytes,
                                       bool fin,
                                       ObjectWriteOptions options) override;
    TransportStatus read_stream(std::uint64_t stream_id,
                                std::vector<std::uint8_t>& bytes,
                                bool& fin,
                                std::chrono::milliseconds timeout) override;
    TransportStatus reset_stream(std::uint64_t stream_id, std::uint64_t error_code) override;
    std::string connection_id() const override;
    std::optional<PathQuality> path_quality() const override;
    std::optional<MediaQueueState> media_queue_state() const override;
    void note_delivery_timeout(std::chrono::milliseconds timeout) override;
    bool media_stream_expired(std::uint64_t stream_id) const override;
    std::vector<std::uint64_t> media_stream_expiry_events() const override;
    void acknowledge_media_stream_expired(std::uint64_t stream_id) override;
    bool media_stream_peer_stopped(std::uint64_t stream_id) const override;
    std::vector<std::uint64_t> media_stream_peer_stop_events() const override;
    void acknowledge_media_stream_peer_stopped(std::uint64_t stream_id) override;
    std::optional<std::uint64_t> media_stream_peer_stop_error(std::uint64_t stream_id) const override;
    std::optional<std::uint64_t> stream_peer_reset_error(std::uint64_t stream_id) const override;
    TransportStatus close(std::uint64_t application_error_code) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::optional<EndpointConfig> endpoint_;
    std::optional<TlsConfig> tls_;
    ConnectionState state_ = ConnectionState::kIdle;
};

}  // namespace openmoq::publisher::transport
