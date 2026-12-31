#include "openmoq/publisher/transport/webtransport_client.h"

#include "openmoq/publisher/transport/moqt_control_messages.h"

#include "close_drain_tracker.h"
#include "pending_media_queue.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef OPENMOQ_HAS_PICOQUIC
#include "picoquic_close_drain.h"

#include <picoquic.h>
#include <picoquic_packet_loop.h>
#include <picoquic_utils.h>
#include <picosocks.h>
#include <h3zero.h>
#include <h3zero_common.h>
#include <pico_webtransport.h>

#include "connect_failure_kind.h"
#include "tls_verification.h"
#include "peer_close.h"
#include "picoquic_stream_errors.h"
#include "relay_authority.h"
#include "webtransport_error_codes.h"
#include "webtransport_requirements.h"
#endif

namespace openmoq::publisher::transport {

namespace {
constexpr std::size_t kMediaAdmissionCapacity = 4ULL * 1024 * 1024;
constexpr std::uint64_t kPeerStopErrorCode = 0x01;
constexpr std::size_t kAppliedMediaPriorityHistoryCapacity = 256;

#ifdef OPENMOQ_HAS_PICOQUIC
// picoquic finds congestion controllers by name in a process-wide list. It is
// filled before main(), so that clients on several threads only read it.
[[maybe_unused]] const bool kCongestionControllersRegistered = [] {
    picoquic_register_all_congestion_control_algorithms();
    return true;
}();
#endif
}

struct WebTransportClient::Impl {
    explicit Impl(std::size_t capacity) : media_capacity(capacity), pending_media(capacity) {}

    struct PendingWrite {
        std::uint64_t stream_id = 0;
        std::vector<std::uint8_t> bytes;
        bool fin = false;
    };

    struct PendingOpen {
        StreamDirection direction = StreamDirection::kBidirectional;
        std::uint64_t assigned_stream_id = 0;
        bool completed = false;
        bool failed = false;
        std::string error;
    };

    struct ReceivedStreamData {
        std::vector<std::uint8_t> bytes;
        bool fin = false;
        // MoQT code of a RESET_STREAM from the peer; empty if none was sent
        // or the WebTransport code could not be mapped back.
        std::optional<std::uint64_t> reset_error;
    };

    struct PendingReset {
        std::uint64_t stream_id = 0;
        std::uint64_t error_code = 0;
    };

    std::mutex mutex;
    std::condition_variable condition;
    std::deque<PendingOpen*> pending_opens;
    std::deque<PendingWrite> pending_writes;
    std::deque<PendingReset> pending_resets;
    const std::size_t media_capacity;
    PendingMediaQueue pending_media;
    SubgroupDeadlineTracker subgroup_deadlines;
    std::set<std::uint64_t> pending_media_activations;
    std::set<std::uint64_t> media_streams_with_pending;
    std::set<std::uint64_t> timed_out_media_streams;
    std::set<std::uint64_t> peer_stopped_media_streams;
    std::map<std::uint64_t, std::uint64_t> peer_stop_errors;
    std::map<std::uint64_t, ReceivedStreamData> received_streams;
    std::set<std::uint64_t> application_streams;
    std::set<std::uint64_t> accepted_streams;
    std::map<std::uint64_t, std::uint8_t> pending_reliable_stream_priorities;
    std::deque<std::pair<std::uint64_t, std::uint8_t>>
        applied_reliable_stream_priorities;
    std::deque<std::pair<std::uint64_t, std::uint8_t>>
        applied_media_stream_priorities;
    bool connected = false;
    DraftVersion datagram_draft = DraftVersion::kDraft14;
    bool failed = false;
    bool disconnected = false;
    bool protocol_error_close = false;
    bool close_requested = false;
    bool close_sent = false;
    // Packet-loop thread only: the CLOSE_WEBTRANSPORT_SESSION capsule is
    // queued and the QUIC close waits for it to drain.
    bool close_capsule_queued = false;
    std::uint64_t close_error_code = 0;
    // Armed by close(): bounds how long the packet loop may hold the QUIC
    // close while queued/in-flight stream data drains (picoquic_close_drain.h).
    CloseDrainTracker close_drain;
    bool loop_ready = false;
    bool loop_exited = false;
    // EndpointConfig::webtransport_allow_missing_reset_stream_at, and whether
    // the peer's transport parameters have been checked against it yet.
    bool allow_missing_reset_stream_at = false;
    bool reset_stream_at_checked = false;
    // QUIC error codes mirrored from the packet-loop thread each cycle.
    // picoquic_get_local_error/get_remote_error may only run on the loop
    // thread, so connect()'s failure path reads these caches instead.
    std::uint64_t quic_local_error = 0;
    std::uint64_t quic_remote_error = 0;
    std::string last_error;
    // Set when the relay, not this client, ended the session: its MOQT
    // termination code and reason, reported in place of a generic close.
    std::string peer_close_message;
    std::thread packet_loop_thread;

#ifdef OPENMOQ_HAS_PICOQUIC
    picoquic_quic_t* quic = nullptr;
    picoquic_cnx_t* cnx = nullptr;
    sockaddr_storage server_address{};
    h3zero_callback_ctx_t* h3_ctx = nullptr;
    h3zero_stream_ctx_t* control_stream_ctx = nullptr;
    int packet_loop_return_code = 0;
    // CONNECT-stream capsule being accumulated; touched only on the loop thread.
    picowt_capsule_t close_capsule{};
#endif
};

#ifdef OPENMOQ_HAS_PICOQUIC
namespace {

bool trace_enabled() {
    static const bool enabled = std::getenv("OPENMOQ_PICOQUIC_TRACE") != nullptr;
    return enabled;
}

void trace(const std::string& message) {
    if (trace_enabled()) {
        std::cerr << "[webtransport-client] " << message << std::endl;
    }
}

std::mutex g_connection_impl_mutex;
std::map<picoquic_cnx_t*, WebTransportClient::Impl*> g_connection_impls;

void register_connection_impl(picoquic_cnx_t* cnx, WebTransportClient::Impl* impl) {
    if (cnx == nullptr || impl == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_connection_impl_mutex);
    g_connection_impls[cnx] = impl;
}

void unregister_connection_impl(picoquic_cnx_t* cnx) {
    if (cnx == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_connection_impl_mutex);
    g_connection_impls.erase(cnx);
}

bool control_stream_connect_established(const WebTransportClient::Impl& impl) {
    const auto* stream_ctx = impl.control_stream_ctx;
    if (stream_ctx == nullptr) {
        return false;
    }

    const int status = stream_ctx->ps.stream_state.header.status;
    return stream_ctx->is_upgraded && status >= 200 && status < 300;
}

int webtransport_callback(picoquic_cnx_t* cnx,
                          uint8_t* bytes,
                          size_t length,
                          picohttp_call_back_event_t event,
                          h3zero_stream_ctx_t* stream_ctx,
                          void* path_app_ctx);

h3zero_stream_ctx_t* find_local_stream_context(WebTransportClient::Impl& impl,
                                               std::uint64_t stream_id) {
    if (impl.cnx == nullptr || impl.h3_ctx == nullptr || impl.control_stream_ctx == nullptr) {
        return nullptr;
    }

    return h3zero_find_stream(impl.h3_ctx, stream_id);
}

bool queue_delivery_timeout_locked(WebTransportClient::Impl& impl,
                                   std::uint64_t stream_id) {
    impl.pending_media.clear_stream(stream_id);
    impl.pending_media_activations.erase(stream_id);
    impl.media_streams_with_pending.erase(stream_id);
    impl.subgroup_deadlines.cancel(stream_id);
    if (!impl.timed_out_media_streams.insert(stream_id).second) {
        return false;
    }
    impl.pending_resets.push_back(
        {.stream_id = stream_id, .error_code = kDeliveryTimeoutErrorCode});
    impl.condition.notify_all();
    return true;
}

void record_media_priority_locked(WebTransportClient::Impl& impl,
                                  std::uint64_t stream_id,
                                  std::uint8_t priority) {
    if (impl.applied_media_stream_priorities.size() >=
        kAppliedMediaPriorityHistoryCapacity) {
        impl.applied_media_stream_priorities.pop_front();
    }
    impl.applied_media_stream_priorities.emplace_back(stream_id, priority);
}

void record_reliable_priority_locked(WebTransportClient::Impl& impl,
                                     std::uint64_t stream_id,
                                     std::uint8_t priority) {
    if (impl.applied_reliable_stream_priorities.size() >=
        kAppliedMediaPriorityHistoryCapacity) {
        impl.applied_reliable_stream_priorities.pop_front();
    }
    impl.applied_reliable_stream_priorities.emplace_back(stream_id, priority);
}

int fail_media_delivery(WebTransportClient::Impl& impl, std::string message, int error_code) {
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.failed = true;
    impl.last_error = std::move(message);
    impl.pending_media.clear_connection();
    impl.subgroup_deadlines.clear();
    impl.pending_media_activations.clear();
    impl.media_streams_with_pending.clear();
    impl.condition.notify_all();
    return error_code;
}

int provide_media_data(WebTransportClient::Impl& impl,
                       void* context,
                       std::size_t available,
                       h3zero_stream_ctx_t* stream_ctx) {
    if (stream_ctx == nullptr) {
        return fail_media_delivery(impl, "missing webtransport media stream context", -1);
    }

    std::array<std::uint8_t, PICOQUIC_MAX_PACKET_SIZE> scratch{};
    std::unique_lock<std::mutex> lock(impl.mutex);
    const std::uint64_t stream_id = stream_ctx->stream_id;
    const PendingMediaFront front =
        impl.pending_media.inspect_front(stream_id, std::chrono::steady_clock::now());
    if (front.status == PendingMediaFrontStatus::kExpired) {
        static_cast<void>(queue_delivery_timeout_locked(impl, stream_id));
        static_cast<void>(picoquic_provide_stream_data_buffer(context, 0, 0, 0));
        return 0;
    }
    const PendingMediaWrite* write = front.write;
    if (write == nullptr) {
        impl.media_streams_with_pending.erase(stream_id);
        static_cast<void>(picoquic_provide_stream_data_buffer(context, 0, 0, 0));
        return 0;
    }

    const std::size_t remaining = write->bytes.size() - write->offset;
    const std::size_t to_send = (std::min)({available, remaining, scratch.size()});
    if (to_send != 0) {
        std::memcpy(scratch.data(), write->bytes.data() + write->offset, to_send);
    }
    const bool send_fin = write->fin && to_send == remaining;
    const bool front_completed = to_send == remaining;

    impl.pending_media.consume(stream_id, to_send);
    if (send_fin) {
        impl.pending_media.clear_stream(stream_id);
    }
    bool still_active = false;
    std::optional<std::uint8_t> next_priority;
    if (!send_fin) {
        const PendingMediaFront next =
            impl.pending_media.inspect_front(stream_id, std::chrono::steady_clock::now());
        if (next.status == PendingMediaFrontStatus::kExpired) {
            static_cast<void>(queue_delivery_timeout_locked(impl, stream_id));
        } else {
            still_active = next.write != nullptr;
            if (front_completed && next.write != nullptr) {
                next_priority = next.write->transport_priority;
            }
        }
    }
    if (!still_active) {
        impl.media_streams_with_pending.erase(stream_id);
    }
    if (next_priority.has_value()) {
        lock.unlock();
        const int priority_result =
            picoquic_set_stream_priority(impl.cnx, stream_id, *next_priority);
        lock.lock();
        if (priority_result != 0) {
            impl.failed = true;
            impl.last_error =
                "failed to set next webtransport media object priority";
            impl.pending_media.clear_connection();
            impl.subgroup_deadlines.clear();
            impl.pending_media_activations.clear();
            impl.media_streams_with_pending.clear();
            impl.condition.notify_all();
            return -1;
        }
        record_media_priority_locked(impl, stream_id, *next_priority);
    }
    std::uint8_t* output = picoquic_provide_stream_data_buffer(
        context, to_send, send_fin ? 1 : 0, still_active ? 1 : 0);
    if (output == nullptr) {
        impl.failed = true;
        impl.last_error = "picoquic failed to provide a webtransport media buffer";
        impl.pending_media.clear_connection();
        impl.subgroup_deadlines.clear();
        impl.pending_media_activations.clear();
        impl.media_streams_with_pending.clear();
        impl.condition.notify_all();
        return -1;
    }
    if (to_send != 0) {
        std::memcpy(output, scratch.data(), to_send);
    }
    if (send_fin) {
        stream_ctx->ps.stream_state.is_fin_sent = 1;
    }
    impl.condition.notify_all();
    return 0;
}

int apply_pending_writes(WebTransportClient::Impl& impl) {
    if (impl.cnx == nullptr) {
        return 0;
    }

    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        if (impl.failed && !impl.protocol_error_close) {
            return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
        }
    }

    std::deque<WebTransportClient::Impl::PendingOpen*> opens;
    std::deque<WebTransportClient::Impl::PendingWrite> writes;
    std::deque<WebTransportClient::Impl::PendingReset> resets;
    std::map<std::uint64_t, std::uint8_t> reliable_stream_priorities;
    std::set<std::uint64_t> media_activations;
    bool close_requested = false;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        for (const DeliveryTimeoutReset& reset :
             impl.subgroup_deadlines.take_expired(std::chrono::steady_clock::now())) {
            static_cast<void>(queue_delivery_timeout_locked(impl, reset.stream_id));
        }
        opens.swap(impl.pending_opens);
        writes.swap(impl.pending_writes);
        resets.swap(impl.pending_resets);
        reliable_stream_priorities.swap(impl.pending_reliable_stream_priorities);
        media_activations.swap(impl.pending_media_activations);
        close_requested = impl.close_requested;
    }

    for (auto* open : opens) {
        if (open == nullptr) {
            continue;
        }
        h3zero_stream_ctx_t* stream_ctx =
            picowt_create_local_stream(impl.cnx,
                                       open->direction == StreamDirection::kBidirectional ? 1 : 0,
                                       impl.h3_ctx,
                                       impl.control_stream_ctx->stream_id);
        std::lock_guard<std::mutex> lock(impl.mutex);
        if (stream_ctx == nullptr) {
            open->failed = true;
            open->error = "failed to create local webtransport stream";
            open->completed = true;
            impl.condition.notify_all();
            continue;
        }
        // For client-created WebTransport application streams, incoming peer bytes on
        // the same QUIC stream must be delivered directly to the application callback.
        stream_ctx->is_open = 0;
        stream_ctx->is_h3 = 0;
        stream_ctx->path_callback = webtransport_callback;
        stream_ctx->path_callback_ctx = &impl;
        open->assigned_stream_id = stream_ctx->stream_id;
        open->completed = true;
        impl.application_streams.insert(stream_ctx->stream_id);
        impl.condition.notify_all();
    }

    for (const auto& [stream_id, priority] : reliable_stream_priorities) {
        if (picoquic_set_stream_priority(impl.cnx, stream_id, priority) != 0) {
            // A stream the peer stopped, or that is reset or gone, takes no
            // more data: there is nothing left to prioritize.
            if (picoquic_stream_send_closed(impl.cnx, stream_id)) {
                continue;
            }
            return fail_media_delivery(
                impl, "failed to set webtransport reliable stream priority", -1);
        }
        std::lock_guard<std::mutex> lock(impl.mutex);
        record_reliable_priority_locked(impl, stream_id, priority);
        impl.condition.notify_all();
    }

    std::deque<WebTransportClient::Impl::PendingWrite> deferred_writes;
    while (!writes.empty()) {
        auto& write = writes.front();
        h3zero_stream_ctx_t* stream_ctx = find_local_stream_context(impl, write.stream_id);
        if (stream_ctx == nullptr) {
            std::lock_guard<std::mutex> lock(impl.mutex);
            impl.failed = true;
            impl.last_error = "failed to find webtransport stream context";
            impl.condition.notify_all();
            return -1;
        }
        if (picoquic_add_to_stream_with_ctx(
                impl.cnx, write.stream_id, write.bytes.data(), write.bytes.size(), write.fin ? 1 : 0, stream_ctx) != 0) {
            if (picoquic_stream_send_closed(impl.cnx, write.stream_id)) {
                // picoquic will never take this write (see
                // picoquic_stream_send_closed); drop it so the queue moves on.
                trace("add_to_stream dropped for closed stream " + std::to_string(write.stream_id));
                writes.pop_front();
                continue;
            }
            // picoquic's per-stream send buffer is full. This is transient
            // back-pressure, not a fatal error: defer the remaining writes so
            // they stay queued in order until picoquic has drained enough to
            // accept them. The producer-side write_stream blocks once the
            // pending queue grows too large, so the queue cannot grow without
            // bound here.
            deferred_writes.push_back(std::move(write));
            writes.pop_front();
            for (auto& pending : writes) {
                deferred_writes.push_back(std::move(pending));
            }
            writes.clear();
            break;
        }
        writes.pop_front();
    }

    if (!deferred_writes.empty()) {
        std::lock_guard<std::mutex> lock(impl.mutex);
        // Re-insert deferred writes at the front of pending_writes to preserve
        // ordering relative to later producer writes.
        for (auto it = deferred_writes.rbegin(); it != deferred_writes.rend(); ++it) {
            impl.pending_writes.push_front(std::move(*it));
        }
        impl.condition.notify_all();
    }

    const auto apply_reset = [&](const WebTransportClient::Impl::PendingReset& reset) {
        // Neither picowt_reset_stream nor the plain RESET_STREAM fallback
        // remaps the code, so map it into the WT_APPLICATION_ERROR range here.
        const std::uint64_t wire_error_code = webtransport_code_to_http_code(reset.error_code);
        h3zero_stream_ctx_t* stream_ctx = find_local_stream_context(impl, reset.stream_id);
        if (stream_ctx != nullptr) {
            const int webtransport_result =
                picowt_reset_stream(impl.cnx, stream_ctx, wire_error_code);
            if (webtransport_result == 0 ||
                webtransport_result == PICOQUIC_ERROR_STREAM_ALREADY_CLOSED) {
                return 0;
            }
        }
        const int fallback_result =
            picoquic_reset_stream(impl.cnx, reset.stream_id, wire_error_code);
        return fallback_result == PICOQUIC_ERROR_STREAM_ALREADY_CLOSED
                   ? 0
                   : fallback_result;
    };
    for (const auto& reset : resets) {
        if (apply_reset(reset) != 0) {
            return fail_media_delivery(
                impl, "failed to reset webtransport media stream", -1);
        }
    }

    for (const std::uint64_t stream_id : media_activations) {
        std::uint8_t priority = 255;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            const PendingMediaFront front =
                impl.pending_media.inspect_front(stream_id, std::chrono::steady_clock::now());
            if (front.status == PendingMediaFrontStatus::kExpired) {
                static_cast<void>(queue_delivery_timeout_locked(impl, stream_id));
                impl.condition.notify_all();
                continue;
            }
            if (front.write == nullptr) {
                impl.media_streams_with_pending.erase(stream_id);
                impl.condition.notify_all();
                continue;
            }
            priority = front.write->transport_priority;
        }
        h3zero_stream_ctx_t* stream_ctx = find_local_stream_context(impl, stream_id);
        if (stream_ctx == nullptr) {
            return fail_media_delivery(impl, "failed to find webtransport media stream context", -1);
        }
        if (picoquic_set_stream_priority(impl.cnx, stream_id, priority) != 0) {
            return fail_media_delivery(impl, "failed to set webtransport media stream priority", -1);
        }
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            record_media_priority_locked(impl, stream_id, priority);
            impl.condition.notify_all();
        }
        if (picoquic_mark_active_stream(impl.cnx, stream_id, 1, stream_ctx) != 0) {
            return fail_media_delivery(impl, "failed to activate webtransport media stream", -1);
        }
    }

    // Activation can enqueue an expiry reset after the initial reset-deque
    // swap.  Drain it before evaluating close so session close cannot overtake
    // the newly generated stream reset.
    std::deque<WebTransportClient::Impl::PendingReset> activation_resets;
    {
        std::lock_guard<std::mutex> lock(impl.mutex);
        activation_resets.swap(impl.pending_resets);
    }
    for (const auto& reset : activation_resets) {
        if (apply_reset(reset) != 0) {
            return fail_media_delivery(
                impl, "failed to reset activated webtransport media stream", -1);
        }
    }
    if (close_requested && (!resets.empty() || !activation_resets.empty())) {
        // Give the packet loop one send opportunity for the reset before a
        // subsequent pass emits the WebTransport and QUIC connection closes.
        return 0;
    }

    if (close_requested) {
        std::uint64_t close_error_code = 0;
        bool already_sent = false;
        std::chrono::steady_clock::time_point drain_deadline{};
        std::chrono::milliseconds drain_bound{};
        std::size_t queued_media_streams = 0;
        {
            std::lock_guard<std::mutex> lock(impl.mutex);
            close_error_code = impl.close_error_code;
            already_sent = impl.close_sent;
            drain_deadline = impl.close_drain.deadline;
            drain_bound = impl.close_drain.bound;
            queued_media_streams = impl.media_streams_with_pending.size();
        }
        if (!already_sent) {
            // MoQT wind-down (draft -16 9.15 / -18 10.11): the last objects
            // and their stream FINs must actually be delivered before the
            // connection goes away. Hold the close while writes are still
            // queued locally or picoquic has unsent/unacked stream data; the
            // time_check callback re-enters here every 10 ms. Bounded by
            // the negotiated delivery timeout (or a fallback) so a peer that
            // stops acking cannot hang us.
            std::string drain_summary;
            if (close_drain_should_wait(impl.cnx,
                                        deferred_writes.size() + queued_media_streams,
                                        drain_deadline,
                                        drain_bound,
                                        impl.close_drain.timeout_logged,
                                        "[webtransport-client]",
                                        trace_enabled() ? &drain_summary : nullptr)) {
                return 0;
            }
            if (!drain_summary.empty()) {
                trace(drain_summary);
            }
            // Tell the peer the WebTransport session is over, then close the
            // QUIC connection ourselves. The packet loop only exits once the
            // connection reaches picoquic_state_disconnected; relying on the
            // relay to tear QUIC down after the CLOSE_WEBTRANSPORT_SESSION
            // capsule left close() joining the loop thread forever whenever
            // the relay kept the connection open. picoquic_close() bounds
            // the wait: the connection reaches disconnected either when the
            // peer acknowledges the CONNECTION_CLOSE or when the closing
            // timer expires. The capsule send is best-effort; a stream whose
            // FIN already went out cannot carry it and that is fine. A queued
            // capsule goes through the same drain before the QUIC close, as
            // picoquic drops stream data still queued once it is closing.
            if (!impl.close_capsule_queued && impl.control_stream_ctx != nullptr) {
                impl.close_capsule_queued = true;
                const int capsule_ret = picowt_send_close_session_message(
                    impl.cnx, impl.control_stream_ctx, close_error_code, "closed");
                trace("close session capsule queued ret=" + std::to_string(capsule_ret));
                if (capsule_ret == 0) {
                    return 0;
                }
            }
            {
                std::lock_guard<std::mutex> lock(impl.mutex);
                impl.close_sent = true;
            }
            trace("closing quic connection state=" + std::to_string(picoquic_get_cnx_state(impl.cnx)));
            if (picoquic_get_cnx_state(impl.cnx) < picoquic_state_disconnecting &&
                picoquic_close(impl.cnx, close_error_code) != 0) {
                std::lock_guard<std::mutex> lock(impl.mutex);
                impl.failed = true;
                impl.last_error = "failed to close webtransport connection";
                impl.condition.notify_all();
                return -1;
            }
        }
    }

    return 0;
}

// Records why the relay ended the session, unless this client asked to close.
void note_peer_close(WebTransportClient::Impl& impl, std::string message) {
    std::lock_guard<std::mutex> lock(impl.mutex);
    if (!impl.close_requested && impl.peer_close_message.empty()) {
        impl.peer_close_message = std::move(message);
    }
}

// Loop thread. MoQT ends a WebTransport session with a CLOSE_WEBTRANSPORT_SESSION
// capsule on the CONNECT stream (draft-ietf-moq-transport-18 section 3.5) whose
// code is the session termination code.
void note_session_close_capsule(picoquic_cnx_t* cnx, WebTransportClient::Impl& impl,
                                const uint8_t* bytes, size_t length) {
    if (bytes == nullptr || length == 0 ||
        picowt_receive_capsule(cnx, bytes, bytes + length, &impl.close_capsule) != 0) {
        return;
    }
    const picowt_capsule_t& capsule = impl.close_capsule;
    if (!capsule.h3_capsule.is_stored ||
        capsule.h3_capsule.capsule_type != picowt_capsule_close_webtransport_session) {
        return;
    }
    std::string reason;
    if (capsule.error_msg != nullptr && capsule.error_msg_len != 0) {
        reason.assign(reinterpret_cast<const char*>(capsule.error_msg), capsule.error_msg_len);
    }
    note_peer_close(impl, describe_peer_close(PeerClose{
                              .application_error = capsule.error_code,
                              .reason = std::move(reason),
                          }));
    // The capsule ends the session whether or not a FIN follows it.
    std::lock_guard<std::mutex> lock(impl.mutex);
    impl.disconnected = true;
    impl.condition.notify_all();
}

// Why a closed session can no longer carry data: the relay's own close
// (termination code and reason) when it ended the session, else a local close.
std::string closed_message(const WebTransportClient::Impl& impl) {
    if (!impl.close_requested && !impl.peer_close_message.empty()) {
        return impl.peer_close_message;
    }
    return "transport close requested";
}

// Runs on the packet-loop thread (from the h3zero callback), so reading the
// peer's SETTINGS and transport parameters here does not race the loop.
std::string describe_unanswered_connect(picoquic_cnx_t* cnx, const h3zero_callback_ctx_t* h3_ctx) {
    WebTransportPeerRequirements peer;
    if (h3_ctx != nullptr) {
        peer.settings_received = h3_ctx->settings.settings_received != 0;
        peer.h3_datagram = h3_ctx->settings.h3_datagram != 0;
        peer.enable_connect_protocol = h3_ctx->settings.enable_connect_protocol != 0;
        peer.wt_enabled = h3_ctx->settings.webtransport_enabled;
        peer.wt_max_sessions = h3_ctx->settings.webtransport_max_sessions;
    }
    const picoquic_tp_t* remote_tp = cnx == nullptr ? nullptr : picoquic_get_transport_parameters(cnx, 0);
    if (remote_tp != nullptr) {
        peer.transport_parameters_known = true;
        peer.max_datagram_frame_size = remote_tp->max_datagram_frame_size;
        peer.reset_stream_at = remote_tp->is_reset_stream_at_enabled != 0;
    }
    return describe_webtransport_requirements_failure(peer);
}

int webtransport_callback(picoquic_cnx_t* cnx,
                          uint8_t* bytes,
                          size_t length,
                          picohttp_call_back_event_t event,
                          h3zero_stream_ctx_t* stream_ctx,
                          void* path_app_ctx) {
    auto* impl = static_cast<WebTransportClient::Impl*>(path_app_ctx);
    if (impl == nullptr) {
        return -1;
    }

    switch (event) {
        case picohttp_callback_get:
        case picohttp_callback_post:
        case picohttp_callback_connect:
        case picohttp_callback_provide_datagram:
        case picohttp_callback_connecting:
            return 0;
        case picohttp_callback_post_datagram: {
            // h3zero has already removed the HTTP Datagram quarter-stream ID.
            if (validate_publisher_datagram(std::span<const std::uint8_t>(bytes, length),
                                            impl->datagram_draft)) {
                // This publisher has no incoming subscriptions, so valid
                // objects use unknown aliases and can be discarded.
                return 0;
            }
            // Draft 23 names the cause (section 12.2); earlier drafts use 0x3.
            const std::uint64_t datagram_fault = take_decode_fault();
            const std::uint64_t datagram_close_code = datagram_fault != 0 ? datagram_fault : 0x3;
            {
                std::lock_guard<std::mutex> lock(impl->mutex);
                if (impl->failed || impl->close_requested) {
                    return 0;
                }
                impl->failed = true;
                impl->protocol_error_close = true;
                impl->close_requested = true;
                impl->close_error_code = datagram_close_code;
                // Session termination is reliable even when the negotiated
                // media delivery timeout is shorter than a network RTT.
                impl->close_drain.bound = (std::max)(impl->close_drain.bound, kDefaultCloseDrainTimeout);
                impl->close_drain.arm();
                impl->last_error = datagram_close_code == 0x3
                                       ? "invalid MOQT datagram (PROTOCOL_VIOLATION)"
                                       : "invalid MOQT datagram (code " + std::to_string(datagram_close_code) + ")";
                for (auto* open : impl->pending_opens) {
                    if (open != nullptr) {
                        open->failed = true;
                        open->completed = true;
                        open->error = impl->last_error;
                    }
                }
                impl->pending_opens.clear();
                impl->condition.notify_all();
            }
            // A MoQT WebTransport session ends with a capsule, not a QUIC
            // application close (draft-22 section 6.6). Keep QUIC alive so
            // the capsule and CONNECT FIN can reach the peer; close() drains
            // this queued stream data before tearing the connection down.
            if (impl->control_stream_ctx != nullptr) {
                const int ret = picowt_send_close_session_message(
                    cnx, impl->control_stream_ctx, static_cast<std::uint32_t>(datagram_close_code), "invalid MOQT datagram");
                trace("invalid datagram close session capsule queued ret=" + std::to_string(ret));
                if (ret == 0) {
                    return 0;
                }
            }
            return picoquic_close_ex(cnx, datagram_close_code, "invalid MOQT datagram");
        }
        case picohttp_callback_free: {
            if (stream_ctx != nullptr) {
                std::lock_guard<std::mutex> lock(impl->mutex);
                impl->pending_media.clear_stream(stream_ctx->stream_id);
                // h3zero forwards picoquic_callback_stream_released here, so
                // this is the per-stream all-data-committed notification.
                impl->subgroup_deadlines.mark_all_data_committed(stream_ctx->stream_id);
                impl->pending_media_activations.erase(stream_ctx->stream_id);
                impl->media_streams_with_pending.erase(stream_ctx->stream_id);
                impl->condition.notify_all();
            }
            return 0;
        }
        case picohttp_callback_provide_data:
            return provide_media_data(*impl, bytes, length, stream_ctx);
        case picohttp_callback_connect_refused: {
            std::lock_guard<std::mutex> lock(impl->mutex);
            impl->failed = true;
            const int status = stream_ctx != nullptr ? stream_ctx->ps.stream_state.header.status : 0;
            // No status means no response: picoquic withheld the CONNECT because
            // the server's SETTINGS or transport parameters fall short.
            std::string requirements_failure;
            if (status == 0) {
                requirements_failure = describe_unanswered_connect(cnx, impl->h3_ctx);
            }
            impl->last_error = !requirements_failure.empty()
                                   ? requirements_failure
                                   : "webtransport CONNECT refused with status=" + std::to_string(status);
            impl->condition.notify_all();
            return 0;
        }
        case picohttp_callback_connect_accepted: {
            std::lock_guard<std::mutex> lock(impl->mutex);
            impl->connected = true;
            impl->condition.notify_all();
            return 0;
        }
        case picohttp_callback_post_data:
        case picohttp_callback_post_fin: {
            if (stream_ctx == nullptr) {
                return 0;
            }
            if (impl->control_stream_ctx != nullptr &&
                stream_ctx->stream_id == impl->control_stream_ctx->stream_id) {
                note_session_close_capsule(cnx, *impl, bytes, length);
            }
            std::lock_guard<std::mutex> lock(impl->mutex);
            auto& received = impl->received_streams[stream_ctx->stream_id];
            if (bytes != nullptr && length != 0) {
                received.bytes.insert(received.bytes.end(), bytes, bytes + length);
            }
            if (event == picohttp_callback_post_fin) {
                received.fin = true;
                if (impl->control_stream_ctx != nullptr &&
                    stream_ctx->stream_id == impl->control_stream_ctx->stream_id) {
                    impl->disconnected = true;
                }
            }
            impl->condition.notify_all();
            return 0;
        }
        case picohttp_callback_reset: {
            if (stream_ctx != nullptr) {
                std::lock_guard<std::mutex> lock(impl->mutex);
                impl->pending_media.clear_stream(stream_ctx->stream_id);
                impl->subgroup_deadlines.cancel(stream_ctx->stream_id);
                impl->pending_media_activations.erase(stream_ctx->stream_id);
                impl->media_streams_with_pending.erase(stream_ctx->stream_id);
                auto& received = impl->received_streams[stream_ctx->stream_id];
                received.fin = true;
                received.reset_error = http_code_to_webtransport_code(
                    picoquic_get_remote_stream_error(cnx, stream_ctx->stream_id));
                impl->condition.notify_all();
            }
            return 0;
        }
        case picohttp_callback_stop_sending: {
            if (stream_ctx != nullptr) {
                std::lock_guard<std::mutex> lock(impl->mutex);
                const std::uint64_t stream_id = stream_ctx->stream_id;
                impl->pending_media.clear_stream(stream_id);
                impl->subgroup_deadlines.cancel(stream_id);
                impl->pending_media_activations.erase(stream_id);
                impl->media_streams_with_pending.erase(stream_id);
                impl->peer_stopped_media_streams.insert(stream_id);
                if (const auto code = http_code_to_webtransport_code(picoquic_remote_stop_error(cnx, stream_id))) {
                    impl->peer_stop_errors.insert_or_assign(stream_id, *code);
                } else {
                    impl->peer_stop_errors.erase(stream_id);
                }
                impl->pending_resets.push_back(
                    {.stream_id = stream_id,
                     .error_code = kPeerStopErrorCode});
                impl->received_streams[stream_id].fin = true;
                impl->condition.notify_all();
            }
            return 0;
        }
        case picohttp_callback_deregister: {
            std::lock_guard<std::mutex> lock(impl->mutex);
            if (!impl->connected && control_stream_connect_established(*impl)) {
                impl->connected = true;
            }
            impl->disconnected = true;
            impl->pending_media.clear_connection();
            impl->subgroup_deadlines.clear();
            impl->pending_media_activations.clear();
            impl->media_streams_with_pending.clear();
            impl->timed_out_media_streams.clear();
            impl->condition.notify_all();
            return 0;
        }
        default:
            return 0;
    }
}

int loop_callback(picoquic_quic_t* quic,
                  picoquic_packet_loop_cb_enum cb_mode,
                  void* callback_ctx,
                  void* callback_arg) {
    static_cast<void>(quic);
    static_cast<void>(callback_arg);

    auto* impl = static_cast<WebTransportClient::Impl*>(callback_ctx);
    if (impl == nullptr) {
        return PICOQUIC_ERROR_UNEXPECTED_ERROR;
    }

    switch (cb_mode) {
        case picoquic_packet_loop_ready: {
            auto* options = static_cast<picoquic_packet_loop_options_t*>(callback_arg);
            if (options != nullptr) {
                options->do_time_check = 1;
            }
            std::lock_guard<std::mutex> lock(impl->mutex);
            impl->loop_ready = true;
            impl->condition.notify_all();
            return 0;
        }
        case picoquic_packet_loop_wake_up:
            return apply_pending_writes(*impl);
        case picoquic_packet_loop_time_check: {
            auto* time_check = static_cast<packet_loop_time_check_arg_t*>(callback_arg);
            if (time_check != nullptr && time_check->delta_t > 10000) {
                time_check->delta_t = 10000;
            }
            return apply_pending_writes(*impl);
        }
        case picoquic_packet_loop_after_send: {
            std::lock_guard<std::mutex> lock(impl->mutex);
            if (impl->failed && !impl->protocol_error_close) {
                return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
            }
            if (!impl->connected && control_stream_connect_established(*impl)) {
                impl->connected = true;
                impl->condition.notify_all();
            }
            if (impl->cnx != nullptr) {
                impl->quic_local_error = picoquic_get_local_error(impl->cnx);
                impl->quic_remote_error = picoquic_get_remote_error(impl->cnx);
            }
            if (impl->cnx != nullptr && picoquic_get_cnx_state(impl->cnx) == picoquic_state_disconnected) {
                impl->disconnected = true;
                impl->pending_media.clear_connection();
                impl->pending_media_activations.clear();
                impl->media_streams_with_pending.clear();
                impl->condition.notify_all();
                return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
            }
            return 0;
        }
        case picoquic_packet_loop_after_receive:
            return 0;
        case picoquic_packet_loop_port_update:
            return 0;
        default:
            return PICOQUIC_ERROR_UNEXPECTED_ERROR;
    }
}

// Runs on the packet-loop thread once the peer's transport parameters are
// known, before h3zero sees the SETTINGS that release the deferred CONNECT.
// picoquic withholds that CONNECT unless the peer advertised
// reset_stream_at, with no way to opt out. When the operator has opted out,
// mark the parameter as advertised so the CONNECT is sent. picoquic decided
// whether RESET_STREAM_AT may actually be used (cnx->is_reset_stream_at_enabled)
// while processing the transport parameters, so that stays off:
// picowt_reset_stream then fails and apply_reset falls back to RESET_STREAM.
void allow_missing_reset_stream_at(picoquic_cnx_t* cnx, WebTransportClient::Impl& impl) {
    if (!impl.allow_missing_reset_stream_at || impl.reset_stream_at_checked) {
        return;
    }
    impl.reset_stream_at_checked = true;
    std::cerr << "[webtransport-client] warning: relay does not advertise the reset_stream_at "
                 "transport parameter; proceeding without RESET_STREAM_AT (stream resets use "
                 "RESET_STREAM)"
              << std::endl;
    cnx->remote_parameters.is_reset_stream_at_enabled = 1;
}

// A relay can stop one of its request streams before that stream's first
// bytes arrive. h3zero has no stream context for it yet and drops the
// STOP_SENDING, so the session would never learn that the request was
// cancelled and would keep serving it. Record the stop here instead; the
// session ends the request once it has read it.
void note_early_peer_stop(picoquic_cnx_t* cnx, std::uint64_t stream_id) {
    WebTransportClient::Impl* impl = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_connection_impl_mutex);
        const auto it = g_connection_impls.find(cnx);
        impl = it == g_connection_impls.end() ? nullptr : it->second;
    }
    if (impl == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->peer_stopped_media_streams.insert(stream_id);
    if (const auto code = http_code_to_webtransport_code(picoquic_remote_stop_error(cnx, stream_id))) {
        impl->peer_stop_errors.insert_or_assign(stream_id, *code);
    } else {
        impl->peer_stop_errors.erase(stream_id);
    }
    impl->condition.notify_all();
}

int webtransport_connection_callback(picoquic_cnx_t* cnx,
                                     uint64_t stream_id,
                                     uint8_t* bytes,
                                     size_t length,
                                     picoquic_call_back_event_t fin_or_event,
                                     void* callback_ctx,
                                     void* v_stream_ctx) {
    // Checked ahead of every event: the server may send SETTINGS as 0.5-RTT
    // data, which h3zero can process before picoquic_callback_almost_ready.
    // Compliant peers, and opted-out ones once patched, skip the lookup.
    if (cnx->remote_parameters_received && cnx->remote_parameters.is_reset_stream_at_enabled == 0) {
        WebTransportClient::Impl* impl = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_connection_impl_mutex);
            const auto it = g_connection_impls.find(cnx);
            impl = it == g_connection_impls.end() ? nullptr : it->second;
        }
        if (impl != nullptr) {
            allow_missing_reset_stream_at(cnx, *impl);
        }
    }
    if (fin_or_event == picoquic_callback_close || fin_or_event == picoquic_callback_application_close ||
        fin_or_event == picoquic_callback_stateless_reset) {
        WebTransportClient::Impl* impl = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_connection_impl_mutex);
            const auto it = g_connection_impls.find(cnx);
            impl = it == g_connection_impls.end() ? nullptr : it->second;
        }
        std::uint64_t local_reason = 0;
        std::uint64_t remote_reason = 0;
        std::uint64_t local_application_reason = 0;
        std::uint64_t remote_application_reason = 0;
        picoquic_get_close_reasons(
            cnx, &local_reason, &remote_reason, &local_application_reason, &remote_application_reason);
        if (impl != nullptr && fin_or_event == picoquic_callback_stateless_reset) {
            note_peer_close(*impl, "relay reset the connection (stateless reset)");
        } else if (impl != nullptr && local_reason == 0 && local_application_reason == 0) {
            note_peer_close(*impl, describe_peer_close(PeerClose{
                                       .application_error = remote_application_reason,
                                       .transport_error = remote_reason,
                                       .reason = cnx->remote_error_reason != nullptr ? cnx->remote_error_reason : "",
                                   }));
        }
    }
    // Bidirectional streams the server opened (low bits 01) are request streams.
    if (fin_or_event == picoquic_callback_stop_sending && v_stream_ctx == nullptr &&
        (stream_id & 0x3ULL) == 0x1ULL) {
        note_early_peer_stop(cnx, stream_id);
    }
    return h3zero_callback(cnx, stream_id, bytes, length, fin_or_event, callback_ctx, v_stream_ctx);
}

}  // namespace
#endif

WebTransportClient::WebTransportClient() : WebTransportClient(kMediaAdmissionCapacity) {}

WebTransportClient::WebTransportClient(std::size_t media_capacity_for_testing)
    : impl_(std::make_unique<Impl>(media_capacity_for_testing)) {}

WebTransportClient::~WebTransportClient() {
    const auto status = close(0);
    static_cast<void>(status);
#ifdef OPENMOQ_HAS_PICOQUIC
    // close() has joined the packet loop, so the capsule buffer is no longer in use.
    picowt_release_capsule(&impl_->close_capsule);
#endif
}

TransportStatus WebTransportClient::configure(const EndpointConfig& endpoint, const TlsConfig& tls) {
    endpoint_ = endpoint;
    impl_->datagram_draft = DraftVersion::kDraft14;
    const auto& protocol = endpoint.application_protocol;
    for (const auto draft : {DraftVersion::kDraft16, DraftVersion::kDraft17, DraftVersion::kDraft18,
                             DraftVersion::kDraft21, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        const auto alpn = default_alpn(draft);
        if (protocol == alpn || protocol == "\"" + alpn + "\"") {
            impl_->datagram_draft = draft;
            break;
        }
    }
    tls_ = tls;
    state_ = ConnectionState::kIdle;
    next_bidirectional_stream_id_ = 0;
    next_unidirectional_stream_id_ = 2;

    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->connected = false;
    impl_->failed = false;
    impl_->disconnected = false;
    impl_->protocol_error_close = false;
    impl_->close_requested = false;
    impl_->close_sent = false;
    impl_->close_capsule_queued = false;
    impl_->close_error_code = 0;
    impl_->close_drain.reset();
    impl_->loop_ready = false;
    impl_->loop_exited = false;
    impl_->quic_local_error = 0;
    impl_->quic_remote_error = 0;
    impl_->last_error.clear();
    impl_->peer_close_message.clear();
#ifdef OPENMOQ_HAS_PICOQUIC
    picowt_release_capsule(&impl_->close_capsule);
#endif
    impl_->pending_writes.clear();
    impl_->pending_resets.clear();
    impl_->pending_media.clear_connection();
    impl_->subgroup_deadlines.clear();
    impl_->pending_media_activations.clear();
    impl_->media_streams_with_pending.clear();
    impl_->timed_out_media_streams.clear();
    impl_->peer_stopped_media_streams.clear();
    impl_->peer_stop_errors.clear();
    impl_->received_streams.clear();
    impl_->pending_reliable_stream_priorities.clear();
    impl_->applied_reliable_stream_priorities.clear();
    impl_->applied_media_stream_priorities.clear();
    return TransportStatus::success();
}

TransportStatus WebTransportClient::connect() {
    if (!endpoint_.has_value()) {
        state_ = ConnectionState::kFailed;
        return TransportStatus::failure("webtransport transport is not configured");
    }

    if (endpoint_->path.empty()) {
        state_ = ConnectionState::kFailed;
        return TransportStatus::failure("webtransport endpoint path must not be empty");
    }

#ifndef OPENMOQ_HAS_PICOQUIC
    state_ = ConnectionState::kFailed;
    return TransportStatus::failure("picoquic support is not enabled in this build");
#else
    state_ = ConnectionState::kConnecting;

    int is_name = 0;
    if (picoquic_get_server_address(endpoint_->host.c_str(), endpoint_->port, &impl_->server_address, &is_name) != 0) {
        state_ = ConnectionState::kFailed;
        return resolve_failure_status("webtransport", endpoint_->host);
    }

    const bool verify_peer = !(tls_.has_value() && tls_->insecure_skip_verify);
    std::string root_certificate_file;
    {
        const TlsConfig tls_config = tls_.has_value() ? *tls_ : TlsConfig{};
        TransportStatus resolved = tlsverify::resolve_root_certificate_file(tls_config, root_certificate_file);
        if (!resolved.ok) {
            state_ = ConnectionState::kFailed;
            return resolved;
        }
    }

    const char* sni = nullptr;
    if (!endpoint_->sni.empty()) {
        sni = endpoint_->sni.c_str();
    } else if (is_name || verify_peer) {
        // When verifying the server certificate, always provide a server name;
        // picotls handles DNS names and IP literals appropriately and skips
        // emitting the SNI extension for IP literals (see picoquic_client.cpp).
        sni = endpoint_->host.c_str();
    }

    const uint64_t current_time = picoquic_current_time();
    impl_->quic = picoquic_create(1, nullptr, nullptr, verify_peer ? root_certificate_file.c_str() : nullptr,
                                  nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                  current_time, nullptr, nullptr, nullptr, 0);
    if (impl_->quic == nullptr) {
        state_ = ConnectionState::kFailed;
        return TransportStatus::failure("failed to create picoquic context for webtransport");
    }

    if (!verify_peer) {
        picoquic_set_null_verifier(impl_->quic);
    }
    if (endpoint_->idle_timeout_ms > 0) {
        picoquic_set_default_idle_timeout(impl_->quic, endpoint_->idle_timeout_ms);
    }
    if (!endpoint_->congestion_control.empty()) {
        const auto* algorithm = picoquic_get_congestion_algorithm(endpoint_->congestion_control.c_str());
        if (algorithm == nullptr) {
            picoquic_free(impl_->quic);
            impl_->quic = nullptr;
            state_ = ConnectionState::kFailed;
            return TransportStatus::failure("picoquic has no congestion controller named \"" +
                                            endpoint_->congestion_control + "\"");
        }
        picoquic_set_default_congestion_algorithm(impl_->quic, algorithm);
    }

    impl_->cnx = picoquic_create_cnx(impl_->quic, picoquic_null_connection_id, picoquic_null_connection_id,
                                     reinterpret_cast<struct sockaddr*>(&impl_->server_address), current_time, 0,
                                     sni, endpoint_->alpn.c_str(), 1);
    if (impl_->cnx == nullptr) {
        picoquic_free(impl_->quic);
        impl_->quic = nullptr;
        state_ = ConnectionState::kFailed;
        return TransportStatus::failure("failed to create webtransport connection");
    }

    if (picowt_prepare_client_cnx(impl_->quic,
                                  reinterpret_cast<struct sockaddr*>(&impl_->server_address),
                                  &impl_->cnx,
                                  &impl_->h3_ctx,
                                  &impl_->control_stream_ctx,
                                  current_time,
                                  sni) != 0) {
        picoquic_free(impl_->quic);
        impl_->cnx = nullptr;
        impl_->quic = nullptr;
        impl_->h3_ctx = nullptr;
        impl_->control_stream_ctx = nullptr;
        state_ = ConnectionState::kFailed;
        return TransportStatus::failure("failed to prepare webtransport client context");
    }

    // When dialing an IP literal with SNI override, WebTransport still needs a
    // hostname-based :authority so relays can route the request correctly.
    const std::string_view authority_host =
        (!is_name && !endpoint_->sni.empty()) ? std::string_view(endpoint_->sni) : std::string_view(endpoint_->host);
    const std::string authority = relay_authority(authority_host, endpoint_->port);
    if (picowt_connect(impl_->cnx,
                       impl_->h3_ctx,
                       impl_->control_stream_ctx,
                       authority.c_str(),
                       endpoint_->path.c_str(),
                       webtransport_callback,
                       impl_.get(),
                       endpoint_->application_protocol.empty() ? nullptr : endpoint_->application_protocol.c_str()) != 0) {
        picoquic_free(impl_->quic);
        impl_->cnx = nullptr;
        impl_->quic = nullptr;
        impl_->h3_ctx = nullptr;
        impl_->control_stream_ctx = nullptr;
        state_ = ConnectionState::kFailed;
        return TransportStatus::failure("failed to queue webtransport CONNECT request");
    }

    impl_->allow_missing_reset_stream_at = endpoint_->webtransport_allow_missing_reset_stream_at;
    impl_->reset_stream_at_checked = false;
    register_connection_impl(impl_->cnx, impl_.get());
    picoquic_set_callback(impl_->cnx, webtransport_connection_callback, impl_->h3_ctx);

    // Draft-18 section 13.6.1 explicitly permits QUIC PING keep-alives for
    // idle MOQT sessions. This is below MOQT framing and is therefore also
    // draft-neutral for the supported draft-14 and draft-16 sessions. Let
    // picoquic derive the interval from the negotiated idle timeout.
    picoquic_enable_keep_alive(impl_->cnx, 0);

    if (picoquic_start_client_cnx(impl_->cnx) != 0) {
        unregister_connection_impl(impl_->cnx);
        picoquic_free(impl_->quic);
        impl_->cnx = nullptr;
        impl_->quic = nullptr;
        impl_->h3_ctx = nullptr;
        impl_->control_stream_ctx = nullptr;
        state_ = ConnectionState::kFailed;
        return TransportStatus::failure("failed to start webtransport client connection");
    }

    impl_->packet_loop_thread = std::thread([impl = impl_.get()] {
        impl->packet_loop_return_code =
            picoquic_packet_loop(impl->quic, 0, impl->server_address.ss_family, 0, 0, 1, loop_callback, impl);
        std::lock_guard<std::mutex> lock(impl->mutex);
        impl->loop_exited = true;
        impl->pending_media.clear_connection();
        impl->subgroup_deadlines.clear();
        impl->pending_media_activations.clear();
        impl->media_streams_with_pending.clear();
        impl->timed_out_media_streams.clear();
        if (!impl->loop_ready && !impl->failed && !impl->disconnected) {
            impl->failed = true;
            impl->last_error = "webtransport packet loop exited before becoming ready";
        }
        impl->condition.notify_all();
    });

    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        const bool loop_ready = impl_->condition.wait_for(lock, std::chrono::seconds(5), [&] {
            return impl_->loop_ready || impl_->failed || impl_->disconnected || impl_->loop_exited;
        });
        if (!loop_ready) {
            impl_->failed = true;
            impl_->last_error = "timed out waiting for webtransport packet loop";
        }
        if (impl_->failed || impl_->disconnected || impl_->loop_exited) {
            state_ = ConnectionState::kFailed;
            return TransportStatus::failure(impl_->last_error.empty() ? "webtransport startup failed" : impl_->last_error);
        }
        const bool session_ready = impl_->condition.wait_for(lock, std::chrono::seconds(5), [&] {
            return impl_->connected || impl_->failed || impl_->disconnected || impl_->loop_exited;
        });
        if (!session_ready) {
            impl_->failed = true;
            impl_->last_error = "timed out waiting for webtransport CONNECT acceptance";
            if (impl_->cnx != nullptr) {
                // Mirrored from the loop thread in after_send; reading them
                // via picoquic here would race with the running loop.
                const std::uint64_t local_error = impl_->quic_local_error;
                const std::uint64_t remote_error = impl_->quic_remote_error;
                if (local_error != 0) {
                    impl_->last_error += "; local: " + tlsverify::describe_quic_error(local_error);
                    if (tlsverify::is_certificate_verification_error(local_error)) {
                        impl_->last_error +=
                            " -- server certificate verification failed; check the server "
                            "certificate, ca_path (--ca), and that the SNI/host matches the "
                            "certificate, or set insecure_skip_verify (--insecure) to "
                            "intentionally skip verification";
                    }
                }
                if (remote_error != 0) {
                    impl_->last_error += "; peer: " + tlsverify::describe_quic_error(remote_error);
                }
            }
        }
        if (impl_->failed || impl_->disconnected || impl_->loop_exited || !impl_->connected) {
            state_ = ConnectionState::kFailed;
            // A close before the session was ready is a handshake failure: see
            // connect_failure_kind.h.
            return TransportStatus::failure(
                impl_->last_error.empty() ? "webtransport startup failed" : impl_->last_error,
                handshake_failure_kind(impl_->quic_local_error, impl_->quic_remote_error));
        }
    }

    if (impl_->control_stream_ctx != nullptr) {
        next_bidirectional_stream_id_ = impl_->control_stream_ctx->stream_id + 4;
    } else {
        next_bidirectional_stream_id_ = 4;
    }
    next_unidirectional_stream_id_ = 2;
    state_ = ConnectionState::kConnected;
    return TransportStatus::success();

#endif
}

ConnectionState WebTransportClient::state() const {
#ifdef OPENMOQ_HAS_PICOQUIC
    // state_ only changes in connect() and close(). A connection the peer
    // dropped (relay killed, idle timeout) is lost, not still connected, so
    // callers such as publish_failure_kind() can retry it. A close we asked
    // for stays kConnected until close() runs, so our own protocol
    // violations are not retried as lost connections.
    if (state_ == ConnectionState::kConnected && impl_ != nullptr) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->disconnected && !impl_->close_requested) {
            return ConnectionState::kFailed;
        }
    }
#endif
    return state_;
}

TransportStatus WebTransportClient::open_stream(StreamDirection direction, std::uint64_t& stream_id) {
    if (state_ != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }

#ifndef OPENMOQ_HAS_PICOQUIC
    if (direction == StreamDirection::kBidirectional) {
        stream_id = next_bidirectional_stream_id_;
        next_bidirectional_stream_id_ += 4;
    } else {
        stream_id = next_unidirectional_stream_id_;
        next_unidirectional_stream_id_ += 4;
    }
#else
    if (impl_ == nullptr || impl_->cnx == nullptr || impl_->h3_ctx == nullptr || impl_->control_stream_ctx == nullptr) {
        return TransportStatus::failure("webtransport stream context is not initialized");
    }
    Impl::PendingOpen pending_open;
    pending_open.direction = direction;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->failed) {
            return TransportStatus::failure(impl_->last_error.empty()
                                               ? "webtransport connection failed" : impl_->last_error);
        }
        impl_->pending_opens.push_back(&pending_open);
    }
    // No picoquic call here: the packet loop polls pending work every 10 ms
    // (time_check clamp) and picoquic APIs are loop-thread-only. Waking the
    // scheduler from this thread raced with the loop's splay-tree updates.
    impl_->condition.notify_all();

    std::unique_lock<std::mutex> lock(impl_->mutex);
    const bool completed = impl_->condition.wait_for(lock, std::chrono::seconds(5), [&] {
        return pending_open.completed || impl_->failed || impl_->disconnected;
    });
    if (!completed) {
        return TransportStatus::failure("timed out creating local webtransport stream");
    }
    if (pending_open.failed) {
        return TransportStatus::failure(pending_open.error.empty() ? "failed to create local webtransport stream"
                                                                  : pending_open.error);
    }
    if (impl_->failed) {
        return TransportStatus::failure(impl_->last_error.empty() ? "webtransport connection failed" : impl_->last_error);
    }
    if (impl_->disconnected) {
        return TransportStatus::failure("webtransport connection closed");
    }
    stream_id = pending_open.assigned_stream_id;
#endif
    return TransportStatus::success();
}

TransportStatus WebTransportClient::write_stream(std::uint64_t stream_id,
                                                 std::span<const std::uint8_t> bytes,
                                                 bool fin) {
    if (state_ != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }

#ifndef OPENMOQ_HAS_PICOQUIC
    static_cast<void>(stream_id);
    static_cast<void>(bytes);
    static_cast<void>(fin);
    return TransportStatus::failure("picoquic support is not enabled in this build");
#else
    // Preserve the reliable queued behavior for control/request writes.
    // Object media uses try_write_object's separate nonblocking budget.
    constexpr std::size_t kMaxReliablePendingBytes = 4ULL * 1024 * 1024;
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        const auto has_room = [&]() {
            if (impl_->failed) {
                return true;
            }
            std::size_t queued = 0;
            for (const auto& write : impl_->pending_writes) {
                queued += write.bytes.size();
                if (queued >= kMaxReliablePendingBytes) {
                    return false;
                }
            }
            return true;
        };
        if (!has_room()) {
            impl_->condition.wait_for(lock, std::chrono::seconds(30), [&]() { return has_room(); });
        }
        if (impl_->failed) {
            return TransportStatus::failure(impl_->last_error.empty() ? "webtransport connection failed"
                                                                       : impl_->last_error);
        }
        impl_->pending_writes.push_back({
            .stream_id = stream_id,
            .bytes = std::vector<std::uint8_t>(bytes.begin(), bytes.end()),
            .fin = fin,
        });
    }

    // Loop-thread pickup within one 10 ms time_check tick; see open_stream.
    impl_->condition.notify_all();
    return TransportStatus::success();
#endif
}

TransportStatus WebTransportClient::set_reliable_stream_priority(
    std::uint64_t stream_id,
    std::uint8_t priority) {
    if (state_ != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }
#ifndef OPENMOQ_HAS_PICOQUIC
    static_cast<void>(stream_id);
    static_cast<void>(priority);
    return TransportStatus::failure("picoquic support is not enabled in this build");
#else
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pending_reliable_stream_priorities.insert_or_assign(stream_id, priority);
    }
    impl_->condition.notify_all();
    return TransportStatus::success();
#endif
}

std::optional<std::uint8_t>
WebTransportClient::applied_reliable_stream_priority_for_testing(
    std::uint64_t stream_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto priority = std::find_if(
        impl_->applied_reliable_stream_priorities.rbegin(),
        impl_->applied_reliable_stream_priorities.rend(),
        [stream_id](const auto& entry) { return entry.first == stream_id; });
    return priority == impl_->applied_reliable_stream_priorities.rend()
               ? std::nullopt
               : std::optional<std::uint8_t>{priority->second};
}

std::vector<std::uint8_t>
WebTransportClient::applied_reliable_stream_priorities_for_testing(
    std::uint64_t stream_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<std::uint8_t> priorities;
    for (const auto& [applied_stream_id, priority] :
         impl_->applied_reliable_stream_priorities) {
        if (applied_stream_id == stream_id) {
            priorities.push_back(priority);
        }
    }
    return priorities;
}

std::vector<std::uint8_t>
WebTransportClient::applied_media_stream_priorities_for_testing(
    std::uint64_t stream_id) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<std::uint8_t> priorities;
    for (const auto& [applied_stream_id, priority] :
         impl_->applied_media_stream_priorities) {
        if (applied_stream_id == stream_id) {
            priorities.push_back(priority);
        }
    }
    return priorities;
}

ObjectWriteResult WebTransportClient::try_write_object(std::uint64_t stream_id,
                                                       std::span<const std::uint8_t> bytes,
                                                       bool fin,
                                                       ObjectWriteOptions options) {
#ifndef OPENMOQ_HAS_PICOQUIC
    static_cast<void>(stream_id);
    static_cast<void>(bytes);
    static_cast<void>(fin);
    static_cast<void>(options);
    return {ObjectWriteDisposition::kFailed,
            state_ == ConnectionState::kConnected
                ? "picoquic support is not enabled in this build"
                : "transport is not connected"};
#else
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->failed) {
        return {ObjectWriteDisposition::kFailed,
                impl_->last_error.empty() ? "webtransport connection failed" : impl_->last_error};
    }
    if (impl_->close_requested || impl_->disconnected || impl_->cnx == nullptr) {
        return {ObjectWriteDisposition::kFailed, closed_message(*impl_)};
    }
    if (!impl_->connected) {
        return {ObjectWriteDisposition::kFailed, "transport is not connected"};
    }
    if (impl_->timed_out_media_streams.contains(stream_id)) {
        return {ObjectWriteDisposition::kFailed,
                "media subgroup stream already expired"};
    }
    if (impl_->peer_stopped_media_streams.contains(stream_id)) {
        return {ObjectWriteDisposition::kFailed,
                "media subgroup stream stopped by peer"};
    }
    if (bytes.empty() && !fin) {
        return {ObjectWriteDisposition::kAccepted, {}};
    }
    if (bytes.size() > impl_->media_capacity) {
        return {ObjectWriteDisposition::kFailed,
                "media object exceeds the connection admission budget"};
    }
    if (bytes.size() > impl_->media_capacity - impl_->pending_media.queued_bytes()) {
        return {ObjectWriteDisposition::kWouldBlock,
                "media admission budget is full"};
    }

    MediaAdmission admission = MediaAdmission::kWouldBlock;
    try {
        PendingMediaWrite write{
            .stream_id = stream_id,
            .bytes = std::vector<std::uint8_t>(bytes.begin(), bytes.end()),
            .offset = 0,
            .fin = fin,
            .transport_priority = options.transport_priority,
            .object_deadline = options.object_deadline,
            .subgroup_deadline = options.subgroup_deadline,
        };
        admission = impl_->pending_media.try_push(std::move(write));
        if (admission == MediaAdmission::kAccepted) {
            if (options.subgroup_deadline.has_value()) {
                impl_->subgroup_deadlines.arm(stream_id, *options.subgroup_deadline);
            }
            impl_->pending_media_activations.insert(stream_id);
            impl_->media_streams_with_pending.insert(stream_id);
        }
    } catch (...) {
        impl_->failed = true;
        impl_->last_error = "failed to allocate webtransport media admission storage";
        impl_->pending_media.clear_connection();
        impl_->subgroup_deadlines.clear();
        impl_->pending_media_activations.clear();
        impl_->media_streams_with_pending.clear();
        impl_->condition.notify_all();
        return {ObjectWriteDisposition::kFailed, impl_->last_error};
    }
    if (admission != MediaAdmission::kAccepted) {
        return {admission == MediaAdmission::kOversized ? ObjectWriteDisposition::kFailed
                                                        : ObjectWriteDisposition::kWouldBlock,
                admission == MediaAdmission::kOversized
                    ? "media object exceeds the connection admission budget"
                    : "media admission budget is full"};
    }
    impl_->condition.notify_all();
    return {ObjectWriteDisposition::kAccepted, {}};
#endif
}

TransportStatus WebTransportClient::accept_stream(StreamDirection direction,
                                                  std::uint64_t& stream_id,
                                                  std::chrono::milliseconds timeout) {
    if (state_ != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }

#ifndef OPENMOQ_HAS_PICOQUIC
    static_cast<void>(direction);
    static_cast<void>(stream_id);
    static_cast<void>(timeout);
    return TransportStatus::failure("picoquic support is not enabled in this build");
#else
    const auto matches_direction = [direction](std::uint64_t id) {
        const bool bidi = (id & 0x2ULL) == 0;
        return direction == StreamDirection::kBidirectional ? bidi : !bidi;
    };
    const auto is_peer_application_stream = [&](std::uint64_t id) {
        if (impl_->control_stream_ctx != nullptr && id == impl_->control_stream_ctx->stream_id) {
            return false;
        }
        if (impl_->application_streams.contains(id) || impl_->accepted_streams.contains(id)) {
            return false;
        }
        return matches_direction(id);
    };

    std::unique_lock<std::mutex> lock(impl_->mutex);
    const bool ready = impl_->condition.wait_for(lock, timeout, [&] {
        if (impl_->failed || impl_->disconnected || impl_->close_requested) {
            return true;
        }
        for (const auto& [candidate_stream_id, ignored] : impl_->received_streams) {
            static_cast<void>(ignored);
            if (is_peer_application_stream(candidate_stream_id)) {
                return true;
            }
        }
        return false;
    });
    if (!ready) {
        return TransportStatus::failure("timed out waiting for stream data");
    }
    if (impl_->failed) {
        return TransportStatus::failure(impl_->last_error.empty() ? "webtransport connection failed" : impl_->last_error);
    }
    if (impl_->close_requested || impl_->disconnected) {
        return TransportStatus::failure(closed_message(*impl_));
    }
    for (const auto& [candidate_stream_id, ignored] : impl_->received_streams) {
        static_cast<void>(ignored);
        if (is_peer_application_stream(candidate_stream_id)) {
            impl_->accepted_streams.insert(candidate_stream_id);
            stream_id = candidate_stream_id;
            return TransportStatus::success();
        }
    }
    return TransportStatus::failure("no queued read for stream");
#endif
}

TransportStatus WebTransportClient::read_stream(std::uint64_t stream_id,
                                                std::vector<std::uint8_t>& bytes,
                                                bool& fin,
                                                std::chrono::milliseconds timeout) {
    if (state_ != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }

#ifndef OPENMOQ_HAS_PICOQUIC
    static_cast<void>(stream_id);
    static_cast<void>(bytes);
    static_cast<void>(fin);
    static_cast<void>(timeout);
    return TransportStatus::failure("picoquic support is not enabled in this build");
#else
    std::unique_lock<std::mutex> lock(impl_->mutex);
    const bool ready = impl_->condition.wait_for(lock, timeout, [&] {
        return impl_->received_streams.contains(stream_id) || impl_->failed || impl_->disconnected ||
               impl_->close_requested;
    });
    if (!ready) {
        return TransportStatus::failure("timed out waiting for stream data");
    }

    if (impl_->failed) {
        return TransportStatus::failure(impl_->last_error.empty() ? "webtransport connection failed" : impl_->last_error);
    }
    if ((impl_->close_requested || impl_->disconnected) && !impl_->received_streams.contains(stream_id)) {
        return TransportStatus::failure(closed_message(*impl_));
    }

    auto it = impl_->received_streams.find(stream_id);
    if (it == impl_->received_streams.end()) {
        return TransportStatus::failure("no queued read for stream");
    }

    bytes = std::move(it->second.bytes);
    fin = it->second.fin;
    impl_->received_streams.erase(it);
    return TransportStatus::success();
#endif
}

TransportStatus WebTransportClient::reset_stream(std::uint64_t stream_id,
                                                  std::uint64_t error_code) {
#ifndef OPENMOQ_HAS_PICOQUIC
    static_cast<void>(stream_id);
    static_cast<void>(error_code);
    return TransportStatus::failure("picoquic support is not enabled in this build");
#else
    if (impl_ == nullptr || impl_->cnx == nullptr) {
        return TransportStatus::failure("transport is not connected");
    }
    // Queued for the packet-loop thread: picowt/picoquic reset calls walk
    // stream state that only that thread may touch. Applied within one
    // 10 ms time_check tick.
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (error_code == kDeliveryTimeoutErrorCode) {
            static_cast<void>(queue_delivery_timeout_locked(*impl_, stream_id));
        } else {
            impl_->pending_media.clear_stream(stream_id);
            impl_->subgroup_deadlines.cancel(stream_id);
            impl_->pending_media_activations.erase(stream_id);
            impl_->media_streams_with_pending.erase(stream_id);
            impl_->pending_resets.push_back({.stream_id = stream_id, .error_code = error_code});
        }
    }
    impl_->condition.notify_all();
    return TransportStatus::success();
#endif
}

std::string WebTransportClient::connection_id() const {
#ifdef OPENMOQ_HAS_PICOQUIC
    if (impl_ != nullptr && impl_->cnx != nullptr) {
        return std::string("wt-") + std::to_string(reinterpret_cast<std::uintptr_t>(impl_->cnx));
    }
#endif
    return {};
}

std::optional<MediaQueueState> WebTransportClient::media_queue_state() const {
#ifdef OPENMOQ_HAS_PICOQUIC
    if (impl_ != nullptr) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return MediaQueueState{impl_->pending_media.queued_bytes(), impl_->media_capacity};
    }
#endif
    return std::nullopt;
}

void WebTransportClient::note_delivery_timeout(std::chrono::milliseconds timeout) {
#ifdef OPENMOQ_HAS_PICOQUIC
    if (impl_ != nullptr) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->close_drain.note_delivery_timeout(timeout);
    }
#else
    static_cast<void>(timeout);
#endif
}

bool WebTransportClient::media_stream_expired(std::uint64_t stream_id) const {
#ifndef OPENMOQ_HAS_PICOQUIC
    static_cast<void>(stream_id);
    return false;
#else
    if (impl_ == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->timed_out_media_streams.contains(stream_id);
#endif
}

std::vector<std::uint64_t> WebTransportClient::media_stream_expiry_events()
    const {
#ifndef OPENMOQ_HAS_PICOQUIC
    return {};
#else
    if (impl_ == nullptr) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return {impl_->timed_out_media_streams.begin(),
            impl_->timed_out_media_streams.end()};
#endif
}

void WebTransportClient::acknowledge_media_stream_expired(
    std::uint64_t stream_id) {
#ifdef OPENMOQ_HAS_PICOQUIC
    if (impl_ != nullptr) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->timed_out_media_streams.erase(stream_id);
        impl_->condition.notify_all();
    }
#else
    static_cast<void>(stream_id);
#endif
}

std::size_t WebTransportClient::timed_out_media_stream_count_for_testing()
    const {
    if (impl_ == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->timed_out_media_streams.size();
}

bool WebTransportClient::media_stream_peer_stopped(
    std::uint64_t stream_id) const {
#ifndef OPENMOQ_HAS_PICOQUIC
    static_cast<void>(stream_id);
    return false;
#else
    if (impl_ == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->peer_stopped_media_streams.contains(stream_id);
#endif
}

std::vector<std::uint64_t> WebTransportClient::media_stream_peer_stop_events()
    const {
#ifndef OPENMOQ_HAS_PICOQUIC
    return {};
#else
    if (impl_ == nullptr) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return {impl_->peer_stopped_media_streams.begin(),
            impl_->peer_stopped_media_streams.end()};
#endif
}

void WebTransportClient::acknowledge_media_stream_peer_stopped(
    std::uint64_t stream_id) {
#ifdef OPENMOQ_HAS_PICOQUIC
    if (impl_ != nullptr) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->peer_stopped_media_streams.erase(stream_id);
        impl_->peer_stop_errors.erase(stream_id);
        impl_->condition.notify_all();
    }
#else
    static_cast<void>(stream_id);
#endif
}

std::optional<std::uint64_t> WebTransportClient::media_stream_peer_stop_error(
    std::uint64_t stream_id) const {
    if (impl_ == nullptr) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->peer_stop_errors.find(stream_id);
    return it == impl_->peer_stop_errors.end() ? std::nullopt : std::optional<std::uint64_t>(it->second);
}

std::optional<std::uint64_t> WebTransportClient::stream_peer_reset_error(
    std::uint64_t stream_id) const {
    if (impl_ == nullptr) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->received_streams.find(stream_id);
    return it == impl_->received_streams.end() ? std::nullopt : it->second.reset_error;
}

std::size_t WebTransportClient::peer_stopped_media_stream_count_for_testing()
    const {
    if (impl_ == nullptr) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->peer_stopped_media_streams.size();
}

bool WebTransportClient::connection_close_sent_for_testing() const {
    if (impl_ == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->close_sent;
}

TransportStatus WebTransportClient::close(std::uint64_t application_error_code) {
    static_cast<void>(application_error_code);

    if (impl_ == nullptr) {
        state_ = ConnectionState::kClosed;
        return TransportStatus::success();
    }

#ifdef OPENMOQ_HAS_PICOQUIC
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->close_requested = true;
        if (!impl_->protocol_error_close) {
            impl_->close_error_code = application_error_code;
            impl_->close_drain.arm();
        }
    }
    // Loop-thread pickup within one 10 ms time_check tick; see open_stream.
    impl_->condition.notify_all();

    if (impl_->packet_loop_thread.joinable()) {
        trace("close requested; joining packet loop thread");
        impl_->packet_loop_thread.join();
        trace("packet loop thread joined rc=" + std::to_string(impl_->packet_loop_return_code));
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pending_media.clear_connection();
        impl_->subgroup_deadlines.clear();
        impl_->pending_media_activations.clear();
        impl_->media_streams_with_pending.clear();
        impl_->timed_out_media_streams.clear();
        impl_->condition.notify_all();
    }

    if (impl_->quic != nullptr) {
        // The loop thread is gone; this thread now owns the QUIC context for
        // the cleanup calls below. No-op unless built with thread checking.
        PICOQUIC_THREAD_DISABLE_CHECK(impl_->quic);
    }

    unregister_connection_impl(impl_->cnx);

    if (impl_->h3_ctx != nullptr && impl_->control_stream_ctx != nullptr && impl_->cnx != nullptr) {
        picowt_deregister(impl_->cnx, impl_->h3_ctx, impl_->control_stream_ctx);
        impl_->control_stream_ctx = nullptr;
    }
    if (impl_->quic != nullptr) {
        picoquic_free(impl_->quic);
        impl_->quic = nullptr;
        impl_->cnx = nullptr;
        impl_->h3_ctx = nullptr;
    }
#endif

    state_ = ConnectionState::kClosed;
    return TransportStatus::success();
}

}  // namespace openmoq::publisher::transport
