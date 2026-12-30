#pragma once

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace openmoq::publisher::transport {

enum class TransportKind {
    kRawQuic,
    kWebTransport,
};

// QUIC stack the libmoq publish route asks the libmoq endpoint for. kAuto is
// libmoq's stable default (picoquic for raw QUIC, picoquic WebTransport for
// WebTransport). kMvfst selects Meta's mvfst; it is raw QUIC only and needs
// a build with OPENMOQ_LIBMOQ_ENABLE_MVFST=ON. kMsquic selects Microsoft's
// MsQuic; also raw QUIC only, needs OPENMOQ_LIBMOQ_ENABLE_MSQUIC=ON, and
// verifies against the platform trust store only (no --ca, no --sni
// override). kQuicst selects the quicst engine (sans-I/O, MIT), raw QUIC or WebTransport; needs
// OPENMOQ_LIBMOQ_ENABLE_QUICST=ON. Ignored by the legacy MoqtSession path.
enum class LibmoqBackend {
    kAuto,
    kPicoquic,
    kMvfst,
    kMsquic,
    kQuicst,
};

// QUIC library behind the MoqtSession publish path. kAuto is picoquic when the
// build has it, otherwise quicst (which needs OPENMOQ_ENABLE_QUICST=ON).
// Asking for quicst also bypasses the libmoq publish route.
enum class QuicStack {
    kAuto,
    kPicoquic,
    kQuicst,
};

enum class StreamDirection {
    kBidirectional,
    kUnidirectional,
};

enum class ConnectionState {
    kIdle,
    kConnecting,
    kConnected,
    kClosed,
    kFailed,
};

enum class FailureKind {
    kNone,
    kRetryable,
    kEndpointPermanent,
    kFatal,
    kCancelled,
};

struct EndpointConfig {
    TransportKind transport = TransportKind::kRawQuic;
    std::string host;
    std::uint16_t port = 0;
    std::string alpn = "moq-00";
    std::string application_protocol;
    std::string sni;
    std::string path = "/";
    bool path_explicit = false;
    // WebTransport only: send the CONNECT even when the server omits the
    // reset_stream_at transport parameter. Stream resets then use plain
    // RESET_STREAM, so a reset stream's WebTransport header may not arrive.
    bool webtransport_allow_missing_reset_stream_at = false;
    // The QUIC idle timeout this client offers, in ms. The connection closes
    // after this long without a packet from the peer (the lower of the two
    // peers' values applies), so a lower value notices a relay that vanished
    // sooner. picoquic also uses it as the handshake timeout, so it bounds
    // each connection attempt. The keepalive then runs at half of it. 0 keeps
    // the picoquic default of 30 s and a 5 s keepalive on raw QUIC. A very small
    // value fails every handshake: the CLI accepts 1000 ms and up.
    std::uint32_t idle_timeout_ms = 0;
    // The congestion controller, by its picoquic name: newreno, cubic, dcubic,
    // fast, bbr, bbr1, prague or c4. connect() fails on a name that picoquic
    // does not have. Empty keeps the picoquic default, newreno.
    std::string congestion_control;
};

struct TlsConfig {
    std::string certificate_path;
    std::string private_key_path;
    // PEM CA bundle used to verify the server certificate. When empty and
    // insecure_skip_verify is false, $SSL_CERT_FILE and then the system CA
    // bundle are used; if no usable bundle is found, connect() fails with an
    // actionable error rather than silently skipping verification.
    std::string ca_path;
    // When true, the server certificate is NOT verified. Only use this for
    // local testing against relays with self-signed certificates.
    bool insecure_skip_verify = false;
};

struct TransportStatus {
    bool ok = true;
    std::string message;
    FailureKind failure_kind = FailureKind::kFatal;
    // Engaged for GOAWAY migration; an empty URI reuses the current endpoint.
    std::optional<std::string> migration_uri = std::nullopt;
    std::optional<std::uint64_t> migration_timeout_ms = std::nullopt;

    static TransportStatus success();
    static TransportStatus failure(std::string_view error_message,
                                   FailureKind failure_kind = FailureKind::kFatal);
};

struct ObjectWriteOptions {
    std::uint8_t transport_priority = 255;
    std::optional<std::chrono::steady_clock::time_point> object_deadline;
    std::optional<std::chrono::steady_clock::time_point> subgroup_deadline;
};

enum class ObjectWriteDisposition { kAccepted, kWouldBlock, kFailed };

// The media bytes that try_write_object has admitted and not yet sent, and
// the bound on them past which it answers kWouldBlock.
struct MediaQueueState {
    std::size_t queued_bytes = 0;
    std::size_t capacity = 0;
};

struct ObjectWriteResult {
    ObjectWriteDisposition disposition = ObjectWriteDisposition::kFailed;
    std::string message;
};

// The state of a connection's path as the QUIC stack measures it
// (picoquic_get_default_path_quality). The counters start at 0 with each
// connection.
struct PathQuality {
    std::uint64_t rtt_us = 0;          // smoothed round-trip time
    std::uint64_t rtt_min_us = 0;      // smallest round-trip time since the path opened
    std::uint64_t cwin_bytes = 0;      // congestion window
    std::uint64_t bytes_in_flight = 0; // sent and not yet acknowledged
    std::uint64_t pacing_rate_bytes_per_second = 0;
    std::uint64_t sent_packets = 0;    // packets sent on the path
    std::uint64_t lost_packets = 0;    // packets declared lost
    std::uint64_t timer_losses = 0;    // losses found when a timer expired
    std::uint64_t spurious_losses = 0; // packets declared lost and acknowledged later
};

class PublisherTransport {
public:
    virtual ~PublisherTransport() = default;

    virtual TransportStatus configure(const EndpointConfig& endpoint, const TlsConfig& tls) = 0;
    virtual TransportStatus connect() = 0;
    virtual ConnectionState state() const = 0;
    virtual TransportStatus open_stream(StreamDirection direction, std::uint64_t& stream_id) = 0;
    virtual TransportStatus accept_stream(StreamDirection direction,
                                          std::uint64_t& stream_id,
                                          std::chrono::milliseconds timeout) = 0;
    virtual TransportStatus write_stream(std::uint64_t stream_id,
                                         std::span<const std::uint8_t> bytes,
                                         bool fin) = 0;
    // Assigns a reliable MOQT stream to an explicit transport scheduler class.
    // Sessions call this only for draft-specific stream roles they know; the
    // transport must not infer a role from write order or stream identifiers.
    virtual TransportStatus set_reliable_stream_priority(std::uint64_t stream_id,
                                                         std::uint8_t priority) {
        static_cast<void>(stream_id);
        static_cast<void>(priority);
        return TransportStatus::success();
    }
    virtual ObjectWriteResult try_write_object(std::uint64_t stream_id,
                                               std::span<const std::uint8_t> bytes,
                                               bool fin,
                                               ObjectWriteOptions options) {
        static_cast<void>(options);
        TransportStatus status = write_stream(stream_id, bytes, fin);
        return {
            .disposition = status.ok ? ObjectWriteDisposition::kAccepted
                                     : ObjectWriteDisposition::kFailed,
            .message = std::move(status.message),
        };
    }
    virtual TransportStatus read_stream(std::uint64_t stream_id,
                                        std::vector<std::uint8_t>& bytes,
                                        bool& fin,
                                        std::chrono::milliseconds timeout) = 0;
    virtual TransportStatus reset_stream(std::uint64_t stream_id,
                                         std::uint64_t error_code) = 0;
    virtual std::string connection_id() const = 0;
    // The latest reading of the connection's path, or nothing when the
    // transport does not measure it or has no connection yet.
    virtual std::optional<PathQuality> path_quality() const { return std::nullopt; }
    // How full the try_write_object queue is, or nothing when the transport
    // does not say. A session uses it to keep lower-priority media, such as a
    // FETCH response, from filling the queue that live Objects need.
    virtual std::optional<MediaQueueState> media_queue_state() const { return std::nullopt; }
    // Reports a delivery timeout negotiated on a subscription (MoQT
    // DELIVERY_TIMEOUT / OBJECT_DELIVERY_TIMEOUT / SUBGROUP_DELIVERY_TIMEOUT).
    // Transports use the largest value reported as the bound on how long
    // close() lets queued and in-flight stream data drain before the
    // connection is torn down (draft -16 9.15 / -18 10.11). Optional: the
    // default ignores it and transports fall back to a built-in bound.
    virtual void note_delivery_timeout(std::chrono::milliseconds timeout) { static_cast<void>(timeout); }
    // Stable, non-destructive notification that the transport has already
    // reset this media stream because a delivery deadline won. Sessions use
    // it to retire the owning subgroup without conflating timeout with the
    // three admission outcomes. Optional transports never report expiry.
    virtual bool media_stream_expired(std::uint64_t stream_id) const {
        static_cast<void>(stream_id);
        return false;
    }
    // Returns a stable, non-destructive snapshot of all unacknowledged media
    // stream expiry notifications. This mirrors peer-stop ownership: a
    // session checks every independent sender before releasing an event.
    virtual std::vector<std::uint64_t> media_stream_expiry_events() const {
        return {};
    }
    // Releases a previously observed expiry notification after the owning
    // session has permanently retired that subgroup.
    virtual void acknowledge_media_stream_expired(std::uint64_t stream_id) {
        static_cast<void>(stream_id);
    }
    // Stable, non-destructive notification that the peer sent STOP_SENDING
    // for this media stream.  Sessions use it to retire the owning subgroup
    // without allowing later admissions to recreate that exact stream.
    virtual bool media_stream_peer_stopped(std::uint64_t stream_id) const {
        static_cast<void>(stream_id);
        return false;
    }
    // Returns a stable, non-destructive snapshot of all unacknowledged media
    // stream peer-stop notifications. A session can inspect every sender for
    // ownership before acknowledging an entry, so one independent sender
    // cannot consume another sender's event.
    virtual std::vector<std::uint64_t> media_stream_peer_stop_events() const {
        return {};
    }
    // Releases a previously observed peer-stop notification after the owning
    // session has retired the subgroup. Optional transports have no retained
    // notification state to release.
    virtual void acknowledge_media_stream_peer_stopped(
        std::uint64_t stream_id) {
        static_cast<void>(stream_id);
    }
    // The MoQT stream reset code (draft 18 section 3.3.3) the peer sent with
    // STOP_SENDING for this media stream, while the peer-stop notification is
    // unacknowledged. Empty when the transport could not attribute a code,
    // for example a WebTransport code outside the WT_APPLICATION_ERROR range.
    virtual std::optional<std::uint64_t> media_stream_peer_stop_error(
        std::uint64_t stream_id) const {
        static_cast<void>(stream_id);
        return std::nullopt;
    }
    // The MoQT stream reset code carried by a RESET_STREAM received on this
    // stream, with the same attribution rules as above.
    virtual std::optional<std::uint64_t> stream_peer_reset_error(
        std::uint64_t stream_id) const {
        static_cast<void>(stream_id);
        return std::nullopt;
    }
    virtual TransportStatus close(std::uint64_t application_error_code) = 0;
};

}  // namespace openmoq::publisher::transport
