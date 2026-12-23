// The Windows headers define min and max as macros unless told not to.
#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include "openmoq/publisher/transport/quicst_client.h"

#include "openmoq/publisher/transport/moqt_control_messages.h"

#include "close_drain_tracker.h"
#include "connect_failure_kind.h"
#include "peer_close.h"
#include "pending_media_queue.h"
#include "tls_verification.h"

#include <quicst.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <sys/socket.h>
#endif

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

namespace openmoq::publisher::transport {

namespace {

constexpr std::size_t kMediaAdmissionCapacity = 4ULL * 1024 * 1024;
constexpr std::size_t kMaxReliablePendingBytes = 4ULL * 1024 * 1024;
// Media handed to quicst and not yet sent: per stream, so that a stream the
// relay has stopped reading holds up no other, and over all streams of a
// priority and of every more urgent one. The rest waits in PendingMediaQueue, where it
// counts against the admission budget and delivery timeouts can still drop it.
constexpr std::size_t kUnsentPerStream = 128 * 1024;
constexpr std::size_t kUnsentLimit = 2 * 1024 * 1024;
constexpr std::uint64_t kPeerStopErrorCode = 0x01;
constexpr std::uint8_t kDefaultStreamPriority = 9;  // as picoquic
constexpr auto kConnectTimeout = std::chrono::seconds(5);
constexpr auto kOpenTimeout = std::chrono::seconds(10);
constexpr auto kCloseFlushTimeout = std::chrono::milliseconds(500);
constexpr int kIdleWaitMs = 10;
// How long sending or receiving may keep failing (a network outage, say)
// before the connection is given up, unless an idle timeout is configured.
constexpr std::uint32_t kIoFailureLimitMs = 30'000;
// A WebTransport peer that closes the session resets its streams just before
// the close arrives. A read that would report only the reset waits this long
// for it, so that the caller sees why the session ended.
constexpr auto kSessionCloseGrace = std::chrono::milliseconds(250);

// The quicst send key for a picoquic-style 8-bit priority: lower goes first,
// an even priority takes turns between its streams and an odd one sends them
// in the order they were opened.
std::uint32_t send_key(std::uint8_t priority, std::uint64_t stream_id) {
    const std::uint32_t order = (priority & 1U) != 0
                                    ? static_cast<std::uint32_t>(std::min<std::uint64_t>(stream_id >> 2, 0xFFFFFF))
                                    : 0;
    return (static_cast<std::uint32_t>(priority) << 24) | order;
}

// Publisher gives WebTransport protocols as a structured-field list ("moqt-16"
// in quotes, as picoquic sends it); quicst takes the plain names.
std::string protocol_names(std::string value) {
    std::erase_if(value, [](char c) { return c == '"' || c == ' '; });
    return value;
}

std::optional<std::uint32_t> congestion_controller(const std::string& name) {
    if (name.empty() || name == "newreno") {
        return QS_CC_NEWRENO;
    }
    if (name == "cubic") {
        return QS_CC_CUBIC;
    }
    if (name == "bbr" || name == "bbr1") {
        return QS_CC_BBR;
    }
    return std::nullopt;
}

struct ResolvedAddress {
    std::string peer;   // "ip:port" or "[v6]:port"
    std::string local;  // the wildcard to bind, same family
};

TransportStatus resolve(const std::string& host, std::uint16_t port, ResolvedAddress& out) {
#ifdef _WIN32
    static const bool winsock_started = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    static_cast<void>(winsock_started);
#endif
    addrinfo hints{};
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* result = nullptr;
    const int lookup = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &result);
    if (lookup != 0 || result == nullptr) {
        return TransportStatus::failure(
            std::string("failed to resolve quicst server address: ") + gai_strerror(lookup),
            resolve_failure_kind(lookup == EAI_NONAME));
    }
    char ip[NI_MAXHOST] = "";
    const int named = getnameinfo(result->ai_addr, static_cast<socklen_t>(result->ai_addrlen), ip, sizeof ip,
                                  nullptr, 0, NI_NUMERICHOST);
    const bool v6 = result->ai_family == AF_INET6;
    freeaddrinfo(result);
    if (named != 0) {
        return TransportStatus::failure("failed to format quicst server address", FailureKind::kRetryable);
    }
    out.peer = (v6 ? "[" + std::string(ip) + "]" : std::string(ip)) + ":" + std::to_string(port);
    out.local = v6 ? "[::]:0" : "0.0.0.0:0";
    return TransportStatus::success();
}

std::string last_error(qs_endpoint* endpoint) {
    char text[256] = "";
    qs_last_error(endpoint, text, sizeof text);
    return text;
}

}  // namespace

struct QuicstClient::Impl {
    struct ReliableWrite {
        std::vector<std::uint8_t> bytes;
        std::size_t offset = 0;
        bool fin = false;
        bool after_media = false;  // queued behind objects on its stream
    };

    struct PendingOpen {
        StreamDirection direction = StreamDirection::kBidirectional;
        std::uint64_t stream_id = 0;
        bool done = false;
        std::string error;
    };

    struct ReceivedStreamData {
        std::vector<std::uint8_t> bytes;
        bool fin = false;
        bool reset = false;  // WebTransport only: the peer reset the stream
    };

    std::mutex mutex;
    std::mutex join_mutex;
    std::condition_variable condition;
    std::thread io_thread;

    // Owned by the I/O thread once it runs; no other thread calls into quicst,
    // except for the waker.
    qs_endpoint* endpoint = nullptr;
    qs_waker* waker = nullptr;
    std::uint64_t conn = 0;
    bool webtransport = false;
    DraftVersion datagram_draft = DraftVersion::kDraft14;
    std::chrono::milliseconds io_failure_limit{kIoFailureLimitMs};

    std::deque<std::shared_ptr<PendingOpen>> pending_opens;
    // Per direction (bidirectional first): the id the next open gets, and the
    // ids already given out that wait for the peer to allow more streams.
    std::optional<std::uint64_t> next_id[2];
    std::deque<std::uint64_t> awaiting_open[2];
    std::set<std::uint64_t> unopened;
    std::map<std::uint64_t, std::deque<ReliableWrite>> reliable_writes;
    std::size_t reliable_bytes = 0;
    std::map<std::uint64_t, std::uint8_t> pending_priorities;
    std::deque<std::pair<std::uint64_t, std::uint64_t>> pending_resets;  // stream, code
    PendingMediaQueue pending_media{kMediaAdmissionCapacity};
    std::set<std::uint64_t> media_streams;  // with something in pending_media
    std::map<std::uint64_t, std::size_t> unsent;
    std::map<std::uint64_t, std::uint8_t> media_priority;
    SubgroupDeadlineTracker subgroup_deadlines;
    std::set<std::uint64_t> timed_out_streams;
    std::set<std::uint64_t> peer_stopped_streams;
    std::map<std::uint64_t, std::uint64_t> peer_stop_errors;
    std::map<std::uint64_t, std::uint64_t> peer_reset_errors;
    std::map<std::uint64_t, ReceivedStreamData> received_streams;
    std::set<std::uint64_t> accepted_streams;

    bool connected = false;
    bool failed = false;
    bool disconnected = false;
    bool close_requested = false;
    bool close_sent = false;
    bool stopped = false;  // the I/O thread has returned
    std::uint64_t close_error_code = 0;
    CloseDrainTracker close_drain;
    std::chrono::steady_clock::time_point close_sent_at{};
    std::string error;
    std::string peer_close_message;
    FailureKind failure_kind = FailureKind::kRetryable;
    std::string connection_id;
    std::optional<PathQuality> path_quality;

    ~Impl() {
        qs_waker_free(waker);
        qs_endpoint_free(endpoint);
    }

    void wake() const {
        if (waker != nullptr) {
            qs_waker_wake(waker);
        }
    }

    std::string closed_message() const {
        if (!peer_close_message.empty()) {
            return peer_close_message;
        }
        if (!error.empty()) {
            return error;
        }
        return close_requested ? "transport close requested" : "connection closed";
    }

    bool unusable() const { return failed || disconnected || stopped; }

    void fail(std::string message) {
        failed = true;
        error = std::move(message);
        drop_all_media();
        condition.notify_all();
    }

    void drop_media(std::uint64_t stream_id) {
        pending_media.clear_stream(stream_id);
        subgroup_deadlines.cancel(stream_id);
        media_streams.erase(stream_id);
        unsent.erase(stream_id);
        media_priority.erase(stream_id);
    }

    void drop_all_media() {
        pending_media.clear_connection();
        subgroup_deadlines.clear();
        media_streams.clear();
        unsent.clear();
        media_priority.clear();
    }

    void drop_reliable(std::uint64_t stream_id) {
        const auto it = reliable_writes.find(stream_id);
        if (it == reliable_writes.end()) {
            return;
        }
        for (const ReliableWrite& write : it->second) {
            reliable_bytes -= write.bytes.size() - write.offset;
        }
        reliable_writes.erase(it);
        condition.notify_all();
    }

    void expire_stream(std::uint64_t stream_id) {
        drop_media(stream_id);
        drop_reliable(stream_id);
        if (timed_out_streams.insert(stream_id).second) {
            pending_resets.emplace_back(stream_id, kDeliveryTimeoutErrorCode);
            condition.notify_all();
        }
    }

    // ---- I/O thread -----------------------------------------------------------------------

    void set_default_priority(std::uint64_t stream_id) {
        qs_stream_set_priority(endpoint, conn, stream_id, send_key(kDefaultStreamPriority, stream_id));
    }

    // As with picoquic, opening at the peer's stream limit does not block: the
    // id is handed out and what is written to it waits for the stream.
    void apply_opens() {
        for (int direction = 0; direction < 2; ++direction) {
            std::deque<std::uint64_t>& waiting = awaiting_open[direction];
            while (!waiting.empty()) {
                std::uint64_t stream_id = 0;
                const int result = qs_stream_open(endpoint, conn, direction == 0 ? 1 : 0, &stream_id);
                if (result == QS_ERR_AGAIN) {
                    break;
                }
                if (result != QS_OK || stream_id != waiting.front()) {
                    fail("quicst failed to open a promised stream: " + last_error(endpoint));
                    return;
                }
                set_default_priority(stream_id);
                unopened.erase(stream_id);
                waiting.pop_front();
            }
        }
        std::erase_if(pending_opens, [this](const std::shared_ptr<PendingOpen>& open) {
            const int direction = open->direction == StreamDirection::kBidirectional ? 0 : 1;
            std::optional<std::uint64_t>& next = next_id[direction];
            int result = QS_ERR_AGAIN;
            if (awaiting_open[direction].empty()) {
                result = qs_stream_open(endpoint, conn, direction == 0 ? 1 : 0, &open->stream_id);
            }
            if (result == QS_OK) {
                set_default_priority(open->stream_id);
                next = open->stream_id + 4;
            } else if (result == QS_ERR_AGAIN) {
                if (!next.has_value()) {
                    return false;  // no id to promise yet: keep waiting
                }
                open->stream_id = *next;
                next = *next + 4;
                awaiting_open[direction].push_back(open->stream_id);
                unopened.insert(open->stream_id);
            } else {
                open->error = "quicst failed to open a stream: " + last_error(endpoint);
            }
            open->done = true;
            condition.notify_all();
            return true;
        });
    }

    // Returns false when quicst takes no more of this stream for now.
    bool feed_reliable(std::uint64_t stream_id, bool& wrote) {
        const auto it = reliable_writes.find(stream_id);
        if (it == reliable_writes.end()) {
            return true;
        }
        std::deque<ReliableWrite>& writes = it->second;
        while (!writes.empty()) {
            ReliableWrite& write = writes.front();
            if (write.after_media && media_streams.contains(stream_id)) {
                return true;  // the objects go first
            }
            const std::size_t remaining = write.bytes.size() - write.offset;
            if (remaining != 0) {
                const std::int64_t count =
                    qs_stream_write(endpoint, conn, stream_id, write.bytes.data() + write.offset, remaining);
                if (count < 0) {
                    drop_reliable(stream_id);  // stopped or reset: it takes no more data
                    return true;
                }
                write.offset += static_cast<std::size_t>(count);
                reliable_bytes -= static_cast<std::size_t>(count);
                wrote = wrote || count != 0;
                if (write.offset != write.bytes.size()) {
                    return false;
                }
            }
            if (write.fin) {
                qs_stream_finish(endpoint, conn, stream_id);
                wrote = true;
            }
            writes.pop_front();
            condition.notify_all();
        }
        reliable_writes.erase(it);
        return true;
    }

    // Writes `stream_id`'s queued objects while less than kUnsentLimit, counting
    // `ahead`, waits to be sent. Returns the bytes this stream now has waiting.
    std::size_t feed_media(std::uint64_t stream_id, std::size_t ahead, bool& wrote) {
        const auto found = unsent.find(stream_id);
        std::size_t waiting = found == unsent.end() ? 0 : found->second;
        while (waiting < kUnsentPerStream && ahead + waiting < kUnsentLimit) {
            const PendingMediaFront front = pending_media.inspect_front(stream_id, std::chrono::steady_clock::now());
            if (front.status == PendingMediaFrontStatus::kExpired) {
                expire_stream(stream_id);
                return 0;
            }
            const PendingMediaWrite* write = front.write;
            if (write == nullptr) {
                media_streams.erase(stream_id);
                break;
            }
            const auto applied = media_priority.find(stream_id);
            if (applied == media_priority.end() || applied->second != write->transport_priority) {
                qs_stream_set_priority(endpoint, conn, stream_id,
                                       send_key(write->transport_priority, stream_id));
                media_priority.insert_or_assign(stream_id, write->transport_priority);
            }
            const std::size_t remaining = write->bytes.size() - write->offset;
            const std::size_t offered = std::min({remaining, kUnsentPerStream - waiting, kUnsentLimit - ahead - waiting});
            const bool fin = write->fin;
            std::int64_t count = 0;
            if (offered != 0) {
                count = qs_stream_write(endpoint, conn, stream_id, write->bytes.data() + write->offset, offered);
                if (count < 0) {
                    drop_media(stream_id);
                    return 0;
                }
                if (count == 0) {
                    break;
                }
                wrote = true;
                waiting += static_cast<std::size_t>(count);
                unsent[stream_id] = waiting;
            }
            const bool completed = static_cast<std::size_t>(count) == remaining;
            pending_media.consume(stream_id, static_cast<std::size_t>(count));
            condition.notify_all();
            if (completed && fin) {
                qs_stream_finish(endpoint, conn, stream_id);
                wrote = true;
                pending_media.clear_stream(stream_id);
                media_streams.erase(stream_id);
                break;
            }
        }
        return waiting;
    }

    // The most urgent streams first, in opening order among equals.
    void feed_all_media(bool& wrote) {
        std::set<std::pair<std::uint8_t, std::uint64_t>> order;
        const std::set<std::uint64_t> queued = media_streams;
        for (const std::uint64_t stream_id : queued) {
            // Objects and plain writes to one stream keep the order they were given in.
            const auto reliable = reliable_writes.find(stream_id);
            if (reliable != reliable_writes.end() && !reliable->second.front().after_media) {
                continue;
            }
            if (unopened.contains(stream_id)) {
                // Its deadline still runs.
                if (pending_media.inspect_front(stream_id, std::chrono::steady_clock::now()).status ==
                    PendingMediaFrontStatus::kExpired) {
                    expire_stream(stream_id);
                }
                continue;
            }
            const PendingMediaFront front = pending_media.inspect_front(stream_id, std::chrono::steady_clock::now());
            if (front.status == PendingMediaFrontStatus::kExpired) {
                expire_stream(stream_id);
            } else if (front.write == nullptr) {
                media_streams.erase(stream_id);
            } else {
                order.emplace(front.write->transport_priority, stream_id);
            }
        }
        std::map<std::uint8_t, std::size_t> waiting;  // unsent bytes by priority
        for (const auto& [stream_id, bytes] : unsent) {
            const auto priority = media_priority.find(stream_id);
            if (priority != media_priority.end() && !media_streams.contains(stream_id)) {
                waiting[priority->second] += bytes;
            }
        }
        std::size_t fed = 0;  // unsent bytes of the queued streams served so far
        for (const auto& [priority, stream_id] : order) {
            std::size_t ahead = fed;
            for (auto it = waiting.begin(); it != waiting.end() && it->first <= priority; ++it) {
                ahead += it->second;
            }
            fed += feed_media(stream_id, ahead, wrote);
        }
    }

    // Does the queued work. Returns true when quicst was given something to
    // send, so that the next poll must not wait.
    bool apply() {
        bool wrote = false;
        const auto now = std::chrono::steady_clock::now();
        apply_opens();
        for (const DeliveryTimeoutReset& reset : subgroup_deadlines.take_expired(now)) {
            expire_stream(reset.stream_id);
        }
        std::erase_if(pending_priorities, [this](const auto& entry) {
            if (unopened.contains(entry.first)) {
                return false;
            }
            // Fails only for a stream that is gone: nothing left to prioritize.
            qs_stream_set_priority(endpoint, conn, entry.first, send_key(entry.second, entry.first));
            return true;
        });

        std::vector<std::uint64_t> reliable;
        for (const auto& [stream_id, writes] : reliable_writes) {
            if (!unopened.contains(stream_id)) {
                reliable.push_back(stream_id);
            }
        }
        for (const std::uint64_t stream_id : reliable) {
            static_cast<void>(feed_reliable(stream_id, wrote));
        }
        feed_all_media(wrote);

        std::erase_if(pending_resets, [this, &wrote](const auto& reset) {
            if (unopened.contains(reset.first)) {
                return false;
            }
            qs_stream_reset(endpoint, conn, reset.first, reset.second);
            wrote = true;
            return true;
        });

        if (close_requested && !close_sent && connected && !disconnected) {
            const bool queued = !reliable_writes.empty() || !media_streams.empty() || !pending_resets.empty();
            bool drained = !queued && qs_conn_flushed(endpoint, conn) == 1;
            if (!drained && now >= close_drain.deadline) {
                std::cerr << "[quicst-client] warning: close drain timed out after " << close_drain.bound.count()
                          << " ms; closing with undelivered data\n";
                drained = true;
            }
            if (drained) {
                qs_conn_close(endpoint, conn, close_error_code, "");
                close_sent = true;
                close_sent_at = now;
                wrote = true;
            }
        }
        return wrote;
    }

    void on_closed(const qs_event& event) {
        char reason[512] = "";
        qs_conn_close_reason(endpoint, conn, reason, sizeof reason);
        const bool remote = (event.flags & QS_FLAG_REMOTE) != 0;
        const bool application = (event.flags & QS_FLAG_APP) != 0;
        disconnected = true;
        drop_all_media();
        condition.notify_all();
        if (close_requested) {
            return;
        }
        if (!connected) {
            failed = true;
            const std::uint64_t code = application ? 0 : event.code;
            failure_kind = handshake_failure_kind(remote ? 0 : code, remote ? code : 0);
            error = "connection closed before reaching ready state: " + std::string(reason);
            if (code != 0) {
                error += std::string(remote ? "; peer: " : "; local: ") + tlsverify::describe_quic_error(code);
            }
            if (!remote && tlsverify::is_certificate_verification_error(code)) {
                error +=
                    " -- server certificate verification failed; check the server certificate, ca_path (--ca), "
                    "and that the SNI/host matches the certificate, or set insecure_skip_verify (--insecure) to "
                    "intentionally skip verification";
            }
            return;
        }
        if (remote) {
            peer_close_message = describe_peer_close(PeerClose{
                .application_error = application ? event.code : 0,
                .transport_error = application ? 0 : event.code,
                .reason = reason,
            });
        }
        if (error.empty()) {
            error = peer_close_message.empty() ? "connection lost: " + std::string(reason) : peer_close_message;
        }
    }

    bool peer_takes_datagrams() {
        qs_conn_stats stats{};
        return qs_conn_get_stats(endpoint, conn, &stats) == QS_OK && stats.peer_max_datagram_frame_size != 0;
    }

    void on_datagram() {
        std::vector<std::uint8_t> buffer(65536);
        for (;;) {
            const std::int64_t length = qs_datagram_recv(endpoint, conn, buffer.data(), buffer.size());
            if (length <= 0) {
                return;
            }
            if (!validate_publisher_datagram({buffer.data(), static_cast<std::size_t>(length)}, datagram_draft)) {
                const std::uint64_t fault = take_decode_fault();
                const std::uint64_t code = fault != 0 ? fault : 0x3;
                fail(code == 0x3 ? "invalid MOQT datagram (PROTOCOL_VIOLATION)"
                                 : "invalid MOQT datagram (code " + std::to_string(code) + ")");
                qs_conn_close(endpoint, conn, code, "invalid MOQT datagram");
                return;
            }
            // This publisher never subscribes to incoming tracks. Every received
            // Object alias is unknown, which MOQT permits us to discard.
        }
    }

    void on_readable(std::uint64_t stream_id) {
        std::uint8_t buffer[16384];
        for (;;) {
            int fin = 0;
            const std::int64_t count = qs_stream_read(endpoint, conn, stream_id, buffer, sizeof buffer, &fin);
            if (count < 0 || (count == 0 && fin == 0)) {
                return;
            }
            ReceivedStreamData& received = received_streams[stream_id];
            received.bytes.insert(received.bytes.end(), buffer, buffer + count);
            received.fin = received.fin || fin != 0;
            condition.notify_all();
            if (fin != 0) {
                return;
            }
        }
    }

    void handle(const qs_event& event) {
        if (event.conn != conn) {
            return;
        }
        switch (event.kind) {
            case QS_EV_CONNECTED:
                // RFC 9221 negotiation is mandatory even for stream-only MOQT publishers.
                if (!peer_takes_datagrams()) {
                    fail("QUIC DATAGRAM not negotiated: peer omitted max_datagram_frame_size");
                    qs_conn_close(endpoint, conn, 0x3, "QUIC DATAGRAM not negotiated");
                    return;
                }
                connected = true;
                break;
            case QS_EV_STREAM_OPENED:
                if ((event.stream & 0x2) == 0) {
                    set_default_priority(event.stream);  // our replies go on it
                }
                return;
            case QS_EV_STREAM_READABLE:
                on_readable(event.stream);
                return;
            case QS_EV_STREAM_RESET:
                peer_reset_errors.insert_or_assign(event.stream, event.code);
                drop_media(event.stream);
                if (webtransport) {
                    // As with picoquic, a waiting read ends here.
                    ReceivedStreamData& received = received_streams[event.stream];
                    received.fin = true;
                    received.reset = true;
                }
                break;
            case QS_EV_STREAM_STOPPED:
                drop_media(event.stream);
                drop_reliable(event.stream);
                peer_stopped_streams.insert(event.stream);
                peer_stop_errors.insert_or_assign(event.stream, event.code);
                pending_resets.emplace_back(event.stream, kPeerStopErrorCode);
                break;
            case QS_EV_STREAM_DRAINED:
                unsent.erase(event.stream);
                return;
            case QS_EV_STREAM_COMMITTED:
                subgroup_deadlines.cancel(event.stream);
                return;
            case QS_EV_STREAM_CLOSED:
                drop_media(event.stream);
                drop_reliable(event.stream);
                break;
            case QS_EV_DATAGRAM:
                on_datagram();
                return;
            case QS_EV_CLOSED:
                on_closed(event);
                return;
            default:
                return;
        }
        condition.notify_all();
    }

    void update_path_quality() {
        qs_conn_stats stats{};
        if (!connected || qs_conn_get_stats(endpoint, conn, &stats) != QS_OK) {
            return;
        }
        // quicst reports the smoothed round trip only; the smallest one seen
        // stands in for the minimum. It has no timer or spurious loss counts.
        const std::uint64_t previous_min = path_quality ? path_quality->rtt_min_us : 0;
        path_quality = PathQuality{
            .rtt_us = stats.rtt_us,
            .rtt_min_us = previous_min == 0 ? stats.rtt_us : std::min(previous_min, stats.rtt_us),
            .cwin_bytes = stats.congestion_window,
            .bytes_in_flight = stats.bytes_in_flight,
            .pacing_rate_bytes_per_second = stats.pacing_rate,
            .sent_packets = stats.packets_sent,
            .lost_packets = stats.packets_lost,
        };
    }

    void run() {
        std::unique_lock<std::mutex> lock(mutex);
        std::optional<std::chrono::steady_clock::time_point> failing_since;
        for (;;) {
            const bool wrote = apply();
            if (close_requested) {
                const bool never_connected = !connected;
                const bool flushed =
                    close_sent && std::chrono::steady_clock::now() >= close_sent_at + kCloseFlushTimeout;
                if (disconnected || never_connected || flushed) {
                    break;
                }
            } else if (disconnected || failed) {
                break;
            }
            lock.unlock();
            const int polled = qs_poll(endpoint, wrote ? 0 : kIdleWaitMs);
            if (polled < 0) {
                // QUIC retransmits what was lost; do not spin meanwhile.
                std::this_thread::sleep_for(std::chrono::milliseconds(kIdleWaitMs));
            }
            lock.lock();
            if (polled >= 0) {
                failing_since.reset();
            } else if (!failing_since) {
                failing_since = std::chrono::steady_clock::now();
            } else if (std::chrono::steady_clock::now() - *failing_since >= io_failure_limit) {
                fail("quicst I/O failed: " + last_error(endpoint));
                break;
            }
            qs_event event;
            while (qs_next_event(endpoint, &event) == 1) {
                handle(event);
            }
            update_path_quality();
        }
        // Lets a CONNECTION_CLOSE queued by a failure above leave.
        lock.unlock();
        qs_poll(endpoint, 0);
        lock.lock();
        stopped = true;
        drop_all_media();
        condition.notify_all();
    }
};

QuicstClient::QuicstClient() : impl_(std::make_unique<Impl>()) {}

QuicstClient::~QuicstClient() {
    static_cast<void>(close(0));
}

TransportStatus QuicstClient::configure(const EndpointConfig& endpoint, const TlsConfig& tls) {
    static_cast<void>(close(0));
    impl_ = std::make_unique<Impl>();
    endpoint_ = endpoint;
    tls_ = tls;
    state_ = ConnectionState::kIdle;
    impl_->webtransport = endpoint.transport == TransportKind::kWebTransport;
    // Publisher preserves the MOQT profile here even with an ALPN override.
    const std::string protocol = protocol_names(endpoint.application_protocol.empty() && !impl_->webtransport
                                                    ? endpoint.alpn
                                                    : endpoint.application_protocol);
    for (const auto draft : {DraftVersion::kDraft16, DraftVersion::kDraft17, DraftVersion::kDraft18,
                             DraftVersion::kDraft21, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        if (protocol == default_alpn(draft)) {
            impl_->datagram_draft = draft;
            break;
        }
    }
    return TransportStatus::success();
}

TransportStatus QuicstClient::connect() {
    if (!endpoint_.has_value()) {
        state_ = ConnectionState::kFailed;
        return TransportStatus::failure("quicst transport is not configured");
    }
    if (impl_->endpoint != nullptr) {
        // A second connect on the same configuration starts over.
        const EndpointConfig endpoint = *endpoint_;
        const TlsConfig tls = tls_.value_or(TlsConfig{});
        static_cast<void>(configure(endpoint, tls));
    }
    state_ = ConnectionState::kConnecting;
    const auto failed = [this](std::string message, FailureKind kind = FailureKind::kFatal) {
        state_ = ConnectionState::kFailed;
        return TransportStatus::failure(message, kind);
    };

    const std::optional<std::uint32_t> controller = congestion_controller(endpoint_->congestion_control);
    if (!controller.has_value()) {
        return failed("quicst has no congestion controller named \"" + endpoint_->congestion_control +
                      "\"; it has newreno, cubic and bbr");
    }
    ResolvedAddress address;
    if (TransportStatus resolved = resolve(endpoint_->host, endpoint_->port, address); !resolved.ok) {
        state_ = ConnectionState::kFailed;
        return resolved;
    }
    const TlsConfig tls = tls_.value_or(TlsConfig{});
    std::string root_file;
    if (TransportStatus resolved = tlsverify::resolve_root_certificate_file(tls, root_file); !resolved.ok) {
        state_ = ConnectionState::kFailed;
        return resolved;
    }

    qs_config config;
    qs_config_default(&config);
    config.alpn = impl_->webtransport ? "h3" : endpoint_->alpn.c_str();
    config.ca_path = tls.insecure_skip_verify ? nullptr : root_file.c_str();
    config.insecure_skip_verify = tls.insecure_skip_verify ? 1 : 0;
    config.congestion_control = *controller;
    config.report_drained = 1;
    if (endpoint_->idle_timeout_ms > 0) {
        config.idle_timeout_ms = endpoint_->idle_timeout_ms;
        impl_->io_failure_limit = std::chrono::milliseconds(endpoint_->idle_timeout_ms);
    }
    // A publisher waiting for a SUBSCRIBE sends nothing else to keep the
    // connection open.
    config.keep_alive_ms = endpoint_->idle_timeout_ms > 0 ? endpoint_->idle_timeout_ms / 2 : 5000;

    char error[256] = "";
    impl_->endpoint = qs_endpoint_new(&config, 0, error, sizeof error);
    if (impl_->endpoint == nullptr) {
        return failed(std::string("failed to create quicst endpoint: ") + error);
    }
    if (qs_bind(impl_->endpoint, address.local.c_str()) != QS_OK) {
        return failed("failed to bind a UDP socket: " + last_error(impl_->endpoint), FailureKind::kRetryable);
    }
    impl_->waker = qs_waker_new(impl_->endpoint);

    const std::string& server_name = endpoint_->sni.empty() ? endpoint_->host : endpoint_->sni;
    const std::string offered = protocol_names(endpoint_->application_protocol);
    impl_->conn =
        impl_->webtransport
            ? qs_wt_connect(impl_->endpoint, address.peer.c_str(), server_name.c_str(), endpoint_->path.c_str(),
                            nullptr, offered.empty() ? nullptr : offered.c_str())
            : qs_connect(impl_->endpoint, address.peer.c_str(), server_name.c_str());
    if (impl_->conn == 0) {
        return failed("failed to start quicst connection: " + last_error(impl_->endpoint),
                      FailureKind::kRetryable);
    }
    char local[96] = "";
    qs_local_addr(impl_->endpoint, local, sizeof local);
    impl_->connection_id = std::string("quicst-") + local + "-" + std::to_string(impl_->conn);

    impl_->io_thread = std::thread([impl = impl_.get()] { impl->run(); });

    std::unique_lock<std::mutex> lock(impl_->mutex);
    const bool completed = impl_->condition.wait_for(lock, kConnectTimeout, [&] {
        return impl_->connected || impl_->unusable();
    });
    if (completed && impl_->connected && !impl_->failed && !impl_->disconnected) {
        state_ = ConnectionState::kConnected;
        return TransportStatus::success();
    }
    if (!completed) {
        impl_->fail("timed out waiting for quicst handshake");
        impl_->wake();
    }
    return failed(impl_->error.empty() ? "quicst handshake failed" : impl_->error, impl_->failure_kind);
}

ConnectionState QuicstClient::state() const {
    // As with picoquic: a connection the peer dropped is lost, a close we
    // asked for stays connected until close() runs.
    if (state_ == ConnectionState::kConnected) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if ((impl_->disconnected || impl_->stopped) && !impl_->close_requested) {
            return ConnectionState::kFailed;
        }
    }
    return state_;
}

TransportStatus QuicstClient::open_stream(StreamDirection direction, std::uint64_t& stream_id) {
    if (state_ != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }
    auto open = std::make_shared<Impl::PendingOpen>();
    open->direction = direction;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    if (impl_->unusable() || impl_->close_requested) {
        return TransportStatus::failure(impl_->closed_message());
    }
    impl_->pending_opens.push_back(open);
    impl_->wake();
    impl_->condition.wait_for(lock, kOpenTimeout,
                              [&] { return open->done || impl_->unusable() || impl_->close_requested; });
    if (!open->done) {
        std::erase(impl_->pending_opens, open);
        return TransportStatus::failure(impl_->unusable() || impl_->close_requested
                                            ? impl_->closed_message()
                                                          : "timed out waiting for the peer's stream limit");
    }
    if (!open->error.empty()) {
        return TransportStatus::failure(open->error);
    }
    stream_id = open->stream_id;
    return TransportStatus::success();
}

TransportStatus QuicstClient::write_stream(std::uint64_t stream_id,
                                           std::span<const std::uint8_t> bytes,
                                           bool fin) {
    if (state_ != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }
    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->condition.wait_for(lock, std::chrono::seconds(30), [&] {
        return impl_->unusable() || impl_->close_requested || impl_->reliable_bytes < kMaxReliablePendingBytes;
    });
    if (impl_->unusable()) {
        return TransportStatus::failure(impl_->closed_message());
    }
    impl_->reliable_writes[stream_id].push_back(
        {.bytes = std::vector<std::uint8_t>(bytes.begin(), bytes.end()),
         .offset = 0,
         .fin = fin,
         .after_media = impl_->media_streams.contains(stream_id)});
    impl_->reliable_bytes += bytes.size();
    impl_->wake();
    return TransportStatus::success();
}

TransportStatus QuicstClient::set_reliable_stream_priority(std::uint64_t stream_id, std::uint8_t priority) {
    if (state_ != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->pending_priorities.insert_or_assign(stream_id, priority);
    impl_->wake();
    return TransportStatus::success();
}

ObjectWriteResult QuicstClient::try_write_object(std::uint64_t stream_id,
                                                 std::span<const std::uint8_t> bytes,
                                                 bool fin,
                                                 ObjectWriteOptions options) {
    if (state_ != ConnectionState::kConnected) {
        return {ObjectWriteDisposition::kFailed, "transport is not connected"};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->unusable() || impl_->close_requested) {
        return {ObjectWriteDisposition::kFailed, impl_->closed_message()};
    }
    if (impl_->timed_out_streams.contains(stream_id)) {
        return {ObjectWriteDisposition::kFailed, "media subgroup stream already expired"};
    }
    if (impl_->peer_stopped_streams.contains(stream_id)) {
        return {ObjectWriteDisposition::kFailed, "media subgroup stream stopped by peer"};
    }
    if (bytes.empty() && !fin) {
        return {ObjectWriteDisposition::kAccepted, {}};
    }
    const MediaAdmission admission = impl_->pending_media.try_push({
        .stream_id = stream_id,
        .bytes = std::vector<std::uint8_t>(bytes.begin(), bytes.end()),
        .offset = 0,
        .fin = fin,
        .transport_priority = options.transport_priority,
        .object_deadline = options.object_deadline,
        .subgroup_deadline = options.subgroup_deadline,
    });
    if (admission == MediaAdmission::kOversized) {
        return {ObjectWriteDisposition::kFailed, "media object exceeds the connection admission budget"};
    }
    if (admission == MediaAdmission::kWouldBlock) {
        return {ObjectWriteDisposition::kWouldBlock, "media admission budget is full"};
    }
    if (options.subgroup_deadline.has_value()) {
        impl_->subgroup_deadlines.arm(stream_id, *options.subgroup_deadline);
    }
    impl_->media_streams.insert(stream_id);
    impl_->wake();
    return {ObjectWriteDisposition::kAccepted, {}};
}

TransportStatus QuicstClient::accept_stream(StreamDirection direction,
                                            std::uint64_t& stream_id,
                                            std::chrono::milliseconds timeout) {
    if (state_ != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }
    // Server-initiated stream ids end in 01 (bidirectional) or 11.
    const std::uint64_t kind = direction == StreamDirection::kBidirectional ? 0x1 : 0x3;
    const auto next = [this, kind]() -> std::optional<std::uint64_t> {
        for (const auto& [id, received] : impl_->received_streams) {
            if ((id & 0x3) == kind && !impl_->accepted_streams.contains(id)) {
                return id;
            }
        }
        return std::nullopt;
    };
    std::unique_lock<std::mutex> lock(impl_->mutex);
    const bool ready = impl_->condition.wait_for(lock, timeout, [&] {
        return impl_->unusable() || impl_->close_requested || next().has_value();
    });
    if (!ready) {
        return TransportStatus::failure("timed out waiting for stream data");
    }
    if (impl_->unusable() || impl_->close_requested) {
        return TransportStatus::failure(impl_->closed_message());
    }
    stream_id = *next();
    impl_->accepted_streams.insert(stream_id);
    return TransportStatus::success();
}

TransportStatus QuicstClient::read_stream(std::uint64_t stream_id,
                                          std::vector<std::uint8_t>& bytes,
                                          bool& fin,
                                          std::chrono::milliseconds timeout) {
    if (state_ != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }
    std::unique_lock<std::mutex> lock(impl_->mutex);
    const bool ready = impl_->condition.wait_for(lock, timeout, [&] {
        return impl_->received_streams.contains(stream_id) || impl_->unusable() || impl_->close_requested;
    });
    if (!ready) {
        return TransportStatus::failure("timed out waiting for stream data");
    }
    auto it = impl_->received_streams.find(stream_id);
    if (it != impl_->received_streams.end() && it->second.reset && it->second.bytes.empty()) {
        if (impl_->condition.wait_for(lock, kSessionCloseGrace, [&] { return impl_->unusable(); })) {
            return TransportStatus::failure(impl_->closed_message());
        }
        it = impl_->received_streams.find(stream_id);
    }
    if (it == impl_->received_streams.end()) {
        return TransportStatus::failure(impl_->closed_message());
    }
    bytes = std::move(it->second.bytes);
    fin = it->second.fin;
    impl_->received_streams.erase(it);
    return TransportStatus::success();
}

TransportStatus QuicstClient::reset_stream(std::uint64_t stream_id, std::uint64_t error_code) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->conn == 0 || impl_->stopped) {
        return TransportStatus::failure("transport is not connected");
    }
    if (error_code == kDeliveryTimeoutErrorCode) {
        impl_->expire_stream(stream_id);
    } else {
        impl_->drop_media(stream_id);
        impl_->drop_reliable(stream_id);
        impl_->pending_resets.emplace_back(stream_id, error_code);
    }
    impl_->wake();
    return TransportStatus::success();
}

std::string QuicstClient::connection_id() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->connection_id;
}

std::optional<PathQuality> QuicstClient::path_quality() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->path_quality;
}

void QuicstClient::note_delivery_timeout(std::chrono::milliseconds timeout) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->close_drain.note_delivery_timeout(timeout);
}

std::optional<MediaQueueState> QuicstClient::media_queue_state() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return MediaQueueState{impl_->pending_media.queued_bytes(), kMediaAdmissionCapacity};
}

bool QuicstClient::media_stream_expired(std::uint64_t stream_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->timed_out_streams.contains(stream_id);
}

std::vector<std::uint64_t> QuicstClient::media_stream_expiry_events() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return {impl_->timed_out_streams.begin(), impl_->timed_out_streams.end()};
}

void QuicstClient::acknowledge_media_stream_expired(std::uint64_t stream_id) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->timed_out_streams.erase(stream_id);
}

bool QuicstClient::media_stream_peer_stopped(std::uint64_t stream_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->peer_stopped_streams.contains(stream_id);
}

std::vector<std::uint64_t> QuicstClient::media_stream_peer_stop_events() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return {impl_->peer_stopped_streams.begin(), impl_->peer_stopped_streams.end()};
}

void QuicstClient::acknowledge_media_stream_peer_stopped(std::uint64_t stream_id) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->peer_stopped_streams.erase(stream_id);
    impl_->peer_stop_errors.erase(stream_id);
}

std::optional<std::uint64_t> QuicstClient::media_stream_peer_stop_error(std::uint64_t stream_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->peer_stop_errors.find(stream_id);
    return it == impl_->peer_stop_errors.end() ? std::nullopt : std::optional<std::uint64_t>(it->second);
}

std::optional<std::uint64_t> QuicstClient::stream_peer_reset_error(std::uint64_t stream_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->peer_reset_errors.find(stream_id);
    return it == impl_->peer_reset_errors.end() ? std::nullopt : std::optional<std::uint64_t>(it->second);
}

TransportStatus QuicstClient::close(std::uint64_t application_error_code) {
    std::lock_guard<std::mutex> join_lock(impl_->join_mutex);
    if (impl_->io_thread.joinable()) {
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->close_requested = true;
            impl_->close_error_code = application_error_code;
            impl_->close_drain.arm();
            impl_->wake();
            impl_->condition.notify_all();
        }
        impl_->io_thread.join();
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->timed_out_streams.clear();
        // A later connection reports its own path, not this one's.
        impl_->path_quality.reset();
    }
    state_ = ConnectionState::kClosed;
    return TransportStatus::success();
}

}  // namespace openmoq::publisher::transport
