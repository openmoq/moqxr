#include "openmoq/publisher/transport/moqt_session.h"
#include "openmoq/publisher/transport/fetch_retention_window.h"
#include "openmoq/publisher/transport/moqt_control_messages.h"
#include "openmoq/publisher/cmaf_segmenter.h"
#include "openmoq/publisher/live_srt_ingest.h"
#include "openmoq/publisher/live_timeline.h"
#include "openmoq/publisher/locmaf_encoder.h"
#include "openmoq/publisher/loc_codec_profile.h"
#include "openmoq/publisher/mp4_box.h"
#include "openmoq/publisher/publisher_api.h"
#include "openmoq/publisher/version.h"
#include "../live_media_queue.h"
#include "../loc_packager.h"
#include "../loop_timestamps.h"
#include "live_input.h"
#include "relay_authority.h"
#include "stream_reset_codes.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <vector>

#if !defined(_WIN32)
#include <poll.h>
#include <unistd.h>
#endif

namespace openmoq::publisher::transport {

namespace priority_scheduler_internal {

thread_local bool count_priority_comparisons = false;
thread_local std::uint64_t priority_comparison_count = 0;
thread_local bool track_generation_availability_storage = false;
thread_local std::size_t peak_generation_availability_entries = 0;
thread_local bool track_subgroup_completion_storage = false;
thread_local std::size_t peak_subgroup_completion_entries = 0;

struct CandidatePriority {
    std::uint8_t subscriber_priority = 128;
    std::uint8_t publisher_priority = 128;
    // Real playout deadline of this candidate's object (source_object.media_time_us,
    // pre-loop-offset). Non-media objects (catalog/init/metadata) default to 0 so they
    // are never held behind an in-progress media backlog. Compared ahead of
    // request_fairness_round so that across two equal-priority tracks the one whose
    // next object is due sooner always wins a tie, instead of a pure per-request turn
    // count -- a track with a higher native object rate (e.g. ~43 AAC objects/s vs
    // ~24 video objects/s) would otherwise be capped to the same turn count as a
    // slower track and fall further behind every round, surfacing as a multi-second
    // silent burst-then-catch-up whenever the other track has an unusually large
    // backlog to drain (e.g. an outsized trailing GOP at end-of-file/loop-wrap).
    std::uint64_t media_time_us = 0;
    std::uint64_t request_fairness_round = 0;
    std::uint8_t group_order = 1;
    std::uint64_t group_id = 0;
    std::uint64_t subgroup_id = 0;
    std::uint64_t object_id = 0;
    std::uint64_t request_id = 0;
    std::size_t plan_index = 0;
};

bool precedes(const CandidatePriority& first, const CandidatePriority& second) {
    if (count_priority_comparisons) {
        ++priority_comparison_count;
    }
    if (first.subscriber_priority != second.subscriber_priority) {
        return first.subscriber_priority < second.subscriber_priority;
    }
    if (first.publisher_priority != second.publisher_priority) {
        return first.publisher_priority < second.publisher_priority;
    }

    // Request fairness precedes the request-local object ordering. Entries in
    // one request's frontier set use round zero; the one entry exported to the
    // session heap receives the request's current scheduling round. Keeping a
    // single unconditional tuple order makes this a strict weak ordering even
    // while stale heap entries await generation-based removal.
    if (std::tie(first.request_fairness_round, first.request_id) !=
        std::tie(second.request_fairness_round, second.request_id)) {
        return std::tie(first.request_fairness_round, first.request_id) <
               std::tie(second.request_fairness_round, second.request_id);
    }

    const std::uint8_t first_group_order = first.group_order == 2 ? 2 : 1;
    const std::uint8_t second_group_order = second.group_order == 2 ? 2 : 1;
    if (first_group_order != second_group_order) {
        return first_group_order < second_group_order;
    }
    if (first.group_id != second.group_id) {
        return first_group_order == 2 ? first.group_id > second.group_id
                                      : first.group_id < second.group_id;
    }
    if (first.subgroup_id != second.subgroup_id) {
        return first.subgroup_id < second.subgroup_id;
    }
    if (first.object_id != second.object_id) {
        return first.object_id < second.object_id;
    }
    return std::tie(first.request_id, first.plan_index) <
           std::tie(second.request_id, second.plan_index);
}

struct CandidatePriorityLess {
    bool operator()(const CandidatePriority& first,
                    const CandidatePriority& second) const {
        return precedes(first, second);
    }
};

// Cross-request ordering for the session-wide eligible_candidates heap, where each
// active request contributes at most one representative entry (its own frontier
// head). Unlike precedes() -- which also orders entries *within* one request's own
// scheduler_frontiers set and therefore must preserve that request's requested
// group_order (ascending/descending SUBSCRIBE delivery order) untouched -- this
// comparator additionally breaks ties by real playout deadline (media_time_us)
// ahead of the per-request fairness round. Plain round-robin gives every request an
// equal *count* of turns, which silently caps a track with a higher native object
// rate (e.g. ~43 AAC objects/s vs ~24 video objects/s) to the same turn rate as a
// slower one; it then falls further behind every round and only catches up in a
// burst once the other track's backlog drains (e.g. an outsized trailing GOP at
// end-of-file/loop-wrap), which surfaces as a multi-second audio silence. Ties on
// deadline (including the common case where neither candidate is a kMedia object)
// fall through to precedes() unchanged.
bool precedes_cross_request(const CandidatePriority& first, const CandidatePriority& second) {
    if (first.subscriber_priority != second.subscriber_priority) {
        return first.subscriber_priority < second.subscriber_priority;
    }
    if (first.publisher_priority != second.publisher_priority) {
        return first.publisher_priority < second.publisher_priority;
    }
    if (first.media_time_us != second.media_time_us) {
        return first.media_time_us < second.media_time_us;
    }
    return precedes(first, second);
}

void begin_priority_comparison_count_for_testing() {
    priority_comparison_count = 0;
    count_priority_comparisons = true;
}

std::uint64_t end_priority_comparison_count_for_testing() {
    count_priority_comparisons = false;
    return priority_comparison_count;
}

void begin_generation_availability_storage_tracking_for_testing() {
    peak_generation_availability_entries = 0;
    track_generation_availability_storage = true;
}

std::size_t end_generation_availability_storage_tracking_for_testing() {
    track_generation_availability_storage = false;
    return peak_generation_availability_entries;
}

void note_generation_availability_storage(std::size_t entries) {
    if (track_generation_availability_storage) {
        peak_generation_availability_entries =
            (std::max)(peak_generation_availability_entries, entries);
    }
}

void begin_subgroup_completion_storage_tracking_for_testing() {
    peak_subgroup_completion_entries = 0;
    track_subgroup_completion_storage = true;
}

std::size_t end_subgroup_completion_storage_tracking_for_testing() {
    track_subgroup_completion_storage = false;
    return peak_subgroup_completion_entries;
}

void note_subgroup_completion_storage(std::size_t entries) {
    if (track_subgroup_completion_storage) {
        peak_subgroup_completion_entries =
            (std::max)(peak_subgroup_completion_entries, entries);
    }
}

std::mutex& publisher_priority_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::map<std::uint64_t, std::uint8_t>& publisher_priorities_for_testing() {
    static std::map<std::uint64_t, std::uint8_t> priorities;
    return priorities;
}

std::uint8_t publisher_priority_for_request(std::uint64_t request_id, std::uint8_t track_priority) {
    std::lock_guard lock(publisher_priority_mutex());
    const auto& priorities = publisher_priorities_for_testing();
    const auto it = priorities.find(request_id);
    return it == priorities.end() ? track_priority : it->second;
}

void set_publisher_priority_for_testing(std::uint64_t request_id,
                                        std::uint8_t priority) {
    std::lock_guard lock(publisher_priority_mutex());
    publisher_priorities_for_testing().insert_or_assign(request_id, priority);
}

void clear_publisher_priorities_for_testing() {
    std::lock_guard lock(publisher_priority_mutex());
    publisher_priorities_for_testing().clear();
}

std::uint8_t object_transport_priority(std::uint8_t subscriber_priority,
                                       std::uint8_t publisher_priority) {
    constexpr std::uint32_t kObjectPriorityClassCount = 254;
    constexpr std::uint32_t kObjectPriorityRange = kObjectPriorityClassCount - 1;
    constexpr std::uint32_t kTupleRange = 0xffff;
    const std::uint32_t tuple_rank =
        (static_cast<std::uint32_t>(subscriber_priority) << 8U) |
        static_cast<std::uint32_t>(publisher_priority);
    return static_cast<std::uint8_t>(
        2U + ((tuple_rank * kObjectPriorityRange) / kTupleRange));
}

std::uint8_t object_transport_priority_for_testing(
    std::uint8_t subscriber_priority,
    std::uint8_t publisher_priority) {
    return object_transport_priority(subscriber_priority, publisher_priority);
}

}  // namespace priority_scheduler_internal

namespace {

// The counters of the session whose publish call runs on this thread. The
// relay's answers (REQUEST_ERROR, GOAWAY) are decoded in free functions that
// have no session, so they report through this. Set by RelayAnswerScope.
thread_local PublishCounters* t_relay_answer_counters = nullptr;

class RelayAnswerScope {
public:
    explicit RelayAnswerScope(PublishCounters& counters)
        : previous_(t_relay_answer_counters) {
        t_relay_answer_counters = &counters;
    }
    ~RelayAnswerScope() { t_relay_answer_counters = previous_; }
    RelayAnswerScope(const RelayAnswerScope&) = delete;
    RelayAnswerScope& operator=(const RelayAnswerScope&) = delete;

private:
    PublishCounters* previous_;
};

// The request a refusal answers, as a bounded metrics label.
std::string_view relay_request_name(std::uint64_t request_type) {
    switch (request_type) {
    case 0x06: return "publish_namespace";
    case 0x1d: return "publish";
    case 0x03: return "subscribe";
    case 0x50: return "subscribe_namespace";
    case 0x51: return "subscribe_tracks";
    default: return "other";
    }
}

void note_relay_rejection(std::string_view request, std::uint64_t code) {
    if (t_relay_answer_counters != nullptr) {
        t_relay_answer_counters->record_rejection(request, code);
    }
}

void note_relay_goaway() {
    if (t_relay_answer_counters != nullptr) {
        t_relay_answer_counters->record_goaway();
    }
}

// A live object track's kind comes from its declared media type; a track
// whose media type is unset counts as other.
openmoq::publisher::TrackKind live_track_kind(const openmoq::publisher::LiveTrack& track) {
    if (track.track_name == "catalog") return openmoq::publisher::TrackKind::kCatalog;
    switch (track.media_type) {
        case openmoq::publisher::LiveMediaType::kAudio: return openmoq::publisher::TrackKind::kAudio;
        case openmoq::publisher::LiveMediaType::kVideo: return openmoq::publisher::TrackKind::kVideo;
        case openmoq::publisher::LiveMediaType::kUnset: break;
    }
    return openmoq::publisher::TrackKind::kOther;
}

// Hands the negotiated delivery timeouts to the transport so it can bound the
// close() drain with the larger timeout (draft -16 9.15 / -18 10.11).
void note_delivery_timeouts(openmoq::publisher::transport::PublisherTransport& transport,
                            const DeliveryTimeouts& delivery_timeouts) {
    const std::uint64_t close_drain_timeout_ms =
        std::max(delivery_timeouts.object_ms, delivery_timeouts.subgroup_ms);
    if (close_drain_timeout_ms != 0) {
        transport.note_delivery_timeout(std::chrono::milliseconds(close_drain_timeout_ms));
    }
}


constexpr std::uint64_t kCancelledErrorCode = 0x1;
constexpr std::uint64_t kProtocolViolationErrorCode = 0x3;
constexpr std::uint64_t kDoesNotExistLegacyRequestErrorCode = 0x02;
constexpr std::uint64_t kDoesNotExistRequestErrorCode = 0x10;
constexpr std::uint64_t kDeliveryTimeoutErrorCode = 0x02;
constexpr std::uint64_t kInvalidRequestIdErrorCode = 0x04;
constexpr std::uint64_t kKeyValueFormattingErrorCode = 0x06;
constexpr std::uint64_t kTooManyRequestsErrorCode = 0x07;

std::uint64_t advertised_max_request_id(TransportKind transport) {
    return transport == TransportKind::kWebTransport ? 128 : 100;
}

TransportStatus close_session(PublisherTransport& transport,
                              std::uint64_t error_code,
                              std::string_view message) {
    const TransportStatus close_status = transport.close(error_code);
    static_cast<void>(close_status);
    return TransportStatus::failure(message);
}

class PeerRequestIdValidator {
public:
    PeerRequestIdValidator(openmoq::publisher::DraftVersion draft,
                           std::uint64_t advertised_max_request_id)
        : draft_(draft),
          advertised_max_request_id_(advertised_max_request_id) {}

    TransportStatus validate(PublisherTransport& transport,
                             std::uint64_t request_id) {
        if (draft_ != openmoq::publisher::DraftVersion::kDraft16 &&
            !is_draft18_or_later(draft_)) {
            return TransportStatus::success();
        }

        if (draft_ == openmoq::publisher::DraftVersion::kDraft16 &&
            request_id >= advertised_max_request_id_) {
            return close_session(transport,
                                 kTooManyRequestsErrorCode,
                                 "peer request id exceeds advertised maximum");
        }
        if ((request_id & 0x1ULL) == 0) {
            return close_session(transport,
                                 kInvalidRequestIdErrorCode,
                                 "peer request id has invalid parity");
        }

        if (draft_ == openmoq::publisher::DraftVersion::kDraft16) {
            if (request_id != next_draft16_request_id_) {
                return close_session(transport,
                                     kInvalidRequestIdErrorCode,
                                     "peer request id is not next in sequence");
            }
            next_draft16_request_id_ += 2;
            return TransportStatus::success();
        }

        if (!draft18_request_ids_.insert(request_id).second) {
            return close_session(transport,
                                 kInvalidRequestIdErrorCode,
                                 "peer request id is duplicated");
        }
        return TransportStatus::success();
    }

private:
    openmoq::publisher::DraftVersion draft_;
    std::uint64_t advertised_max_request_id_ = 0;
    std::uint64_t next_draft16_request_id_ = 1;
    std::set<std::uint64_t> draft18_request_ids_;
};

const NowFunction& steady_now_function() {
    static const NowFunction now = std::chrono::steady_clock::now;
    return now;
}

std::chrono::steady_clock::time_point read_now(const NowFunction& now_function) {
    return now_function ? now_function() : std::chrono::steady_clock::now();
}

std::optional<std::chrono::steady_clock::time_point> deadline_after(
    std::chrono::steady_clock::time_point start,
    std::uint64_t timeout_ms) {
    if (timeout_ms == 0) {
        return std::nullopt;
    }

    using Clock = std::chrono::steady_clock;
    using Milliseconds = std::chrono::milliseconds;
    using Rep = Milliseconds::rep;
    const auto nonnegative_start = (std::max)(start, Clock::time_point{});
    const auto remaining_ms = std::chrono::duration_cast<Milliseconds>(
        Clock::time_point::max() - nonnegative_start);
    if (timeout_ms > static_cast<std::uint64_t>(remaining_ms.count()) ||
        timeout_ms > static_cast<std::uint64_t>((std::numeric_limits<Rep>::max)())) {
        return std::chrono::steady_clock::time_point::max();
    }
    const Milliseconds timeout(static_cast<Rep>(timeout_ms));
    return start + timeout;
}

DeliveryTimeouts timeouts_for_draft(openmoq::publisher::DraftVersion draft,
                                    DeliveryTimeouts timeouts) {
    if (draft != openmoq::publisher::DraftVersion::kDraft16 &&
        !is_draft18_or_later(draft)) {
        return {};
    }
    if (!is_draft18_or_later(draft)) {
        timeouts.subgroup_ms = 0;
    }
    return timeouts;
}

std::uint64_t smaller_nonzero_timeout(std::uint64_t first,
                                      std::uint64_t second) {
    if (first == 0) {
        return second;
    }
    if (second == 0) {
        return first;
    }
    return (std::min)(first, second);
}

DeliveryTimeouts merge_delivery_timeouts(DeliveryTimeouts first,
                                         const DeliveryTimeouts& second) {
    first.object_ms = smaller_nonzero_timeout(first.object_ms, second.object_ms);
    first.subgroup_ms = smaller_nonzero_timeout(first.subgroup_ms, second.subgroup_ms);
    return first;
}

DeliveryTimeouts delivery_timeouts_for_track(
    const std::map<std::uint64_t, SubscribeMessage>& subscriptions,
    std::string_view track_name,
    DeliveryTimeouts publisher_timeouts = {}) {
    DeliveryTimeouts effective = publisher_timeouts;
    for (const auto& [request_id, subscribe] : subscriptions) {
        static_cast<void>(request_id);
        if (subscribe.track_name == track_name) {
            effective = merge_delivery_timeouts(effective, subscribe.delivery_timeouts);
        }
    }
    return effective;
}

std::uint8_t subscriber_priority_for_track(
    const std::map<std::uint64_t, SubscribeMessage>& subscriptions,
    std::string_view track_name,
    std::uint8_t fallback = 128) {
    std::optional<std::uint8_t> priority;
    for (const auto& [request_id, subscribe] : subscriptions) {
        static_cast<void>(request_id);
        if (subscribe.track_name != track_name) {
            continue;
        }
        priority = priority.has_value()
                       ? (std::min)(*priority, subscribe.subscriber_priority)
                       : subscribe.subscriber_priority;
    }
    return priority.value_or(fallback);
}

bool deadline_reached(
    std::chrono::steady_clock::time_point now,
    const std::optional<std::chrono::steady_clock::time_point>& object_deadline,
    const std::optional<std::chrono::steady_clock::time_point>& subgroup_deadline) {
    return (object_deadline.has_value() && now >= *object_deadline) ||
           (subgroup_deadline.has_value() && now >= *subgroup_deadline);
}

TransportStatus protocol_violation(PublisherTransport& transport, std::string_view message) {
    // A draft-23 decoder names the cause of its failure (section 12.2); PROTOCOL_VIOLATION
    // is the code for when no more specific one applies, and for every earlier draft.
    const std::uint64_t fault = take_decode_fault();
    const TransportStatus close_status = transport.close(fault != 0 ? fault : kProtocolViolationErrorCode);
    static_cast<void>(close_status);
    return TransportStatus::failure(message);
}

// Draft-23 session termination codes (§12.2) for conditions earlier drafts
// close with PROTOCOL_VIOLATION.
constexpr std::uint64_t kInvalidStreamHeaderErrorCode = 0x200;
constexpr std::uint64_t kMalformedObjectErrorCode = 0x201;
constexpr std::uint64_t kInvalidObjectStatusErrorCode = 0x202;
constexpr std::uint64_t kMalformedMessageErrorCode = 0x300;
constexpr std::uint64_t kInvalidFieldErrorCode = 0x301;
constexpr std::uint64_t kUnexpectedMessageErrorCode = 0x303;
constexpr std::uint64_t kRoleViolationErrorCode = 0x304;
constexpr std::uint64_t kClosedControlStreamErrorCode = 0x306;
constexpr std::uint64_t kFieldLengthExceededErrorCode = 0x401;

TransportStatus session_violation(PublisherTransport& transport,
                                  openmoq::publisher::DraftVersion draft,
                                  std::uint64_t draft23_error_code,
                                  std::string_view message) {
    if (!openmoq::publisher::is_draft23_or_later(draft)) {
        return protocol_violation(transport, message);
    }
    return close_session(transport, draft23_error_code, message);
}

// A bidirectional stream opened by the peer whose first message this publisher does not
// serve. Draft 23 section 6.3: a stream that begins with anything other than one of the
// seven request messages is UNEXPECTED_MESSAGE. A request message that is cut short or
// whose Length disagrees with its contents is malformed (sections 8.7, 9), and a bad Track
// Namespace names its own code. A well-formed request is just unsupported here.
TransportStatus unsupported_request_violation(PublisherTransport& transport,
                                              openmoq::publisher::DraftVersion draft,
                                              std::uint64_t request_type,
                                              std::span<const std::uint8_t> message_bytes,
                                              std::string_view message) {
    if (openmoq::publisher::is_draft23_or_later(draft)) {
        constexpr std::uint64_t kRequestTypes[] = {0x03, 0x06, 0x0d, 0x16, 0x1d, 0x50, 0x51};
        if (std::find(std::begin(kRequestTypes), std::end(kRequestTypes), request_type) ==
            std::end(kRequestTypes)) {
            return close_session(transport, kUnexpectedMessageErrorCode,
                                 "request stream began with a message that is not a request");
        }
        if (const std::uint64_t fault = take_decode_fault(); fault != 0) {
            return close_session(transport, fault, message);  // the decoder named its own cause
        }
        if (const std::uint64_t code = diagnose_malformed_request(message_bytes, draft); code != 0) {
            return close_session(transport, code, message);
        }
    }
    return protocol_violation(transport, message);
}

// Draft-23 §9: FIELD_LENGTH_EXCEEDED for a control message longer than this
// endpoint's MAX_CONTROL_MESSAGE_SIZE, instead of buffering it indefinitely.
TransportStatus check_control_message_length(PublisherTransport& transport,
                                             openmoq::publisher::DraftVersion draft,
                                             std::span<const std::uint8_t> pending) {
    if (!control_message_exceeds_limit(pending, draft)) {
        return TransportStatus::success();
    }
    return close_session(transport, kFieldLengthExceededErrorCode,
                         "control message exceeds MAX_CONTROL_MESSAGE_SIZE");
}

TransportStatus authorization_token_status(PublisherTransport& transport,
                                            bool malformed,
                                            bool cache_overflow,
                                            bool unknown_alias = false) {
    if (malformed) {
        return close_session(transport, kKeyValueFormattingErrorCode,
                             "malformed AUTHORIZATION_TOKEN structure");
    }
    if (cache_overflow) {
        return close_session(transport, 0x13,
                             "AUTHORIZATION_TOKEN registration exceeds the zero-byte cache");
    }
    if (unknown_alias) {
        return close_session(transport, 0x17, "unregistered AUTHORIZATION_TOKEN alias");
    }
    return TransportStatus::success();
}

std::uint64_t does_not_exist_request_error_code(openmoq::publisher::DraftVersion draft) {
    return openmoq::publisher::is_draft18_or_later(draft)
               ? kDoesNotExistRequestErrorCode
               : kDoesNotExistLegacyRequestErrorCode;
}

TransportStatus request_update_decode_failure(
    PublisherTransport& transport,
    RequestUpdateDecodeError error,
    std::string_view message) {
    if (error == RequestUpdateDecodeError::kKeyValueFormatting) {
        return close_session(transport, kKeyValueFormattingErrorCode, message);
    }
    if (error == RequestUpdateDecodeError::kAuthTokenCacheOverflow) {
        return close_session(transport, 0x13, message);
    }
    if (error == RequestUpdateDecodeError::kUnknownAuthTokenAlias) {
        return close_session(transport, 0x17, message);
    }
    return protocol_violation(transport, message);
}

// Draft-23 section 9.5 and 9.10: once its request is answered, the peer that sent a
// SUBSCRIBE or accepted a PUBLISH may send REQUEST_UPDATE (and the receiver of a
// request, GOAWAY). A PUBLISH_STATE_NOTIFY is only ever sent by a publisher, so a
// publisher that receives one has the peer in the wrong role; any other message,
// such as a second answer, is out of order. Earlier drafts keep their own checks.
TransportStatus unexpected_requester_message(PublisherTransport& transport,
                                             openmoq::publisher::DraftVersion draft,
                                             std::uint64_t message_type) {
    if (!openmoq::publisher::is_draft23_or_later(draft) || message_type == 0x02 || message_type == 0x10) {
        return TransportStatus::success();
    }
    if (message_type == 0x22) {
        return close_session(transport, kRoleViolationErrorCode,
                             "PUBLISH_STATE_NOTIFY received by the publisher of the subscription");
    }
    return close_session(transport, kUnexpectedMessageErrorCode, "unexpected message on a request stream");
}

bool trace_enabled() {
    static const bool enabled = std::getenv("OPENMOQ_PICOQUIC_TRACE") != nullptr;
    return enabled;
}

const char* trace_csv_path() {
    static const char* path = std::getenv("OPENMOQ_PICOQUIC_TRACE_CSV");
    return path;
}

bool trace_csv_enabled() {
    const char* path = trace_csv_path();
    return trace_enabled() && path != nullptr && path[0] != '\0';
}

std::chrono::steady_clock::time_point trace_epoch() {
    static const auto epoch = std::chrono::steady_clock::now();
    return epoch;
}

long long trace_elapsed_ms(std::chrono::steady_clock::time_point time_point) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(time_point - trace_epoch()).count();
}

std::uint64_t next_send_seq() {
    static std::uint64_t counter = 0;
    return ++counter;
}

struct TraceCsvSink {
    std::mutex mutex;
    std::ofstream stream;
    bool header_written = false;
};

TraceCsvSink& trace_csv_sink() {
    static TraceCsvSink sink;
    return sink;
}

void trace_csv_write_row(std::initializer_list<std::string_view> fields) {
    if (!trace_csv_enabled()) {
        return;
    }

    TraceCsvSink& sink = trace_csv_sink();
    std::lock_guard<std::mutex> lock(sink.mutex);
    if (!sink.stream.is_open()) {
        sink.stream.open(trace_csv_path(), std::ios::out | std::ios::app);
        if (!sink.stream.is_open()) {
            return;
        }
    }
    if (!sink.header_written) {
        sink.stream
            << "event,send_seq,now_ms,target_ms,delta_ms,track,group_id,subgroup_id,object_id,media_time_us,"
               "stream_id,opened,payload_bytes,wire_bytes,fin\n";
        sink.header_written = true;
    }

    bool first = true;
    for (const auto field : fields) {
        if (!first) {
            sink.stream << ',';
        }
        first = false;
        sink.stream << field;
    }
    sink.stream << '\n';
    sink.stream.flush();
}

bool is_idle_subscribe_exit(std::string_view message) {
    return message == "timed out waiting for stream data" ||
           message == "no queued read for stream" ||
           message == "webtransport connection closed";
}

bool uses_peer_max_request_id(openmoq::publisher::DraftVersion draft) {
    return draft != openmoq::publisher::DraftVersion::kDraft17 &&
           !is_draft18_or_later(draft);
}

bool uses_request_streams(openmoq::publisher::DraftVersion draft) {
    return draft == openmoq::publisher::DraftVersion::kDraft17 ||
           is_draft18_or_later(draft);
}

bool uses_priority_scheduler(openmoq::publisher::DraftVersion draft) {
    return draft == openmoq::publisher::DraftVersion::kDraft16 ||
           is_draft18_or_later(draft);
}

bool subscription_forwards_objects(
    openmoq::publisher::DraftVersion draft,
    std::uint8_t forward) {
    return !uses_priority_scheduler(draft) || forward != 0;
}

TransportStatus assign_request_stream_priority(
    PublisherTransport& transport,
    openmoq::publisher::DraftVersion draft,
    std::uint64_t stream_id) {
    if (!is_draft18_or_later(draft)) {
        return TransportStatus::success();
    }
    return transport.set_reliable_stream_priority(stream_id, 1);
}

bool decode_moqint(std::span<const std::uint8_t> bytes,
                   std::size_t& offset,
                   openmoq::publisher::DraftVersion draft,
                   std::uint64_t& value) {
    return uses_request_streams(draft) ? decode_vi64(bytes, offset, value) : decode_varint(bytes, offset, value);
}

std::string hex_dump(std::span<const std::uint8_t> bytes);

TransportStatus try_read_wt_session_stream(PublisherTransport& transport,
                                           bool& saw_bytes,
                                           bool& fin) {
    std::vector<std::uint8_t> session_chunk;
    bool session_fin = false;
    const TransportStatus session_status =
        transport.read_stream(0, session_chunk, session_fin, std::chrono::milliseconds(0));
    if (!session_status.ok) {
        return session_status;
    }
    saw_bytes = !session_chunk.empty();
    if (trace_enabled()) {
        std::cerr << "[moqt-session] setup fallback read stream=0 bytes=" << session_chunk.size()
                  << " fin=" << (session_fin ? 1 : 0)
                  << " bytes=[" << hex_dump(session_chunk) << "]" << std::endl;
    }
    fin = session_fin;
    return TransportStatus::success();
}

const char* control_message_type_name(std::uint64_t message_type,
                                      openmoq::publisher::DraftVersion draft) {
    switch (message_type) {
        case 0x02:
            return "SUBSCRIBE_UPDATE";
        case 0x03:
            return "SUBSCRIBE";
        case 0x04:
            return "SUBSCRIBE_OK";
        case 0x05:
            return draft == openmoq::publisher::DraftVersion::kDraft16 ? "REQUEST_ERROR" : "SUBSCRIBE_ERROR";
        case 0x06:
            return "PUBLISH_NAMESPACE";
        case 0x07:
            return "PUBLISH_NAMESPACE_OK";
        case 0x08:
            return "PUBLISH_NAMESPACE_ERROR";
        case 0x09:
            return "PUBLISH_NAMESPACE_DONE";
        case 0x0b:
            return "PUBLISH_DONE";
        case 0x11:
            return uses_request_streams(draft) ? "UNKNOWN" : "SUBSCRIBE_NAMESPACE";
        case 0x12:
            return "SUBSCRIBE_NAMESPACE_OK";
        case 0x15:
            return "MAX_REQUEST_ID";
        case 0x1d:
            return "PUBLISH";
        case 0x1e:
            return "PUBLISH_OK";
        case 0x1f:
            return "PUBLISH_ERROR";
        case 0x51:
            return is_draft18_or_later(draft) ? "SUBSCRIBE_TRACKS"
                                                                       : "STREAM_HEADER_GROUP";
        case 0x20:
            return "CLIENT_SETUP";
        case 0x21:
            return "SERVER_SETUP";
        case 0x0a:
            return "UNSUBSCRIBE";
        case 0x10:
            return "GOAWAY";
        case 0x13:
            return "SUBSCRIBE_NAMESPACE_ERROR";
        case 0x14:
            return "SUBSCRIBE_DONE";
        case 0x16:
            return "FETCH";
        case 0x17:
            return "FETCH_CANCEL";
        case 0x18:
            return "FETCH_OK";  // reserved in draft 23
        case 0x1a:
            return "REQUESTS_BLOCKED";
        case 0x1b:
            return "UNSUBSCRIBE_NAMESPACE";
        case 0x2f00:
            return "SETUP";
        case 0x50:
            return is_draft18_or_later(draft) ? "SUBSCRIBE_NAMESPACE" : "UNKNOWN";
        default:
            return "UNKNOWN";
    }
}

std::string hex_dump(std::span<const std::uint8_t> bytes) {
    // Control frames can carry bearer credentials, including peer echoes.
    return "redacted " + std::to_string(bytes.size()) + " bytes";
}

template <typename MapLike>
std::string format_request_id_keys(const MapLike& values) {
    std::ostringstream out;
    out << '[';
    bool first = true;
    for (const auto& [request_id, ignored] : values) {
        static_cast<void>(ignored);
        if (!first) {
            out << ',';
        }
        out << request_id;
        first = false;
    }
    out << ']';
    return out.str();
}

std::string format_request_id_keys(const std::set<std::uint64_t>& values) {
    std::ostringstream out;
    out << '[';
    bool first = true;
    for (const auto request_id : values) {
        if (!first) {
            out << ',';
        }
        out << request_id;
        first = false;
    }
    out << ']';
    return out.str();
}

void trace_control_message(std::span<const std::uint8_t> message_bytes, openmoq::publisher::DraftVersion draft) {
    if (!trace_enabled()) {
        return;
    }

    std::size_t offset = 0;
    std::uint64_t message_type = 0;
    if (!decode_moqint(message_bytes, offset, draft, message_type)) {
        std::cerr << "[moqt-session] control message parse error now_ms="
                  << trace_elapsed_ms(std::chrono::steady_clock::now())
                  << " bytes=[" << hex_dump(message_bytes) << "]" << std::endl;
        return;
    }

    std::cerr << "[moqt-session] control message now_ms="
              << trace_elapsed_ms(std::chrono::steady_clock::now())
              << " type=0x" << std::hex << message_type << std::dec << " "
              << control_message_type_name(message_type, draft);

    if (message_type == 0x07) {
        PublishNamespaceOk message;
        if (decode_request_ok(message_bytes, draft, message)) {
            std::cerr << " request_id=" << message.request_id;
        }
    } else if (message_type == 0x08) {
        PublishNamespaceError message;
        if (decode_publish_namespace_error(message_bytes, message)) {
            std::cerr << " request_id=" << message.request_id << " error_code=" << message.error_code
                      << " reason=" << message.reason;
        }
    } else if (message_type == 0x05 && draft == openmoq::publisher::DraftVersion::kDraft16) {
        RequestError message;
        if (decode_request_error(message_bytes, draft, message)) {
            std::cerr << " request_id=" << message.request_id << " error_code=" << message.error_code
                      << " reason=" << message.reason;
        }
    } else if (message_type == 0x02) {
        RequestUpdateMessage message;
        if (decode_request_update_message(message_bytes, draft, message)) {
            std::cerr << " request_id=" << message.request_id
                      << " existing_request_id=";
            if (message.existing_request_id.has_value()) {
                std::cerr << *message.existing_request_id;
            } else {
                std::cerr << "stream";
            }
            if (message.forward.has_value()) {
                std::cerr << " forward=" << static_cast<unsigned int>(*message.forward);
            }
        }
    } else if ((is_draft18_or_later(draft) && message_type == 0x50) ||
               (!is_draft18_or_later(draft) && message_type == 0x11)) {
        SubscribeNamespaceMessage message;
        if (decode_subscribe_namespace_message(message_bytes, draft, message)) {
            std::cerr << " request_id=" << message.request_id;
            if (!message.track_namespace_prefix.empty()) {
                std::cerr << " prefix=" << message.track_namespace_prefix.front();
            } else {
                std::cerr << " prefix=<empty>";
            }
        }
    } else if (message_type == 0x03) {
        SubscribeMessage message;
        if (decode_subscribe_message(message_bytes, draft, message)) {
            std::cerr << " request_id=" << message.request_id << " track=" << message.track_name
                      << " forward=" << static_cast<unsigned int>(message.forward)
                      << " filter_type=" << message.filter_type;
        }
    } else if (message_type == 0x51 && is_draft18_or_later(draft)) {
        SubscribeTracksMessage message;
        if (decode_subscribe_tracks_message(message_bytes, draft, message)) {
            std::cerr << " request_id=" << message.request_id
                      << " forward=" << static_cast<unsigned int>(message.forward);
            if (!message.track_namespace_prefix.empty()) {
                std::cerr << " prefix=" << message.track_namespace_prefix.front();
            } else {
                std::cerr << " prefix=<empty>";
            }
        }
    } else if (message_type == 0x1e) {
        PublishOk message;
        if (decode_publish_ok(message_bytes, draft, message)) {
            std::cerr << " request_id=" << message.request_id
                      << " forward=" << static_cast<unsigned int>(message.forward)
                      << " subscriber_priority=" << static_cast<unsigned int>(message.subscriber_priority)
                      << " group_order=" << static_cast<unsigned int>(message.group_order)
                      << " filter_type=" << message.filter_type;
        }
    } else if (message_type == 0x1f) {
        PublishError message;
        if (decode_publish_error(message_bytes, draft, message)) {
            std::cerr << " request_id=" << message.request_id << " error_code=" << message.error_code
                      << " reason=" << message.reason;
        }
    }

    std::cerr << " bytes=[" << hex_dump(message_bytes) << "]" << std::endl;
}

std::span<const std::uint8_t> object_payload(const openmoq::publisher::CmsfObject& object) {
    if (!object.owned_payload.empty()) {
        return object.owned_payload;
    }
    return {};
}

std::size_t object_payload_size(const openmoq::publisher::CmsfObject& object) {
    if (!object.owned_payload.empty()) {
        return object.owned_payload.size();
    }
    return object.payload.size;
}

void trace_csv_write_media_timing(std::string_view event,
                                  std::uint64_t send_seq,
                                  long long now_ms,
                                  long long target_ms,
                                  long long delta_ms,
                                  const openmoq::publisher::CmsfObject& object) {
    if (!trace_csv_enabled() || object.kind != openmoq::publisher::CmsfObjectKind::kMedia) {
        return;
    }

    trace_csv_write_row({
        std::string(event),
        std::to_string(send_seq),
        std::to_string(now_ms),
        std::to_string(target_ms),
        std::to_string(delta_ms),
        object.track_name,
        std::to_string(object.group_id),
        std::to_string(object.subgroup_id),
        std::to_string(object.object_id),
        std::to_string(object.media_time_us),
        "",
        "",
        std::to_string(object_payload_size(object)),
        "",
        "",
    });
}

void trace_csv_write_enqueue(std::uint64_t send_seq,
                             long long now_ms,
                             const openmoq::publisher::CmsfObject& object,
                             std::uint64_t stream_id,
                             bool opened_stream,
                             std::size_t payload_bytes,
                             std::size_t wire_bytes,
                             bool fin) {
    if (!trace_csv_enabled() || object.kind != openmoq::publisher::CmsfObjectKind::kMedia) {
        return;
    }

    trace_csv_write_row({
        "enqueue",
        std::to_string(send_seq),
        std::to_string(now_ms),
        "",
        "",
        object.track_name,
        std::to_string(object.group_id),
        std::to_string(object.subgroup_id),
        std::to_string(object.object_id),
        std::to_string(object.media_time_us),
        std::to_string(stream_id),
        opened_stream ? "1" : "0",
        std::to_string(payload_bytes),
        std::to_string(wire_bytes),
        fin ? "1" : "0",
    });
}

void trace_csv_write_served(std::string_view event,
                            std::uint64_t send_seq,
                            long long now_ms,
                            const openmoq::publisher::CmsfObject& object) {
    if (!trace_csv_enabled() || object.kind != openmoq::publisher::CmsfObjectKind::kMedia) {
        return;
    }

    trace_csv_write_row({
        std::string(event),
        std::to_string(send_seq),
        std::to_string(now_ms),
        "",
        "",
        object.track_name,
        std::to_string(object.group_id),
        std::to_string(object.subgroup_id),
        std::to_string(object.object_id),
        std::to_string(object.media_time_us),
        "",
        "",
        std::to_string(object_payload_size(object)),
        "",
        "",
    });
}

// Media objects and growing-timeline metadata objects are paced by media time.
bool is_paced_object(const openmoq::publisher::CmsfObject& object) {
    return object.kind == openmoq::publisher::CmsfObjectKind::kMedia || object.pace_with_media;
}

void pace_until(std::chrono::steady_clock::time_point start_time,
                std::uint64_t first_media_time_us,
                const openmoq::publisher::CmsfObject& object,
                bool paced) {
    if (!paced || !is_paced_object(object)) {
        return;
    }
    if (object.media_time_us < first_media_time_us) {
        return;
    }
    std::this_thread::sleep_until(start_time + std::chrono::microseconds(object.media_time_us - first_media_time_us));
}

void trace_pacing_decision(std::string_view phase,
                           std::uint64_t send_seq,
                           std::chrono::steady_clock::time_point pacing_start,
                           std::uint64_t first_media_time_us,
                           const openmoq::publisher::CmsfObject& object,
                           bool paced) {
    if (!trace_enabled() || object.kind != openmoq::publisher::CmsfObjectKind::kMedia) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    const std::uint64_t target_offset_us =
        object.media_time_us < first_media_time_us ? 0 : (object.media_time_us - first_media_time_us);
    const auto target_time = pacing_start + std::chrono::microseconds(target_offset_us);
    const auto now_ms = trace_elapsed_ms(now);
    const auto target_ms = trace_elapsed_ms(target_time);
    const auto delta_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - target_time).count();

    std::cerr << "[moqt-session] pacing " << phase
              << " send_seq=" << send_seq
              << " now_ms=" << now_ms
              << " target_ms=" << target_ms
              << " delta_ms=" << delta_ms
              << " paced=" << (paced ? 1 : 0)
              << " track=" << object.track_name
              << " group=" << object.group_id
              << " object=" << object.object_id
              << " media_time_us=" << object.media_time_us
              << std::endl;
    trace_csv_write_media_timing(phase == "before" ? "pacing_before" : "pacing_after",
                                 send_seq,
                                 now_ms,
                                 target_ms,
                                 delta_ms,
                                 object);
}

struct TrackLoopInfo {
    std::size_t group_span = 0;
    std::size_t first_loop_object_index = 0;
    bool has_loopable_objects = false;
    // Media timestamps in looped objects are rebased in this timescale,
    // according to the track's packaging. Zero for tracks without media.
    std::uint32_t timescale = 0;
    std::string packaging;
    // Set once a looped object of this track could not be rebased, so the
    // warning is logged once per track. Mutable because LoopState is passed
    // as const; this is safe only because a publish sends from one thread.
    mutable bool rebase_failed = false;
};

struct LoopState {
    bool enabled = false;
    std::uint64_t cycle_duration_us = 0;
    std::map<std::string, TrackLoopInfo> tracks;
};

struct PublishedTrack {
    std::string name;
    std::uint64_t alias = 0;
    std::size_t largest_group_id = 0;
    std::size_t largest_object_id = 0;
    bool content_exists = false;
};

class SubgroupSenderState;

struct SubgroupFrontier {
    std::vector<std::size_t> object_indices;
    std::size_t next = 0;
};

struct ActiveSubscription {
    SubscribeMessage subscribe;
    PublishedTrack track;
    std::shared_ptr<SubgroupSenderState> sender;
    std::uint64_t request_stream_id = 0;
    std::size_t loop_cycle = 0;
    std::size_t next_object_index = 0;
    std::set<std::size_t> admitted_object_indices;
    std::map<std::size_t, std::uint64_t> send_sequence_by_object_index;
    std::map<std::pair<std::uint64_t, std::uint64_t>, SubgroupFrontier>
        subgroup_frontiers;
    std::set<priority_scheduler_internal::CandidatePriority,
             priority_scheduler_internal::CandidatePriorityLess>
        scheduler_frontiers;
    std::map<std::size_t, ObjectWriteOptions> availability_by_object_index;
    std::vector<std::uint8_t> pending_request_bytes;
    std::uint8_t publisher_priority = 128;
    std::uint64_t scheduling_round = 0;
    std::uint64_t scheduler_generation = 0;
    bool forward_paused_by_update = false;
    bool generation_lead_parked = false;
    bool completed = false;
};

// True while an active subscription still has the plan object at `index` queued
// to send. A growing-timeline object waits for this to clear so it never goes out
// before the media it lists, even when priority would pick it first. With no
// subscription holding the object, nothing waits (the object is not being sent).
bool object_still_pending_in_subscriptions(const openmoq::publisher::PublishPlan& plan,
                                           const std::map<std::uint64_t, ActiveSubscription>& subscriptions,
                                           std::size_t index) {
    if (index >= plan.objects.size()) {
        return false;
    }
    const auto& object = plan.objects[index];
    for (const auto& [request_id, active] : subscriptions) {
        static_cast<void>(request_id);
        // A subscription that is not forwarding never sends its objects, so waiting
        // on it would hold the timeline back for good.
        if (active.completed || active.subscribe.forward == 0 || active.forward_paused_by_update ||
            active.subscribe.track_name != object.track_name || active.admitted_object_indices.contains(index)) {
            continue;
        }
        const auto frontier_it = active.subgroup_frontiers.find(
            {static_cast<std::uint64_t>(object.group_id), object.subgroup_id});
        if (frontier_it == active.subgroup_frontiers.end()) {
            continue;
        }
        const auto& indices = frontier_it->second.object_indices;
        if (frontier_it->second.next < indices.size() &&
            std::find(indices.begin() + static_cast<std::ptrdiff_t>(frontier_it->second.next), indices.end(), index) !=
                indices.end()) {
            return true;
        }
    }
    return false;
}

struct DormantPublishedTrack {
    SubscribeMessage subscribe;
    PublishedTrack track;
};

// Tracks sent with a paused PUBLISH (--preannounce-tracks without forwarding),
// for drafts 18 and later, where the relay resumes each with REQUEST_UPDATE on
// its PUBLISH stream.
struct PausedPublications {
    std::map<std::string, std::uint64_t> request_id_by_track;
    std::map<std::uint64_t, std::uint64_t> stream_by_request_id;
    // Bytes read from a PUBLISH stream and not yet handled.
    std::map<std::uint64_t, std::vector<std::uint8_t>> pending_bytes;
    std::set<std::uint64_t> terminated_request_ids;
    // Accepted by a PUBLISH_OK that asks for forwarding (drafts 18 to 20).
    std::set<std::uint64_t> forwarding_at_accept;
    std::set<std::uint64_t> request_goaways;
};

std::string format_alias_mapping(const std::map<std::uint64_t, std::uint64_t>* request_id_by_track_alias) {
    if (request_id_by_track_alias == nullptr || request_id_by_track_alias->empty()) {
        return "[]";
    }

    std::ostringstream out;
    out << '[';
    bool first = true;
    for (const auto& [alias, request_id] : *request_id_by_track_alias) {
        if (!first) {
            out << ',';
        }
        out << alias << "->" << request_id;
        first = false;
    }
    out << ']';
    return out.str();
}

void trace_subscribe_update_state(std::string_view reason,
                                  const SubscribeUpdateMessage& subscribe_update,
                                  std::uint64_t original_request_id,
                                  std::uint64_t remapped_request_id,
                                  const std::map<std::uint64_t, SubscribeMessage>& pending_subscriptions,
                                  const std::map<std::uint64_t, ActiveSubscription>& active_subscriptions,
                                  const std::map<std::uint64_t, DormantPublishedTrack>* dormant_published_tracks,
                                  const std::set<std::uint64_t>& completed_request_ids,
                                  const std::map<std::uint64_t, std::uint64_t>* request_id_by_track_alias) {
    if (!trace_enabled()) {
        return;
    }

    std::cerr << "[moqt-session] SUBSCRIBE_UPDATE reject reason=" << reason
              << " request_id=" << subscribe_update.request_id
              << " subscription_request_id=" << original_request_id
              << " remapped_request_id=" << remapped_request_id
              << " start_group=" << subscribe_update.start_group_id
              << " start_object=" << subscribe_update.start_object_id
              << " end_group_plus_one=" << subscribe_update.end_group_plus_one
              << " forward=" << static_cast<unsigned int>(subscribe_update.forward)
              << " subscriber_priority=" << static_cast<unsigned int>(subscribe_update.subscriber_priority)
              << " pending=" << format_request_id_keys(pending_subscriptions)
              << " active=" << format_request_id_keys(active_subscriptions)
              << " dormant="
              << (dormant_published_tracks != nullptr ? format_request_id_keys(*dormant_published_tracks) : "[]")
              << " completed=" << format_request_id_keys(completed_request_ids)
              << " alias_map=" << format_alias_mapping(request_id_by_track_alias)
              << std::endl;
}

LoopState build_loop_state(const openmoq::publisher::PublishPlan& plan, bool loop_enabled) {
    LoopState state;
    state.enabled = loop_enabled;
    if (!loop_enabled) {
        return state;
    }

    for (std::size_t index = 0; index < plan.objects.size(); ++index) {
        const auto& object = plan.objects[index];
        auto& track = state.tracks[object.track_name];
        track.group_span = std::max(track.group_span, object.group_id + 1);
        if (object.kind == openmoq::publisher::CmsfObjectKind::kInitialization) {
            continue;
        }
        if (!track.has_loopable_objects) {
            track.first_loop_object_index = index;
            track.has_loopable_objects = true;
        }
    }
    // The loop period follows the video media (see loop_cycle_duration_us), not the longest track.
    state.cycle_duration_us = openmoq::publisher::loop_cycle_duration_us(plan);
    for (const auto& description : plan.tracks) {
        const auto it = state.tracks.find(description.track_name);
        if (it != state.tracks.end()) {
            it->second.timescale = description.timescale;
            it->second.packaging = description.packaging;
        }
        // A timeline track's single object describes one pass of the input
        // and is resent unchanged, so seeking by it lands on first-pass groups.
        if ((description.packaging == "mediatimeline" || description.packaging == "eventtimeline") &&
            it != state.tracks.end() && it->second.has_loopable_objects) {
            std::cerr << "[moqt-session] warning: timeline track " << description.track_name
                      << " is not rebased across loop cycles; it repeats the first pass, so seeking by it "
                         "may request groups from that pass"
                      << std::endl;
        }
    }

    return state;
}

const TrackLoopInfo* find_track_loop_info(const LoopState& loop_state, std::string_view track_name) {
    const auto it = loop_state.tracks.find(std::string(track_name));
    return it == loop_state.tracks.end() ? nullptr : &it->second;
}

bool track_can_loop(const LoopState& loop_state, std::string_view track_name) {
    const TrackLoopInfo* info = find_track_loop_info(loop_state, track_name);
    return info != nullptr && info->has_loopable_objects;
}

openmoq::publisher::CmsfObject make_looped_object(const openmoq::publisher::CmsfObject& object,
                                                  const LoopState& loop_state,
                                                  std::size_t loop_cycle) {
    if (!loop_state.enabled || loop_cycle == 0) {
        return object;
    }

    const TrackLoopInfo* info = find_track_loop_info(loop_state, object.track_name);
    if (info == nullptr || !info->has_loopable_objects || object.kind == openmoq::publisher::CmsfObjectKind::kInitialization) {
        return object;
    }

    openmoq::publisher::CmsfObject adjusted = object;
    adjusted.group_id += info->group_span * loop_cycle;
    adjusted.media_time_us += loop_state.cycle_duration_us * loop_cycle;
    return adjusted;
}

// make_looped_object for an object about to be sent: also advances the media
// timestamps carried in the payload or properties by the elapsed loop cycles,
// so a subscriber's media timeline keeps increasing across loops. All tracks
// advance by the same cycle duration, which keeps them aligned.
openmoq::publisher::CmsfObject make_looped_send_object(const openmoq::publisher::CmsfObject& object,
                                                       const LoopState& loop_state,
                                                       std::size_t loop_cycle) {
    openmoq::publisher::CmsfObject adjusted = make_looped_object(object, loop_state, loop_cycle);
    if (!loop_state.enabled || loop_cycle == 0 || object.kind != openmoq::publisher::CmsfObjectKind::kMedia) {
        return adjusted;
    }
    const TrackLoopInfo* info = find_track_loop_info(loop_state, object.track_name);
    if (info == nullptr || info->timescale == 0) {
        return adjusted;
    }
    const std::uint64_t delta =
        openmoq::publisher::loop_offset_ticks(loop_state.cycle_duration_us, loop_cycle, info->timescale);
    bool rebased = true;
    if (info->packaging == "loc") {
        openmoq::publisher::rebase_loc_timestamps(adjusted.properties, delta);
    } else if (info->packaging == "locmaf") {
        rebased = openmoq::publisher::rebase_locmaf_timestamps(adjusted.owned_payload, delta);
    } else if (info->packaging == "cmaf") {
        rebased = openmoq::publisher::rebase_cmaf_timestamps(adjusted.owned_payload, delta);
    }
    if (!rebased && !info->rebase_failed) {
        info->rebase_failed = true;
        std::cerr << "[moqt-session] warning: could not rebase looped media timestamps for track "
                  << object.track_name << "; sending them unchanged" << std::endl;
    }
    return adjusted;
}

std::vector<PublishedTrack> build_published_tracks(const openmoq::publisher::PublishPlan& plan) {
    std::map<std::string, PublishedTrack> tracks;
    std::uint64_t next_alias = 0;
    for (const auto& object : plan.objects) {
        auto [it, inserted] = tracks.emplace(object.track_name,
                                             PublishedTrack{
                                                 .name = object.track_name,
                                                 .alias = next_alias,
                                             });
        if (inserted) {
            ++next_alias;
        }
        it->second.content_exists = true;
        if (object.group_id > it->second.largest_group_id ||
            (object.group_id == it->second.largest_group_id && object.object_id > it->second.largest_object_id)) {
            it->second.largest_group_id = object.group_id;
            it->second.largest_object_id = object.object_id;
        }
    }

    std::vector<PublishedTrack> ordered_tracks;
    ordered_tracks.reserve(tracks.size());
    for (auto& [name, track] : tracks) {
        static_cast<void>(name);
        ordered_tracks.push_back(track);
    }
    return ordered_tracks;
}

TransportStatus collect_control_acknowledgements(PublisherTransport& transport,
                                                 std::uint64_t control_stream_id,
                                                 openmoq::publisher::DraftVersion draft,
                                                 std::size_t expected_namespace_responses,
                                                 std::size_t expected_publish_responses,
                                                 std::vector<std::uint8_t>& pending_control_bytes,
                                                 std::map<std::uint64_t, PublishOk>* publish_ok_by_request_id = nullptr) {
    std::vector<std::uint8_t> buffer = std::move(pending_control_bytes);
    std::vector<std::uint8_t> deferred_messages;
    pending_control_bytes.clear();
    std::size_t namespace_responses = 0;
    std::size_t publish_responses = 0;
    std::set<std::uint64_t> seen_publish_response_ids;
    bool fin = false;

    while (namespace_responses < expected_namespace_responses || publish_responses < expected_publish_responses) {
        std::size_t consumed = 0;
        std::size_t message_size = 0;
        if (const auto length_status = check_control_message_length(transport, draft, buffer); !length_status.ok) {
            return length_status;
        }
        while (next_control_message(std::span<const std::uint8_t>(buffer).subspan(consumed), draft, message_size)) {
            const std::vector<std::uint8_t> message_bytes(buffer.begin() + static_cast<std::ptrdiff_t>(consumed),
                                                          buffer.begin() + static_cast<std::ptrdiff_t>(consumed + message_size));
            std::size_t offset = 0;
            std::uint64_t message_type = 0;
            if (!decode_moqint(message_bytes, offset, draft, message_type)) {
                return protocol_violation(transport, "failed to parse control response type");
            }
            trace_control_message(message_bytes, draft);

            bool handled = false;
            if (message_type == 0x07 && namespace_responses < expected_namespace_responses) {
                PublishNamespaceOk message;
                if (!decode_request_ok(message_bytes, draft, message)) {
                    return protocol_violation(transport,
                                              draft == openmoq::publisher::DraftVersion::kDraft16
                                                  ? "received invalid REQUEST_OK"
                                                  : "received invalid PUBLISH_NAMESPACE_OK");
                }
                ++namespace_responses;
                handled = true;
            } else if (namespace_responses < expected_namespace_responses &&
                       draft == openmoq::publisher::DraftVersion::kDraft14 &&
                       message_type == 0x08) {
                RequestError message;
                if (!decode_request_error(message_bytes, draft, message)) {
                    return protocol_violation(transport, "received invalid PUBLISH_NAMESPACE_ERROR");
                }
                note_relay_rejection("publish_namespace", message.error_code);
                return TransportStatus::failure(
                    "peer rejected namespace publish: " + message.reason,
                    FailureKind::kEndpointPermanent);
            } else if (draft == openmoq::publisher::DraftVersion::kDraft16 &&
                       message_type == 0x05) {
                RequestError message;
                if (!decode_request_error(message_bytes, draft, message)) {
                    return protocol_violation(transport, "received invalid REQUEST_ERROR");
                }
                note_relay_rejection(message.request_id == 0 ? "publish_namespace" : "publish", message.error_code);
                if (message.request_id == 0 && namespace_responses < expected_namespace_responses) {
                    return TransportStatus::failure(
                        "peer rejected namespace publish: " + message.reason,
                        FailureKind::kEndpointPermanent);
                }
                if (message.request_id != 0 && publish_responses < expected_publish_responses) {
                    if (message.request_id % 2 != 0) {
                        return protocol_violation(transport, "received invalid publish request_id in REQUEST_ERROR");
                    }
                    if (seen_publish_response_ids.contains(message.request_id)) {
                        return TransportStatus::failure("received duplicate publish response request_id");
                    }
                    seen_publish_response_ids.insert(message.request_id);
                    return TransportStatus::failure(
                        "peer rejected track publish: " + message.reason,
                        FailureKind::kEndpointPermanent);
                }
            } else if (message_type == 0x1e && publish_responses < expected_publish_responses) {
                PublishOk message;
                if (!decode_publish_ok(message_bytes, draft, message)) {
                    return protocol_violation(transport, "received invalid PUBLISH_OK");
                }
                note_delivery_timeouts(transport, message.delivery_timeouts);
                if (message.request_id == 0 ||
                    (draft != openmoq::publisher::DraftVersion::kDraft14 && message.request_id % 2 != 0)) {
                    return protocol_violation(transport, "received invalid request_id in PUBLISH_OK");
                }
                if (seen_publish_response_ids.contains(message.request_id)) {
                    return TransportStatus::failure("received duplicate publish response request_id");
                }
                seen_publish_response_ids.insert(message.request_id);
                if (publish_ok_by_request_id != nullptr) {
                    publish_ok_by_request_id->insert_or_assign(message.request_id, message);
                }
                ++publish_responses;
                handled = true;
            } else if (message_type == 0x1f && publish_responses < expected_publish_responses) {
                PublishError message;
                if (!decode_publish_error(message_bytes, draft, message)) {
                    return protocol_violation(transport, "received invalid PUBLISH_ERROR");
                }
                if (message.request_id == 0 ||
                    (draft != openmoq::publisher::DraftVersion::kDraft14 && message.request_id % 2 != 0)) {
                    return protocol_violation(transport, "received invalid request_id in PUBLISH_ERROR");
                }
                if (seen_publish_response_ids.contains(message.request_id)) {
                    return TransportStatus::failure("received duplicate publish response request_id");
                }
                seen_publish_response_ids.insert(message.request_id);
                note_relay_rejection("publish", message.error_code);
                return TransportStatus::failure(
                    "peer rejected track publish: " + message.reason,
                    FailureKind::kEndpointPermanent);
            }
            if (!handled) {
                deferred_messages.insert(deferred_messages.end(), message_bytes.begin(), message_bytes.end());
            }
            consumed += message_size;
        }

        buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(consumed));

        if (namespace_responses >= expected_namespace_responses && publish_responses >= expected_publish_responses) {
            break;
        }
        if (fin) {
            break;
        }

        std::vector<std::uint8_t> chunk;
        const TransportStatus status = transport.read_stream(control_stream_id, chunk, fin, std::chrono::seconds(2));
        if (!status.ok) {
            // Preserve whatever bytes we already parsed-but-deferred (or received
            // but hadn't parsed yet) before bailing out. A caller that treats this
            // failure as non-fatal -- e.g. publish_live() tolerating a missing
            // namespace acknowledgement -- still needs those bytes available to
            // its own control-message loop, so a late-arriving ack is not
            // silently dropped here.
            deferred_messages.insert(deferred_messages.end(), buffer.begin(), buffer.end());
            pending_control_bytes = std::move(deferred_messages);
            return status;
        }
        if (trace_enabled()) {
            std::cerr << "[moqt-session] control chunk fin=" << (fin ? 1 : 0) << " bytes=[" << hex_dump(chunk)
                      << "]" << std::endl;
        }
        buffer.insert(buffer.end(), chunk.begin(), chunk.end());
    }

    if (namespace_responses < expected_namespace_responses || publish_responses < expected_publish_responses) {
        if (trace_enabled() && (!buffer.empty() || !deferred_messages.empty())) {
            if (!deferred_messages.empty()) {
                std::cerr << "[moqt-session] deferred control bytes=[" << hex_dump(deferred_messages) << "]" << std::endl;
            }
            if (!buffer.empty()) {
                std::cerr << "[moqt-session] unparsed control bytes=[" << hex_dump(buffer) << "]" << std::endl;
            }
        }
        return TransportStatus::failure("timed out waiting for publish acknowledgements");
    }

    deferred_messages.insert(deferred_messages.end(), buffer.begin(), buffer.end());
    pending_control_bytes = std::move(deferred_messages);
    return TransportStatus::success();
}

TransportStatus send_request_stream_and_wait(PublisherTransport& transport,
                                             openmoq::publisher::DraftVersion draft,
                                             std::span<const std::uint8_t> request_bytes,
                                             bool expect_publish_ack,
                                             PublishOk* publish_ok = nullptr,
                                             std::uint64_t* out_stream_id = nullptr,
                                             std::vector<std::uint8_t>* trailing_bytes = nullptr) {
    std::size_t request_offset = 0;
    std::uint64_t request_type = 0;
    if (!decode_moqint(request_bytes, request_offset, draft, request_type)) {
        return protocol_violation(transport, "failed to parse request type for request stream");
    }
    std::uint64_t request_stream_id = 0;
    TransportStatus status = transport.open_stream(StreamDirection::kBidirectional, request_stream_id);
    if (!status.ok) {
        return status;
    }
    status = assign_request_stream_priority(transport, draft, request_stream_id);
    if (!status.ok) {
        return status;
    }
    status = transport.write_stream(request_stream_id, request_bytes, false);
    if (!status.ok) {
        return status;
    }

    auto set_out_stream = [&]() {
        if (out_stream_id != nullptr) {
            *out_stream_id = request_stream_id;
        }
    };

    std::vector<std::uint8_t> buffered;
    bool fin = false;
    while (true) {
        std::vector<std::uint8_t> chunk;
        status = transport.read_stream(request_stream_id, chunk, fin, std::chrono::seconds(2));
        if (!status.ok) {
            return status;
        }
        buffered.insert(buffered.end(), chunk.begin(), chunk.end());

        std::size_t consumed = 0;
        while (consumed < buffered.size()) {
            std::size_t message_size = 0;
            if (const auto length_status = check_control_message_length(
                    transport, draft, std::span<const std::uint8_t>(buffered).subspan(consumed));
                !length_status.ok) return length_status;
            if (!next_control_message(std::span<const std::uint8_t>(buffered).subspan(consumed), draft, message_size)) {
                break;
            }
            const std::vector<std::uint8_t> message_bytes(
                buffered.begin() + static_cast<std::ptrdiff_t>(consumed),
                buffered.begin() + static_cast<std::ptrdiff_t>(consumed + message_size));
            consumed += message_size;

            std::size_t response_offset = 0;
            std::uint64_t response_type = 0;
            if (!decode_moqint(message_bytes, response_offset, draft, response_type)) {
                return protocol_violation(transport, "failed to parse response type on request stream");
            }

            const bool is_request_error = response_type == 0x05;
            const bool is_request_ok = response_type == 0x07;
            const bool is_publish_ok = response_type == 0x1e;
            const bool is_goaway = response_type == 0x10;

            if (is_goaway) {
                if (!is_draft18_or_later(draft)) {
                    return protocol_violation(transport, "request stream received GOAWAY");
                }
                GoawayMessage goaway;
                if (is_draft22_or_later(draft) && !decode_goaway_message(message_bytes, draft, goaway)) {
                    return protocol_violation(transport, "invalid request GOAWAY");
                }
                note_relay_goaway();
                const TransportStatus reset_status = transport.reset_stream(request_stream_id, 0x0);
                if (!reset_status.ok) {
                    return reset_status;
                }
                return TransportStatus::failure(
                    "request stream received GOAWAY migration",
                    FailureKind::kRetryable);
            }

            bool response_type_allowed = false;
            if (request_type == 0x06) {  // PUBLISH_NAMESPACE
                response_type_allowed = is_request_error || is_request_ok;
            } else if (request_type == 0x1d) {  // PUBLISH
                response_type_allowed = is_request_error || is_request_ok || is_publish_ok;
            } else {
                response_type_allowed = is_request_error || is_request_ok;
            }
            if (!response_type_allowed) {
                return session_violation(transport, draft, kUnexpectedMessageErrorCode, "unexpected response type for request stream");
            }

            RequestError request_error;
            const bool request_error_decoded = decode_request_error(message_bytes, draft, request_error);
            // Read now: the decoders that run next for other response types clear it.
            const std::uint64_t request_error_fault = request_error_decoded ? 0 : take_decode_fault();
            if (request_error_decoded) {
                note_relay_rejection(relay_request_name(request_type), request_error.error_code);
                // Draft 23 section 9.4.2.1: a REDIRECT for a request about a namespace
                // (PUBLISH_NAMESPACE, SUBSCRIBE_NAMESPACE, SUBSCRIBE_TRACKS) has no Track Name.
                if (openmoq::publisher::is_draft23_or_later(draft) && request_error.redirect_has_track_name &&
                    (request_type == 0x06 || request_type == 0x50 || request_type == 0x51)) {
                    return close_session(transport, kInvalidFieldErrorCode,
                                         "REDIRECT names a track for a namespace-scoped request");
                }
                return TransportStatus::failure(
                    "request failed: " + request_error.reason,
                    FailureKind::kEndpointPermanent);
            }

            // Draft 23 section 3.1: a second answer to a PUBLISH, or a message only a
            // publisher sends, can already follow the answer in the same read.
            const auto check_trailing_messages = [&]() -> TransportStatus {
                for (std::size_t offset = consumed; offset < buffered.size();) {
                    const auto rest = std::span<const std::uint8_t>(buffered).subspan(offset);
                    std::size_t size = 0;
                    if (!next_control_message(rest, draft, size)) break;
                    std::size_t type_offset = 0;
                    std::uint64_t type = 0;
                    static_cast<void>(decode_moqint(rest.first(size), type_offset, draft, type));
                    if (const auto status = unexpected_requester_message(transport, draft, type); !status.ok) {
                        return status;
                    }
                    offset += size;
                }
                return TransportStatus::success();
            };

            if (expect_publish_ack) {
                PublishOk decoded_publish_ok;
                if (decode_publish_ok(message_bytes, draft, decoded_publish_ok)) {
                    if (const auto status = check_trailing_messages(); !status.ok) return status;
                    note_delivery_timeouts(transport, decoded_publish_ok.delivery_timeouts);
                    if (publish_ok != nullptr) {
                        *publish_ok = decoded_publish_ok;
                    }
                    if (trailing_bytes != nullptr) {
                        trailing_bytes->assign(
                            buffered.begin() + static_cast<std::ptrdiff_t>(consumed), buffered.end());
                    }
                    set_out_stream();
                    return TransportStatus::success();
                }
                if (is_draft18_or_later(draft)) {
                    return protocol_violation(transport, "invalid draft-18 PUBLISH_OK");
                }
            }

            PublishNamespaceOk request_ok;
            if (decode_request_ok(message_bytes, draft, request_ok)) {
                if (expect_publish_ack && publish_ok != nullptr) {
                    publish_ok->forward = 1;
                    publish_ok->subscriber_priority = 128;
                    publish_ok->group_order = 0;
                    publish_ok->filter_type = 0;
                }
                if (expect_publish_ack) {
                    if (const auto status = check_trailing_messages(); !status.ok) return status;
                    if (trailing_bytes != nullptr) {
                        trailing_bytes->assign(
                            buffered.begin() + static_cast<std::ptrdiff_t>(consumed), buffered.end());
                    }
                    set_out_stream();
                    return TransportStatus::success();
                }
                if (consumed > 0) {
                    buffered.erase(buffered.begin(), buffered.begin() + static_cast<std::ptrdiff_t>(consumed));
                    consumed = 0;
                }
                // Request streams are single request/single terminal response.
                // Reject additional response messages on the same stream. A second
                // answer can already be buffered behind the first when both arrive
                // in one read, so look at what is buffered before reading again.
                if (std::size_t leftover_size = 0; next_control_message(buffered, draft, leftover_size)) {
                    return session_violation(transport, draft, kUnexpectedMessageErrorCode, "multiple responses on request stream");
                }
                while (true) {
                    std::vector<std::uint8_t> extra_chunk;
                    bool extra_fin = false;
                    const TransportStatus extra_status = transport.read_stream(
                        request_stream_id, extra_chunk, extra_fin, std::chrono::milliseconds(0));
                    if (!extra_status.ok) {
                        if (extra_status.message == "timed out waiting for stream data" ||
                            extra_status.message == "no queued read for stream") {
                            set_out_stream();
                            return TransportStatus::success();
                        }
                        return extra_status;
                    }
                    buffered.insert(buffered.end(), extra_chunk.begin(), extra_chunk.end());
                    std::size_t extra_consumed = 0;
                    std::size_t extra_message_size = 0;
                    if (next_control_message(
                            std::span<const std::uint8_t>(buffered).subspan(extra_consumed), draft, extra_message_size)) {
                        return session_violation(transport, draft, kUnexpectedMessageErrorCode, "multiple responses on request stream");
                    }
                    if (extra_fin && !buffered.empty()) {
                        return session_violation(transport, draft, kMalformedMessageErrorCode, "trailing bytes after request response");
                    }
                    if (extra_fin) {
                        set_out_stream();
                        return TransportStatus::success();
                    }
                }
            }

            // A response of the right type that does not decode is malformed in the way
            // its decoder found (draft 23 section 12.2); that fault is read now, as the
            // decoder that ran last was for another response type.
            if (openmoq::publisher::is_draft23_or_later(draft) && (is_request_error || is_request_ok)) {
                const std::uint64_t fault = is_request_error ? request_error_fault : take_decode_fault();
                if (fault != 0) return close_session(transport, fault, "invalid response on request stream");
            }
            // Draft-18 request streams are strictly request/response. Any
            // non-response control message on the same request stream is a
            // protocol mismatch for the current request.
            return session_violation(transport, draft, kUnexpectedMessageErrorCode,
                                     "unexpected response message on request stream");
        }

        if (consumed > 0) {
            buffered.erase(buffered.begin(), buffered.begin() + static_cast<std::ptrdiff_t>(consumed));
        }

        if (fin) {
            return TransportStatus::failure("request stream closed before acknowledgement");
        }
    }
}

bool namespace_matches(std::span<const std::string> track_namespace, std::string_view expected) {
    std::size_t component_count = 0;
    std::size_t start = 0;
    for (; start <= expected.size(); ++component_count) {
        const std::size_t slash = expected.find('/', start);
        const std::size_t end = slash == std::string_view::npos ? expected.size() : slash;
        if (component_count >= track_namespace.size() || track_namespace[component_count] != expected.substr(start, end - start)) {
            return false;
        }
        if (slash == std::string_view::npos) {
            return component_count + 1 == track_namespace.size();
        }
        start = slash + 1;
    }
    return false;
}

bool namespace_prefix_matches(std::span<const std::string> prefix, std::string_view expected,
                              bool exact = false) {
    std::size_t start = 0;
    for (const auto& component : prefix) {
        if (start > expected.size()) return false;
        const auto slash = expected.find('/', start);
        const auto end = slash == std::string_view::npos ? expected.size() : slash;
        if (component != expected.substr(start, end - start)) return false;
        start = end + 1;
    }
    return !exact || prefix.empty() || start > expected.size();
}

bool namespace_prefixes_overlap(std::span<const std::string> first,
                                std::span<const std::string> second) {
    const std::size_t common_length = (std::min)(first.size(), second.size());
    return std::equal(first.begin(), first.begin() + static_cast<std::ptrdiff_t>(common_length),
                      second.begin());
}

bool is_known_peer_unidirectional_stream_type(std::uint64_t type,
                                              openmoq::publisher::DraftVersion draft) {
    if (type == 0x05 || type == 0x2f00 || type == 0x132b3e28) return true;
    if (!is_draft18_or_later(draft)) return false;
    // Draft 23 section 11.3.1: SUBGROUP_ID_MODE 0b11 (bits 1-2) is reserved, so such a
    // header is invalid rather than a subgroup stream.
    if (openmoq::publisher::is_draft23_or_later(draft) && (type & 0x06) == 0x06) return false;
    return type <= 0x7f && (type & 0x90) == 0x10;
}

std::vector<std::string> split_track_namespace_components(std::string_view ns) {
    std::vector<std::string> components;
    std::size_t start = 0;
    while (start <= ns.size()) {
        const std::size_t slash = ns.find('/', start);
        const std::size_t end = slash == std::string_view::npos ? ns.size() : slash;
        components.emplace_back(ns.substr(start, end - start));
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return components;
}
bool no_stream_data(const TransportStatus& status) {
    return status.message == "timed out waiting for stream data" ||
           status.message == "no queued read for stream";
}

class PeerUnidirectionalStreams {
public:
    TransportStatus poll(PublisherTransport& transport, DraftVersion draft) {
        if (!is_draft18_or_later(draft)) return TransportStatus::success();
        while (true) {
            std::uint64_t stream_id = 0;
            const auto status = transport.accept_stream(StreamDirection::kUnidirectional, stream_id,
                                                       std::chrono::milliseconds(0));
            if (!status.ok) {
                if (!no_stream_data(status)) return status;
                break;
            }
            streams_.try_emplace(stream_id);
        }
        for (auto it = streams_.begin(); it != streams_.end();) {
            bool finished = false;
            while (true) {
                std::vector<std::uint8_t> chunk;
                bool fin = false;
                const auto status = transport.read_stream(it->first, chunk, fin, std::chrono::milliseconds(0));
                if (!status.ok) {
                    if (!no_stream_data(status)) return status;
                    break;
                }
                auto& state = it->second;
                if (!state.type.has_value()) {
                    const auto count = (std::min)(chunk.size(), 9 - state.prefix.size());
                    state.prefix.insert(state.prefix.end(), chunk.begin(), chunk.begin() + count);
                    std::size_t offset = 0;
                    std::uint64_t type = 0;
                    if (decode_moqint(state.prefix, offset, draft, type)) {
                        if (!is_known_peer_unidirectional_stream_type(type, draft))
                            return session_violation(transport, draft, kInvalidStreamHeaderErrorCode,
                                                     "received unknown unidirectional stream type");
                        state.type = type;
                        state.prefix.clear();
                    } else if (fin) {
                        return session_violation(transport, draft, kInvalidStreamHeaderErrorCode,
                                                 "received truncated unidirectional stream type");
                    }
                }
                // Consume padding rather than leaving it in transport receive buffers.
                if (fin) { finished = true; break; }
                if (chunk.empty()) break;
            }
            if (finished) it = streams_.erase(it);
            else ++it;
        }
        return TransportStatus::success();
    }
private:
    struct State {
        std::vector<std::uint8_t> prefix;
        std::optional<std::uint64_t> type;
    };
    std::map<std::uint64_t, State> streams_;
};

TransportStatus reject_unsupported_request(PublisherTransport& transport, DraftVersion draft,
                                           std::uint64_t stream_id,
                                           std::span<const std::uint8_t> bytes,
                                           PeerRequestIdValidator& peer_request_ids) {
    std::size_t offset = 0;
    std::size_t length = 0;
    std::uint64_t type = 0;
    std::uint64_t request_id = 0;
    if (!decode_control_message_header(bytes, draft, type, offset, length) ||
        !decode_moqint(bytes, offset, draft, request_id))
        return protocol_violation(transport, "malformed unsupported request");
    const auto status = peer_request_ids.validate(transport, request_id);
    if (!status.ok) return status;
    if (type == 0x16 && draft == DraftVersion::kDraft18) {
        std::uint64_t fetch_type = 0;
        if (!decode_moqint(bytes, offset, draft, fetch_type) || fetch_type < 1 || fetch_type > 3)
            return protocol_violation(transport, "unknown FETCH type");
    }
    return transport.write_stream(stream_id,
        encode_request_error_message(draft, request_id, 0x03, 0,
                                     "request type not supported"), true);
}

// Draft-22 refuses overlapping SUBSCRIBE_TRACKS with PREFIX_OVERLAP.
// Draft-23 removes that code and expects a PUBLISH per matching request, but
// each track here has one Track Alias and one set of data streams, so an
// overlapping SUBSCRIBE_TRACKS is declined as NOT_SUPPORTED instead.
std::uint64_t subscribe_tracks_overlap_error_code(DraftVersion draft) {
    return is_draft23_or_later(draft) ? 0x3 : 0x30;
}

TransportStatus read_request_stream_message(PublisherTransport& transport,
                                            std::uint64_t request_stream_id,
                                            openmoq::publisher::DraftVersion draft,
                                            std::chrono::milliseconds timeout,
                                            std::vector<std::uint8_t>& message_bytes,
                                            std::vector<std::uint8_t>* trailing_bytes);

class DiscoveryRequests {
public:
    struct Request {
        std::uint64_t type;
        std::vector<std::string> prefix;
        std::uint8_t forward = 0;
        std::vector<std::uint8_t> pending;
        bool fin = false;
        bool active = true;
        // SUBSCRIBE_TRACKS: its Request ID, carried as SUBSCRIBE_TRACKS_ID on
        // draft-23, and whether its PUBLISHes have been sent.
        std::uint64_t request_id = 0;
        bool published = false;
    };
    bool overlaps_tracks(std::span<const std::string> prefix) const {
        return std::any_of(requests_.begin(), requests_.end(), [&](const auto& entry) {
            return entry.second.active && entry.second.type == 0x51 && namespace_prefixes_overlap(prefix, entry.second.prefix);
        });
    }
    bool overlaps_namespaces(std::span<const std::string> prefix) const {
        return std::any_of(requests_.begin(), requests_.end(), [&](const auto& entry) {
            return entry.second.active && entry.second.type == 0x50 && namespace_prefixes_overlap(prefix, entry.second.prefix);
        });
    }
    void retain(std::uint64_t stream_id, std::uint64_t type, std::vector<std::string> prefix,
                std::uint8_t forward, std::vector<std::uint8_t> pending = {},
                std::uint64_t request_id = 0, bool published = false) {
        requests_.emplace(stream_id, Request{type, std::move(prefix), forward, std::move(pending), false, true,
                                             request_id, published});
    }
    TransportStatus notify_namespace(PublisherTransport& transport, DraftVersion draft,
                                     std::uint64_t stream_id, std::span<const std::string> prefix,
                                     std::string_view track_namespace) {
        if (!is_draft22_or_later(draft) || !namespace_prefix_matches(prefix, track_namespace))
            return TransportStatus::success();
        const auto components = split_track_namespace_components(track_namespace);
        return transport.write_stream(stream_id,
            encode_namespace_notification(draft, std::span(components).subspan(prefix.size())), false);
    }
    TransportStatus goaway(PublisherTransport& transport, DraftVersion draft,
                           std::uint64_t stream_id, std::span<const std::uint8_t> bytes) {
        GoawayMessage message;
        if (is_draft22_or_later(draft) && !decode_goaway_message(bytes, draft, message))
            return protocol_violation(transport, "invalid request GOAWAY");
        if (!goaway_streams_.insert(stream_id).second)
            return session_violation(transport, draft, kUnexpectedMessageErrorCode, "duplicate request GOAWAY");
        note_relay_goaway();
        return TransportStatus::success();
    }
    template<class OnTracksForward>
    TransportStatus poll(PublisherTransport& transport, DraftVersion draft,
                         PeerRequestIdValidator& peer_request_ids, OnTracksForward&& on_tracks_forward,
                         std::string_view track_namespace) {
        if (draft == DraftVersion::kDraft16)
            return poll_draft16_namespace_streams(transport, peer_request_ids, track_namespace);
        if (!is_draft22_or_later(draft)) return TransportStatus::success();
        for (auto& [stream_id, request] : requests_) {
            if (!request.active) continue;
            while (true) {
                std::size_t message_size = 0;
                if (const auto length_status = check_control_message_length(transport, draft, request.pending);
                    !length_status.ok) return length_status;
                if (next_control_message(request.pending, draft, message_size)) {
                    const std::span<const std::uint8_t> bytes(request.pending.data(), message_size);
                    std::size_t offset = 0;
                    std::uint64_t type = 0;
                    if (!decode_moqint(bytes, offset, draft, type))
                        return protocol_violation(transport, "invalid retained request message");
                    TransportStatus status;
                    if (type == 0x10) {
                        // Draft-23 §9.2: only a request's receiver sends GOAWAY on its stream,
                        // and the peer sent SUBSCRIBE_NAMESPACE and SUBSCRIBE_TRACKS.
                        if (is_draft23_or_later(draft) && request.type != 0x06)
                            return protocol_violation(transport, "GOAWAY from the sender of a request");
                        status = goaway(transport, draft, stream_id, bytes);
                    } else if (type == 0x02 && request.type != 0x06) {
                        RequestUpdateMessage update;
                        RequestUpdateDecodeError error = RequestUpdateDecodeError::kNone;
                        if (!decode_request_update_message(bytes, draft, update, &error, request.type))
                            return request_update_decode_failure(transport, error, "invalid discovery REQUEST_UPDATE");
                        status = peer_request_ids.validate(transport, update.request_id);
                        if (!status.ok) return status;
                        if ((request.type == 0x50 && update.forward) || update.subscriber_priority ||
                            update.subscription_filter || update.fill_requested || update.new_group_request ||
                            update.object_delivery_timeout_ms || update.subgroup_delivery_timeout_ms)
                            return protocol_violation(transport, "invalid discovery update parameter");
                        // Draft-23 allows overlapping namespace subscriptions (§4.2).
                        const bool overlap = update.track_namespace_prefix &&
                            !(is_draft23_or_later(draft) && request.type == 0x50) &&
                            std::any_of(requests_.begin(), requests_.end(), [&](const auto& entry) {
                                return entry.first != stream_id && entry.second.active && entry.second.type == request.type &&
                                    namespace_prefixes_overlap(*update.track_namespace_prefix, entry.second.prefix);
                            });
                        if (overlap || update.has_unnegotiated_range_filter) {
                            status = transport.write_stream(stream_id, encode_request_error_message(draft,
                                update.request_id, overlap ? subscribe_tracks_overlap_error_code(draft) : 0x36, 0,
                                "invalid discovery update"), true);
                            if (!status.ok) return status;
                            request.active = false;
                            request.pending.clear();
                            break;
                        }
                        if (update.track_namespace_prefix) request.prefix = *update.track_namespace_prefix;
                        const auto updated_forward = update.forward.value_or(request.forward);
                        // Draft-23 §9.5.2: a prefix update never re-PUBLISHes a track
                        // already published for this SUBSCRIBE_TRACKS.
                        const bool resume_tracks = request.type == 0x51 &&
                            updated_forward == 1 &&
                            namespace_prefix_matches(request.prefix, track_namespace) &&
                            (request.forward == 0 || update.track_namespace_prefix.has_value()) &&
                            !(is_draft23_or_later(draft) && request.published);
                        if (request.type == 0x51 && update.forward) request.forward = *update.forward;
                        status = transport.write_stream(stream_id, encode_request_ok_message(draft, update.request_id), false);
                        if (!status.ok) return status;
                        if (request.type == 0x50 && update.track_namespace_prefix)
                            status = notify_namespace(transport, draft, stream_id, request.prefix, track_namespace);
                        if (!status.ok) return status;
                        if (resume_tracks) {
                            request.published = true;
                            status = on_tracks_forward(request.request_id);
                        }
                    } else {
                        return session_violation(transport, draft, kUnexpectedMessageErrorCode,
                                                 "unexpected message on retained discovery request");
                    }
                    if (!status.ok) return status;
                    request.pending.erase(request.pending.begin(), request.pending.begin() + message_size);
                    continue;
                }
                if (request.fin) {
                    if (!request.pending.empty()) return protocol_violation(transport, "truncated discovery request message");
                    break;
                }
                std::vector<std::uint8_t> chunk;
                bool fin = false;
                const auto status = transport.read_stream(stream_id, chunk, fin, std::chrono::milliseconds(0));
                if (!status.ok) {
                    if (!no_stream_data(status)) return status;
                    break;
                }
                request.pending.insert(request.pending.end(), chunk.begin(), chunk.end());
                request.fin = fin;
                if (chunk.empty() && !fin) break;
            }
        }
        return TransportStatus::success();
    }
private:
    // Draft 16 section 3: the only bidirectional stream besides the control
    // stream opens with SUBSCRIBE_NAMESPACE. Its Request ID still counts in the
    // peer's sequence (section 9.1), so it must be read before a later SUBSCRIBE
    // on the control stream is checked. The publisher already announced the
    // namespace with PUBLISH_NAMESPACE, so the reply is a bare REQUEST_OK.
    TransportStatus poll_draft16_namespace_streams(PublisherTransport& transport,
                                                   PeerRequestIdValidator& peer_request_ids,
                                                   std::string_view track_namespace) {
        constexpr auto draft = DraftVersion::kDraft16;
        while (true) {
            std::uint64_t stream_id = 0;
            const TransportStatus accept_status = transport.accept_stream(
                StreamDirection::kBidirectional, stream_id, std::chrono::milliseconds(0));
            if (!accept_status.ok) {
                if (no_stream_data(accept_status)) return TransportStatus::success();
                return accept_status;
            }
            std::vector<std::uint8_t> bytes;
            const TransportStatus read_status = read_request_stream_message(
                transport, stream_id, draft, std::chrono::milliseconds(1000), bytes, nullptr);
            if (!read_status.ok) return read_status;
            trace_control_message(bytes, draft);

            std::size_t offset = 0;
            std::uint64_t type = 0;
            if (!decode_moqint(bytes, offset, draft, type) || type != 0x11)
                return protocol_violation(transport, "bidirectional stream did not open with SUBSCRIBE_NAMESPACE");
            SubscribeNamespaceMessage request;
            if (!decode_subscribe_namespace_message(bytes, draft, request))
                return protocol_violation(transport, "received invalid SUBSCRIBE_NAMESPACE");
            const TransportStatus token_status = authorization_token_status(
                transport, request.malformed_authorization_token,
                request.authorization_token_cache_overflow, request.unknown_authorization_token_alias);
            if (!token_status.ok) return token_status;
            const TransportStatus id_status = peer_request_ids.validate(transport, request.request_id);
            if (!id_status.ok) return id_status;

            // Section 6.1: overlapping namespace subscriptions get PREFIX_OVERLAP.
            const bool overlap = std::any_of(draft16_prefixes_.begin(), draft16_prefixes_.end(),
                [&](const auto& prefix) { return namespace_prefixes_overlap(request.track_namespace_prefix, prefix); });
            if (overlap) {
                const TransportStatus rejected = transport.write_stream(stream_id,
                    encode_request_error_message(draft, request.request_id, 0x30, 0, "namespace prefix overlap"), true);
                if (!rejected.ok) return rejected;
                continue;
            }
            if (!namespace_prefix_matches(request.track_namespace_prefix, track_namespace, true)) {
                const TransportStatus rejected = transport.write_stream(stream_id,
                    encode_request_error_message(draft, request.request_id,
                                                 does_not_exist_request_error_code(draft), 0,
                                                 "unsupported namespace prefix"), true);
                if (!rejected.ok) return rejected;
                continue;
            }
            const TransportStatus ok_status = transport.write_stream(
                stream_id, encode_request_ok_message(draft, request.request_id), false);
            if (!ok_status.ok) return ok_status;
            draft16_prefixes_.push_back(std::move(request.track_namespace_prefix));
        }
    }

    std::map<std::uint64_t, Request> requests_;
    std::set<std::uint64_t> goaway_streams_;
    std::vector<std::vector<std::string>> draft16_prefixes_;
};

// peer_sent_request: the GOAWAY arrived on a request the peer sent, such as
// SUBSCRIBE. Draft-23 §9.2 lets only a request's receiver send GOAWAY on it.
TransportStatus request_goaway(PublisherTransport& transport, DraftVersion draft,
                                std::uint64_t stream_id, std::span<const std::uint8_t> bytes,
                                std::set<std::uint64_t>& seen, bool peer_sent_request) {
    if (peer_sent_request && is_draft23_or_later(draft))
        return protocol_violation(transport, "GOAWAY from the sender of a request");
    GoawayMessage message;
    if (is_draft22_or_later(draft) && !decode_goaway_message(bytes, draft, message))
        return protocol_violation(transport, "invalid request GOAWAY");
    if (!seen.insert(stream_id).second)
        return session_violation(transport, draft, kUnexpectedMessageErrorCode, "duplicate request GOAWAY");
    note_relay_goaway();
    return TransportStatus::success();
}

class SessionControlReader {
public:
    TransportStatus poll(PublisherTransport& transport, DraftVersion draft,
                         std::uint64_t stream_id, std::vector<std::uint8_t>& pending) {
        if (!is_draft22_or_later(draft)) return TransportStatus::success();
        while (true) {
            std::size_t size = 0;
            if (const auto length_status = check_control_message_length(transport, draft, pending);
                !length_status.ok) return length_status;
            while (next_control_message(pending, draft, size)) {
                const std::span<const std::uint8_t> bytes(pending.data(), size);
                std::size_t offset = 0;
                std::uint64_t type = 0;
                if (!decode_moqint(bytes, offset, draft, type) || type != 0x10)
                    return session_violation(transport, draft, kUnexpectedMessageErrorCode,
                                             "unknown or misplaced control-stream message");
                if (goaway_) return session_violation(transport, draft, kUnexpectedMessageErrorCode,
                                                       "duplicate control GOAWAY");
                GoawayMessage message;
                if (!decode_goaway_message(bytes, draft, message))
                    return protocol_violation(transport, "invalid control GOAWAY");
                note_relay_goaway();
                goaway_ = std::move(message);
                pending.erase(pending.begin(), pending.begin() + size);
            }
            std::vector<std::uint8_t> chunk;
            bool fin = false;
            const auto status = transport.read_stream(stream_id, chunk, fin, std::chrono::milliseconds(0));
            if (!status.ok) {
                if (!no_stream_data(status)) return status;
                break;
            }
            pending.insert(pending.end(), chunk.begin(), chunk.end());
            if (fin)
                return session_violation(transport, draft, kClosedControlStreamErrorCode, "unexpected control-stream FIN");
            if (chunk.empty()) break;
        }
        if (!goaway_) return TransportStatus::success();
        auto status = TransportStatus::failure("session migration requested", FailureKind::kRetryable);
        status.migration_uri = goaway_->new_session_uri;
        status.migration_timeout_ms = goaway_->timeout_ms;
        return status;
    }
private:
    std::optional<GoawayMessage> goaway_;
};


bool object_matches_filter(const openmoq::publisher::CmsfObject& object, const SubscribeMessage& subscribe) {
    switch (subscribe.filter_type) {
        // Next Group Start and Largest Object: publish_live_objects resolves
        // the Start Location at SUBSCRIBE, elsewhere it stays {0, 0}.
        case 0x01:
        case 0x02:
        case 0x03:
            return object.group_id > subscribe.start_group_id ||
                   (object.group_id == subscribe.start_group_id && object.object_id >= subscribe.start_object_id);
        case 0x04:
            return (object.group_id > subscribe.start_group_id ||
                    (object.group_id == subscribe.start_group_id && object.object_id >= subscribe.start_object_id)) &&
                   object.group_id <= subscribe.end_group_id &&
                   !(subscribe.end_object_id.has_value() && object.group_id == subscribe.end_group_id &&
                     object.object_id > *subscribe.end_object_id);
        default:
            return true;
    }
}

using LargestObjectByTrack =
    std::map<std::string, std::pair<std::size_t, std::size_t>>;

void note_largest_live_object(LargestObjectByTrack& largest_by_track,
                              std::string_view track_name,
                              std::size_t group_id,
                              std::size_t object_id) {
    auto [it, inserted] = largest_by_track.try_emplace(
        std::string(track_name), group_id, object_id);
    if (!inserted) {
        it->second = std::max(it->second,
                              std::pair{group_id, object_id});
    }
}

std::optional<std::pair<std::size_t, std::size_t>> live_largest_object(
    const LargestObjectByTrack& largest_by_track,
    const std::string& track_name) {
    const auto largest_it = largest_by_track.find(track_name);
    if (largest_it == largest_by_track.end()) {
        return std::nullopt;
    }
    return largest_it->second;
}

std::vector<std::uint8_t> encode_live_request_ok_message(
    DraftVersion draft,
    std::uint64_t request_id,
    const std::string& track_name,
    const LargestObjectByTrack& largest_by_track) {
    const auto largest = live_largest_object(largest_by_track, track_name);
    if (!largest) {
        return encode_request_ok_message(draft, request_id);
    }
    return encode_request_ok_message(draft, request_id, largest->first, largest->second);
}

// Draft-21 §3.4.1: FILL_PARAMETERS on a REQUEST_UPDATE while Forward is 1 and
// the REQUEST_OK reported a Largest Object opens a fill fetch stream. Holding no
// fetchable history, the publisher reports fill failure the only way the draft
// allows: FETCH_HEADER, then an immediate reset.
// publish_live() serves draft-21+ catalog fills itself (serve_catalog_fill);
// every other fill reports failure through open_failed_fill_stream().
bool serves_catalog_fills(openmoq::publisher::DraftVersion draft, const SubscribeMessage& subscribe) {
    return openmoq::publisher::is_draft21_or_later(draft) && subscribe.track_name == "catalog";
}

void open_failed_fill_stream(PublisherTransport& transport,
                             openmoq::publisher::DraftVersion draft,
                             bool fill_requested,
                             std::uint64_t request_id,
                             std::uint8_t forward,
                             bool largest_reported) {
    if (!openmoq::publisher::is_draft21_or_later(draft) || !fill_requested || forward != 1 ||
        !largest_reported) {
        return;
    }
    // A fill failure never affects the subscription (§3.4.1), so transport
    // errors here are logged rather than ending the session.
    std::uint64_t stream_id = 0;
    TransportStatus status = transport.open_stream(StreamDirection::kUnidirectional, stream_id);
    if (!status.ok) {
        std::cerr << "[moqt-session] warning: could not open fill fetch stream for request_id="
                  << request_id << ": " << status.message << '\n';
        return;
    }
    status = transport.write_stream(stream_id, encode_fetch_header(draft, request_id), false);
    if (!status.ok) {
        std::cerr << "[moqt-session] warning: could not write fill FETCH_HEADER for request_id="
                  << request_id << ": " << status.message << '\n';
    }
    // Stream reset INTERNAL_ERROR (§12.5): the draft has no reset code for an
    // unsupported fill, and 0x3 here would mean SESSION_CLOSED.
    constexpr std::uint64_t kResetInternalError = 0x00;
    status = transport.reset_stream(stream_id, kResetInternalError);
    if (!status.ok) {
        std::cerr << "[moqt-session] warning: could not reset fill fetch stream for request_id="
                  << request_id << ": " << status.message << '\n';
    }
}

// Draft-21 SUBSCRIBE_TRACKS may seed the resulting subscriptions with a
// LOCATION_FILTER (§9.18.1). Published-track delivery has no per-request
// filter, so any filter other than Next Object (0x02), which matches PUBLISH's
// own delivery start (§9.8), is declined rather than over-delivered.
bool declines_subscribe_tracks_filter(openmoq::publisher::DraftVersion draft,
                                      const SubscribeTracksMessage& subscribe_tracks) {
    return openmoq::publisher::is_draft21_or_later(draft) &&
           (subscribe_tracks.has_unnegotiated_range_filter ||
            (subscribe_tracks.subscription_filter.has_value() &&
             subscribe_tracks.subscription_filter->filter_type != 0 &&
             subscribe_tracks.subscription_filter->filter_type != 0x02));
}

constexpr std::uint64_t kRequestErrorNotSupported = 0x3;
constexpr std::uint64_t kRequestErrorInvalidFilter = 0x36;
constexpr std::string_view kSubscribeTracksFilterUnsupported =
    "SUBSCRIBE_TRACKS location filters are not supported";

bool live_object_matches_request_union(
    const openmoq::publisher::CmsfObject& object,
    openmoq::publisher::DraftVersion draft,
    const std::map<std::uint64_t, SubscribeMessage>& active_subscriptions,
    const SubscribeMessage* published_request = nullptr) {
    if (!uses_priority_scheduler(draft)) {
        return true;
    }

    bool has_matching_request = false;
    for (const auto& [request_id, subscribe] : active_subscriptions) {
        static_cast<void>(request_id);
        if (subscribe.track_name != object.track_name) {
            continue;
        }
        has_matching_request = true;
        if (subscribe.forward != 0 &&
            object_matches_filter(object, subscribe)) {
            return true;
        }
    }
    if (published_request != nullptr &&
        published_request->track_name == object.track_name) {
        has_matching_request = true;
        if (published_request->forward != 0 &&
            object_matches_filter(object, *published_request)) {
            return true;
        }
    }
    return !has_matching_request;
}

bool apply_request_update(SubscribeMessage& subscribe,
                          const RequestUpdateMessage& update) {
    if (update.object_delivery_timeout_ms.has_value()) {
        subscribe.delivery_timeouts.object_ms = *update.object_delivery_timeout_ms;
    }
    if (update.subgroup_delivery_timeout_ms.has_value()) {
        subscribe.delivery_timeouts.subgroup_ms = *update.subgroup_delivery_timeout_ms;
    }
    if (update.subscriber_priority.has_value()) {
        subscribe.subscriber_priority = *update.subscriber_priority;
    }
    if (update.forward.has_value()) {
        subscribe.forward = *update.forward;
    }
    if (update.subscription_filter.has_value()) {
        const SubscriptionFilter& filter = *update.subscription_filter;
        subscribe.filter_type = filter.filter_type;
        subscribe.start_group_id = filter.start_group_id;
        subscribe.start_object_id = filter.start_object_id;
        subscribe.end_group_id = filter.end_group_id;
        subscribe.end_object_id = filter.end_object_id;
    }
    return true;
}

bool request_update_renews_peer_stopped_subgroups(
    openmoq::publisher::DraftVersion draft,
    const SubscribeMessage& subscribe,
    const RequestUpdateMessage& update) {
    return is_draft18_or_later(draft) &&
           subscribe.forward == 0 &&
           update.forward == std::optional<std::uint8_t>{1};
}

bool request_update_extends_end(const SubscribeMessage& subscribe,
                                const RequestUpdateMessage& update) {
    if (!update.subscription_filter.has_value() ||
        subscribe.filter_type != 0x04) {
        return false;
    }
    const SubscriptionFilter& updated = *update.subscription_filter;
    if (updated.filter_type != 0x04) {
        return true;
    }
    constexpr std::size_t kWholeGroup = std::numeric_limits<std::size_t>::max();
    return std::pair{updated.end_group_id, updated.end_object_id.value_or(kWholeGroup)} >
           std::pair{subscribe.end_group_id, subscribe.end_object_id.value_or(kWholeGroup)};
}

bool apply_subscribe_update(SubscribeMessage& subscribe, const SubscribeUpdateMessage& update) {
    const bool start_increases = update.start_group_id > subscribe.start_group_id ||
                                 (update.start_group_id == subscribe.start_group_id &&
                                  update.start_object_id >= subscribe.start_object_id);
    if (!start_increases) {
        return false;
    }

    const std::size_t updated_end_group_id =
        update.end_group_plus_one == 0 ? 0 : (update.end_group_plus_one - 1);

    if (subscribe.filter_type == 0x04) {
        if (update.end_group_plus_one == 0 || updated_end_group_id > subscribe.end_group_id) {
            return false;
        }
    }

    subscribe.start_group_id = update.start_group_id;
    subscribe.start_object_id = update.start_object_id;
    subscribe.subscriber_priority = update.subscriber_priority;
    subscribe.forward = update.forward;

    if (update.end_group_plus_one != 0) {
        subscribe.filter_type = 0x04;
        subscribe.end_group_id = updated_end_group_id;
    } else if (subscribe.filter_type != 0x04) {
        subscribe.end_group_id = 0;
    }

    return true;
}

bool decode_legacy_subscribe_update_message(std::span<const std::uint8_t> bytes,
                                            const std::map<std::string, PublishedTrack>& tracks_by_name,
                                            const std::map<std::uint64_t, SubscribeMessage>& pending_subscriptions,
                                            const std::map<std::uint64_t, std::uint64_t>* request_id_by_track_alias,
                                            SubscribeUpdateMessage& message) {
    std::size_t offset = 0;
    std::uint64_t message_type = 0;
    if (!decode_varint(bytes, offset, message_type) || message_type != 0x02 || offset + 2 > bytes.size()) {
        return false;
    }

    const std::size_t payload_length =
        (static_cast<std::size_t>(bytes[offset]) << 8) | static_cast<std::size_t>(bytes[offset + 1]);
    offset += 2;
    if (offset + payload_length != bytes.size() || payload_length != 7) {
        return false;
    }

    std::size_t payload_offset = offset;
    std::uint64_t track_alias = 0;
    std::uint64_t start_group_id = 0;
    std::uint64_t start_object_id = 0;
    if (!decode_varint(bytes, payload_offset, track_alias) ||
        !decode_varint(bytes, payload_offset, start_group_id) ||
        !decode_varint(bytes, payload_offset, start_object_id) ||
        payload_offset + 4 != bytes.size()) {
        return false;
    }

    const std::uint8_t subscriber_priority = bytes[payload_offset++];
    const std::uint8_t group_order = bytes[payload_offset++];
    const std::uint8_t parameter_or_filter = bytes[payload_offset++];
    const std::uint8_t forward = bytes[payload_offset++];
    if (group_order > 2 || forward > 1) {
        return false;
    }
    static_cast<void>(parameter_or_filter);

    for (const auto& [request_id, subscribe] : pending_subscriptions) {
        const auto track_it = tracks_by_name.find(subscribe.track_name);
        if (track_it == tracks_by_name.end() || track_it->second.alias != track_alias) {
            continue;
        }

        message.request_id = 0;
        message.subscription_request_id = request_id;
        message.start_group_id = static_cast<std::size_t>(start_group_id);
        message.start_object_id = static_cast<std::size_t>(start_object_id);
        message.end_group_plus_one = subscribe.filter_type == 0x04 ? (subscribe.end_group_id + 1) : 0;
        message.subscriber_priority = subscriber_priority;
        message.forward = forward;
        return true;
    }

    if (request_id_by_track_alias != nullptr) {
        const auto request_id_it = request_id_by_track_alias->find(track_alias);
        if (request_id_it != request_id_by_track_alias->end()) {
            message.request_id = 0;
            message.subscription_request_id = request_id_it->second;
            message.start_group_id = static_cast<std::size_t>(start_group_id);
            message.start_object_id = static_cast<std::size_t>(start_object_id);
            message.end_group_plus_one = 0;
            message.subscriber_priority = subscriber_priority;
            message.forward = forward;
            return true;
        }
    }

    return false;
}

bool decode_unsubscribe_message(std::span<const std::uint8_t> bytes,
                                openmoq::publisher::DraftVersion draft,
                                std::uint64_t& request_id) {
    std::size_t offset = 0;
    std::size_t payload_length = 0;
    std::uint64_t message_type = 0;
    if (!decode_control_message_header(bytes, draft, message_type, offset, payload_length) || message_type != 0x0a) {
        return false;
    }
    const std::size_t payload_end = offset + payload_length;
    return decode_moqint(bytes, offset, draft, request_id) && offset == payload_end;
}

bool find_next_matching_object_index(const openmoq::publisher::PublishPlan& plan,
                                     const SubscribeMessage& subscribe,
                                     std::size_t start_index,
                                     std::size_t& object_index) {
    for (std::size_t index = start_index; index < plan.objects.size(); ++index) {
        const auto& object = plan.objects[index];
        if (object.track_name == subscribe.track_name && object_matches_filter(object, subscribe)) {
            object_index = index;
            return true;
        }
    }
    return false;
}

bool is_final_object_in_subgroup(const openmoq::publisher::PublishPlan& plan,
                                 std::size_t object_index);

// Batch-plan objects belong to the publisher generation, not to any one
// subscription.  Record availability once per loop generation so a late
// subscriber or a filter rebuild cannot restart a delivery timer.  In paced
// mode the application availability point is the object's media pacing point;
// an unpaced plan is wholly available when the generation is exposed.
constexpr std::size_t kMaximumGenerationLeadCycles = 64;

class GenerationAvailability {
public:
    GenerationAvailability(const openmoq::publisher::PublishPlan& plan,
                           const LoopState& loop_state,
                           bool paced,
                           const NowFunction& now_function,
                           bool enabled)
        : loop_state_(loop_state),
          paced_(paced),
          now_function_(now_function),
          enabled_(enabled) {
        if (!enabled_) {
            return;
        }
        first_generation_at_ = read_now(now_function);
        priority_scheduler_internal::note_generation_availability_storage(1);
        for (const auto& object : plan.objects) {
            if (!is_paced_object(object)) {
                continue;
            }
            first_media_time_us_ =
                first_media_time_us_.has_value()
                    ? (std::min)(*first_media_time_us_, object.media_time_us)
                    : object.media_time_us;
        }

        object_offsets_.resize(plan.objects.size());
        using SubgroupKey =
            std::tuple<std::string, std::size_t, std::uint64_t>;
        std::map<SubgroupKey,
                 std::pair<std::uint64_t, std::size_t>>
            final_object_indices;
        for (std::size_t index = 0; index < plan.objects.size(); ++index) {
            const auto& object = plan.objects[index];
            if (paced_ && first_media_time_us_.has_value() &&
                is_paced_object(object) &&
                object.media_time_us >= *first_media_time_us_) {
                object_offsets_[index] = std::chrono::microseconds(
                    object.media_time_us - *first_media_time_us_);
            }
            const SubgroupKey subgroup{
                object.track_name, object.group_id, object.subgroup_id};
            const auto final_it = final_object_indices.find(subgroup);
            if (final_it == final_object_indices.end() ||
                object.object_id >= final_it->second.first) {
                final_object_indices.insert_or_assign(
                    subgroup,
                    std::pair<std::uint64_t, std::size_t>{
                        object.object_id, index});
            }
        }

        subgroup_completion_offsets_.resize(plan.objects.size());
        for (std::size_t index = 0; index < plan.objects.size(); ++index) {
            const auto& object = plan.objects[index];
            const auto final_it = final_object_indices.find(
                {object.track_name, object.group_id, object.subgroup_id});
            if (final_it != final_object_indices.end()) {
                subgroup_completion_offsets_[index] =
                    object_offsets_[final_it->second.second];
            }
        }
    }

    std::chrono::steady_clock::time_point object_available_at(
        std::size_t loop_cycle,
        std::size_t plan_index) {
        return generation_origin(loop_cycle) + object_offsets_.at(plan_index);
    }

    std::chrono::steady_clock::time_point subgroup_completed_at(
        std::size_t loop_cycle,
        std::size_t plan_index) {
        return generation_origin(loop_cycle) +
               subgroup_completion_offsets_.at(plan_index);
    }

    std::size_t initial_loop_cycle() const {
        return enabled_ ? oldest_retained_cycle_ : 0;
    }

    void retain_generations(
        const std::set<std::size_t>& needed_cycles) {
        if (!enabled_ || paced_ || needed_cycles.empty()) {
            return;
        }
        oldest_retained_cycle_ =
            (std::max)(oldest_retained_cycle_, *needed_cycles.begin());
        const std::size_t newest_retained_cycle = *needed_cycles.rbegin();
        for (auto origin_it = generation_origins_.begin();
             origin_it != generation_origins_.end();) {
            if (origin_it->first >= oldest_retained_cycle_ &&
                origin_it->first <= newest_retained_cycle) {
                ++origin_it;
                continue;
            }
            origin_it = generation_origins_.erase(origin_it);
        }
        priority_scheduler_internal::note_generation_availability_storage(
            generation_origins_.size() + 1);
    }

private:
    std::chrono::steady_clock::time_point generation_origin(
        std::size_t loop_cycle) {
        if (loop_cycle == 0) {
            return first_generation_at_;
        }
        if (paced_ && loop_state_.cycle_duration_us != 0) {
            return first_generation_at_ +
                std::chrono::microseconds(
                    loop_cycle * loop_state_.cycle_duration_us);
        }

        // Exact origins are retained while a request can still start at that
        // cycle. New and reactivated requests begin at
        // oldest_retained_cycle_, so an evicted cycle is never recreated at
        // the current wall clock or silently mapped to cycle 0's timestamp.
        const auto existing_it = generation_origins_.find(loop_cycle);
        if (existing_it != generation_origins_.end()) {
            return existing_it->second;
        }
        const auto origin_it = generation_origins_.emplace(
            loop_cycle, read_now(now_function_)).first;
        priority_scheduler_internal::note_generation_availability_storage(
            generation_origins_.size() + 1);
        return origin_it->second;
    }

    const LoopState& loop_state_;
    bool paced_ = false;
    const NowFunction& now_function_;
    bool enabled_ = false;
    std::chrono::steady_clock::time_point first_generation_at_{};
    std::optional<std::uint64_t> first_media_time_us_;
    std::vector<std::chrono::microseconds> object_offsets_;
    std::vector<std::chrono::microseconds> subgroup_completion_offsets_;
    std::map<std::size_t, std::chrono::steady_clock::time_point>
        generation_origins_;
    std::size_t oldest_retained_cycle_ = 0;
};

void rebuild_priority_frontiers(const openmoq::publisher::PublishPlan& plan,
                                const LoopState& loop_state,
                                ActiveSubscription& active,
                                openmoq::publisher::DraftVersion draft,
                                GenerationAvailability& availability) {
    if (trace_enabled()) {
        std::cerr << "[moqt-session] rebuild-frontiers track=" << active.track.name
                  << " old_generation=" << active.scheduler_generation
                  << " new_generation=" << (active.scheduler_generation + 1)
                  << " admitted_count=" << active.admitted_object_indices.size()
                  << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                  << std::endl;
    }
    ++active.scheduler_generation;
    active.subgroup_frontiers.clear();
    active.scheduler_frontiers.clear();
    for (std::size_t index = 0; index < plan.objects.size(); ++index) {
        const auto& object = plan.objects[index];
        if (active.admitted_object_indices.contains(index) ||
            object.track_name != active.subscribe.track_name ||
            !object_matches_filter(object, active.subscribe)) {
            continue;
        }
        active.subgroup_frontiers[{static_cast<std::uint64_t>(object.group_id),
                                   object.subgroup_id}]
            .object_indices.push_back(index);
    }

    for (auto& [key, frontier] : active.subgroup_frontiers) {
        static_cast<void>(key);
        std::sort(frontier.object_indices.begin(),
                  frontier.object_indices.end(),
                  [&](std::size_t first, std::size_t second) {
                      return std::tie(plan.objects[first].object_id, first) <
                             std::tie(plan.objects[second].object_id, second);
                  });
        if (!frontier.object_indices.empty()) {
            const std::size_t plan_index = frontier.object_indices.front();
            const auto& object = plan.objects[plan_index];
            active.scheduler_frontiers.insert({
                .subscriber_priority = active.subscribe.subscriber_priority,
                .publisher_priority = active.publisher_priority,
                // Loop-adjusted, not the raw plan value: once this subscription is
                // mid-cycle N (active.loop_cycle >= 1), the raw media_time_us of a
                // freshly rebuilt frontier restarts near 0 for the new cycle. Left
                // unadjusted, a fast track wrapping into loop_cycle+1 would compare
                // as perpetually "more due" than a slower track still finishing
                // loop_cycle -- starving it for the length of an entire cycle
                // (precedes_cross_request has no other signal to break the tie).
                .media_time_us = is_paced_object(object)
                                     ? make_looped_object(object, loop_state, active.loop_cycle).media_time_us
                                     : 0,
                .request_fairness_round = 0,
                .group_order = active.subscribe.group_order,
                .group_id = static_cast<std::uint64_t>(object.group_id),
                .subgroup_id = object.subgroup_id,
                .object_id = static_cast<std::uint64_t>(object.object_id),
                .request_id = active.subscribe.request_id,
                .plan_index = plan_index,
            });
        }
    }

    for (auto availability_it = active.availability_by_object_index.begin();
         availability_it != active.availability_by_object_index.end();) {
        const std::size_t index = availability_it->first;
        const auto& object = plan.objects[index];
        if (active.admitted_object_indices.contains(index) ||
            object.track_name != active.subscribe.track_name ||
            !object_matches_filter(object, active.subscribe)) {
            availability_it =
                active.availability_by_object_index.erase(availability_it);
        } else {
            ++availability_it;
        }
    }

    const DeliveryTimeouts timeouts =
        timeouts_for_draft(draft, active.subscribe.delivery_timeouts);
    for (const auto& [key, frontier] : active.subgroup_frontiers) {
        static_cast<void>(key);
        for (const std::size_t plan_index : frontier.object_indices) {
            active.availability_by_object_index.try_emplace(
                plan_index,
                ObjectWriteOptions{
                    .transport_priority = 255,
                    .object_deadline = deadline_after(
                        availability.object_available_at(
                            active.loop_cycle, plan_index),
                        timeouts.object_ms),
                    .subgroup_deadline = deadline_after(
                        availability.subgroup_completed_at(
                            active.loop_cycle, plan_index),
                        timeouts.subgroup_ms),
                });
        }
    }
    active.completed = active.scheduler_frontiers.empty();
}

bool advance_subscription_to_next_loop_object(const openmoq::publisher::PublishPlan& plan,
                                              const LoopState& loop_state,
                                              ActiveSubscription& active,
                                              openmoq::publisher::DraftVersion draft,
                                              GenerationAvailability& availability,
                                              std::optional<std::size_t> maximum_loop_cycle = std::nullopt,
                                              bool* generation_lead_parked = nullptr) {
    if (generation_lead_parked != nullptr) {
        *generation_lead_parked = false;
    }
    if (!loop_state.enabled || !track_can_loop(loop_state, active.track.name)) {
        if (trace_enabled()) {
            std::cerr << "[moqt-session] loop-advance track=" << active.track.name
                      << " outcome=cannot-loop"
                      << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                      << std::endl;
        }
        return false;
    }

    const TrackLoopInfo* info = find_track_loop_info(loop_state, active.track.name);
    if (info == nullptr || !info->has_loopable_objects) {
        if (trace_enabled()) {
            std::cerr << "[moqt-session] loop-advance track=" << active.track.name
                      << " outcome=no-loop-info"
                      << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                      << std::endl;
        }
        return false;
    }

    std::size_t next_object_index = 0;
    if (!find_next_matching_object_index(plan, active.subscribe, info->first_loop_object_index, next_object_index)) {
        if (trace_enabled()) {
            std::cerr << "[moqt-session] loop-advance track=" << active.track.name
                      << " outcome=no-matching-object"
                      << " first_loop_object_index=" << info->first_loop_object_index
                      << " subscribe_start_group=" << active.subscribe.start_group_id
                      << " subscribe_start_object=" << active.subscribe.start_object_id
                      << " subscribe_filter_type=" << static_cast<int>(active.subscribe.filter_type)
                      << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                      << std::endl;
        }
        return false;
    }

    if (maximum_loop_cycle.has_value() &&
        active.loop_cycle >= *maximum_loop_cycle) {
        if (generation_lead_parked != nullptr) {
            *generation_lead_parked = true;
        }
        if (trace_enabled()) {
            std::cerr << "[moqt-session] loop-advance track=" << active.track.name
                      << " outcome=lead-parked"
                      << " active_loop_cycle=" << active.loop_cycle
                      << " maximum_loop_cycle=" << *maximum_loop_cycle
                      << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                      << std::endl;
        }
        active.completed = false;
        return true;
    }

    if (trace_enabled()) {
        std::cerr << "[moqt-session] loop-advance track=" << active.track.name
                  << " outcome=advanced"
                  << " from_loop_cycle=" << active.loop_cycle
                  << " to_loop_cycle=" << (active.loop_cycle + 1)
                  << " next_object_index=" << next_object_index
                  << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                  << std::endl;
    }

    ++active.loop_cycle;
    active.next_object_index = next_object_index;
    active.admitted_object_indices.clear();
    active.send_sequence_by_object_index.clear();
    active.availability_by_object_index.clear();
    if (uses_priority_scheduler(draft)) {
        rebuild_priority_frontiers(plan, loop_state, active, draft, availability);
    }
    active.completed = false;
    return true;
}

bool is_final_object_in_subgroup(const openmoq::publisher::PublishPlan& plan, std::size_t object_index) {
    const auto& object = plan.objects.at(object_index);
    for (std::size_t index = 0; index < plan.objects.size(); ++index) {
        if (index == object_index) {
            continue;
        }
        const auto& candidate = plan.objects[index];
        if (candidate.track_name == object.track_name && candidate.group_id == object.group_id &&
            candidate.subgroup_id == object.subgroup_id && candidate.object_id > object.object_id) {
            return false;
        }
    }
    return true;
}

bool subgroup_contains_group_largest(const openmoq::publisher::PublishPlan& plan, std::size_t object_index) {
    // The subgroup "contains the group's largest object" iff no later plan
    // object in the same track+group has a larger object_id outside this
    // subgroup. For the current baseline (every object is in subgroup 0) this
    // is equivalent to is_final_object_in_group; the helper is defined
    // explicitly so future multi-subgroup packagers don't mis-set the
    // END_OF_GROUP bit.
    const auto& object = plan.objects.at(object_index);
    for (std::size_t index = 0; index < plan.objects.size(); ++index) {
        const auto& candidate = plan.objects[index];
        if (candidate.track_name != object.track_name || candidate.group_id != object.group_id) {
            continue;
        }
        if (candidate.object_id > object.object_id && candidate.subgroup_id != object.subgroup_id) {
            return false;
        }
    }
    return true;
}

// Exact completed-subgroup membership with compact contiguous group ranges.
// One range is the normal live-track frontier for a fixed Subgroup ID; a
// small number of additional ranges preserves legitimate out-of-order gaps.
// If an application exceeds that bounded sparse representation, publishing
// fails explicitly rather than either reopening a completed subgroup or
// conservatively suppressing an unseen group in the gap.
class BoundedSubgroupCompletionTracker {
public:
    bool contains(std::uint64_t group_id,
                  std::uint64_t subgroup_id) const {
        const auto subgroup_it = ranges_by_subgroup_.find(subgroup_id);
        if (subgroup_it == ranges_by_subgroup_.end()) {
            return false;
        }
        const auto& ranges = subgroup_it->second;
        auto range_it = ranges.upper_bound(group_id);
        if (range_it == ranges.begin()) {
            return false;
        }
        --range_it;
        return group_id <= range_it->second;
    }

    bool insert(std::uint64_t group_id, std::uint64_t subgroup_id) {
        auto [subgroup_it, inserted_subgroup] =
            ranges_by_subgroup_.try_emplace(subgroup_id);
        auto& ranges = subgroup_it->second;
        auto next_it = ranges.upper_bound(group_id);
        auto previous_it = next_it;
        const bool has_previous = previous_it != ranges.begin();
        if (has_previous) {
            --previous_it;
            if (group_id <= previous_it->second) {
                return true;
            }
        }

        const bool joins_next =
            next_it != ranges.end() &&
            group_id != (std::numeric_limits<std::uint64_t>::max)() &&
            group_id + 1 == next_it->first;
        const bool joins_previous =
            has_previous &&
            previous_it->second !=
                (std::numeric_limits<std::uint64_t>::max)() &&
            previous_it->second + 1 == group_id;
        if (joins_previous && joins_next) {
            previous_it->second = next_it->second;
            ranges.erase(next_it);
            --range_count_;
            return true;
        }
        if (joins_previous) {
            previous_it->second = group_id;
            return true;
        }
        if (joins_next) {
            const std::uint64_t next_last = next_it->second;
            ranges.erase(next_it);
            ranges.emplace(group_id, next_last);
            return true;
        }
        if (range_count_ >= kMaximumSparseRanges) {
            if (inserted_subgroup) {
                ranges_by_subgroup_.erase(subgroup_it);
            }
            exhausted_ = true;
            return false;
        }
        ranges.emplace(group_id, group_id);
        ++range_count_;
        return true;
    }

    void clear() {
        ranges_by_subgroup_.clear();
        range_count_ = 0;
        exhausted_ = false;
    }

    std::size_t storage_entry_count() const {
        return range_count_ + ranges_by_subgroup_.size();
    }
    bool exhausted() const { return exhausted_; }

private:
    static constexpr std::size_t kMaximumSparseRanges = 256;
    std::map<std::uint64_t, std::map<std::uint64_t, std::uint64_t>>
        ranges_by_subgroup_;
    std::size_t range_count_ = 0;
    bool exhausted_ = false;
};

// Tracks per-subgroup open QUIC streams so that the same subgroup's objects
// are appended onto a single data stream rather than splitting across streams
// (draft-16 §2.2 / §10.4.2). Callers instantiate one of these per "sending
// context" -- per-subscription for serve_subscriptions, per-track for the
// publish paths -- and delegate the stream lifecycle to it.
class SubgroupSenderState {
public:
    enum class ServeDisposition { kAccepted, kWouldBlock, kSkipped };

    struct ServeResult {
        TransportStatus status;
        ServeDisposition disposition = ServeDisposition::kSkipped;
    };

    struct SchedulingPriority {
        std::uint8_t subscriber;
        std::uint8_t publisher;
    };

    TransportStatus serve(PublisherTransport& transport,
                          openmoq::publisher::DraftVersion draft,
                          std::uint64_t track_alias,
                          std::uint64_t send_seq,
                          const openmoq::publisher::CmsfObject& object,
                          bool subgroup_contains_group_largest,
                          bool is_final_in_subgroup,
                          std::span<const std::uint8_t> payload,
                          DeliveryTimeouts delivery_timeouts = {},
                          const NowFunction& now_function = steady_now_function(),
                          bool* published = nullptr,
                          SchedulingPriority priority = {128, 128},
                          const std::function<TransportStatus()>& while_blocked = {}) {
        if (published != nullptr) {
            *published = false;
        }
        while (true) {
            const ServeResult result = try_serve(transport,
                                                 draft,
                                                 track_alias,
                                                 send_seq,
                                                 object,
                                                 subgroup_contains_group_largest,
                                                 is_final_in_subgroup,
                                                 payload,
                                                 delivery_timeouts,
                                                 now_function,
                                                 priority);
            if (!result.status.ok) {
                return result.status;
            }
            if (result.disposition != ServeDisposition::kWouldBlock) {
                if (published != nullptr) {
                    *published = result.disposition == ServeDisposition::kAccepted;
                }
                return result.status;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (while_blocked) {
                const TransportStatus status = while_blocked();
                if (!status.ok) {
                    return status;
                }
            }
        }
    }

    ServeResult try_serve(PublisherTransport& transport,
                          openmoq::publisher::DraftVersion draft,
                          std::uint64_t track_alias,
                          std::uint64_t send_seq,
                          const openmoq::publisher::CmsfObject& object,
                          bool subgroup_contains_group_largest,
                          bool is_final_in_subgroup,
                          std::span<const std::uint8_t> payload,
                          DeliveryTimeouts delivery_timeouts,
                          const NowFunction& now_function,
                          SchedulingPriority priority,
                          std::optional<ObjectWriteOptions> prepared_options =
                              std::nullopt) {
        const Key key{static_cast<std::uint64_t>(object.group_id), object.subgroup_id};
        last_skip_reason_ = SkipReason::kOther;
        observe_transport_stream_state(transport);
        const TransportStatus history_status = completion_history_status();
        if (!history_status.ok) {
            return {history_status, ServeDisposition::kSkipped};
        }
        if (is_closed(key)) {
            last_skip_reason_ = closed_reason(key);
            return {TransportStatus::success(), ServeDisposition::kSkipped};
        }

        delivery_timeouts = timeouts_for_draft(draft, delivery_timeouts);
        const std::uint8_t transport_priority =
            uses_priority_scheduler(draft)
                ? priority_scheduler_internal::object_transport_priority(
                      priority.subscriber, priority.publisher)
                : 255;
        auto pending_it = pending_objects_.find(key);
        if (pending_it == pending_objects_.end()) {
            const auto first_available_at = read_now(now_function);
            const auto object_deadline =
                prepared_options.has_value()
                    ? prepared_options->object_deadline
                    : deadline_after(first_available_at,
                                     delivery_timeouts.object_ms);
            const auto subgroup_deadline =
                prepared_options.has_value()
                    ? prepared_options->subgroup_deadline
                    : (is_final_in_subgroup
                           ? deadline_after(first_available_at,
                                            delivery_timeouts.subgroup_ms)
                           : std::nullopt);
            if (deadline_reached(read_now(now_function), object_deadline, subgroup_deadline)) {
                last_skip_reason_ = SkipReason::kDeliveryTimeout;
                const auto expired_stream_it = streams_.find(key);
                if (expired_stream_it != streams_.end()) {
                    const std::uint64_t expired_stream_id =
                        expired_stream_it->second.stream_id;
                    const bool completion_recorded = close_subgroup(key);
                    const TransportStatus reset_status = transport.reset_stream(
                        expired_stream_id, kDeliveryTimeoutErrorCode);
                    if (!reset_status.ok) {
                        return {reset_status, ServeDisposition::kSkipped};
                    }
                    if (!completion_recorded) {
                        return {completion_history_status(),
                                ServeDisposition::kSkipped};
                    }
                    return {reset_status, ServeDisposition::kSkipped};
                }
                if (!record_permanent_completion(key)) {
                    return {completion_history_status(),
                            ServeDisposition::kSkipped};
                }
                return {TransportStatus::success(), ServeDisposition::kSkipped};
            }

            auto stream_it = streams_.find(key);
            std::optional<std::uint64_t> previous_object_id;
            std::uint64_t stream_id = 0;
            std::vector<std::uint8_t> wire_bytes;
            const bool opened_stream = stream_it == streams_.end();
            const bool properties_present = opened_stream
                                                ? !object.properties.empty()
                                                : stream_it->second.properties_present;
            if (!properties_present && !object.properties.empty()) {
                return {TransportStatus::failure("cannot add properties to a subgroup opened without PROPERTIES"),
                        ServeDisposition::kSkipped};
            }
            if (!opened_stream) {
                previous_object_id = stream_it->second.last_object_id;
            }
            std::vector<std::uint8_t> object_bytes;
            try {
                object_bytes = encode_subgroup_object(draft, previous_object_id, object.object_id,
                                                      payload, object.properties, properties_present);
                if (opened_stream) {
                    wire_bytes = encode_subgroup_header(
                        draft, track_alias, static_cast<std::uint64_t>(object.group_id),
                        object.subgroup_id, subgroup_contains_group_largest, properties_present,
                        object.object_id == 0);
                }
            } catch (const std::exception& error) {
                return {TransportStatus::failure(error.what()), ServeDisposition::kSkipped};
            }
            if (opened_stream) {
                const auto open_started_ms =
                    trace_enabled() ? trace_elapsed_ms(std::chrono::steady_clock::now()) : 0;
                TransportStatus status =
                    transport.open_stream(StreamDirection::kUnidirectional, stream_id);
                if (trace_enabled()) {
                    const auto open_finished_ms = trace_elapsed_ms(std::chrono::steady_clock::now());
                    std::cerr << "[moqt-session] open_stream send_seq=" << send_seq
                              << " track=" << object.track_name
                              << " group=" << object.group_id
                              << " subgroup=" << object.subgroup_id
                              << " started_ms=" << open_started_ms
                              << " finished_ms=" << open_finished_ms
                              << " blocked_ms=" << (open_finished_ms - open_started_ms)
                              << " ok=" << (status.ok ? 1 : 0)
                              << std::endl;
                }
                if (!status.ok) {
                    return {status, ServeDisposition::kSkipped};
                }
                ++stream_count_;
                stream_it = streams_.emplace(
                    key, OpenStream{stream_id, std::nullopt, transport_priority, properties_present}).first;
                stream_keys_.insert_or_assign(stream_id, key);
            } else {
                stream_id = stream_it->second.stream_id;
                stream_it->second.transport_priority = transport_priority;
            }

            wire_bytes.insert(wire_bytes.end(), object_bytes.begin(), object_bytes.end());
            if (!payload.empty() &&
                (object_bytes.size() < payload.size() ||
                 !std::equal(payload.begin(), payload.end(),
                             object_bytes.end() - static_cast<std::ptrdiff_t>(payload.size())))) {
                return {TransportStatus::failure("encoded subgroup object payload mismatch"),
                        ServeDisposition::kSkipped};
            }

            pending_it = pending_objects_.emplace(
                key,
                PendingObject{
                    .object_id = object.object_id,
                    .wire_bytes = std::move(wire_bytes),
                    .fin = is_final_in_subgroup,
                    .options = ObjectWriteOptions{
                        .transport_priority = stream_it->second.transport_priority,
                        .object_deadline = object_deadline,
                        .subgroup_deadline = subgroup_deadline,
                    },
                }).first;

            if (trace_enabled()) {
                const auto now_ms = trace_elapsed_ms(std::chrono::steady_clock::now());
                std::cerr << "[moqt-session] enqueue object stream=" << stream_id
                          << " send_seq=" << send_seq
                          << " now_ms=" << now_ms
                          << " opened=" << (opened_stream ? 1 : 0)
                          << " track=" << object.track_name
                          << " group=" << object.group_id
                          << " subgroup=" << object.subgroup_id
                          << " object=" << object.object_id
                          << " payload_bytes=" << payload.size()
                          << " wire_bytes=" << pending_it->second.wire_bytes.size()
                          << " fin=" << (is_final_in_subgroup ? 1 : 0)
                          << std::endl;
                trace_csv_write_enqueue(send_seq,
                                        now_ms,
                                        object,
                                        stream_id,
                                        opened_stream,
                                        payload.size(),
                                        pending_it->second.wire_bytes.size(),
                                        is_final_in_subgroup);
            }
        } else if (pending_it->second.object_id != object.object_id) {
            return {TransportStatus::failure(
                        "attempted a later object while its subgroup predecessor is blocked"),
                    ServeDisposition::kSkipped};
        }

        auto stream_it = streams_.find(key);
        if (stream_it == streams_.end()) {
            pending_objects_.erase(key);
            last_skip_reason_ = is_closed(key) ? closed_reason(key) : SkipReason::kOther;
            return {TransportStatus::success(), ServeDisposition::kSkipped};
        }
        stream_it->second.transport_priority = transport_priority;
        pending_it->second.options.transport_priority = transport_priority;
        const std::uint64_t stream_id = stream_it->second.stream_id;
        const ObjectWriteOptions options = pending_it->second.options;
        if (deadline_reached(read_now(now_function),
                             options.object_deadline,
                             options.subgroup_deadline)) {
            last_skip_reason_ = SkipReason::kDeliveryTimeout;
            const bool completion_recorded = close_subgroup(key);
            const TransportStatus reset_status =
                transport.reset_stream(stream_id, kDeliveryTimeoutErrorCode);
            if (!reset_status.ok) {
                return {reset_status, ServeDisposition::kSkipped};
            }
            if (!completion_recorded) {
                return {completion_history_status(),
                        ServeDisposition::kSkipped};
            }
            return {reset_status, ServeDisposition::kSkipped};
        }

        const ObjectWriteResult result = transport.try_write_object(
            stream_id,
            pending_it->second.wire_bytes,
            pending_it->second.fin,
            options);
        if (result.disposition == ObjectWriteDisposition::kWouldBlock) {
            if (trace_enabled()) {
                std::cerr << "[moqt-session] wouldblock stream=" << stream_id
                          << " send_seq=" << send_seq
                          << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                          << " track=" << object.track_name
                          << " group=" << object.group_id
                          << " subgroup=" << object.subgroup_id
                          << " object=" << object.object_id
                          << " wire_bytes=" << pending_it->second.wire_bytes.size()
                          << std::endl;
            }
            return {TransportStatus::success(), ServeDisposition::kWouldBlock};
        }
        if (result.disposition == ObjectWriteDisposition::kFailed) {
            observe_transport_stream_state(transport);
            if (is_closed(key)) {
                last_skip_reason_ = closed_reason(key);
                return {TransportStatus::success(), ServeDisposition::kSkipped};
            }
            return {TransportStatus::failure(
                        result.message.empty() ? "transport object admission failed"
                                               : result.message),
                    ServeDisposition::kSkipped};
        }

        const std::uint64_t object_id = pending_it->second.object_id;
        const bool fin = pending_it->second.fin;
        pending_objects_.erase(pending_it);
        if (fin) {
            if (!close_subgroup(key)) {
                return {completion_history_status(),
                        ServeDisposition::kSkipped};
            }
        } else {
            stream_it = streams_.find(key);
            if (stream_it != streams_.end()) {
                stream_it->second.last_object_id = object_id;
            }
        }
        return {TransportStatus::success(), ServeDisposition::kAccepted};
    }

    // Why the last try_serve() that skipped its Object did so.
    SkipReason last_skip_reason() const { return last_skip_reason_; }
    std::uint64_t stream_count() const { return stream_count_; }
    // Completed, reset, or stopped by the peer: nothing more goes on it.
    bool subgroup_closed(std::uint64_t group_id, std::uint64_t subgroup_id) const {
        return is_closed(Key{group_id, subgroup_id});
    }

    // REQUEST_UPDATE can remove an object while it is still owned entirely by
    // this sender after a would-block result. No transport bytes were accepted,
    // so discard only that pending record and retain any earlier accepted
    // objects on the subgroup stream.
    void discard_unadmitted(std::uint64_t group_id,
                            std::uint64_t subgroup_id,
                            std::uint64_t object_id) {
        const Key key{group_id, subgroup_id};
        const auto pending_it = pending_objects_.find(key);
        if (pending_it == pending_objects_.end() ||
            pending_it->second.object_id != object_id) {
            return;
        }
        pending_objects_.erase(pending_it);

        const auto stream_it = streams_.find(key);
        if (stream_it == streams_.end() || stream_it->second.last_object_id.has_value()) {
            return;
        }
        stream_keys_.erase(stream_it->second.stream_id);
        streams_.erase(stream_it);
        if (stream_count_ != 0) {
            --stream_count_;
        }
    }

    void refresh_unadmitted_deadlines(
        std::uint64_t group_id,
        std::uint64_t subgroup_id,
        std::uint64_t object_id,
        const std::optional<std::chrono::steady_clock::time_point>&
            object_deadline,
        const std::optional<std::chrono::steady_clock::time_point>&
            subgroup_deadline) {
        const Key key{group_id, subgroup_id};
        const auto pending_it = pending_objects_.find(key);
        if (pending_it == pending_objects_.end() ||
            pending_it->second.object_id != object_id) {
            return;
        }
        pending_it->second.options.object_deadline = object_deadline;
        pending_it->second.options.subgroup_deadline = subgroup_deadline;
    }

    // Retires a peer-stopped stream only when this sender owns it. The caller
    // acknowledges the transport event after checking every independent
    // sender, so sender iteration order cannot steal an event.
    bool retire_peer_stopped_stream(PublisherTransport& transport,
                                    std::uint64_t stream_id) {
        if (!transport.media_stream_peer_stopped(stream_id)) {
            return false;
        }
        return retire_transport_stream(
            stream_id,
            true,
            transport.media_stream_expired(stream_id));
    }

    // Mirrors peer-stop retirement, but expiry is permanently terminal for
    // the subgroup and therefore never enters the draft-18 renewable set.
    bool retire_expired_stream(PublisherTransport& transport,
                               std::uint64_t stream_id) {
        if (!transport.media_stream_expired(stream_id)) {
            return false;
        }
        return retire_transport_stream(stream_id, false, true);
    }

    TransportStatus completion_history_status() const {
        if (completion_history_exhausted_) {
            return TransportStatus::failure(
                "subgroup completion history exceeded bounded sparse range capacity");
        }
        return TransportStatus::success();
    }

    void renew_peer_stopped_subgroups(PublisherTransport& transport) {
        observe_transport_stream_state(transport);
        peer_stopped_subgroups_.clear();
        note_completion_storage();
    }

    TransportStatus cancel_all_open_subgroups(PublisherTransport& transport,
                                              std::uint64_t error_code) {
        observe_transport_stream_state(transport);
        const std::vector<std::pair<Key, OpenStream>> open_streams(
            streams_.begin(), streams_.end());
        TransportStatus first_failure = TransportStatus::success();
        for (const auto& [key, stream] : open_streams) {
            if (!close_subgroup(key) && first_failure.ok) {
                first_failure = completion_history_status();
            }
            const TransportStatus reset_status =
                transport.reset_stream(stream.stream_id, error_code);
            if (!reset_status.ok && first_failure.ok) {
                first_failure = reset_status;
            }
        }
        return first_failure;
    }

    // FIN all currently open streams (used when transitioning to a new group).
    TransportStatus finish_group(PublisherTransport& transport) {
        return finish_group(transport,
                            openmoq::publisher::DraftVersion::kDraft14,
                            {},
                            steady_now_function());
    }

    TransportStatus finish_group(PublisherTransport& transport,
                                 openmoq::publisher::DraftVersion draft,
                                 DeliveryTimeouts delivery_timeouts,
                                 const NowFunction& now_function,
                                 const std::function<TransportStatus()>&
                                     resource_status = {}) {
        delivery_timeouts = timeouts_for_draft(draft, delivery_timeouts);
        const auto subgroup_deadline =
            deadline_after(read_now(now_function), delivery_timeouts.subgroup_ms);
        observe_transport_stream_state(transport);
        const TransportStatus history_status = completion_history_status();
        if (!history_status.ok) {
            return history_status;
        }
        const std::vector<std::pair<Key, OpenStream>> open_streams(streams_.begin(), streams_.end());
        for (const auto& [key, stream] : open_streams) {
            if (is_closed(key)) {
                continue;
            }
            pending_objects_.erase(key);

            while (true) {
                if (resource_status) {
                    const TransportStatus status = resource_status();
                    if (!status.ok) {
                        return status;
                    }
                    // The callback can end the subgroup, for example on a
                    // reset after its subscription ended.
                    if (is_closed(key)) {
                        break;
                    }
                }
                if (deadline_reached(read_now(now_function), std::nullopt, subgroup_deadline)) {
                    const std::uint64_t stream_id = stream.stream_id;
                    const bool completion_recorded = close_subgroup(key);
                    const TransportStatus status =
                        transport.reset_stream(stream_id, kDeliveryTimeoutErrorCode);
                    if (!status.ok) {
                        return status;
                    }
                    if (!completion_recorded) {
                        return completion_history_status();
                    }
                    break;
                }
                ObjectWriteResult result = transport.try_write_object(
                    stream.stream_id,
                    {},
                    true,
                    ObjectWriteOptions{
                        .transport_priority = stream.transport_priority,
                        .object_deadline = std::nullopt,
                        .subgroup_deadline = subgroup_deadline,
                    });
                if (result.disposition == ObjectWriteDisposition::kFailed) {
                    observe_transport_stream_state(transport);
                    if (is_closed(key)) {
                        break;
                    }
                    return TransportStatus::failure(
                        result.message.empty() ? "transport subgroup FIN admission failed"
                                               : result.message);
                }
                if (result.disposition == ObjectWriteDisposition::kAccepted) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!close_subgroup(key)) {
                return completion_history_status();
            }
        }
        streams_.clear();
        stream_keys_.clear();
        pending_objects_.clear();
        return TransportStatus::success();
    }

private:
    struct Key {
        std::uint64_t group_id;
        std::uint64_t subgroup_id;
        friend bool operator<(const Key& a, const Key& b) {
            return std::tie(a.group_id, a.subgroup_id) < std::tie(b.group_id, b.subgroup_id);
        }
    };
    struct OpenStream {
        std::uint64_t stream_id;
        std::optional<std::uint64_t> last_object_id;
        std::uint8_t transport_priority;
        bool properties_present = false;
    };
    struct PendingObject {
        std::uint64_t object_id;
        std::vector<std::uint8_t> wire_bytes;
        bool fin;
        ObjectWriteOptions options;
    };

    bool is_closed(const Key& key) const {
        return closed_subgroups_.contains(key.group_id, key.subgroup_id) ||
               peer_stopped_subgroups_.contains(key.group_id,
                                                 key.subgroup_id);
    }

    SkipReason closed_reason(const Key& key) const {
        return peer_stopped_subgroups_.contains(key.group_id, key.subgroup_id) ? SkipReason::kPeerStopSending
                                                                                : SkipReason::kSubgroupClosed;
    }

    void note_completion_storage() const {
        priority_scheduler_internal::note_subgroup_completion_storage(
            closed_subgroups_.storage_entry_count() +
            peer_stopped_subgroups_.storage_entry_count());
    }

    bool record_permanent_completion(const Key& key) {
        const bool recorded =
            closed_subgroups_.insert(key.group_id, key.subgroup_id);
        if (!recorded) {
            completion_history_exhausted_ = true;
        }
        note_completion_storage();
        return recorded;
    }

    bool record_peer_stopped_completion(const Key& key) {
        const bool recorded =
            peer_stopped_subgroups_.insert(key.group_id, key.subgroup_id);
        if (!recorded) {
            completion_history_exhausted_ = true;
        }
        note_completion_storage();
        return recorded;
    }

    bool close_subgroup(const Key& key) {
        const auto stream_it = streams_.find(key);
        if (stream_it != streams_.end()) {
            stream_keys_.erase(stream_it->second.stream_id);
            streams_.erase(stream_it);
        }
        pending_objects_.erase(key);
        return record_permanent_completion(key);
    }

    bool retire_transport_stream(std::uint64_t stream_id,
                                 bool peer_stopped,
                                 bool expired) {
        const auto key_it = stream_keys_.find(stream_id);
        if (key_it == stream_keys_.end()) {
            return false;
        }
        const Key key = key_it->second;
        const auto stream_it = streams_.find(key);
        if (stream_it != streams_.end() &&
            stream_it->second.stream_id == stream_id) {
            streams_.erase(stream_it);
        }
        pending_objects_.erase(key);
        if (peer_stopped && !expired) {
            static_cast<void>(record_peer_stopped_completion(key));
        } else {
            static_cast<void>(record_permanent_completion(key));
        }
        stream_keys_.erase(key_it);
        return true;
    }

    void observe_transport_stream_state(PublisherTransport& transport) {
        std::vector<std::uint64_t> changed_stream_ids;
        changed_stream_ids.reserve(stream_keys_.size());
        for (const auto& [stream_id, key] : stream_keys_) {
            static_cast<void>(key);
            const bool expired = transport.media_stream_expired(stream_id);
            const bool peer_stopped =
                transport.media_stream_peer_stopped(stream_id);
            if (expired || peer_stopped) {
                changed_stream_ids.push_back(stream_id);
            }
        }
        for (const std::uint64_t stream_id : changed_stream_ids) {
            const bool expired = transport.media_stream_expired(stream_id);
            const bool peer_stopped =
                transport.media_stream_peer_stopped(stream_id);
            retire_transport_stream(stream_id, peer_stopped, expired);
            if (expired) {
                transport.acknowledge_media_stream_expired(stream_id);
            }
            if (peer_stopped) {
                transport.acknowledge_media_stream_peer_stopped(stream_id);
            }
        }
    }

    std::map<Key, OpenStream> streams_;
    std::map<Key, PendingObject> pending_objects_;
    std::map<std::uint64_t, Key> stream_keys_;
    BoundedSubgroupCompletionTracker closed_subgroups_;
    BoundedSubgroupCompletionTracker peer_stopped_subgroups_;
    bool completion_history_exhausted_ = false;
    std::uint64_t stream_count_ = 0;
    SkipReason last_skip_reason_ = SkipReason::kOther;
};

// A QUIC stream ID with bit 0x2 clear is bidirectional: a request stream.
// Media subgroup streams are unidirectional.
bool is_request_stream(std::uint64_t stream_id) {
    return (stream_id & 0x2ULL) == 0;
}

// Retires and acknowledges peer STOP_SENDING on media streams. A STOP_SENDING
// on a request stream ends that request (draft 18 §5.1.1), so it is left
// queued for end_peer_stopped_subscriptions() unless include_request_streams
// drains everything, as close() does.
template <typename VisitSenders>
[[nodiscard]] TransportStatus dispatch_peer_stopped_media_streams(
    PublisherTransport& transport,
    VisitSenders&& visit_senders,
    bool include_request_streams = false) {
    for (const std::uint64_t stream_id :
         transport.media_stream_expiry_events()) {
        bool owned = false;
        visit_senders([&](SubgroupSenderState& sender) {
            if (!owned) {
                owned = sender.retire_expired_stream(transport, stream_id);
            }
        });
        // Expiry is permanently terminal. An ownerless entry raced after FIN
        // and is still safe to release after every sender saw the snapshot.
        transport.acknowledge_media_stream_expired(stream_id);
    }
    for (const std::uint64_t stream_id :
         transport.media_stream_peer_stop_events()) {
        // A stop on a request (bidirectional) stream ends its subscription.
        if ((stream_id & 0x2ULL) == 0 && !include_request_streams) {
            continue;
        }
        if (const auto code = transport.media_stream_peer_stop_error(stream_id)) {
            std::cerr << "[moqt-session] peer STOP_SENDING stream=" << stream_id << " code="
                      << describe_stream_reset_code(*code) << '\n';
        }
        bool owned = false;
        visit_senders([&](SubgroupSenderState& sender) {
            if (!owned) {
                owned = sender.retire_peer_stopped_stream(transport,
                                                          stream_id);
            }
        });
        // No owner means the stream was already retired, most commonly by an
        // accepted FIN. It is safe to release only after every sender had the
        // opportunity to claim the stable snapshot entry.
        transport.acknowledge_media_stream_peer_stopped(stream_id);
    }

    TransportStatus terminal_status = TransportStatus::success();
    visit_senders([&](SubgroupSenderState& sender) {
        const TransportStatus sender_status =
            sender.completion_history_status();
        if (terminal_status.ok && !sender_status.ok) {
            terminal_status = sender_status;
        }
    });
    return terminal_status;
}

[[nodiscard]] TransportStatus dispatch_peer_stopped_media_streams(
    PublisherTransport& transport,
    std::map<std::uint64_t, ActiveSubscription>& active_subscriptions) {
    return dispatch_peer_stopped_media_streams(
        transport,
        [&](const auto& visit) {
            for (auto& [request_id, active] : active_subscriptions) {
                static_cast<void>(request_id);
                visit(*active.sender);
            }
        });
}

[[nodiscard]] TransportStatus dispatch_peer_stopped_media_streams(
    PublisherTransport& transport,
    std::map<std::string, SubgroupSenderState>& sender_by_track) {
    return dispatch_peer_stopped_media_streams(
        transport,
        [&](const auto& visit) {
            for (auto& [track_name, sender] : sender_by_track) {
                static_cast<void>(track_name);
                visit(sender);
            }
        });
}

[[nodiscard]] TransportStatus acknowledge_ownerless_peer_stopped_media_streams(
    PublisherTransport& transport) {
    return dispatch_peer_stopped_media_streams(
        transport, [](const auto&) {}, true);
}

template <typename SenderMap>
[[nodiscard]] TransportStatus finish_after_media_event_dispatch(
    PublisherTransport& transport,
    SenderMap& senders,
    TransportStatus operation_status) {
    const TransportStatus event_status =
        dispatch_peer_stopped_media_streams(transport, senders);
    return operation_status.ok ? event_status : operation_status;
}

std::uint64_t live_srt_resource_reset_code(
    openmoq::publisher::DraftVersion draft) {
    return uses_request_streams(draft) ? 0x05 : 0x01;
}

struct LiveSrtSchedulingOptions {
    DeliveryTimeouts delivery_timeouts;
    SubgroupSenderState::SchedulingPriority priority;
};

openmoq::publisher::LiveMediaAdmission admit_live_srt_fragment(
    LiveSrtQueueAdapter& queue,
    openmoq::publisher::MediaFragment fragment,
    const NowFunction& now_function) {
    const auto available_at = read_now(now_function);
    const auto available_us =
        std::chrono::duration_cast<std::chrono::microseconds>(
            available_at.time_since_epoch())
            .count();
    fragment.creation_time_us =
        available_us <= 0
            ? 0
            : static_cast<std::uint64_t>(available_us);
    return queue.admit(std::move(fragment));
}

std::chrono::steady_clock::time_point live_srt_fragment_available_at(
    const openmoq::publisher::MediaFragment& fragment) {
    return std::chrono::steady_clock::time_point{
        std::chrono::microseconds(fragment.creation_time_us)};
}

TransportStatus append_control_stream_bytes_nonblocking(
    PublisherTransport& transport,
    std::uint64_t control_stream_id,
    std::vector<std::uint8_t>& pending_bytes,
    bool* stream_fin = nullptr) {
    std::vector<std::uint8_t> chunk;
    bool fin = false;
    const TransportStatus status = transport.read_stream(
        control_stream_id, chunk, fin, std::chrono::milliseconds(0));
    if (!status.ok) {
        if (status.message == "timed out waiting for stream data") {
            return TransportStatus::success();
        }
        return status;
    }
    pending_bytes.insert(
        pending_bytes.end(), chunk.begin(), chunk.end());
    if (stream_fin != nullptr) {
        *stream_fin = fin;
    }
    return TransportStatus::success();
}

bool is_live_srt_resource_limit(const TransportStatus& status) {
    return !status.ok &&
           status.message == kLiveSrtResourceLimitDiagnostic;
}

TransportStatus terminate_live_srt_resource_limit(
    PublisherTransport& transport,
    openmoq::publisher::DraftVersion draft,
    std::uint64_t control_stream_id,
    const std::map<std::uint64_t, SubscribeMessage>& active_subscriptions,
    const std::map<std::uint64_t, std::uint64_t>& subscription_stream_ids,
    std::map<std::string, SubgroupSenderState>& sender_by_track,
    TransportStatus resource_status) {
    const std::uint64_t reset_code = live_srt_resource_reset_code(draft);
    bool all_subgroups_reset = true;
    for (auto& [track_name, sender] : sender_by_track) {
        static_cast<void>(track_name);
        const TransportStatus reset_status =
            sender.cancel_all_open_subgroups(transport, reset_code);
        if (!reset_status.ok) {
            all_subgroups_reset = false;
            std::cerr << "[moqt-session] warning: failed to reset live SRT "
                         "subgroup after resource overflow: "
                      << reset_status.message << '\n';
        }
    }

    // PUBLISH_DONE promises that all streams belonging to this request have
    // been closed. If any required reset failed, keep the stable resource
    // diagnostic but do not make that false wire-level promise. Every sender
    // above is still attempted so one failed reset cannot strand later ones.
    if (!all_subgroups_reset) {
        return resource_status;
    }

    const std::uint64_t too_far_behind =
        is_draft18_or_later(draft) ? 0x05 : 0x06;
    for (const auto& [request_id, subscribe] : active_subscriptions) {
        if (subscribe.track_name == "catalog") {
            continue;
        }
        const auto sender_it = sender_by_track.find(subscribe.track_name);
        if (sender_it == sender_by_track.end()) {
            continue;
        }
        std::uint64_t response_stream_id = control_stream_id;
        if (uses_request_streams(draft)) {
            const auto stream_it = subscription_stream_ids.find(request_id);
            if (stream_it == subscription_stream_ids.end()) {
                std::cerr << "[moqt-session] warning: missing retained "
                             "SUBSCRIBE stream for resource PUBLISH_DONE\n";
                continue;
            }
            response_stream_id = stream_it->second;
        }
        const TransportStatus done_status = transport.write_stream(
            response_stream_id,
            encode_publish_done_message(
                draft,
                request_id,
                sender_it->second.stream_count(),
                too_far_behind,
                "subscriber exceeded publisher resource limit"),
            uses_request_streams(draft));
        if (!done_status.ok) {
            std::cerr << "[moqt-session] warning: failed to send live SRT "
                         "resource PUBLISH_DONE: "
                      << done_status.message << '\n';
        }
    }
    return resource_status;
}

TransportStatus serve_live_srt_object_until_admitted(
    PublisherTransport& transport,
    LiveSrtQueueAdapter& queue,
    SubgroupSenderState& sender,
    openmoq::publisher::DraftVersion draft,
    std::uint64_t track_alias,
    std::uint64_t send_seq,
    const openmoq::publisher::CmsfObject& object,
    std::span<const std::uint8_t> payload,
    std::chrono::steady_clock::time_point object_available_at,
    const NowFunction& now_function,
    const std::function<LiveSrtSchedulingOptions()>& scheduling_options,
    const std::function<TransportStatus()>& poll_control,
    const std::function<bool()>& remains_eligible,
    bool* published,
    bool is_final_in_subgroup = false) {
    if (published != nullptr) {
        *published = false;
    }
    const auto resource_status = [&]() {
        return queue.publishing_status(TransportStatus::success());
    };
    while (true) {
        const LiveSrtSchedulingOptions current = scheduling_options();
        const DeliveryTimeouts effective_timeouts =
            timeouts_for_draft(draft, current.delivery_timeouts);
        const ObjectWriteOptions prepared_options{
            .transport_priority = 255,
            .object_deadline = deadline_after(
                object_available_at, effective_timeouts.object_ms),
            // As in try_serve: only the object that ends the subgroup
            // carries the subgroup deadline.
            .subgroup_deadline = is_final_in_subgroup
                                     ? deadline_after(object_available_at,
                                                      effective_timeouts.subgroup_ms)
                                     : std::nullopt,
        };
        sender.refresh_unadmitted_deadlines(
            object.group_id,
            object.subgroup_id,
            object.object_id,
            prepared_options.object_deadline,
            prepared_options.subgroup_deadline);
        const SubgroupSenderState::ServeResult result = sender.try_serve(
            transport,
            draft,
            track_alias,
            send_seq,
            object,
            true,
            is_final_in_subgroup,
            payload,
            current.delivery_timeouts,
            now_function,
            current.priority,
            prepared_options);
        if (!result.status.ok) {
            return result.status;
        }
        if (result.disposition !=
            SubgroupSenderState::ServeDisposition::kWouldBlock) {
            if (published != nullptr) {
                *published = result.disposition ==
                             SubgroupSenderState::ServeDisposition::kAccepted;
            }
            const TransportStatus status = resource_status();
            if (!status.ok) {
                return status;
            }
            return result.status;
        }

        TransportStatus status = resource_status();
        if (!status.ok) {
            return status;
        }
        status = poll_control();
        if (!status.ok) {
            return status;
        }
        status = resource_status();
        if (!status.ok) {
            return status;
        }
        if (!remains_eligible()) {
            sender.discard_unadmitted(
                object.group_id, object.subgroup_id, object.object_id);
            return TransportStatus::success();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

class LiveSrtPublishFlow {
public:
    using ProcessControlMessages =
        std::function<std::pair<TransportStatus, std::size_t>()>;

    LiveSrtPublishFlow(
        PublisherTransport& transport,
        openmoq::publisher::DraftVersion draft,
        std::uint64_t control_stream_id,
        LiveSrtQueueAdapter& queue,
        std::vector<std::uint8_t>& pending_control_bytes,
        bool& control_fin,
        ProcessControlMessages& process_control_messages,
        std::map<std::uint64_t, SubscribeMessage>& active_subscriptions,
        std::map<std::uint64_t, std::uint64_t>& subscription_stream_ids,
        std::map<std::string, SubgroupSenderState>& sender_by_track,
        const NowFunction& now_function)
        : transport_(transport),
          draft_(draft),
          control_stream_id_(control_stream_id),
          queue_(queue),
          pending_control_bytes_(pending_control_bytes),
          control_fin_(control_fin),
          process_control_messages_(process_control_messages),
          active_subscriptions_(active_subscriptions),
          subscription_stream_ids_(subscription_stream_ids),
          sender_by_track_(sender_by_track),
          now_function_(now_function) {}

    TransportStatus publishing_status(TransportStatus status) const {
        status = queue_.publishing_status(std::move(status));
        return finish_after_media_event_dispatch(
            transport_, sender_by_track_, std::move(status));
    }

    TransportStatus poll_control() {
        if (!process_control_messages_) {
            return TransportStatus::failure(
                "live SRT control poll unavailable");
        }
        if (draft_ == openmoq::publisher::DraftVersion::kDraft16) {
            const TransportStatus read_status =
                append_control_stream_bytes_nonblocking(
                    transport_,
                    control_stream_id_,
                    pending_control_bytes_,
                    &control_fin_);
            if (!read_status.ok) {
                return read_status;
            }
        }
        auto [control_status, new_subscriptions] =
            process_control_messages_();
        static_cast<void>(new_subscriptions);
        return control_status;
    }

    TransportStatus serve_object(
        SubgroupSenderState& sender,
        std::uint64_t track_alias,
        std::uint64_t send_seq,
        const openmoq::publisher::CmsfObject& object,
        std::span<const std::uint8_t> payload,
        std::chrono::steady_clock::time_point object_available_at,
        const std::function<LiveSrtSchedulingOptions()>&
            scheduling_options,
        const std::function<bool()>& remains_eligible,
        bool* published,
        bool is_final_in_subgroup = false) {
        return serve_live_srt_object_until_admitted(
            transport_,
            queue_,
            sender,
            draft_,
            track_alias,
            send_seq,
            object,
            payload,
            object_available_at,
            now_function_,
            scheduling_options,
            [this]() { return poll_control(); },
            remains_eligible,
            published,
            is_final_in_subgroup);
    }

    TransportStatus finish_group(
        SubgroupSenderState& sender,
        DeliveryTimeouts delivery_timeouts,
        const std::function<void()>& before_resource_check = {}) {
        return sender.finish_group(
            transport_,
            draft_,
            delivery_timeouts,
            now_function_,
            [&]() {
                if (before_resource_check) {
                    before_resource_check();
                }
                return publishing_status(TransportStatus::success());
            });
    }

    TransportStatus terminate_resource(TransportStatus status) {
        return terminate_live_srt_resource_limit(
            transport_,
            draft_,
            control_stream_id_,
            active_subscriptions_,
            subscription_stream_ids_,
            sender_by_track_,
            std::move(status));
    }

private:
    PublisherTransport& transport_;
    openmoq::publisher::DraftVersion draft_;
    std::uint64_t control_stream_id_;
    LiveSrtQueueAdapter& queue_;
    std::vector<std::uint8_t>& pending_control_bytes_;
    bool& control_fin_;
    ProcessControlMessages& process_control_messages_;
    std::map<std::uint64_t, SubscribeMessage>& active_subscriptions_;
    std::map<std::uint64_t, std::uint64_t>& subscription_stream_ids_;
    std::map<std::string, SubgroupSenderState>& sender_by_track_;
    const NowFunction& now_function_;
};

TransportStatus finalize_subscription(PublisherTransport& transport,
                                      openmoq::publisher::DraftVersion draft,
                                      std::uint64_t response_stream_id,
                                      std::uint64_t request_id,
                                      std::uint64_t stream_count,
                                      std::set<std::uint64_t>& completed_request_ids,
                                      std::uint64_t status_code = 0x2,
                                      std::string_view reason = {}) {
    const TransportStatus write_status = transport.write_stream(
        response_stream_id,
        encode_publish_done_message(
            draft, request_id, stream_count, status_code, reason),
        // Draft 23 section 3.1 / 6.4.2.2: PUBLISH_DONE ends the request stream, so a
        // request-stream draft finishes it. Earlier drafts share the control stream.
        uses_request_streams(draft));
    if (!write_status.ok) {
        return write_status;
    }
    completed_request_ids.insert(request_id);
    return TransportStatus::success();
}

TransportStatus write_publish_done_for_request(PublisherTransport& transport,
                                               openmoq::publisher::DraftVersion draft,
                                               std::uint64_t control_stream_id,
                                               const std::map<std::uint64_t, std::uint64_t>& publish_stream_ids,
                                               std::uint64_t request_id,
                                               std::uint64_t stream_count,
                                               std::uint64_t status_code = 0x2,
                                               std::string_view reason = {}) {
    std::uint64_t response_stream_id = control_stream_id;
    if (uses_request_streams(draft)) {
        const auto stream_it = publish_stream_ids.find(request_id);
        if (stream_it == publish_stream_ids.end()) {
            return TransportStatus::failure("missing draft-18 publish request stream");
        }
        response_stream_id = stream_it->second;
    }
    return transport.write_stream(response_stream_id,
                                  encode_publish_done_message(draft, request_id, stream_count, status_code, reason),
                                  uses_request_streams(draft));
}

TransportStatus write_namespace_done_for_request(PublisherTransport& transport,
                                                 openmoq::publisher::DraftVersion draft,
                                                 std::uint64_t control_stream_id,
                                                 std::uint64_t namespace_stream_id,
                                                 NamespaceMessage namespace_message) {
    const std::uint64_t response_stream_id =
        uses_request_streams(draft) ? namespace_stream_id : control_stream_id;
    if (uses_request_streams(draft)) {
        return transport.reset_stream(response_stream_id, 0x0);
    }
    return transport.write_stream(response_stream_id, encode_publish_namespace_done_message(namespace_message), false);
}

using TrackAuthorization = std::function<AuthorizationValues(std::string_view)>;

TransportStatus publish_selected_tracks(PublisherTransport& transport,
                                        std::uint64_t control_stream_id,
                                        const openmoq::publisher::PublishPlan& plan,
                                        const LoopState& loop_state,
                                        std::span<const PublishedTrack> tracks,
                                        std::uint64_t peer_max_request_id,
                                        std::string_view track_namespace,
                                        const TrackAuthorization& authorization_token,
                                        bool paced,
                                        std::vector<std::uint8_t>& pending_control_bytes,
                                        std::map<std::uint64_t, std::uint64_t>& publish_stream_ids,
                                        std::map<std::uint64_t, DormantPublishedTrack>* dormant_published_tracks,
                                        std::map<std::uint64_t, std::uint64_t>* request_id_by_track_alias,
                                        const NowFunction& now_function,
                                        std::uint64_t first_request_id = 2,
                                        std::optional<std::uint64_t> subscribe_tracks_request_id = std::nullopt,
                                        const openmoq::publisher::TrackProperties& track_properties = {});

using PublishedObjectSink =
    std::function<void(const std::string&, std::uint64_t group_id, std::uint64_t object_id, std::size_t)>;
using LargestSentLookup =
    std::function<std::optional<std::pair<std::size_t, std::size_t>>(const std::string& track_name)>;

// Draft-18+ SUBSCRIBE_OK LARGEST_OBJECT: "If Objects have been published on
// this Track the Publisher MUST include this parameter" (draft 18 §10.2.11,
// draft 21 §9.20.18, draft 22 §9.20.17). The batch path re-sends its retained
// catalog at its existing Location to each new subscriber, so it omits the
// catalog's Largest Object; otherwise a Next Object filter would exclude that
// re-send. publish_live() and publish_live_objects() send a later subscriber
// a new catalog group instead, so they report it.
std::optional<std::pair<std::size_t, std::size_t>> subscribe_ok_largest(
    openmoq::publisher::DraftVersion draft,
    const std::string& track_name,
    std::optional<std::pair<std::size_t, std::size_t>> largest_sent,
    bool omit_catalog = true) {
    if (!openmoq::publisher::is_draft18_or_later(draft) || (omit_catalog && track_name == "catalog")) {
        return std::nullopt;
    }
    return largest_sent;
}

std::vector<std::uint8_t> encode_subscribe_ok_with_largest(
    openmoq::publisher::DraftVersion draft,
    std::uint64_t request_id,
    std::uint64_t track_alias,
    const std::optional<std::pair<std::size_t, std::size_t>>& largest,
    std::span<const openmoq::publisher::ObjectProperty> track_properties = {}) {
    return encode_subscribe_ok_message(draft,
                                       request_id,
                                       track_alias,
                                       largest ? largest->first : 0,
                                       largest ? largest->second : 0,
                                       largest.has_value(),
                                       track_properties);
}


TransportStatus read_request_stream_message(PublisherTransport& transport,
                                            std::uint64_t request_stream_id,
                                            openmoq::publisher::DraftVersion draft,
                                            std::chrono::milliseconds timeout,
                                            std::vector<std::uint8_t>& message_bytes,
                                            std::vector<std::uint8_t>* trailing_bytes = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    message_bytes.clear();

    while (true) {
        const auto now = std::chrono::steady_clock::now();
        const auto remaining = now < deadline
                                   ? std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                                   : std::chrono::milliseconds(0);
        std::vector<std::uint8_t> chunk;
        bool fin = false;
        const TransportStatus read_status =
            transport.read_stream(request_stream_id, chunk, fin, remaining);
        if (!read_status.ok) {
            return read_status;
        }
        message_bytes.insert(message_bytes.end(), chunk.begin(), chunk.end());

        std::size_t message_size = 0;
        if (const auto length_status = check_control_message_length(transport, draft, message_bytes);
            !length_status.ok) return length_status;
        if (next_control_message(message_bytes, draft, message_size)) {
            if (trailing_bytes != nullptr) {
                trailing_bytes->assign(
                    message_bytes.begin() +
                        static_cast<std::ptrdiff_t>(message_size),
                    message_bytes.end());
            }
            message_bytes.resize(message_size);
            return TransportStatus::success();
        }
        if (fin) {
            return protocol_violation(transport, "request stream closed before a complete message");
        }
    }
}

using LargestObject = std::optional<std::pair<std::size_t, std::size_t>>;

// Drafts 18 and later, section 10.14: TRACK_STATUS is read like a SUBSCRIBE
// that creates no subscription. A track this session publishes gets
// TRACK_STATUS_OK (a REQUEST_OK) with the parameters its SUBSCRIBE_OK would
// carry, which here is LARGEST_OBJECT once the track has objects. Any other
// track gets DOES_NOT_EXIST. The stream ends with a FIN after the answer.
// lookup returns nullopt for a track the session does not publish.
TransportStatus answer_track_status(
    PublisherTransport& transport,
    openmoq::publisher::DraftVersion draft,
    std::uint64_t request_stream_id,
    std::span<const std::uint8_t> message_bytes,
    PeerRequestIdValidator& peer_request_ids,
    std::string_view track_namespace,
    const std::function<std::optional<LargestObject>(const std::string&)>& lookup,
    const openmoq::publisher::TrackProperties& track_properties) {
    SubscribeMessage request;
    if (!decode_track_status_message(message_bytes, draft, request)) {
        return protocol_violation(transport, "received invalid TRACK_STATUS");
    }
    const TransportStatus token_status = authorization_token_status(
        transport, request.malformed_authorization_token, request.authorization_token_cache_overflow,
        request.unknown_authorization_token_alias);
    if (!token_status.ok) return token_status;
    const TransportStatus id_status = peer_request_ids.validate(transport, request.request_id);
    if (!id_status.ok) return id_status;

    std::optional<LargestObject> track;
    if (namespace_matches(request.track_namespace, track_namespace)) {
        track = lookup(request.track_name);
    }
    if (!track.has_value()) {
        return transport.write_stream(
            request_stream_id,
            encode_request_error_message(draft, request.request_id, does_not_exist_request_error_code(draft), 0,
                                         "track does not exist"),
            true);
    }
    // TRACK_STATUS_OK carries the Track Properties the SUBSCRIBE_OK would
    // (draft 18 section 10.14), unless INCLUDE_PROPERTIES asks for none.
    const std::vector<openmoq::publisher::ObjectProperty> properties =
        request.include_properties ? track_properties.signalled(request.track_name)
                                   : std::vector<openmoq::publisher::ObjectProperty>{};
    const LargestObject& largest = *track;
    return transport.write_stream(
        request_stream_id,
        largest ? encode_request_ok_message(draft, request.request_id, largest->first, largest->second, properties)
                : encode_request_ok_message(draft, request.request_id, properties),
        true);
}

struct CatalogFetchObject {
    std::uint64_t group_id = 0;
    std::uint64_t object_id = 0;
    std::vector<std::uint8_t> payload;
    // Matches the catalog track's subgroups, so a relay never sees the same
    // catalog subgroup at two priorities.
    std::uint8_t publisher_priority = 128;
};

// Draft 18 section 10.12: only the latest catalog object is retained, and it
// is served to two kinds of FETCH. A Joining FETCH (10.12.2) gives a late
// catalog subscriber the catalog object it missed (MSF section 5). A
// standalone FETCH of the catalog gives it to a relay whose cached copy has
// expired, as the relay asks with a standalone FETCH. Every other fetch is
// declined with NOT_SUPPORTED. joined_track maps a Joining Request ID to the
// track of a subscription this session accepted, or nullopt for an unknown
// ID. A subscription that has already completed still counts, since the fetch
// reaches the publisher after the catalog object has been sent on it.
TransportStatus answer_catalog_fetch(
    PublisherTransport& transport,
    openmoq::publisher::DraftVersion draft,
    std::uint64_t request_stream_id,
    std::span<const std::uint8_t> message_bytes,
    PeerRequestIdValidator& peer_request_ids,
    std::string_view track_namespace,
    const std::function<std::optional<std::string>(std::uint64_t)>& joined_track,
    const std::function<std::vector<CatalogFetchObject>()>& catalog_objects) {
    FetchMessage fetch;
    if (!decode_fetch_message(message_bytes, draft, fetch)) {
        return protocol_violation(transport, "received invalid FETCH");
    }
    const TransportStatus token_status = authorization_token_status(
        transport, fetch.malformed_authorization_token, fetch.authorization_token_cache_overflow,
        fetch.unknown_authorization_token_alias);
    if (!token_status.ok) return token_status;
    const TransportStatus id_status = peer_request_ids.validate(transport, fetch.request_id);
    if (!id_status.ok) return id_status;

    const auto reject = [&](std::uint64_t code, std::string_view reason) {
        return transport.write_stream(
            request_stream_id, encode_request_error_message(draft, fetch.request_id, code, 0, reason), true);
    };
    constexpr std::uint64_t kInvalidRange = 0x11;
    constexpr std::uint64_t kInvalidJoiningRequestId = 0x32;
    const bool standalone = fetch.fetch_type == 0x1;
    if (standalone) {
        if (!namespace_matches(fetch.track_namespace, track_namespace) || fetch.track_name != "catalog") {
            return reject(kRequestErrorNotSupported, "standalone FETCH is only served for the catalog");
        }
        // A range that holds no Object: empty or inverted. End is the last
        // Object plus 1, except that an End Object of 0 requests the whole End
        // Group, so {G, 0}..{G, 0} is valid.
        const bool inverted = fetch.end_object == 0
                                  ? fetch.start_group > fetch.end_group
                                  : std::make_pair(fetch.start_group, fetch.start_object) >=
                                        std::make_pair(fetch.end_group, fetch.end_object);
        if (inverted) {
            return reject(kInvalidRange, "fetch range is empty or inverted");
        }
    } else {
        const std::optional<std::string> track = joined_track(fetch.joining_request_id);
        if (!track.has_value()) {
            return reject(kInvalidJoiningRequestId, "unknown joining request id");
        }
        if (*track != "catalog") {
            return reject(kRequestErrorNotSupported, "joining FETCH is only served for the catalog");
        }
    }
    const std::vector<CatalogFetchObject> retained = catalog_objects();
    if (retained.empty()) {
        return reject(kInvalidRange, "no objects published");
    }
    // The Objects to send, oldest first: for a standalone FETCH every retained
    // one its range holds, since an Object left out of the response is read as
    // not existing (draft 18 section 10.12.3). The session keeps the catalog
    // object sent before the latest too, since a SUBSCRIBE_OK may have reported
    // it as the Largest Object just before the latest went out. A Joining FETCH
    // is served the latest.
    const CatalogFetchObject& latest = retained.back();
    std::vector<const CatalogFetchObject*> selected;
    if (standalone) {
        for (const CatalogFetchObject& candidate : retained) {
            const auto at = std::make_pair(candidate.group_id, candidate.object_id);
            const bool from = std::make_pair(fetch.start_group, fetch.start_object) <= at;
            const bool to = fetch.end_object == 0 ? candidate.group_id <= fetch.end_group
                                                  : at < std::make_pair(fetch.end_group, fetch.end_object);
            if (from && to) selected.push_back(&candidate);
        }
        if (selected.empty()) {
            // A range that holds no retained Object either starts past the
            // latest or ends before it.
            if (std::make_pair(fetch.start_group, fetch.start_object) >
                std::make_pair(latest.group_id, latest.object_id)) {
                return reject(kInvalidRange, "fetch start is past the largest object");
            }
            return reject(kRequestErrorNotSupported, "only the latest catalog objects are retained");
        }
    } else {
        // Relative: start group = Joining Location.Group - Joining Start;
        // absolute: Joining Start itself. Either way the range ends at the
        // Joining Location, the catalog object, so it is served unless the
        // start lies past it.
        if (fetch.joining_start > latest.group_id) {
            return reject(kInvalidRange, "joining start is past the largest object");
        }
        selected.push_back(&latest);
    }
    const CatalogFetchObject& largest = *selected.back();
    // Groups go in the requested order; Objects within a Group stay ascending.
    const bool descending = fetch.group_order == 0x2;
    if (descending) {
        std::stable_sort(selected.begin(), selected.end(),
                         [](const auto* a, const auto* b) { return a->group_id > b->group_id; });
    }

    std::uint64_t data_stream_id = 0;
    TransportStatus status = transport.open_stream(StreamDirection::kUnidirectional, data_stream_id);
    if (!status.ok) return status;
    std::vector<std::uint8_t> data = encode_fetch_header(draft, fetch.request_id);
    std::optional<FetchObjectPrior> prior;
    for (const CatalogFetchObject* object : selected) {
        const std::vector<std::uint8_t> fetch_object = encode_fetch_object(
            draft, object->group_id, object->object_id, object->publisher_priority, object->payload, prior);
        data.insert(data.end(), fetch_object.begin(), fetch_object.end());
        prior = FetchObjectPrior{object->group_id, object->object_id, descending};
    }
    status = transport.write_stream(data_stream_id, data, true);
    if (!status.ok) return status;
    return transport.write_stream(
        request_stream_id,
        encode_fetch_ok_message(draft, false, static_cast<std::size_t>(largest.group_id),
                                static_cast<std::size_t>(largest.object_id) + 1),
        true);
}

// Draft 16 section 4: a limited endpoint answers a request it does not
// support with NOT_SUPPORTED instead of ignoring it. Draft 16 carries FETCH
// (0x16) and TRACK_STATUS (0xd) on the control stream, with the Request ID
// right after the length.
bool is_draft16_unsupported_request(openmoq::publisher::DraftVersion draft, std::uint64_t message_type) {
    return draft == openmoq::publisher::DraftVersion::kDraft16 && (message_type == 0x16 || message_type == 0x0d);
}

TransportStatus reject_draft16_unsupported_request(PublisherTransport& transport,
                                                   std::uint64_t control_stream_id,
                                                   std::span<const std::uint8_t> message_bytes,
                                                   PeerRequestIdValidator& peer_request_ids) {
    constexpr auto draft = openmoq::publisher::DraftVersion::kDraft16;
    std::size_t offset = 0;
    std::size_t length = 0;
    std::uint64_t type = 0;
    std::uint64_t request_id = 0;
    if (!decode_control_message_header(message_bytes, draft, type, offset, length) ||
        !decode_moqint(message_bytes, offset, draft, request_id)) {
        return protocol_violation(transport, "malformed unsupported request");
    }
    const TransportStatus id_status = peer_request_ids.validate(transport, request_id);
    if (!id_status.ok) return id_status;
    return transport.write_stream(
        control_stream_id,
        encode_request_error_message(draft, request_id, kRequestErrorNotSupported, 0, "request type not supported"),
        false);
}

// Draft 18 section 6.2 (drafts 22 and 23 section 4.1): any publisher MAY send
// PUBLISH_NAMESPACE to a subscriber, and the subscriber answers it with one
// REQUEST_OK or REQUEST_ERROR on its request stream. A relay such as moq-relay
// announces every namespace it holds to each peer unasked. This session takes
// no namespaces: a PUBLISH_NAMESPACE whose framing, Request ID and Track
// Namespace decode is refused and the session goes on. Its parameters are not
// parsed, so one with bad parameters is refused too. Returns nullopt for any
// other stream, so the caller keeps its own handling (a PUBLISH_NAMESPACE that
// fails those checks still closes the session).
std::optional<TransportStatus> refuse_publish_namespace(PublisherTransport& transport,
                                                        openmoq::publisher::DraftVersion draft,
                                                        std::uint64_t request_type,
                                                        std::uint64_t request_stream_id,
                                                        std::span<const std::uint8_t> message_bytes,
                                                        PeerRequestIdValidator& peer_request_ids) {
    constexpr std::uint64_t kPublishNamespaceType = 0x06;
    std::uint64_t request_id = 0;
    if (request_type != kPublishNamespaceType ||
        !decode_publish_namespace_request(message_bytes, draft, request_id)) {
        return std::nullopt;
    }
    const TransportStatus id_status = peer_request_ids.validate(transport, request_id);
    if (!id_status.ok) return id_status;
    return transport.write_stream(
        request_stream_id,
        encode_request_error_message(draft, request_id, kRequestErrorNotSupported, 0,
                                     "publisher does not accept PUBLISH_NAMESPACE"),
        true);
}

// Drafts 18 and later: routes TRACK_STATUS and FETCH. TRACK_STATUS is
// answered on every draft; a FETCH is answered on draft 18 (a Joining or
// standalone FETCH of the catalog) and declined with NOT_SUPPORTED on the
// others.
TransportStatus serve_track_status_or_fetch(
    PublisherTransport& transport,
    openmoq::publisher::DraftVersion draft,
    std::uint64_t request_type,
    std::uint64_t request_stream_id,
    std::span<const std::uint8_t> message_bytes,
    PeerRequestIdValidator& peer_request_ids,
    std::string_view track_namespace,
    const std::function<std::optional<LargestObject>(const std::string&)>& lookup,
    const std::map<std::uint64_t, std::string>& joinable_subscriptions,
    const std::function<std::vector<CatalogFetchObject>()>& catalog_objects,
    const openmoq::publisher::TrackProperties& track_properties) {
    if (request_type == 0x0d) {
        return answer_track_status(transport, draft, request_stream_id, message_bytes, peer_request_ids,
                                   track_namespace, lookup, track_properties);
    }
    if (draft != openmoq::publisher::DraftVersion::kDraft18) {
        return reject_unsupported_request(transport, draft, request_stream_id, message_bytes, peer_request_ids);
    }
    return answer_catalog_fetch(
        transport, draft, request_stream_id, message_bytes, peer_request_ids, track_namespace,
        [&](std::uint64_t request_id) -> std::optional<std::string> {
            const auto it = joinable_subscriptions.find(request_id);
            if (it == joinable_subscriptions.end()) return std::nullopt;
            return it->second;
        },
        catalog_objects);
}

// Draft 18 §5.1.1: a subscriber terminates a subscription by sending
// STOP_SENDING on its request stream, and "The Publisher can destroy
// subscription state as soon as it has received STOP_SENDING". Ends each
// active subscription whose request stream the peer stopped, so a later
// SUBSCRIBE to the same track starts a new subscription instead of failing as
// a DUPLICATE_SUBSCRIPTION (§5.1). Returns the subscriptions it ended. This is
// the only consumer of request-stream stops outside close():
// dispatch_peer_stopped_media_streams() leaves them queued, so a stop is seen
// here however its arrival interleaves with media dispatch.
std::vector<SubscribeMessage> end_peer_stopped_subscriptions(
    PublisherTransport& transport,
    openmoq::publisher::DraftVersion draft,
    std::map<std::uint64_t, SubscribeMessage>& active_subscriptions,
    std::map<std::uint64_t, std::uint64_t>& active_subscription_stream_ids,
    std::map<std::uint64_t, std::vector<std::uint8_t>>& pending_subscription_request_bytes,
    std::set<std::pair<std::vector<std::string>, std::string>>* established_subscription_tracks) {
    std::vector<SubscribeMessage> ended;
    if (!is_draft18_or_later(draft)) {
        return ended;
    }
    for (const std::uint64_t stream_id : transport.media_stream_peer_stop_events()) {
        if (!is_request_stream(stream_id)) {
            continue;
        }
        bool matched = false;
        for (auto it = active_subscription_stream_ids.begin(); it != active_subscription_stream_ids.end();) {
            const auto subscription_it = it->second == stream_id ? active_subscriptions.find(it->first)
                                                                 : active_subscriptions.end();
            if (subscription_it == active_subscriptions.end()) {
                ++it;
                continue;
            }
            const SubscribeMessage& subscription = subscription_it->second;
            matched = true;
            if (const auto code = transport.media_stream_peer_stop_error(stream_id)) {
                std::cerr << "[moqt-session] peer STOP_SENDING stream=" << stream_id << " code="
                          << describe_stream_reset_code(*code) << '\n';
            }
            std::cerr << "[moqt-session] live: subscriber ended subscription track=" << subscription.track_name
                      << " request_id=" << subscription.request_id << " (STOP_SENDING on its request stream)\n";
            if (established_subscription_tracks != nullptr) {
                established_subscription_tracks->erase(
                    std::pair{subscription.track_namespace, subscription.track_name});
            }
            pending_subscription_request_bytes.erase(it->first);
            ended.push_back(subscription);
            active_subscriptions.erase(subscription_it);
            it = active_subscription_stream_ids.erase(it);
        }
        // A stop that matches no subscription stays queued: its SUBSCRIBE may
        // not have been parsed yet, and acknowledging it here would leave that
        // subscription running after the subscriber ended it. close() drains
        // the stops that never match.
        if (matched) {
            transport.acknowledge_media_stream_peer_stopped(stream_id);
        }
    }
    return ended;
}

// Draft 18 §5.1.1: the publisher resets the open subgroup streams of a
// subscription that ended with CANCELLED. Subgroup streams belong to the
// track, so they stay open while another subscription, or auto-forward,
// still forwards it.
TransportStatus cancel_unforwarded_track_subgroups(
    PublisherTransport& transport,
    bool auto_forward,
    const std::set<std::string>& subscribed_tracks,
    std::map<std::string, SubgroupSenderState>& sender_by_track,
    const std::string& track_name) {
    if (auto_forward || subscribed_tracks.contains(track_name)) {
        return TransportStatus::success();
    }
    const auto sender_it = sender_by_track.find(track_name);
    return sender_it == sender_by_track.end()
               ? TransportStatus::success()
               : sender_it->second.cancel_all_open_subgroups(transport, kCancelledErrorCode);
}

template <typename ApplyUpdate>
TransportStatus poll_retained_subscribe_request_updates(
    PublisherTransport& transport,
    openmoq::publisher::DraftVersion draft,
    std::set<std::uint64_t>& request_goaways,
    const std::map<std::uint64_t, SubscribeMessage>& active_subscriptions,
    const std::map<std::uint64_t, std::uint64_t>& request_stream_ids,
    std::map<std::uint64_t, std::vector<std::uint8_t>>& pending_bytes,
    PeerRequestIdValidator& peer_request_ids,
    ApplyUpdate&& apply_update) {
    if (!is_draft18_or_later(draft)) {
        return TransportStatus::success();
    }
    for (const auto& [existing_request_id, subscribe] :
         active_subscriptions) {
        static_cast<void>(subscribe);
        const auto stream_it = request_stream_ids.find(existing_request_id);
        if (stream_it == request_stream_ids.end()) {
            return TransportStatus::failure(
                "missing draft-18 subscriber request stream");
        }
        auto& pending = pending_bytes[existing_request_id];
        bool stream_fin = false;
        while (true) {
            std::size_t message_size = 0;
            if (const auto length_status = check_control_message_length(transport, draft, pending);
                !length_status.ok) return length_status;
            if (next_control_message(pending, draft, message_size)) {
                const std::vector<std::uint8_t> message_bytes(
                    pending.begin(),
                    pending.begin() +
                        static_cast<std::ptrdiff_t>(message_size));
                std::size_t type_offset = 0;
                std::uint64_t type = 0;
                if (decode_moqint(message_bytes, type_offset, draft, type) && type == 0x10) {
                    const auto status =
                        request_goaway(transport, draft, stream_it->second, message_bytes, request_goaways, true);
                    if (!status.ok) return status;
                    pending.erase(pending.begin(), pending.begin() + message_size);
                    continue;
                }
                if (const auto status = unexpected_requester_message(
                        transport, draft, type);
                    !status.ok) {
                    return status;
                }
                RequestUpdateMessage update;
                RequestUpdateDecodeError decode_error =
                    RequestUpdateDecodeError::kNone;
                if (!decode_request_update_message(
                        message_bytes, draft, update, &decode_error)) {
                    return request_update_decode_failure(
                        transport,
                        decode_error,
                        "invalid REQUEST_UPDATE on retained SUBSCRIBE stream");
                }
                if (update.existing_request_id.has_value()) {
                    return protocol_violation(
                        transport,
                        "draft-18 REQUEST_UPDATE carried an existing request id");
                }
                const TransportStatus request_id_status =
                    peer_request_ids.validate(transport, update.request_id);
                if (!request_id_status.ok) {
                    return request_id_status;
                }
                const TransportStatus update_status = apply_update(
                    existing_request_id, stream_it->second, update);
                if (!update_status.ok) {
                    return update_status;
                }
                pending.erase(
                    pending.begin(),
                    pending.begin() +
                        static_cast<std::ptrdiff_t>(message_size));
                continue;
            }

            if (stream_fin) {
                if (pending.empty()) {
                    break;
                }
                return protocol_violation(
                    transport,
                    "truncated REQUEST_UPDATE on retained SUBSCRIBE stream");
            }

            std::vector<std::uint8_t> chunk;
            bool fin = false;
            const TransportStatus read_status = transport.read_stream(
                stream_it->second,
                chunk,
                fin,
                std::chrono::milliseconds(0));
            if (!read_status.ok) {
                if (read_status.message ==
                        "timed out waiting for stream data" ||
                    read_status.message == "no queued read for stream") {
                    break;
                }
                return read_status;
            }
            pending.insert(pending.end(), chunk.begin(), chunk.end());
            stream_fin = fin;
            if (chunk.empty() && !stream_fin) {
                break;
            }
        }
    }
    return TransportStatus::success();
}

template <typename ApplyUpdate, typename OnTerminated>
TransportStatus poll_retained_publish_request_updates(
    PublisherTransport& transport,
    openmoq::publisher::DraftVersion draft,
    std::set<std::uint64_t>& request_goaways,
    const std::map<std::string, std::uint64_t>& request_ids_by_track,
    const std::map<std::uint64_t, std::uint64_t>& request_stream_ids,
    std::map<std::uint64_t, std::vector<std::uint8_t>>& pending_bytes,
    std::set<std::uint64_t>& terminated_request_ids,
    PeerRequestIdValidator& peer_request_ids,
    ApplyUpdate&& apply_update,
    OnTerminated&& on_terminated) {
    if (!is_draft18_or_later(draft)) {
        return TransportStatus::success();
    }
    for (const auto& [track_name, request_id] : request_ids_by_track) {
        if (terminated_request_ids.contains(request_id)) {
            continue;
        }
        const auto stream_it = request_stream_ids.find(request_id);
        if (stream_it == request_stream_ids.end()) {
            return TransportStatus::failure(
                "missing draft-18 publish request stream");
        }
        // The subscriber ends a subscription by sending STOP_SENDING on its
        // request stream, and the publisher MUST then reset the subscription's
        // open streams (draft 22 section 3.1.2; draft 18 section 5.1.1). The
        // stop stays queued on request streams until it is claimed here.
        {
            const auto stops = transport.media_stream_peer_stop_events();
            if (std::find(stops.begin(), stops.end(), stream_it->second) != stops.end()) {
                if (const auto code = transport.media_stream_peer_stop_error(stream_it->second)) {
                    std::cerr << "[moqt-session] peer STOP_SENDING stream=" << stream_it->second << " code="
                              << describe_stream_reset_code(*code) << '\n';
                }
                std::cerr << "[moqt-session] subscriber ended PUBLISH subscription track=" << track_name
                          << " request_id=" << request_id << " (STOP_SENDING on its request stream)\n";
                terminated_request_ids.insert(request_id);
                transport.acknowledge_media_stream_peer_stopped(stream_it->second);
                const TransportStatus stop_status = on_terminated(track_name, request_id, true);
                if (!stop_status.ok) return stop_status;
                continue;
            }
        }
        auto& pending = pending_bytes[request_id];
        bool stream_fin = false;
        while (true) {
            std::size_t message_size = 0;
            if (const auto length_status = check_control_message_length(transport, draft, pending);
                !length_status.ok) return length_status;
            if (next_control_message(pending, draft, message_size)) {
                const std::vector<std::uint8_t> message_bytes(
                    pending.begin(),
                    pending.begin() +
                        static_cast<std::ptrdiff_t>(message_size));
                std::size_t type_offset = 0;
                std::uint64_t type = 0;
                if (decode_moqint(message_bytes, type_offset, draft, type) && type == 0x10) {
                    const auto status =
                        request_goaway(transport, draft, stream_it->second, message_bytes, request_goaways, false);
                    if (!status.ok) return status;
                    pending.erase(pending.begin(), pending.begin() + message_size);
                    continue;
                }
                if (const auto status = unexpected_requester_message(
                        transport, draft, type);
                    !status.ok) {
                    return status;
                }
                RequestUpdateMessage update;
                RequestUpdateDecodeError decode_error =
                    RequestUpdateDecodeError::kNone;
                if (!decode_request_update_message(
                        message_bytes, draft, update, &decode_error)) {
                    return request_update_decode_failure(
                        transport,
                        decode_error,
                        "invalid REQUEST_UPDATE on PUBLISH stream");
                }
                if (update.existing_request_id.has_value()) {
                    return protocol_violation(
                        transport,
                        "draft-18 REQUEST_UPDATE carried an existing request id");
                }
                const TransportStatus request_id_status =
                    peer_request_ids.validate(transport, update.request_id);
                if (!request_id_status.ok) {
                    return request_id_status;
                }
                const TransportStatus update_status = apply_update(
                    track_name, request_id, stream_it->second, update);
                if (!update_status.ok) {
                    return update_status;
                }
                pending.erase(
                    pending.begin(),
                    pending.begin() +
                        static_cast<std::ptrdiff_t>(message_size));
                continue;
            }
            if (stream_fin) {
                if (!pending.empty()) {
                    return protocol_violation(
                        transport,
                        "truncated REQUEST_UPDATE on PUBLISH stream");
                }
                terminated_request_ids.insert(request_id);
                const TransportStatus fin_status = on_terminated(track_name, request_id, false);
                if (!fin_status.ok) return fin_status;
                break;
            }

            std::vector<std::uint8_t> chunk;
            bool fin = false;
            const TransportStatus read_status = transport.read_stream(
                stream_it->second,
                chunk,
                fin,
                std::chrono::milliseconds(0));
            if (!read_status.ok) {
                if (read_status.message ==
                        "timed out waiting for stream data" ||
                    read_status.message == "no queued read for stream") {
                    break;
                }
                return read_status;
            }
            pending.insert(pending.end(), chunk.begin(), chunk.end());
            stream_fin = fin;
            if (chunk.empty() && !stream_fin) {
                break;
            }
        }
    }
    return TransportStatus::success();
}

template <typename ApplyUpdate>
TransportStatus process_draft16_control_request_update(
    PublisherTransport& transport,
    std::span<const std::uint8_t> message_bytes,
    std::uint64_t control_stream_id,
    PeerRequestIdValidator& peer_request_ids,
    ApplyUpdate&& apply_update) {
    RequestUpdateMessage update;
    RequestUpdateDecodeError decode_error =
        RequestUpdateDecodeError::kNone;
    if (!decode_request_update_message(
            message_bytes,
            openmoq::publisher::DraftVersion::kDraft16,
            update,
            &decode_error)) {
        return request_update_decode_failure(
            transport, decode_error, "received invalid REQUEST_UPDATE");
    }
    if (!update.existing_request_id.has_value()) {
        return protocol_violation(
            transport,
            "draft-16 REQUEST_UPDATE omitted existing request id");
    }
    const TransportStatus request_id_status =
        peer_request_ids.validate(transport, update.request_id);
    if (!request_id_status.ok) {
        return request_id_status;
    }
    return apply_update(
        *update.existing_request_id, control_stream_id, update);
}

TransportStatus serve_subscriptions(PublisherTransport& transport,
                                    PublishedObjectSink published_sink,
                                    const LargestSentLookup& largest_sent,
                                    std::uint64_t control_stream_id,
                                    std::uint64_t namespace_stream_id,
                                    std::uint64_t peer_control_stream_id,
                                    const openmoq::publisher::PublishPlan& plan,
                                    const LoopState& loop_state,
                                    const std::map<std::string, PublishedTrack>& tracks_by_name,
                                    openmoq::publisher::DraftVersion draft,
                                    std::string_view track_namespace,
                                    bool paced,
                                    std::chrono::milliseconds subscriber_timeout,
                                    std::vector<std::uint8_t>& pending_control_bytes,
                                    bool send_namespace_done = true,
                                    std::map<std::uint64_t, DormantPublishedTrack>* dormant_published_tracks = nullptr,
                                    const std::map<std::uint64_t, std::uint64_t>* request_id_by_track_alias = nullptr,
                                    std::uint64_t peer_max_request_id = 0,
                                    std::uint64_t local_max_request_id = 100,
                                    std::uint64_t subscribe_tracks_next_request_id = 2,
                                    const TrackAuthorization& authorization_token = {},
                                    const NowFunction& now_function = steady_now_function(),
                                    // Carries the peer request ids an earlier phase already
                                    // accepted, so draft-16's strictly sequential ids continue
                                    // across the hand-off instead of restarting at 1.
                                    PeerRequestIdValidator* inherited_peer_request_ids = nullptr,
                                    const openmoq::publisher::TrackProperties& track_properties = {},
                                    PausedPublications* paused_publications = nullptr) {
    std::vector<std::uint8_t> buffer = std::move(pending_control_bytes);
    pending_control_bytes.clear();
    std::set<std::uint64_t> completed_request_ids;
    std::map<std::uint64_t, SubscribeMessage> pending_subscriptions;
    std::deque<std::uint64_t> pending_subscription_order;
    std::map<std::uint64_t, ActiveSubscription> active_subscriptions;
    std::map<std::uint64_t, std::string> joinable_subscriptions;
    std::vector<std::vector<std::string>> established_namespace_prefixes;
    DiscoveryRequests discovery_requests;
    PeerUnidirectionalStreams peer_unidirectional_streams;
    SessionControlReader session_control;
    std::set<std::uint64_t> request_goaways;
    struct EligibleCandidate {
        std::uint64_t request_id = 0;
        std::uint64_t scheduler_generation = 0;
        std::size_t loop_cycle = 0;
        std::size_t plan_index = 0;
        priority_scheduler_internal::CandidatePriority priority;
    };
    struct LaterCandidate {
        bool operator()(const EligibleCandidate& first,
                        const EligibleCandidate& second) const {
            return priority_scheduler_internal::precedes_cross_request(
                second.priority, first.priority);
        }
    };
    std::priority_queue<EligibleCandidate,
                        std::vector<EligibleCandidate>,
                        LaterCandidate>
        eligible_candidates;
    std::optional<std::chrono::steady_clock::time_point>
        priority_stall_started_at;
    const auto enqueue_active_candidate =
        [&](std::uint64_t request_id, const ActiveSubscription& active) {
            if (active.completed || active.forward_paused_by_update ||
                active.generation_lead_parked ||
                active.scheduler_frontiers.empty()) {
                if (trace_enabled()) {
                    std::cerr << "[moqt-session] enqueue-candidate-skipped track=" << active.track.name
                              << " request_id=" << request_id
                              << " completed=" << (active.completed ? 1 : 0)
                              << " forward_paused=" << (active.forward_paused_by_update ? 1 : 0)
                              << " generation_lead_parked=" << (active.generation_lead_parked ? 1 : 0)
                              << " scheduler_frontiers_empty=" << (active.scheduler_frontiers.empty() ? 1 : 0)
                              << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                              << std::endl;
                }
                return;
            }
            auto priority = *active.scheduler_frontiers.begin();
            priority.request_fairness_round = active.scheduling_round;
            priority.request_id = request_id;
            if (trace_enabled()) {
                std::cerr << "[moqt-session] enqueue-candidate track=" << active.track.name
                          << " request_id=" << request_id
                          << " group=" << priority.group_id
                          << " object=" << priority.object_id
                          << " plan_index=" << priority.plan_index
                          << " media_time_us=" << priority.media_time_us
                          << " round=" << priority.request_fairness_round
                          << " generation=" << active.scheduler_generation
                          << " loop_cycle=" << active.loop_cycle
                          << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                          << std::endl;
            }
            eligible_candidates.push({
                .request_id = request_id,
                .scheduler_generation = active.scheduler_generation,
                .loop_cycle = active.loop_cycle,
                .plan_index = priority.plan_index,
                .priority = priority,
            });
        };
    PeerRequestIdValidator own_peer_request_ids(draft, local_max_request_id);
    PeerRequestIdValidator& peer_request_ids =
        inherited_peer_request_ids != nullptr ? *inherited_peer_request_ids : own_peer_request_ids;
    bool fin = false;
    bool served_any_subscription = false;
    std::optional<std::chrono::steady_clock::time_point> catalog_last_served_at;
    std::uint64_t first_media_time_us = 0;
    bool first_media_time_set = false;
    const auto pacing_start = std::chrono::steady_clock::now();
    GenerationAvailability generation_availability(
        plan,
        loop_state,
        paced,
        now_function,
        uses_priority_scheduler(draft));
    const auto minimum_active_loop_cycle = [&]() {
        std::optional<std::size_t> minimum;
        for (const auto& [request_id, active] : active_subscriptions) {
            static_cast<void>(request_id);
            if (active.completed) {
                continue;
            }
            minimum = minimum.has_value()
                          ? (std::min)(*minimum, active.loop_cycle)
                          : active.loop_cycle;
        }
        return minimum;
    };
    const auto advance_active_subscription =
        [&](ActiveSubscription& active) {
            std::optional<std::size_t> maximum_loop_cycle;
            if (uses_priority_scheduler(draft)) {
                const auto minimum = minimum_active_loop_cycle();
                if (minimum.has_value()) {
                    maximum_loop_cycle =
                        *minimum <=
                                (std::numeric_limits<std::size_t>::max)() -
                                    kMaximumGenerationLeadCycles
                            ? *minimum + kMaximumGenerationLeadCycles
                            : (std::numeric_limits<std::size_t>::max)();
                }
            }
            return advance_subscription_to_next_loop_object(
                plan, loop_state, active, draft, generation_availability,
                maximum_loop_cycle, &active.generation_lead_parked);
        };
    const auto await_subscribe_deadline = pacing_start + subscriber_timeout;
    NamespaceMessage namespace_message{
        .draft = draft,
        .track_namespace = std::string(track_namespace),
        .request_id = 0,
        .authorization_token = std::nullopt,
    };
    const std::uint64_t control_read_stream_id =
        uses_request_streams(draft) ? peer_control_stream_id : control_stream_id;

    const auto apply_update_to_active = [&](ActiveSubscription& active,
                                            const RequestUpdateMessage& update) {
        const bool deadlines_changed =
            update.object_delivery_timeout_ms.has_value() ||
            update.subgroup_delivery_timeout_ms.has_value();
        const bool renew_peer_stopped_subgroups =
            request_update_renews_peer_stopped_subgroups(
                draft, active.subscribe, update);
        if (update.forward.has_value()) {
            active.forward_paused_by_update = *update.forward == 0;
        }
        apply_request_update(active.subscribe, update);
        if (renew_peer_stopped_subgroups) {
            active.sender->renew_peer_stopped_subgroups(transport);
        }
        note_delivery_timeouts(transport, active.subscribe.delivery_timeouts);

        if (deadlines_changed) {
            const DeliveryTimeouts timeouts = timeouts_for_draft(
                draft, active.subscribe.delivery_timeouts);
            for (auto& [plan_index, options] :
                 active.availability_by_object_index) {
                options.object_deadline = deadline_after(
                    generation_availability.object_available_at(
                        active.loop_cycle, plan_index),
                    timeouts.object_ms);
                options.subgroup_deadline = deadline_after(
                    generation_availability.subgroup_completed_at(
                        active.loop_cycle, plan_index),
                    timeouts.subgroup_ms);
                const auto object = make_looped_object(
                    plan.objects[plan_index], loop_state, active.loop_cycle);
                active.sender->refresh_unadmitted_deadlines(
                    object.group_id,
                    object.subgroup_id,
                    object.object_id,
                    options.object_deadline,
                    options.subgroup_deadline);
            }
        }

        for (auto sequence_it = active.send_sequence_by_object_index.begin();
             sequence_it != active.send_sequence_by_object_index.end();) {
            const std::size_t plan_index = sequence_it->first;
            const auto& source_object = plan.objects[plan_index];
            if (object_matches_filter(source_object, active.subscribe)) {
                ++sequence_it;
                continue;
            }
            const auto object = make_looped_object(
                source_object, loop_state, active.loop_cycle);
            active.sender->discard_unadmitted(
                object.group_id, object.subgroup_id, object.object_id);
            sequence_it = active.send_sequence_by_object_index.erase(sequence_it);
        }

        if (uses_priority_scheduler(draft)) {
            active.generation_lead_parked = false;
            rebuild_priority_frontiers(
                plan, loop_state, active, draft, generation_availability);
            if (active.subgroup_frontiers.empty()) {
                active.completed = !advance_active_subscription(active);
            }
            return;
        }

        std::size_t next_object_index = 0;
        if (find_next_matching_object_index(
                plan, active.subscribe, 0, next_object_index)) {
            active.next_object_index = next_object_index;
            active.completed = false;
        } else {
            active.next_object_index = plan.objects.size();
            active.completed =
                !advance_subscription_to_next_loop_object(
                    plan, loop_state, active, draft,
                    generation_availability);
        }
    };

    const auto resume_generation_leaders = [&]() {
        for (auto& [request_id, active] : active_subscriptions) {
            if (!active.generation_lead_parked) {
                continue;
            }
            active.completed = !advance_active_subscription(active);
            enqueue_active_candidate(request_id, active);
        }
    };
    // Draft 18 section 5.1: a Track has at most one subscription with this
    // endpoint as publisher, so a second SUBSCRIBE is a duplicate while one is
    // live. Subscriptions this publisher started with PUBLISH (even Request
    // IDs) are not counted.
    const auto has_live_subscription = [&](const SubscribeMessage& subscribe) {
        return std::any_of(active_subscriptions.begin(), active_subscriptions.end(), [&](const auto& entry) {
            return entry.first % 2 == 1 && !completed_request_ids.contains(entry.first) &&
                   entry.second.subscribe.track_namespace == subscribe.track_namespace &&
                   entry.second.subscribe.track_name == subscribe.track_name;
        });
    };
    const auto erase_active_subscription =
        [&](std::uint64_t request_id) {
            const auto active_it = active_subscriptions.find(request_id);
            if (active_it == active_subscriptions.end()) {
                return;
            }
            active_subscriptions.erase(active_it);
            resume_generation_leaders();
        };

    // Draft-21 #1833 (section 3.3.1): a publisher does not end a subscription
    // because the Largest Object passes the end of its Location Filter; the
    // subscriber can still widen it with REQUEST_UPDATE. A draft-21
    // subscription that has sent everything its filter selects is therefore
    // kept until its track ends: when the track's last plan object becomes
    // available (at once when unpaced), or never while the track loops.
    const auto track_end_at =
        [&](const ActiveSubscription& active)
            -> std::optional<std::chrono::steady_clock::time_point> {
        if (loop_state.enabled && track_can_loop(loop_state, active.track.name)) {
            return std::nullopt;
        }
        std::optional<std::size_t> last_index;
        for (std::size_t index = 0; index < plan.objects.size(); ++index) {
            if (plan.objects[index].track_name == active.track.name) {
                last_index = index;
            }
        }
        if (!last_index.has_value() || !uses_priority_scheduler(draft)) {
            return read_now(now_function);
        }
        return generation_availability.object_available_at(active.loop_cycle, *last_index);
    };
    const auto held_until_track_end = [&](const ActiveSubscription& active) {
        if (!openmoq::publisher::is_draft21_or_later(draft)) {
            return false;
        }
        const auto end_at = track_end_at(active);
        return !end_at.has_value() || read_now(now_function) < *end_at;
    };

    // Turns the dormant publication into an active subscription, applying the
    // update that resumed it. Returns the Forward State it then has.
    const auto activate_dormant = [&](std::uint64_t existing_request_id,
                                      std::uint64_t response_stream_id,
                                      const RequestUpdateMessage& update) -> std::uint8_t {
        const auto dormant_it = dormant_published_tracks->find(existing_request_id);
        ActiveSubscription active{
            .subscribe = dormant_it->second.subscribe,
            .track = dormant_it->second.track,
            .sender = std::make_shared<SubgroupSenderState>(),
            .request_stream_id = response_stream_id,
            .loop_cycle = generation_availability.initial_loop_cycle(),
            .next_object_index = 0,
            .admitted_object_indices = {},
            .send_sequence_by_object_index = {},
            .subgroup_frontiers = {},
            .scheduler_frontiers = {},
            .availability_by_object_index = {},
            .pending_request_bytes = {},
            .publisher_priority =
        priority_scheduler_internal::publisher_priority_for_request(
            existing_request_id,
            track_properties.effective(dormant_it->second.track.name)),
            .scheduling_round = 0,
            .forward_paused_by_update =
        uses_priority_scheduler(draft) &&
        dormant_it->second.subscribe.forward == 0,
        };
        apply_update_to_active(active, update);
        const std::uint8_t forward = active.subscribe.forward;
        if (!active.completed) {
            active_subscriptions.insert_or_assign(
        existing_request_id, std::move(active));
            enqueue_active_candidate(
        existing_request_id,
        active_subscriptions.at(existing_request_id));
        }
        dormant_published_tracks->erase(dormant_it);
        return forward;
    };

    const auto process_subscription_request_update =
        [&](const RequestUpdateMessage& update,
            std::uint64_t existing_request_id,
            std::uint64_t response_stream_id) -> TransportStatus {
        if (update.new_group_request.has_value()) {
            return protocol_violation(
                transport,
                "REQUEST_UPDATE NEW_GROUP requires negotiated DYNAMIC_GROUPS");
        }

        std::optional<std::pair<std::size_t, std::size_t>>
            largest_object_for_response;
        const auto note_current_largest = [&](const SubscribeMessage& subscribe,
                                              const PublishedTrack& track) {
            if (openmoq::publisher::is_draft21_or_later(draft)) {
                if (largest_sent) {
                    largest_object_for_response = largest_sent(track.name);
                }
            } else if (track.content_exists && request_update_extends_end(subscribe, update)) {
                largest_object_for_response =
                    {track.largest_group_id, track.largest_object_id};
            }
        };
        const auto pending_before =
            pending_subscriptions.find(existing_request_id);
        if (pending_before != pending_subscriptions.end()) {
            const auto track_it =
                tracks_by_name.find(pending_before->second.track_name);
            if (track_it != tracks_by_name.end()) {
                note_current_largest(pending_before->second, track_it->second);
            }
        } else {
            const auto active_before =
                active_subscriptions.find(existing_request_id);
            if (active_before != active_subscriptions.end()) {
                note_current_largest(active_before->second.subscribe,
                                     active_before->second.track);
            } else if (dormant_published_tracks != nullptr) {
                const auto dormant_before =
                    dormant_published_tracks->find(existing_request_id);
                if (dormant_before != dormant_published_tracks->end()) {
                    note_current_largest(dormant_before->second.subscribe,
                                         dormant_before->second.track);
                }
            }
        }

        std::uint8_t forward_after_update = 0;
        auto pending_it = pending_subscriptions.find(existing_request_id);
        if (pending_it != pending_subscriptions.end()) {
            apply_request_update(pending_it->second, update);
            note_delivery_timeouts(transport, pending_it->second.delivery_timeouts);
            forward_after_update = pending_it->second.forward;
        } else {
            auto active_it = active_subscriptions.find(existing_request_id);
            if (active_it != active_subscriptions.end()) {
                apply_update_to_active(active_it->second, update);
                forward_after_update = active_it->second.subscribe.forward;
                enqueue_active_candidate(existing_request_id,
                                         active_it->second);
            } else if (dormant_published_tracks != nullptr) {
                auto dormant_it =
                    dormant_published_tracks->find(existing_request_id);
                if (dormant_it == dormant_published_tracks->end()) {
                    return protocol_violation(
                        transport, "REQUEST_UPDATE specified an invalid existing request id");
                }

                forward_after_update = activate_dormant(existing_request_id, response_stream_id, update);
            } else {
                return protocol_violation(
                    transport, "REQUEST_UPDATE specified an invalid existing request id");
            }
        }

        const std::vector<std::uint8_t> response =
            largest_object_for_response.has_value()
                ? encode_request_ok_message(
                      draft,
                      update.request_id,
                      largest_object_for_response->first,
                      largest_object_for_response->second)
                : encode_request_ok_message(draft, update.request_id);
        const TransportStatus response_status = transport.write_stream(response_stream_id, response, false);
        if (!response_status.ok) {
            return response_status;
        }
        open_failed_fill_stream(
            transport, draft, update.fill_requested, update.request_id, forward_after_update, largest_object_for_response.has_value());
        return TransportStatus::success();
    };

    const auto publish_discovered_tracks = [&](std::uint64_t subscribe_tracks_request_id) -> TransportStatus {
            std::vector<PublishedTrack> matching_tracks;
            for (const auto& [name, track] : tracks_by_name) matching_tracks.push_back(track);
            std::map<std::uint64_t, std::uint64_t> stream_ids;
            const auto status = publish_selected_tracks(transport, control_stream_id, plan, loop_state,
                matching_tracks, peer_max_request_id, track_namespace, authorization_token, paced,
                pending_control_bytes, stream_ids, dormant_published_tracks, nullptr, now_function,
                subscribe_tracks_next_request_id, subscribe_tracks_request_id, track_properties);
            if (status.ok) subscribe_tracks_next_request_id += matching_tracks.size() * 2;
            return status;
            };
    if (is_draft22_or_later(draft))
        discovery_requests.retain(namespace_stream_id, 0x06, {}, 0);
    // Ends each SUBSCRIBE whose request stream the subscriber stopped (drafts
    // 18 and later): no more of it is sent, and the Track can be subscribed
    // again. Stops on PUBLISH streams are read with their updates.
    const auto end_stopped_subscriptions = [&]() -> TransportStatus {
        if (!is_draft18_or_later(draft)) {
            return TransportStatus::success();
        }
        for (const std::uint64_t stream_id : transport.media_stream_peer_stop_events()) {
            const auto it = std::find_if(active_subscriptions.begin(), active_subscriptions.end(),
                                         [&](const auto& entry) {
                                             return entry.first % 2 == 1 && entry.second.request_stream_id == stream_id;
                                         });
            // A stop that matches no subscription stays queued: its SUBSCRIBE
            // may not have been read yet.
            if (it == active_subscriptions.end()) {
                continue;
            }
            std::cerr << "[moqt-session] subscriber ended subscription track=" << it->second.track.name
                      << " request_id=" << it->first << " (STOP_SENDING on its request stream)\n";
            const std::uint64_t request_id = it->first;
            const TransportStatus status = it->second.sender->cancel_all_open_subgroups(transport, kCancelledErrorCode);
            transport.acknowledge_media_stream_peer_stopped(stream_id);
            erase_active_subscription(request_id);
            if (!status.ok) {
                return status;
            }
        }
        return TransportStatus::success();
    };
    const auto poll_paused_publications = [&]() -> TransportStatus {
        if (paused_publications == nullptr) {
            return TransportStatus::success();
        }
        return poll_retained_publish_request_updates(
            transport,
            draft,
            paused_publications->request_goaways,
            paused_publications->request_id_by_track,
            paused_publications->stream_by_request_id,
            paused_publications->pending_bytes,
            paused_publications->terminated_request_ids,
            peer_request_ids,
            [&](const std::string&, std::uint64_t request_id, std::uint64_t stream_id,
                const RequestUpdateMessage& update) -> TransportStatus {
                const TransportStatus status = process_subscription_request_update(update, request_id, stream_id);
                if (status.ok && completed_request_ids.contains(request_id)) {
                    erase_active_subscription(request_id);
                }
                return status;
            },
            [&](const std::string&, std::uint64_t request_id, bool) -> TransportStatus {
                dormant_published_tracks->erase(request_id);
                const auto it = active_subscriptions.find(request_id);
                if (it == active_subscriptions.end()) {
                    return TransportStatus::success();
                }
                const TransportStatus status =
                    it->second.sender->cancel_all_open_subgroups(transport, kCancelledErrorCode);
                erase_active_subscription(request_id);
                return status;
            });
    };
    if (paused_publications != nullptr) {
        RequestUpdateMessage forward;
        forward.forward = 1;
        for (const std::uint64_t request_id : paused_publications->forwarding_at_accept) {
            activate_dormant(request_id, paused_publications->stream_by_request_id.at(request_id), forward);
        }
    }
    while (true) {
        const TransportStatus event_status =
            dispatch_peer_stopped_media_streams(transport,
                                                active_subscriptions);
        if (!event_status.ok) {
            return event_status;
        }
        const auto control_status = session_control.poll(transport, draft, peer_control_stream_id, buffer);
        if (!control_status.ok) return control_status;
        const auto uni_status = peer_unidirectional_streams.poll(transport, draft);
        if (!uni_status.ok) return uni_status;
        const auto discovery_status = discovery_requests.poll(transport, draft, peer_request_ids, publish_discovered_tracks, track_namespace);
        if (!discovery_status.ok) return discovery_status;
        const auto publication_status = poll_paused_publications();
        if (!publication_status.ok) return publication_status;
        const auto stopped_status = end_stopped_subscriptions();
        if (!stopped_status.ok) return stopped_status;
        if (uses_request_streams(draft)) {
            while (true) {
                std::uint64_t request_stream_id = 0;
                const TransportStatus accept_status =
                    transport.accept_stream(StreamDirection::kBidirectional,
                                            request_stream_id,
                                            std::chrono::milliseconds(0));
                if (!accept_status.ok) {
                    if (accept_status.message == "timed out waiting for stream data") {
                        break;
                    }
                    return accept_status;
                }
                const TransportStatus priority_status =
                    assign_request_stream_priority(transport, draft, request_stream_id);
                if (!priority_status.ok) {
                    return priority_status;
                }

                std::vector<std::uint8_t> message_bytes;
                std::vector<std::uint8_t> trailing_request_bytes;
                const TransportStatus read_status =
                    read_request_stream_message(
                        transport,
                        request_stream_id,
                        draft,
                        subscriber_timeout,
                        message_bytes,
                        &trailing_request_bytes);
                if (!read_status.ok) {
                    return read_status;
                }
                trace_control_message(message_bytes, draft);

                std::size_t request_offset = 0;
                std::uint64_t request_type = 0;
                if (!decode_moqint(message_bytes, request_offset, draft, request_type)) {
                    return protocol_violation(transport, "failed to parse request stream type");
                }

                SubscribeTracksMessage subscribe_tracks;
                if (request_type == 0x03) {
                    SubscribeMessage subscribe;
                    if (!decode_subscribe_message(message_bytes, draft, subscribe)) {
                        // A request that does not decode is a protocol violation. The draft has no
                        // REQUEST_ERROR code for it, and 0x1 would read as UNAUTHORIZED.
                        return protocol_violation(transport, "received invalid SUBSCRIBE");
                    }
                    const TransportStatus token_status = authorization_token_status(
                        transport, subscribe.malformed_authorization_token,
                        subscribe.authorization_token_cache_overflow,
                        subscribe.unknown_authorization_token_alias);
                    if (!token_status.ok) return token_status;
                    const TransportStatus request_id_status =
                        peer_request_ids.validate(transport, subscribe.request_id);
                    if (!request_id_status.ok) {
                        return request_id_status;
                    }
                    if (subscribe.has_unnegotiated_range_filter) {
                        const auto rejected = transport.write_stream(request_stream_id,
                            encode_request_error_message(draft, subscribe.request_id, kRequestErrorInvalidFilter, 0, "range filter exceeds negotiated limit"), true);
                        if (!rejected.ok) return rejected;
                        continue;
                    }
                    note_delivery_timeouts(transport, subscribe.delivery_timeouts);
                    if (!namespace_matches(subscribe.track_namespace, track_namespace)) {
                        const TransportStatus write_status =
                            transport.write_stream(request_stream_id,
                                                   encode_request_error_message(
                                                       draft, subscribe.request_id,
                                                       does_not_exist_request_error_code(draft), 0,
                                                       "track does not exist"),
                                                   true);
                        return write_status.ok ? TransportStatus::failure("peer requested unsupported track namespace")
                                               : write_status;
                    }
                    const auto track_it = tracks_by_name.find(subscribe.track_name);
                    if (track_it == tracks_by_name.end()) {
                        const TransportStatus write_status =
                            transport.write_stream(request_stream_id,
                                                   encode_request_error_message(
                                                       draft, subscribe.request_id,
                                                       does_not_exist_request_error_code(draft), 0,
                                                       "track does not exist"),
                                                   true);
                        if (!write_status.ok) {
                            return write_status;
                        }
                        continue;
                    }
                    // A stop can arrive just ahead of the SUBSCRIBE that follows it.
                    if (const auto status = end_stopped_subscriptions(); !status.ok) return status;
                    if (draft == openmoq::publisher::DraftVersion::kDraft18 &&
                        has_live_subscription(subscribe)) {
                        const TransportStatus write_status = transport.write_stream(
                            request_stream_id,
                            encode_request_error_message(
                                draft, subscribe.request_id, 0x19, 0, "duplicate subscription"),
                            true);
                        if (!write_status.ok) {
                            return write_status;
                        }
                        continue;
                    }
                    const auto largest = subscribe_ok_largest(
                        draft, subscribe.track_name,
                        largest_sent ? largest_sent(subscribe.track_name) : std::nullopt);
                    const TransportStatus ok_status =
                        transport.write_stream(request_stream_id,
                                               encode_subscribe_ok_with_largest(draft,
                                                                                subscribe.request_id,
                                                                                track_it->second.alias,
                                                                                largest,
                                                                                track_properties.signalled(
                                                                                    subscribe.track_name)),
                                               false);
                    if (!ok_status.ok) {
                        return ok_status;
                    }
                    joinable_subscriptions.insert_or_assign(subscribe.request_id, subscribe.track_name);
                    open_failed_fill_stream(transport, draft, subscribe.fill_requested, subscribe.request_id,
                                            subscribe.forward, largest.has_value());
                    ActiveSubscription active{
                        .subscribe = subscribe,
                        .track = track_it->second,
                        .sender = std::make_shared<SubgroupSenderState>(),
                        .request_stream_id = request_stream_id,
                        .loop_cycle = generation_availability.initial_loop_cycle(),
                        .next_object_index = 0,
                        .admitted_object_indices = {},
                        .send_sequence_by_object_index = {},
                        .subgroup_frontiers = {},
                        .scheduler_frontiers = {},
                        .availability_by_object_index = {},
                        .pending_request_bytes =
                            std::move(trailing_request_bytes),
                        .publisher_priority =
                            priority_scheduler_internal::publisher_priority_for_request(
                                subscribe.request_id,
                                track_properties.effective(track_it->second.name)),
                        .scheduling_round = 0,
                        .forward_paused_by_update =
                            uses_priority_scheduler(draft) &&
                            subscribe.forward == 0,
                        .completed = false,
                    };
                    std::size_t next_object_index = 0;
                    if (find_next_matching_object_index(plan, active.subscribe, 0, next_object_index)) {
                        active.next_object_index = next_object_index;
                        if (uses_priority_scheduler(draft)) {
                            rebuild_priority_frontiers(
                                plan, loop_state, active, draft,
                                generation_availability);
                        }
                        active_subscriptions.insert_or_assign(subscribe.request_id, std::move(active));
                        enqueue_active_candidate(
                            subscribe.request_id,
                            active_subscriptions.at(subscribe.request_id));
                    } else if (openmoq::publisher::is_draft21_or_later(draft)) {
                        // Nothing matches yet; the subscription still lasts until the
                        // track ends (see held_until_track_end).
                        active.completed = true;
                        active_subscriptions.insert_or_assign(subscribe.request_id, std::move(active));
                        served_any_subscription = true;
                    } else {
                        const TransportStatus finalize_status =
                            finalize_subscription(transport, draft, request_stream_id, subscribe.request_id, 0, completed_request_ids);
                        if (!finalize_status.ok) {
                            return finalize_status;
                        }
                        served_any_subscription = true;
                    }
                    continue;
                }

                if (request_type == 0x50) {
                    SubscribeNamespaceMessage subscribe_namespace;
                    if (!decode_subscribe_namespace_message(message_bytes, draft, subscribe_namespace)) {
                        // A request that does not decode is a protocol violation. The draft has no
                        // REQUEST_ERROR code for it, and 0x1 would read as UNAUTHORIZED.
                        return protocol_violation(transport, "received invalid SUBSCRIBE_NAMESPACE");
                    }
                    const TransportStatus token_status = authorization_token_status(
                        transport, subscribe_namespace.malformed_authorization_token,
                        subscribe_namespace.authorization_token_cache_overflow,
                        subscribe_namespace.unknown_authorization_token_alias);
                    if (!token_status.ok) return token_status;
                    const TransportStatus request_id_status =
                        peer_request_ids.validate(
                            transport, subscribe_namespace.request_id);
                    if (!request_id_status.ok) {
                        return request_id_status;
                    }
                    const bool overlaps_established_namespace = draft == DraftVersion::kDraft22
                        ? discovery_requests.overlaps_namespaces(subscribe_namespace.track_namespace_prefix) : std::any_of(
                        established_namespace_prefixes.begin(), established_namespace_prefixes.end(),
                        [&](const std::vector<std::string>& established_prefix) {
                            return namespace_prefixes_overlap(
                                subscribe_namespace.track_namespace_prefix, established_prefix);
                        });
                    // Draft-23 allows overlapping namespace subscriptions (§4.2).
                    if (overlaps_established_namespace && !is_draft23_or_later(draft)) {
                        const TransportStatus write_status = transport.write_stream(
                            request_stream_id,
                            encode_request_error_message(
                                draft, subscribe_namespace.request_id, 0x30, 0, "namespace prefix overlap"),
                            true);
                        if (!write_status.ok) {
                            return write_status;
                        }
                        continue;
                    }
                    if (!namespace_prefix_matches(subscribe_namespace.track_namespace_prefix, track_namespace, draft == DraftVersion::kDraft16)) {
                        const TransportStatus write_status =
                            transport.write_stream(request_stream_id,
                                                   encode_request_error_message(
                                                       draft, subscribe_namespace.request_id,
                                                       does_not_exist_request_error_code(draft), 0,
                                                       "unsupported namespace prefix"),
                                                   true);
                        if (!write_status.ok) return write_status;
                        continue;
                    }
                    const TransportStatus ok_status =
                        transport.write_stream(request_stream_id,
                                               encode_request_ok_message(draft, subscribe_namespace.request_id),
                                               false);
                    if (!ok_status.ok) {
                        return ok_status;
                    }
                    const auto notification_status = discovery_requests.notify_namespace(
                        transport, draft, request_stream_id, subscribe_namespace.track_namespace_prefix, track_namespace);
                    if (!notification_status.ok) return notification_status;
                    discovery_requests.retain(request_stream_id, 0x50,
                        subscribe_namespace.track_namespace_prefix, 0, std::move(trailing_request_bytes));
                    established_namespace_prefixes.push_back(
                        std::move(subscribe_namespace.track_namespace_prefix));
                    continue;
                }

                if (is_draft18_or_later(draft) &&
                    (request_type == 0x16 || request_type == 0x0d)) {  // FETCH / TRACK_STATUS
                    const auto response_status = serve_track_status_or_fetch(
                        transport, draft, request_type, request_stream_id, message_bytes, peer_request_ids,
                        track_namespace,
                        [&](const std::string& name) -> std::optional<LargestObject> {
                            if (!tracks_by_name.contains(name)) return std::nullopt;
                            return subscribe_ok_largest(draft, name,
                                                        largest_sent ? largest_sent(name) : std::nullopt, false);
                        },
                        joinable_subscriptions,
                        [&]() -> std::vector<CatalogFetchObject> {
                            const openmoq::publisher::CmsfObject* latest = nullptr;
                            for (const auto& object : plan.objects) {
                                if (object.track_name != "catalog") continue;
                                if (latest == nullptr || object.group_id > latest->group_id) latest = &object;
                            }
                            if (latest == nullptr || object_payload(*latest).empty()) return {};
                            const auto payload = object_payload(*latest);
                            return {CatalogFetchObject{latest->group_id, latest->object_id,
                                                       {payload.begin(), payload.end()},
                                                       track_properties.effective("catalog")}};
                        },
                        track_properties);
                    if (!response_status.ok) return response_status;
                    continue;
                }

                if (const auto refused = refuse_publish_namespace(transport, draft, request_type, request_stream_id,
                                                                  message_bytes, peer_request_ids)) {
                    if (!refused->ok) return *refused;
                    continue;  // a PUBLISH_NAMESPACE, refused: the session goes on
                }
                if (request_type != 0x51 || !decode_subscribe_tracks_message(message_bytes, draft, subscribe_tracks)) {
                    const TransportStatus write_status =
                        transport.write_stream(request_stream_id,
                                               encode_request_error_message(
                                                   draft, 0, 0x1, 0, "unsupported request stream"),
                                               true);
                    return write_status.ok ? unsupported_request_violation(transport, draft, request_type, message_bytes,
                                                                            "received unsupported request stream")
                                           : write_status;
                }
                const TransportStatus token_status = authorization_token_status(
                    transport, subscribe_tracks.malformed_authorization_token,
                    subscribe_tracks.authorization_token_cache_overflow,
                        subscribe_tracks.unknown_authorization_token_alias);
                if (!token_status.ok) return token_status;
                const TransportStatus request_id_status =
                    peer_request_ids.validate(transport,
                                              subscribe_tracks.request_id);
                if (!request_id_status.ok) {
                    return request_id_status;
                }
                if (is_draft22_or_later(draft) && discovery_requests.overlaps_tracks(subscribe_tracks.track_namespace_prefix)) {
                    const auto overlap_status = transport.write_stream(request_stream_id,
                        encode_request_error_message(draft, subscribe_tracks.request_id,
                                                     subscribe_tracks_overlap_error_code(draft), 0,
                                                     "track prefix overlap"), true);
                    if (!overlap_status.ok) return overlap_status;
                    continue;
                }
                if (!namespace_prefix_matches(subscribe_tracks.track_namespace_prefix, track_namespace, draft == DraftVersion::kDraft16)) {
                    const TransportStatus write_status =
                        transport.write_stream(request_stream_id,
                                               encode_request_error_message(
                                                   draft, 0, does_not_exist_request_error_code(draft), 0,
                                                   "unsupported namespace prefix"),
                                               true);
                    return write_status.ok ? TransportStatus::failure("peer requested unsupported namespace prefix")
                                           : write_status;
                }

                if (declines_subscribe_tracks_filter(draft, subscribe_tracks)) {
                    const TransportStatus decline_status =
                        transport.write_stream(request_stream_id,
                                               encode_request_error_message(
                                                   draft, subscribe_tracks.request_id,
                                                   subscribe_tracks.has_unnegotiated_range_filter
                                                       ? kRequestErrorInvalidFilter
                                                       : kRequestErrorNotSupported,
                                                   0,
                                                   kSubscribeTracksFilterUnsupported),
                                               true);
                    if (!decline_status.ok) {
                        return decline_status;
                    }
                    continue;
                }

                const TransportStatus ok_status =
                    transport.write_stream(request_stream_id,
                                           encode_request_ok_message(draft, subscribe_tracks.request_id),
                                           false);
                if (!ok_status.ok) {
                    return ok_status;
                }

                discovery_requests.retain(request_stream_id, 0x51,
                    subscribe_tracks.track_namespace_prefix, subscribe_tracks.forward, std::move(trailing_request_bytes),
                    subscribe_tracks.request_id, subscribe_tracks.forward != 0);
                if (subscribe_tracks.forward == 0) {
                    continue;
                }

                std::vector<PublishedTrack> matching_tracks;
                matching_tracks.reserve(tracks_by_name.size());
                for (const auto& [ignored, track] : tracks_by_name) {
                    static_cast<void>(ignored);
                    matching_tracks.push_back(track);
                }

                std::map<std::uint64_t, std::uint64_t> publish_stream_ids;
                const TransportStatus publish_status =
                    publish_selected_tracks(transport,
                                            control_stream_id,
                                            plan,
                                            loop_state,
                                            matching_tracks,
                                            peer_max_request_id,
                                            track_namespace,
                                            authorization_token,
                                            paced,
                                            pending_control_bytes,
                                            publish_stream_ids,
                                            dormant_published_tracks,
                                            nullptr,
                                            now_function,
                                            subscribe_tracks_next_request_id,
                                            subscribe_tracks.request_id,
                                            track_properties);
                if (!publish_status.ok) {
                    return publish_status;
                }
                subscribe_tracks_next_request_id += matching_tracks.size() * 2;
                served_any_subscription = true;
            }
        }

        const auto retained_discovery_status = discovery_requests.poll(transport, draft, peer_request_ids, publish_discovered_tracks, track_namespace);
        if (!retained_discovery_status.ok) return retained_discovery_status;
        if (is_draft18_or_later(draft)) {
            for (auto& [existing_request_id, active] : active_subscriptions) {
                while (true) {
                    std::size_t update_size = 0;
                    if (const auto length_status =
                            check_control_message_length(transport, draft, active.pending_request_bytes);
                        !length_status.ok) return length_status;
                    if (next_control_message(
                            active.pending_request_bytes, draft, update_size)) {
                        const std::vector<std::uint8_t> update_bytes(
                            active.pending_request_bytes.begin(),
                            active.pending_request_bytes.begin() +
                                static_cast<std::ptrdiff_t>(update_size));
                        std::size_t type_offset = 0;
                        std::uint64_t type = 0;
                        if (decode_moqint(update_bytes, type_offset, draft, type) && type == 0x10) {
                            const auto status = request_goaway(transport, draft, active.request_stream_id, update_bytes,
                                                               request_goaways, true);
                            if (!status.ok) return status;
                            active.pending_request_bytes.erase(active.pending_request_bytes.begin(), active.pending_request_bytes.begin() + update_size);
                            continue;
                        }
                        if (const auto status = unexpected_requester_message(
                                transport, draft, type);
                            !status.ok) {
                            return status;
                        }
                        RequestUpdateMessage update;
                        RequestUpdateDecodeError decode_error =
                            RequestUpdateDecodeError::kNone;
                        if (!decode_request_update_message(
                                update_bytes, draft, update, &decode_error)) {
                            return request_update_decode_failure(
                                transport,
                                decode_error,
                                "received invalid REQUEST_UPDATE on retained SUBSCRIBE stream");
                        }
                        if (update.existing_request_id.has_value()) {
                            return protocol_violation(
                                transport,
                                "draft-18 REQUEST_UPDATE carried an existing request id");
                        }
                        const TransportStatus request_id_status =
                            peer_request_ids.validate(transport,
                                                      update.request_id);
                        if (!request_id_status.ok) {
                            return request_id_status;
                        }
                        const TransportStatus update_status =
                            process_subscription_request_update(
                                update,
                                existing_request_id,
                                active.request_stream_id);
                        if (!update_status.ok) {
                            return update_status;
                        }
                        active.pending_request_bytes.erase(
                            active.pending_request_bytes.begin(),
                            active.pending_request_bytes.begin() +
                                static_cast<std::ptrdiff_t>(update_size));
                        if (completed_request_ids.contains(existing_request_id)) {
                            break;
                        }
                        continue;
                    }

                    std::vector<std::uint8_t> chunk;
                    bool request_fin = false;
                    const TransportStatus read_status = transport.read_stream(
                        active.request_stream_id,
                        chunk,
                        request_fin,
                        std::chrono::milliseconds(0));
                    if (!read_status.ok) {
                        if (read_status.message ==
                                "timed out waiting for stream data" ||
                            read_status.message == "no queued read for stream") {
                            break;
                        }
                        return read_status;
                    }
                    active.pending_request_bytes.insert(
                        active.pending_request_bytes.end(),
                        chunk.begin(),
                        chunk.end());
                    if (chunk.empty() && !request_fin) break;
                    if (request_fin && active.pending_request_bytes.empty()) break;
                    if (request_fin &&
                        !next_control_message(
                            active.pending_request_bytes, draft, update_size)) {
                        return protocol_violation(
                            transport,
                            "retained SUBSCRIBE stream closed with a truncated REQUEST_UPDATE");
                    }
                }
            }
            for (const std::uint64_t completed_request_id :
                 completed_request_ids) {
                erase_active_subscription(completed_request_id);
            }
        }

        std::size_t message_size = 0;
        if (const auto length_status = check_control_message_length(transport, draft, buffer); !length_status.ok)
            return length_status;
        while (next_control_message(buffer, draft, message_size)) {
            const std::vector<std::uint8_t> message_bytes(buffer.begin(), buffer.begin() + message_size);
            std::size_t offset = 0;
            std::uint64_t message_type = 0;
            if (!decode_moqint(message_bytes, offset, draft, message_type)) {
                return protocol_violation(transport, "failed to parse control request type");
            }
            trace_control_message(message_bytes, draft);

            // Request messages belong on request streams in drafts 18 and 21.
            if (uses_request_streams(draft) &&
                ((is_draft18_or_later(draft) && message_type == 0x02) ||
                 message_type == 0x03 || message_type == 0x06 || message_type == 0x50 ||
                 message_type == 0x16 || message_type == 0x1d || message_type == 0x51)) {
                return session_violation(transport, draft, kUnexpectedMessageErrorCode,
                                         "draft-18 request message received on control stream");
            }
            if (message_type == 0x0a) {
                if (uses_request_streams(draft)) {
                    return session_violation(transport, draft, kUnexpectedMessageErrorCode,
                                             "UNSUBSCRIBE received on draft-18 control stream");
                }
                std::uint64_t unsubscribe_request_id = 0;
                if (!decode_unsubscribe_message(message_bytes, draft, unsubscribe_request_id)) {
                    return protocol_violation(transport, "received invalid UNSUBSCRIBE");
                }
                pending_subscriptions.erase(unsubscribe_request_id);
                auto active_it = active_subscriptions.find(unsubscribe_request_id);
                if (active_it != active_subscriptions.end()) {
                    const TransportStatus finish_status = active_it->second.sender->finish_group(transport);
                    if (!finish_status.ok) {
                        return finish_status;
                    }
                    const TransportStatus finalize_status =
                        finalize_subscription(transport,
                                              draft,
                                              control_stream_id,
                                              unsubscribe_request_id,
                                              active_it->second.sender->stream_count(),
                                              completed_request_ids);
                    if (!finalize_status.ok) {
                        return finalize_status;
                    }
                    erase_active_subscription(unsubscribe_request_id);
                    served_any_subscription = true;
                }
                buffer.erase(buffer.begin(), buffer.begin() + message_size);
                continue;
            }
            const bool is_handled_type =
                message_type == 0x02 ||  // SUBSCRIBE_UPDATE
                (!uses_request_streams(draft) &&
                 (message_type == 0x11 ||  // SUBSCRIBE_NAMESPACE
                  message_type == 0x03));  // SUBSCRIBE
            if (!is_handled_type) {
                if (is_draft18_or_later(draft)) {
                    return session_violation(transport, draft, kUnexpectedMessageErrorCode,
                                             "received unknown or unsupported control-stream message");
                }
                if (is_draft16_unsupported_request(draft, message_type)) {
                    const TransportStatus rejected = reject_draft16_unsupported_request(
                        transport, control_stream_id, message_bytes, peer_request_ids);
                    if (!rejected.ok) return rejected;
                    buffer.erase(buffer.begin(), buffer.begin() + message_size);
                    continue;
                }
                // Earlier drafts allow this implementation's legacy skip path.
                if (trace_enabled()) {
                    std::cerr << "[moqt-session] skipping unhandled control message type=0x"
                              << std::hex << message_type << std::dec
                              << " (" << control_message_type_name(message_type, draft) << ")"
                              << " size=" << message_size << '\n';
                }
                buffer.erase(buffer.begin(), buffer.begin() + message_size);
                continue;
            }

            if (message_type == 0x02) {
                if (draft == DraftVersion::kDraft16) {
                    RequestUpdateMessage request_update;
                    RequestUpdateDecodeError decode_error =
                        RequestUpdateDecodeError::kNone;
                    if (!decode_request_update_message(
                            message_bytes, draft, request_update,
                            &decode_error)) {
                        return request_update_decode_failure(
                            transport,
                            decode_error,
                            "received invalid REQUEST_UPDATE");
                    }
                    if (!request_update.existing_request_id.has_value()) {
                        return protocol_violation(
                            transport, "received invalid REQUEST_UPDATE");
                    }
                    const TransportStatus request_id_status =
                        peer_request_ids.validate(
                            transport, request_update.request_id);
                    if (!request_id_status.ok) {
                        return request_id_status;
                    }
                    const TransportStatus update_status =
                        process_subscription_request_update(
                            request_update,
                            *request_update.existing_request_id,
                            control_stream_id);
                    if (!update_status.ok) {
                        return update_status;
                    }
                    if (completed_request_ids.contains(
                            *request_update.existing_request_id)) {
                        erase_active_subscription(
                            *request_update.existing_request_id);
                    }
                    buffer.erase(buffer.begin(), buffer.begin() + message_size);
                    continue;
                }

                SubscribeUpdateMessage subscribe_update;
                if (!decode_subscribe_update_message(message_bytes, subscribe_update) &&
                    !decode_legacy_subscribe_update_message(message_bytes,
                                                            tracks_by_name,
                                                            pending_subscriptions,
                                                            request_id_by_track_alias,
                                                            subscribe_update)) {
                    return protocol_violation(transport, "received invalid SUBSCRIBE_UPDATE");
                }
                const auto original_request_id = subscribe_update.subscription_request_id;
                auto remapped_request_id = subscribe_update.subscription_request_id;
                if (request_id_by_track_alias != nullptr && !pending_subscriptions.contains(remapped_request_id) &&
                    !active_subscriptions.contains(remapped_request_id) &&
                    (dormant_published_tracks == nullptr || !dormant_published_tracks->contains(remapped_request_id))) {
                    const auto alias_it = request_id_by_track_alias->find(remapped_request_id);
                    if (alias_it != request_id_by_track_alias->end()) {
                        remapped_request_id = alias_it->second;
                        subscribe_update.subscription_request_id = remapped_request_id;
                    }
                }
                if (completed_request_ids.contains(remapped_request_id)) {
                    trace_subscribe_update_state("request already completed",
                                                 subscribe_update,
                                                 original_request_id,
                                                 remapped_request_id,
                                                 pending_subscriptions,
                                                 active_subscriptions,
                                                 dormant_published_tracks,
                                                 completed_request_ids,
                                                 request_id_by_track_alias);
                    return TransportStatus::failure("received invalid SUBSCRIBE_UPDATE state transition");
                }

                auto pending_it = pending_subscriptions.find(remapped_request_id);
                if (pending_it != pending_subscriptions.end()) {
                    if (!apply_subscribe_update(pending_it->second, subscribe_update)) {
                        trace_subscribe_update_state("pending update not monotonic",
                                                     subscribe_update,
                                                     original_request_id,
                                                     remapped_request_id,
                                                     pending_subscriptions,
                                                     active_subscriptions,
                                                     dormant_published_tracks,
                                                     completed_request_ids,
                                                     request_id_by_track_alias);
                        return TransportStatus::failure("received invalid SUBSCRIBE_UPDATE state transition");
                    }
                    buffer.erase(buffer.begin(), buffer.begin() + message_size);
                    continue;
                }

                auto active_it = active_subscriptions.find(remapped_request_id);
                if (active_it != active_subscriptions.end()) {
                    if (!apply_subscribe_update(active_it->second.subscribe, subscribe_update)) {
                        trace_subscribe_update_state("active update not monotonic",
                                                     subscribe_update,
                                                     original_request_id,
                                                     remapped_request_id,
                                                     pending_subscriptions,
                                                     active_subscriptions,
                                                     dormant_published_tracks,
                                                     completed_request_ids,
                                                     request_id_by_track_alias);
                        return TransportStatus::failure("received invalid SUBSCRIBE_UPDATE state transition");
                    }

                    std::size_t next_object_index = 0;
                    if (find_next_matching_object_index(plan,
                                                        active_it->second.subscribe,
                                                        active_it->second.next_object_index,
                                                        next_object_index)) {
                        active_it->second.next_object_index = next_object_index;
                        active_it->second.completed = false;
                    } else {
                        active_it->second.next_object_index = plan.objects.size();
                        active_it->second.completed =
                            !advance_subscription_to_next_loop_object(
                                plan,
                                loop_state,
                                active_it->second,
                                draft,
                                generation_availability);
                    }
                    buffer.erase(buffer.begin(), buffer.begin() + message_size);
                    continue;
                }

                if (dormant_published_tracks != nullptr) {
                    auto dormant_it = dormant_published_tracks->find(remapped_request_id);
                    if (dormant_it != dormant_published_tracks->end()) {
                        ActiveSubscription active{
                            .subscribe = dormant_it->second.subscribe,
                            .track = dormant_it->second.track,
                            .sender = std::make_shared<SubgroupSenderState>(),
                            .request_stream_id = control_stream_id,
                            .loop_cycle = generation_availability.initial_loop_cycle(),
                            .next_object_index = 0,
                            .admitted_object_indices = {},
                            .send_sequence_by_object_index = {},
                            .subgroup_frontiers = {},
                            .scheduler_frontiers = {},
                            .availability_by_object_index = {},
                            .pending_request_bytes = {},
                            .publisher_priority =
                                priority_scheduler_internal::publisher_priority_for_request(
                                    remapped_request_id,
                                    track_properties.effective(dormant_it->second.track.name)),
                            .scheduling_round = 0,
                            .forward_paused_by_update =
                                uses_priority_scheduler(draft) &&
                                dormant_it->second.subscribe.forward == 0,
                            .completed = false,
                        };
                        if (!apply_subscribe_update(active.subscribe, subscribe_update)) {
                            trace_subscribe_update_state("dormant update not monotonic",
                                                         subscribe_update,
                                                         original_request_id,
                                                         remapped_request_id,
                                                         pending_subscriptions,
                                                         active_subscriptions,
                                                         dormant_published_tracks,
                                                         completed_request_ids,
                                                         request_id_by_track_alias);
                            return TransportStatus::failure("received invalid SUBSCRIBE_UPDATE state transition");
                        }

                        std::size_t next_object_index = 0;
                        if (find_next_matching_object_index(plan, active.subscribe, 0, next_object_index)) {
                            active.next_object_index = next_object_index;
                            active_subscriptions.insert_or_assign(remapped_request_id, std::move(active));
                        } else {
                            if (advance_subscription_to_next_loop_object(
                                    plan,
                                    loop_state,
                                    active,
                                    draft,
                                    generation_availability)) {
                                active_subscriptions.insert_or_assign(remapped_request_id, std::move(active));
                            } else {
                                const TransportStatus finalize_status = finalize_subscription(
                                    transport, draft, control_stream_id, remapped_request_id, 0, completed_request_ids);
                                if (!finalize_status.ok) {
                                    return finalize_status;
                                }
                                served_any_subscription = true;
                            }
                        }
                        dormant_published_tracks->erase(dormant_it);
                        buffer.erase(buffer.begin(), buffer.begin() + message_size);
                        continue;
                    }
                }

                trace_subscribe_update_state("unknown subscription_request_id",
                                             subscribe_update,
                                             original_request_id,
                                             remapped_request_id,
                                             pending_subscriptions,
                                             active_subscriptions,
                                             dormant_published_tracks,
                                             completed_request_ids,
                                             request_id_by_track_alias);
                return TransportStatus::failure("received invalid SUBSCRIBE_UPDATE state transition");
            }

            if (message_type == 0x11) {
                SubscribeNamespaceMessage subscribe_namespace;
                if (!decode_subscribe_namespace_message(message_bytes, draft, subscribe_namespace)) {
                    return protocol_violation(transport, "received invalid SUBSCRIBE_NAMESPACE");
                }
                const TransportStatus request_id_status =
                    peer_request_ids.validate(
                        transport, subscribe_namespace.request_id);
                if (!request_id_status.ok) {
                    return request_id_status;
                }
                if (!namespace_prefix_matches(subscribe_namespace.track_namespace_prefix, track_namespace, draft == DraftVersion::kDraft16)) {
                    return TransportStatus::failure("peer requested unsupported namespace prefix");
                }
                const TransportStatus write_status =
                    transport.write_stream(control_stream_id,
                                           encode_subscribe_namespace_ok_message(draft, subscribe_namespace.request_id),
                                           false);
                if (!write_status.ok) {
                    return write_status;
                }
                buffer.erase(buffer.begin(), buffer.begin() + message_size);
                continue;
            }

            if (message_type == 0x03) {
                SubscribeMessage subscribe;
                if (!decode_subscribe_message(message_bytes, draft, subscribe)) {
                    return protocol_violation(transport, "received invalid SUBSCRIBE");
                }
                const TransportStatus request_id_status =
                    peer_request_ids.validate(transport, subscribe.request_id);
                if (!request_id_status.ok) {
                    return request_id_status;
                }
                note_delivery_timeouts(transport, subscribe.delivery_timeouts);
                if (!namespace_matches(subscribe.track_namespace, track_namespace)) {
                    return TransportStatus::failure("peer requested unsupported track namespace");
                }
                pending_subscriptions.insert_or_assign(subscribe.request_id, subscribe);
                pending_subscription_order.push_back(subscribe.request_id);
                buffer.erase(buffer.begin(), buffer.begin() + message_size);
                continue;
            }
        }

        if (!fin && !pending_subscription_order.empty()) {
            std::vector<std::uint8_t> chunk;
            bool immediate_fin = false;
            const TransportStatus read_status =
                transport.read_stream(control_read_stream_id, chunk, immediate_fin, std::chrono::milliseconds(0));
            if (read_status.ok) {
                priority_stall_started_at.reset();
                if (trace_enabled()) {
                    std::cerr << "[moqt-session] control chunk now_ms="
                              << trace_elapsed_ms(std::chrono::steady_clock::now())
                              << " fin=" << (immediate_fin ? 1 : 0) << " bytes=["
                              << hex_dump(chunk) << "]" << std::endl;
                }
                buffer.insert(buffer.end(), chunk.begin(), chunk.end());
                fin = immediate_fin;
                continue;
            }
            if (read_status.message != "timed out waiting for stream data") {
                return read_status;
            }
        }

        while (!pending_subscription_order.empty()) {
            const std::uint64_t request_id = pending_subscription_order.front();
            pending_subscription_order.pop_front();
            auto pending_it = pending_subscriptions.find(request_id);
            if (pending_it == pending_subscriptions.end()) {
                continue;
            }

            const SubscribeMessage subscribe = pending_it->second;
            pending_subscriptions.erase(pending_it);

            const auto track_it = tracks_by_name.find(subscribe.track_name);
            if (track_it == tracks_by_name.end()) {
                const TransportStatus write_status =
                    transport.write_stream(control_stream_id,
                                           encode_request_error_message(
                                               draft, subscribe.request_id,
                                               does_not_exist_request_error_code(draft), 0,
                                               "track does not exist"),
                                           false);
                if (!write_status.ok) {
                    return write_status;
                }
                continue;
            }

            const TransportStatus write_status =
                transport.write_stream(control_stream_id,
                                       encode_subscribe_ok_message(draft,
                                                                   subscribe.request_id,
                                                                   track_it->second.alias,
                                                                   0,
                                                                   0,
                                                                   false,
                                                                   track_properties.signalled(
                                                                       subscribe.track_name)),
                                       false);
            if (!write_status.ok) {
                return write_status;
            }
            std::cerr << "[moqt-session] accepted subscribe track=" << subscribe.track_name
                      << " request_id=" << subscribe.request_id << '\n';

            ActiveSubscription active{
                .subscribe = subscribe,
                .track = track_it->second,
                .sender = std::make_shared<SubgroupSenderState>(),
                .loop_cycle = generation_availability.initial_loop_cycle(),
                .next_object_index = 0,
                .admitted_object_indices = {},
                .send_sequence_by_object_index = {},
                .subgroup_frontiers = {},
                .scheduler_frontiers = {},
                .availability_by_object_index = {},
                .pending_request_bytes = {},
                .publisher_priority =
                    priority_scheduler_internal::publisher_priority_for_request(
                        request_id, track_properties.effective(track_it->second.name)),
                .scheduling_round = 0,
                .forward_paused_by_update =
                    uses_priority_scheduler(draft) &&
                    subscribe.forward == 0,
                .completed = false,
            };

            std::size_t next_object_index = 0;
            if (find_next_matching_object_index(plan, active.subscribe, 0, next_object_index)) {
                active.next_object_index = next_object_index;
                if (uses_priority_scheduler(draft)) {
                    rebuild_priority_frontiers(
                        plan, loop_state, active, draft,
                        generation_availability);
                }
                active_subscriptions.insert_or_assign(request_id, std::move(active));
                enqueue_active_candidate(request_id,
                                         active_subscriptions.at(request_id));
                continue;
            }

            const TransportStatus finalize_status =
                finalize_subscription(transport, draft, control_stream_id, request_id, 0, completed_request_ids);
            if (!finalize_status.ok) {
                return finalize_status;
            }
            served_any_subscription = true;
        }

        if (!active_subscriptions.empty()) {
            std::vector<std::uint64_t> completed_request_ids_to_finalize;
            for (const auto& [request_id, active] : active_subscriptions) {
                if (active.completed && !held_until_track_end(active)) {
                    completed_request_ids_to_finalize.push_back(request_id);
                }
            }
            for (const auto request_id : completed_request_ids_to_finalize) {
                const auto active_it = active_subscriptions.find(request_id);
                if (active_it == active_subscriptions.end()) {
                    continue;
                }
                const TransportStatus finalize_status =
                    finalize_subscription(transport,
                                          draft,
                                          uses_request_streams(draft)
                                              ? active_it->second.request_stream_id
                                              : control_stream_id,
                                          request_id,
                                          active_it->second.sender->stream_count(),
                                          completed_request_ids);
                if (!finalize_status.ok) {
                    return finalize_status;
                }
                erase_active_subscription(request_id);
            }
            if (!completed_request_ids_to_finalize.empty()) {
                served_any_subscription = true;
                continue;
            }

            std::vector<std::uint8_t> chunk;
            bool immediate_fin = false;
            const TransportStatus read_status =
                transport.read_stream(control_read_stream_id, chunk, immediate_fin, std::chrono::milliseconds(0));
            if (read_status.ok) {
                if (trace_enabled()) {
                    std::cerr << "[moqt-session] control chunk now_ms="
                              << trace_elapsed_ms(std::chrono::steady_clock::now())
                              << " fin=" << (immediate_fin ? 1 : 0) << " bytes=["
                              << hex_dump(chunk) << "]" << std::endl;
                }
                buffer.insert(buffer.end(), chunk.begin(), chunk.end());
                fin = immediate_fin;
                continue;
            }
            if (read_status.message != "timed out waiting for stream data") {
                return read_status;
            }

            if (uses_priority_scheduler(draft)) {
                std::set<std::size_t> needed_generation_cycles;
                for (const auto& [request_id, active] :
                     active_subscriptions) {
                    static_cast<void>(request_id);
                    needed_generation_cycles.insert(active.loop_cycle);
                }
                generation_availability.retain_generations(
                    needed_generation_cycles);
                bool made_progress = false;
                bool attempted_eligible_candidate = false;
                std::vector<EligibleCandidate> blocked_candidates;
                // Paced media objects whose media time has not arrived yet. They
                // are set aside, not slept on, so a higher-priority track cannot
                // hold back a lower-priority object that is already due.
                std::vector<EligibleCandidate> not_due_candidates;
                while (!eligible_candidates.empty()) {
                    const EligibleCandidate selected = eligible_candidates.top();
                    eligible_candidates.pop();
                    if (trace_enabled() && selected.priority.group_id >= 60) {
                        std::cerr << "[moqt-session] candidate-popped request_id=" << selected.request_id
                                  << " group=" << selected.priority.group_id
                                  << " object=" << selected.priority.object_id
                                  << " media_time_us=" << selected.priority.media_time_us
                                  << " round=" << selected.priority.request_fairness_round
                                  << " generation=" << selected.scheduler_generation
                                  << " loop_cycle=" << selected.loop_cycle
                                  << " eligible_candidates_size_after_pop=" << eligible_candidates.size()
                                  << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                                  << std::endl;
                    }
                    auto active_it = active_subscriptions.find(selected.request_id);
                    if (active_it == active_subscriptions.end()) {
                        if (trace_enabled()) {
                            std::cerr << "[moqt-session] candidate-no-active-subscription request_id=" << selected.request_id
                                      << " group=" << selected.priority.group_id
                                      << " object=" << selected.priority.object_id
                                      << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                                      << std::endl;
                        }
                        continue;
                    }
                    ActiveSubscription& active = active_it->second;
                    if (active.completed || active.forward_paused_by_update ||
                        selected.scheduler_generation !=
                            active.scheduler_generation ||
                        selected.loop_cycle != active.loop_cycle ||
                        selected.priority.request_fairness_round !=
                            active.scheduling_round ||
                        active.scheduler_frontiers.empty()) {
                        if (trace_enabled()) {
                            std::cerr << "[moqt-session] candidate-discarded track=" << active.track.name
                                      << " request_id=" << selected.request_id
                                      << " plan_index=" << selected.plan_index
                                      << " completed=" << (active.completed ? 1 : 0)
                                      << " forward_paused=" << (active.forward_paused_by_update ? 1 : 0)
                                      << " selected_gen=" << selected.scheduler_generation
                                      << " active_gen=" << active.scheduler_generation
                                      << " selected_loop_cycle=" << selected.loop_cycle
                                      << " active_loop_cycle=" << active.loop_cycle
                                      << " selected_round=" << selected.priority.request_fairness_round
                                      << " active_round=" << active.scheduling_round
                                      << " scheduler_frontiers_empty=" << (active.scheduler_frontiers.empty() ? 1 : 0)
                                      << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                                      << std::endl;
                        }
                        continue;
                    }
                    auto selected_frontier_key = selected.priority;
                    selected_frontier_key.request_fairness_round = 0;
                    const auto scheduler_frontier_it =
                        active.scheduler_frontiers.find(
                            selected_frontier_key);
                    if (scheduler_frontier_it ==
                        active.scheduler_frontiers.end()) {
                        if (trace_enabled()) {
                            std::cerr << "[moqt-session] candidate-frontier-missing track=" << active.track.name
                                      << " request_id=" << selected.request_id
                                      << " plan_index=" << selected.plan_index
                                      << " group=" << selected.priority.group_id
                                      << " object=" << selected.priority.object_id
                                      << " scheduler_frontiers_size=" << active.scheduler_frontiers.size()
                                      << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                                      << std::endl;
                        }
                        continue;
                    }
                    attempted_eligible_candidate = true;
                    const auto& source_object = plan.objects[selected.plan_index];
                    const openmoq::publisher::CmsfObject object =
                        make_looped_send_object(source_object,
                                                loop_state,
                                                selected.loop_cycle);
                    const auto payload = object_payload(object);
                    if (payload.empty()) {
                        return TransportStatus::failure(
                            "transport publish requires materialized object payloads");
                    }

                    if (object.pace_with_media &&
                        std::any_of(object.after_object_indices.begin(), object.after_object_indices.end(),
                                    [&](std::size_t index) {
                                        return object_still_pending_in_subscriptions(plan, active_subscriptions,
                                                                                     index);
                                    })) {
                        not_due_candidates.push_back(selected);
                        continue;
                    }
                    if (is_paced_object(object) && !first_media_time_set) {
                        first_media_time_us = object.media_time_us;
                        first_media_time_set = true;
                    }
                    if (paced && is_paced_object(object) &&
                        object.media_time_us >= first_media_time_us &&
                        std::chrono::steady_clock::now() <
                            pacing_start + std::chrono::microseconds(object.media_time_us - first_media_time_us)) {
                        not_due_candidates.push_back(selected);
                        continue;
                    }
                    auto send_sequence_it =
                        active.send_sequence_by_object_index.find(selected.plan_index);
                    if (send_sequence_it ==
                        active.send_sequence_by_object_index.end()) {
                        const std::uint64_t send_sequence =
                            object.kind == openmoq::publisher::CmsfObjectKind::kMedia
                                ? next_send_seq()
                                : 0;
                        send_sequence_it =
                            active.send_sequence_by_object_index
                                .emplace(selected.plan_index, send_sequence)
                                .first;
                    }
                    const std::uint64_t send_seq = send_sequence_it->second;
                    trace_pacing_decision(
                        "before", send_seq, pacing_start, first_media_time_us, object, paced);
                    pace_until(pacing_start, first_media_time_us, object, paced);
                    trace_pacing_decision(
                        "after", send_seq, pacing_start, first_media_time_us, object, paced);

                    const SubgroupSenderState::ServeResult serve_result =
                        active.sender->try_serve(
                            transport,
                            draft,
                            active.track.alias,
                            send_seq,
                            object,
                            subgroup_contains_group_largest(plan,
                                                            selected.plan_index),
                            is_final_object_in_subgroup(plan,
                                                        selected.plan_index),
                            payload,
                            active.subscribe.delivery_timeouts,
                            now_function,
                            {
                                .subscriber = active.subscribe.subscriber_priority,
                                .publisher = active.publisher_priority,
                            },
                            active.availability_by_object_index.at(
                                selected.plan_index));
                    if (!serve_result.status.ok) {
                        return serve_result.status;
                    }
                    if (serve_result.disposition ==
                        SubgroupSenderState::ServeDisposition::kWouldBlock) {
                        blocked_candidates.push_back(selected);
                        const auto next_frontier_it =
                            std::next(scheduler_frontier_it);
                        if (next_frontier_it !=
                            active.scheduler_frontiers.end()) {
                            auto next_priority = *next_frontier_it;
                            next_priority.request_fairness_round =
                                active.scheduling_round;
                            eligible_candidates.push({
                                .request_id = selected.request_id,
                                .scheduler_generation =
                                    active.scheduler_generation,
                                .loop_cycle = active.loop_cycle,
                                .plan_index = next_priority.plan_index,
                                .priority = next_priority,
                            });
                        }
                        continue;
                    }

                    active.admitted_object_indices.insert(selected.plan_index);
                    active.send_sequence_by_object_index.erase(selected.plan_index);
                    active.availability_by_object_index.erase(selected.plan_index);
                    active.scheduler_frontiers.erase(
                        scheduler_frontier_it);
                    const auto frontier_it = active.subgroup_frontiers.find(
                        {static_cast<std::uint64_t>(source_object.group_id),
                         source_object.subgroup_id});
                    if (frontier_it == active.subgroup_frontiers.end() ||
                        frontier_it->second.next >=
                            frontier_it->second.object_indices.size() ||
                        frontier_it->second.object_indices[frontier_it->second.next] !=
                            selected.plan_index) {
                        return TransportStatus::failure(
                            "priority scheduler lost its subgroup frontier");
                    }
                    ++frontier_it->second.next;
                    ++active.scheduling_round;
                    if (trace_enabled()) {
                        std::cerr << "[moqt-session] frontier-advance track=" << source_object.track_name
                                  << " group=" << source_object.group_id
                                  << " subgroup=" << source_object.subgroup_id
                                  << " served_object=" << source_object.object_id
                                  << " next=" << frontier_it->second.next
                                  << " size=" << frontier_it->second.object_indices.size()
                                  << " has_successor=" << (frontier_it->second.next < frontier_it->second.object_indices.size() ? 1 : 0)
                                  << " scheduler_frontiers_size=" << active.scheduler_frontiers.size()
                                  << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                                  << std::endl;
                    }
                    if (frontier_it->second.next <
                        frontier_it->second.object_indices.size()) {
                        const std::size_t successor_index =
                            frontier_it->second
                                .object_indices[frontier_it->second.next];
                        const auto& successor = plan.objects[successor_index];
                        const auto insert_result = active.scheduler_frontiers.insert({
                            .subscriber_priority =
                                active.subscribe.subscriber_priority,
                            .publisher_priority = active.publisher_priority,
                            // Loop-adjusted -- see the matching comment in
                            // rebuild_priority_frontiers().
                            .media_time_us =
                                is_paced_object(successor)
                                    ? make_looped_object(successor, loop_state, active.loop_cycle).media_time_us
                                    : 0,
                            .request_fairness_round = 0,
                            .group_order = active.subscribe.group_order,
                            .group_id = static_cast<std::uint64_t>(
                                successor.group_id),
                            .subgroup_id = successor.subgroup_id,
                            .object_id = static_cast<std::uint64_t>(
                                successor.object_id),
                            .request_id = selected.request_id,
                            .plan_index = successor_index,
                        });
                        if (trace_enabled()) {
                            std::cerr << "[moqt-session] successor-inserted track=" << successor.track_name
                                      << " group=" << successor.group_id
                                      << " object=" << successor.object_id
                                      << " plan_index=" << successor_index
                                      << " inserted=" << (insert_result.second ? 1 : 0)
                                      << " scheduler_frontiers_size_after=" << active.scheduler_frontiers.size()
                                      << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                                      << std::endl;
                        }
                    }
                    const bool object_published =
                        serve_result.disposition ==
                        SubgroupSenderState::ServeDisposition::kAccepted;
                    if (object_published && published_sink) {
                        published_sink(object.track_name,
                                       object.group_id,
                                       object.object_id,
                                       object_payload_size(object));
                    }
                    if (object_published) {
                        std::cerr << "[moqt-session] served object send_seq=" << send_seq
                                  << " now_ms="
                                  << trace_elapsed_ms(std::chrono::steady_clock::now())
                                  << " track=" << object.track_name
                                  << " group=" << object.group_id
                                  << " object=" << object.object_id
                                  << " bytes=" << object_payload_size(object)
                                  << '\n';
                        if (object.track_name == "catalog") {
                            catalog_last_served_at = std::chrono::steady_clock::now();
                        }
                        trace_csv_write_served(
                            "served",
                            send_seq,
                            trace_elapsed_ms(std::chrono::steady_clock::now()),
                            object);
                    }

                    if (active.scheduler_frontiers.empty()) {
                        active.next_object_index = plan.objects.size();
                        active.completed = !advance_active_subscription(active);
                    }
                    resume_generation_leaders();
                    enqueue_active_candidate(selected.request_id, active);
                    for (const auto& blocked : blocked_candidates) {
                        eligible_candidates.push(blocked);
                    }
                    for (const auto& deferred : not_due_candidates) {
                        eligible_candidates.push(deferred);
                    }
                    priority_stall_started_at.reset();
                    made_progress = true;
                    break;
                }

                if (!made_progress) {
                    for (const auto& blocked : blocked_candidates) {
                        eligible_candidates.push(blocked);
                    }
                    for (const auto& deferred : not_due_candidates) {
                        eligible_candidates.push(deferred);
                    }
                    if (attempted_eligible_candidate &&
                        !blocked_candidates.empty()) {
                        const auto now = read_now(now_function);
                        if (!priority_stall_started_at.has_value()) {
                            priority_stall_started_at = now;
                        } else if (now - *priority_stall_started_at >=
                                   subscriber_timeout) {
                            const EligibleCandidate& victim =
                                blocked_candidates.back();
                            auto victim_it =
                                active_subscriptions.find(victim.request_id);
                            if (victim_it != active_subscriptions.end()) {
                                const std::uint64_t reset_code =
                                    draft == openmoq::publisher::DraftVersion::kDraft16
                                        ? 0x01
                                        : 0x05;
                                const TransportStatus reset_status =
                                    victim_it->second.sender
                                        ->cancel_all_open_subgroups(
                                            transport, reset_code);
                                if (!reset_status.ok) {
                                    return reset_status;
                                }
                                const std::uint64_t too_far_behind =
                                    draft == openmoq::publisher::DraftVersion::kDraft16
                                        ? 0x06
                                        : 0x05;
                                const TransportStatus finalize_status =
                                    finalize_subscription(
                                        transport,
                                        draft,
                                        uses_request_streams(draft)
                                            ? victim_it->second.request_stream_id
                                            : control_stream_id,
                                        victim.request_id,
                                        victim_it->second.sender->stream_count(),
                                        completed_request_ids,
                                        too_far_behind,
                                        "subscriber exceeded publisher resource limit");
                                if (!finalize_status.ok) {
                                    return finalize_status;
                                }
                                erase_active_subscription(victim.request_id);
                                served_any_subscription = true;
                            }
                            priority_stall_started_at.reset();
                            continue;
                        }
                    } else {
                        priority_stall_started_at.reset();
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                continue;
            }

            // Pick the (loop_cycle, media_time_us) of the earliest pending
            // object across all active subscriptions. Scheduling by media time
            // — rather than plan-array index — keeps tracks properly
            // interleaved when the plan lays tracks out track-by-track (e.g.
            // a single giant video group followed by a single giant audio
            // group). Ordering by plan index in that layout would send every
            // video object before any audio object, starving the audio track.
            std::size_t next_plan_index = plan.objects.size();
            std::size_t next_loop_cycle = 0;
            std::uint64_t next_media_time_us = 0;
            bool have_candidate = false;
            for (const auto& [request_id, active] : active_subscriptions) {
                static_cast<void>(request_id);
                if (active.completed) {
                    continue;
                }
                if (active.next_object_index >= plan.objects.size()) {
                    continue;
                }
                const std::uint64_t candidate_time_us = plan.objects[active.next_object_index].media_time_us;
                const bool is_earlier = !have_candidate ||
                                        active.loop_cycle < next_loop_cycle ||
                                        (active.loop_cycle == next_loop_cycle &&
                                         (candidate_time_us < next_media_time_us ||
                                          (candidate_time_us == next_media_time_us &&
                                           active.next_object_index < next_plan_index)));
                if (is_earlier) {
                    next_plan_index = active.next_object_index;
                    next_loop_cycle = active.loop_cycle;
                    next_media_time_us = candidate_time_us;
                    have_candidate = true;
                }
            }

            if (next_plan_index < plan.objects.size()) {
                const auto& source_object = plan.objects[next_plan_index];
                const openmoq::publisher::CmsfObject object =
                    make_looped_send_object(source_object, loop_state, next_loop_cycle);
                const auto payload = object_payload(object);
                if (payload.empty()) {
                    return TransportStatus::failure("transport publish requires materialized object payloads");
                }

                if (is_paced_object(object) && !first_media_time_set) {
                    first_media_time_us = object.media_time_us;
                    first_media_time_set = true;
                }
                const std::uint64_t send_seq = object.kind == openmoq::publisher::CmsfObjectKind::kMedia ? next_send_seq() : 0;
                trace_pacing_decision("before", send_seq, pacing_start, first_media_time_us, object, paced);
                pace_until(pacing_start, first_media_time_us, object, paced);
                trace_pacing_decision("after", send_seq, pacing_start, first_media_time_us, object, paced);

                for (auto& [request_id, active] : active_subscriptions) {
                    if (active.loop_cycle != next_loop_cycle || active.next_object_index != next_plan_index) {
                        continue;
                    }

                    bool object_published = false;
                    const TransportStatus write_status = active.sender->serve(
                        transport,
                        draft,
                        active.track.alias,
                        send_seq,
                        object,
                        subgroup_contains_group_largest(plan, next_plan_index),
                        is_final_object_in_subgroup(plan, next_plan_index),
                        payload,
                        active.subscribe.delivery_timeouts,
                        now_function,
                        &object_published);
                    if (!write_status.ok) {
                        return write_status;
                    }
                    // Record stats for the batch/file path too. Without this,
                    // Publisher::stats() returns zeros for everything except
                    // publish_live, even though objects are flowing.
                    if (object_published && published_sink) {
                        published_sink(object.track_name,
                                       object.group_id,
                                       object.object_id,
                                       object_payload_size(object));
                    }
                    if (object_published) {
                        std::cerr << "[moqt-session] served object send_seq=" << send_seq
                                  << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                                  << " track=" << object.track_name
                                  << " group=" << object.group_id << " object=" << object.object_id
                                  << " bytes=" << object_payload_size(object) << '\n';
                        if (object.track_name == "catalog") {
                            catalog_last_served_at = std::chrono::steady_clock::now();
                        }
                        trace_csv_write_served("served",
                                               send_seq,
                                               trace_elapsed_ms(std::chrono::steady_clock::now()),
                                               object);
                    }

                    std::size_t upcoming_object_index = 0;
                    if (find_next_matching_object_index(plan,
                                                        active.subscribe,
                                                        next_plan_index + 1,
                                                        upcoming_object_index)) {
                        active.next_object_index = upcoming_object_index;
                    } else {
                        static_cast<void>(request_id);
                        active.next_object_index = plan.objects.size();
                        active.completed =
                            !advance_subscription_to_next_loop_object(
                                plan,
                                loop_state,
                                active,
                                draft,
                                generation_availability);
                    }
                }

                served_any_subscription = true;
                continue;
            }

        }

        if (fin) {
            break;
        }

        std::vector<std::uint8_t> chunk;
        const auto read_timeout = uses_request_streams(draft)
                                      ? std::chrono::milliseconds(25)
                                      : subscriber_timeout;
        const TransportStatus read_status =
            transport.read_stream(control_read_stream_id, chunk, fin, read_timeout);
        if (!read_status.ok) {
            if (read_status.message == "timed out waiting for stream data" ||
                read_status.message == "no queued read for stream") {
                if (uses_request_streams(draft) &&
                    std::chrono::steady_clock::now() < await_subscribe_deadline) {
                    continue;
                }
                break;
            }
            if (!served_any_subscription && is_idle_subscribe_exit(read_status.message)) {
                break;
            }
            return read_status;
        }

        if (trace_enabled()) {
            std::cerr << "[moqt-session] control chunk now_ms="
                      << trace_elapsed_ms(std::chrono::steady_clock::now())
                      << " fin=" << (fin ? 1 : 0) << " bytes=[" << hex_dump(chunk)
                      << "]" << std::endl;
        }
        buffer.insert(buffer.end(), chunk.begin(), chunk.end());
    }

    if (!served_any_subscription) {
        std::cerr << "[moqt-session] no downstream SUBSCRIBE before timeout; "
                     "idle await-subscribe publish closing"
                  << " namespace=" << track_namespace
                  << " draft=" << openmoq::publisher::to_string(draft)
                  << " timeout_s=" << subscriber_timeout.count()
                  << " note=expecting relay/internal subscriber subscription"
                  << '\n';
        pending_control_bytes = std::move(buffer);
        if (!send_namespace_done) {
            return finish_after_media_event_dispatch(
                transport, active_subscriptions,
                TransportStatus::success());
        }
        return finish_after_media_event_dispatch(
            transport,
            active_subscriptions,
            write_namespace_done_for_request(
                transport, draft, control_stream_id, namespace_stream_id,
                namespace_message));
    }

    if (send_namespace_done && catalog_last_served_at.has_value()) {
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - *catalog_last_served_at);
        const auto desired_grace = std::min(subscriber_timeout, std::chrono::milliseconds(250));
        if (elapsed < desired_grace) {
            const auto remaining = desired_grace - elapsed;
            std::cerr << "[moqt-session] grace wait after catalog publish: " << remaining.count() << " ms\n";
            std::this_thread::sleep_for(remaining);
        }
    }

    pending_control_bytes = std::move(buffer);
    if (!send_namespace_done) {
        return finish_after_media_event_dispatch(
            transport, active_subscriptions,
            TransportStatus::success());
    }
    return finish_after_media_event_dispatch(
        transport,
        active_subscriptions,
        write_namespace_done_for_request(
            transport, draft, control_stream_id, namespace_stream_id,
            namespace_message));
}

TransportStatus forward_published_tracks(PublisherTransport& transport,
                                         PublishedObjectSink published_sink,
                                         const LargestSentLookup& largest_sent,
                                         std::uint64_t control_stream_id,
                                         std::uint64_t namespace_stream_id,
                                         std::uint64_t peer_control_stream_id,
                                         const openmoq::publisher::PublishPlan& plan,
                                         const LoopState& loop_state,
                                         std::span<const PublishedTrack> tracks,
                                         std::uint64_t peer_max_request_id,
                                         std::uint64_t local_max_request_id,
                                         std::string_view track_namespace,
                                         const TrackAuthorization& authorization_token,
                                         bool paced,
                                         std::chrono::milliseconds subscriber_timeout,
                                         std::vector<std::uint8_t>& pending_control_bytes,
                                         std::map<std::uint64_t, std::uint64_t>& publish_stream_ids,
                                         const NowFunction& now_function,
                                         const openmoq::publisher::TrackProperties& track_properties = {}) {
    std::map<std::string, std::uint64_t> request_id_by_track;
    std::map<std::string, PublishedTrack> tracks_by_name;
    std::map<std::uint64_t, PublishOk> publish_ok_by_request_id;
    std::uint64_t next_request_id = 2;

    for (const auto& track : tracks) {
        if (uses_peer_max_request_id(plan.draft.version) && next_request_id > peer_max_request_id) {
            return TransportStatus::failure("peer max_request_id is too small for publish requests");
        }

        request_id_by_track.emplace(track.name, next_request_id);
        tracks_by_name.emplace(track.name, track);

        const AuthorizationValues track_auth = authorization_token ? authorization_token(track.name) : AuthorizationValues{};
        const TrackMessage track_message{
            .draft = plan.draft.version,
            .track_name = track.name,
            .track_namespace = std::string(track_namespace),
            .request_id = next_request_id,
            .track_alias = track.alias,
            .largest_group_id = track.largest_group_id,
            .largest_object_id = track.largest_object_id,
            .content_exists = track.content_exists,
            .authorization_token = track_auth.token,
            .dpop_proof = track_auth.proof,
            .track_properties = track_properties.signalled(track.name),
        };
        TransportStatus status = TransportStatus::success();
        if (uses_request_streams(plan.draft.version)) {
            PublishOk publish_ok;
            std::uint64_t track_stream_id = 0;
            status = send_request_stream_and_wait(
                transport, plan.draft.version, encode_track_message(track_message), true, &publish_ok,
                &track_stream_id);
            if (status.ok) {
                publish_ok.request_id = next_request_id;
                publish_ok_by_request_id.insert_or_assign(next_request_id, publish_ok);
                publish_stream_ids.insert_or_assign(next_request_id, track_stream_id);
            }
        } else {
            status = transport.write_stream(control_stream_id, encode_track_message(track_message), false);
        }
        if (!status.ok) {
            return status;
        }
        std::cerr << "[moqt-session] publish track namespace=" << track_namespace << " track=" << track.name
                  << " request_id=" << next_request_id << " alias=" << track.alias << '\n';
        next_request_id += 2;
    }

    TransportStatus status = TransportStatus::success();
    if (!uses_request_streams(plan.draft.version)) {
        status = collect_control_acknowledgements(transport,
                                                  control_stream_id,
                                                  plan.draft.version,
                                                  0,
                                                  tracks.size(),
                                                  pending_control_bytes,
                                                  &publish_ok_by_request_id);
        if (!status.ok) {
            return status;
        }
    }

    std::map<std::string, SubgroupSenderState> sender_by_track;
    std::map<std::string, PublishedTrack> downgraded_tracks_by_name;
    auto pacing_start = std::chrono::steady_clock::now();
    std::uint64_t first_media_time_us = 0;
    bool first_media_time_set = false;
    std::size_t loop_cycle = 0;
    std::size_t cycle_start_index = 0;

    // Draft-18+ relays answer PUBLISH_OK forward=0 until a subscriber shows up,
    // then flip it with a REQUEST_UPDATE on the PUBLISH request stream.
    std::map<std::uint64_t, std::vector<std::uint8_t>> pending_publish_request_bytes;
    std::set<std::uint64_t> terminated_publish_request_ids;
    PeerRequestIdValidator peer_request_ids(plan.draft.version, local_max_request_id);
    SessionControlReader session_control;
    std::set<std::uint64_t> request_goaways;
    std::set<std::string> logged_not_forwarding;
    PeerUnidirectionalStreams peer_unidirectional_streams;
    const auto apply_forward_update = [&](const std::string& track_name,
                                          std::uint64_t request_id,
                                          std::uint64_t response_stream_id,
                                          const RequestUpdateMessage& update) -> TransportStatus {
                PublishOk& publish_ok = publish_ok_by_request_id.at(request_id);
                if (update.forward.has_value()) {
                    if (publish_ok.forward == 0 && *update.forward == 1) {
                        sender_by_track[track_name].renew_peer_stopped_subgroups(transport);
                        logged_not_forwarding.erase(track_name);
                    }
                    publish_ok.forward = *update.forward;
                }
                if (update.subscriber_priority.has_value()) {
                    publish_ok.subscriber_priority = *update.subscriber_priority;
                }
                if (update.object_delivery_timeout_ms.has_value()) {
                    publish_ok.delivery_timeouts.object_ms = *update.object_delivery_timeout_ms;
                }
                if (update.subgroup_delivery_timeout_ms.has_value()) {
                    publish_ok.delivery_timeouts.subgroup_ms = *update.subgroup_delivery_timeout_ms;
                }
                std::cerr << "[moqt-session] publish request update track=" << track_name
                          << " request_id=" << request_id
                          << " forward=" << static_cast<unsigned>(publish_ok.forward) << '\n';
                return transport.write_stream(
                    response_stream_id,
                    encode_request_ok_message(plan.draft.version, update.request_id),
                    false);
    };
    // Draft-16 has no PUBLISH request stream: the relay names the PUBLISH
    // request id as Existing Request ID in a REQUEST_UPDATE on the control
    // stream (draft-16 section 9.11).
    const auto poll_draft16_control_updates = [&]() -> TransportStatus {
        std::vector<std::uint8_t> chunk;
        bool fin = false;
        while (true) {
            const auto read_status = transport.read_stream(control_stream_id, chunk, fin, std::chrono::milliseconds(0));
            if (!read_status.ok) {
                if (!no_stream_data(read_status)) return read_status;
                break;
            }
            pending_control_bytes.insert(pending_control_bytes.end(), chunk.begin(), chunk.end());
            // A FIN here is the peer ending the session, which the publish
            // loop observes through its own writes; just stop reading.
            if (fin || chunk.empty()) break;
        }
        // Only REQUEST_UPDATEs are handled here. Anything else (a downstream
        // SUBSCRIBE, say) stays buffered, with what follows it, for
        // serve_subscriptions: handling later messages first would break the
        // strictly sequential peer request ids, and dropping it would lose a
        // request the relay is waiting on.
        std::size_t size = 0;
        if (const auto length_status =
                check_control_message_length(transport, plan.draft.version, pending_control_bytes);
            !length_status.ok) {
            return length_status;
        }
        while (next_control_message(pending_control_bytes, plan.draft.version, size)) {
            const std::span<const std::uint8_t> bytes(pending_control_bytes.data(), size);
            std::size_t offset = 0;
            std::uint64_t type = 0;
            if (!decode_moqint(bytes, offset, plan.draft.version, type)) {
                return protocol_violation(transport, "received invalid control message");
            }
            if (type != 0x02) {
                break;
            }
            const auto status = process_draft16_control_request_update(
                transport, bytes, control_stream_id, peer_request_ids,
                [&](std::uint64_t existing_request_id,
                    std::uint64_t response_stream_id,
                    const RequestUpdateMessage& update) -> TransportStatus {
                    const auto track_it = std::find_if(
                        request_id_by_track.begin(), request_id_by_track.end(),
                        [&](const auto& entry) { return entry.second == existing_request_id; });
                    if (track_it == request_id_by_track.end()) {
                        return protocol_violation(
                            transport, "REQUEST_UPDATE specified an invalid existing subscription");
                    }
                    return apply_forward_update(track_it->first, existing_request_id, response_stream_id, update);
                });
            if (!status.ok) return status;
            pending_control_bytes.erase(pending_control_bytes.begin(), pending_control_bytes.begin() + size);
        }
        return TransportStatus::success();
    };
    const auto poll_forward_updates = [&]() -> TransportStatus {
        if (plan.draft.version == DraftVersion::kDraft16) {
            return poll_draft16_control_updates();
        }
        const auto uni_status = peer_unidirectional_streams.poll(transport, plan.draft.version);
        if (!uni_status.ok) return uni_status;
        const auto control_status = session_control.poll(transport, plan.draft.version, peer_control_stream_id, pending_control_bytes);
        if (!control_status.ok) return control_status;
        return poll_retained_publish_request_updates(
            transport,
            plan.draft.version,
            request_goaways,
            request_id_by_track,
            publish_stream_ids,
            pending_publish_request_bytes,
            terminated_publish_request_ids,
            peer_request_ids,
            apply_forward_update,
            [&](const std::string& track_name, std::uint64_t request_id, bool stopped) -> TransportStatus {
                if (!stopped) return TransportStatus::success();
                // The subscriber ended the subscription: stop sending the track
                // and reset its open streams with CANCELLED.
                if (const auto it = publish_ok_by_request_id.find(request_id); it != publish_ok_by_request_id.end()) {
                    it->second.forward = 0;
                }
                return sender_by_track[track_name].cancel_all_open_subgroups(transport, kCancelledErrorCode);
            });
    };
    const auto any_forwarding = [&]() {
        return std::any_of(publish_ok_by_request_id.begin(),
                           publish_ok_by_request_id.end(),
                           [](const auto& entry) { return entry.second.forward != 0; });
    };
    // Blocks (bounded by subscriber_timeout) until some track is switched to
    // forward=1, instead of spinning through objects that cannot be sent.
    const auto await_forward = [&]() -> TransportStatus {
        const bool can_receive_updates =
            is_draft18_or_later(plan.draft.version) || plan.draft.version == DraftVersion::kDraft16;
        if (!can_receive_updates || any_forwarding()) {
            return TransportStatus::success();
        }
        std::cerr << "[moqt-session] waiting for forward=1 REQUEST_UPDATE on "
                  << request_id_by_track.size() << " track(s) timeout_ms="
                  << subscriber_timeout.count() << '\n';
        const auto deadline = std::chrono::steady_clock::now() + subscriber_timeout;
        while (!any_forwarding() && std::chrono::steady_clock::now() < deadline &&
               terminated_publish_request_ids.size() < request_id_by_track.size()) {
            const TransportStatus poll_status = poll_forward_updates();
            if (!poll_status.ok) {
                return poll_status;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return TransportStatus::success();
    };
    status = await_forward();
    if (!status.ok) {
        return status;
    }

    // Sends one pass over the plan from start_index. Tracks named in
    // only_tracks are the only ones sent when it is given.
    const auto run_pass = [&](std::size_t start_index,
                              const std::set<std::string>* only_tracks) -> TransportStatus {
        TransportStatus status = TransportStatus::success();
        for (std::size_t object_index = start_index; object_index < plan.objects.size(); ++object_index) {
            const auto& source_object = plan.objects[object_index];
            const auto track_it = tracks_by_name.find(source_object.track_name);
            if (track_it == tracks_by_name.end() ||
                (only_tracks != nullptr && !only_tracks->contains(source_object.track_name))) {
                continue;
            }
            status = poll_forward_updates();
            if (!status.ok) {
                return status;
            }
            const auto publish_ok_it = publish_ok_by_request_id.find(request_id_by_track.at(source_object.track_name));
            if (publish_ok_it == publish_ok_by_request_id.end()) {
                return TransportStatus::failure("missing PUBLISH_OK for published track");
            }
            if (publish_ok_it->second.forward == 0) {
                if (logged_not_forwarding.insert(source_object.track_name).second) {
                    std::cerr << "[moqt-session] publish accepted without forwarding track=" << source_object.track_name
                              << " request_id=" << request_id_by_track.at(source_object.track_name) << '\n';
                }
                downgraded_tracks_by_name.emplace(track_it->first, track_it->second);
                continue;
            }

            const openmoq::publisher::CmsfObject object =
                make_looped_send_object(source_object, loop_state, loop_cycle);
            const auto payload = object_payload(object);
            if (payload.empty()) {
                return TransportStatus::failure("transport publish requires materialized object payloads");
            }
            if (is_paced_object(object) && !first_media_time_set) {
                first_media_time_us = object.media_time_us;
                first_media_time_set = true;
            }
            const std::uint64_t send_seq = object.kind == openmoq::publisher::CmsfObjectKind::kMedia ? next_send_seq() : 0;
            trace_pacing_decision("before", send_seq, pacing_start, first_media_time_us, object, paced);
            pace_until(pacing_start, first_media_time_us, object, paced);
            trace_pacing_decision("after", send_seq, pacing_start, first_media_time_us, object, paced);

            bool object_published = false;
            status = sender_by_track[source_object.track_name].serve(
                transport,
                plan.draft.version,
                track_it->second.alias,
                send_seq,
                object,
                subgroup_contains_group_largest(plan, object_index),
                is_final_object_in_subgroup(plan, object_index),
                payload,
                publish_ok_it->second.delivery_timeouts,
                now_function,
                &object_published,
                {.subscriber = publish_ok_it->second.subscriber_priority,
                 .publisher = track_properties.effective(source_object.track_name)});
            const TransportStatus event_status =
                dispatch_peer_stopped_media_streams(transport,
                                                    sender_by_track);
            if (!status.ok) {
                return status;
            }
            if (!event_status.ok) {
                return event_status;
            }
            if (!object_published) {
                continue;
            }
            std::cerr << "[moqt-session] sent object send_seq=" << send_seq
                      << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                      << " track=" << object.track_name << " group=" << object.group_id
                      << " object=" << object.object_id << " bytes=" << object_payload_size(object)
                      << " kind="
                      << (object.kind == openmoq::publisher::CmsfObjectKind::kInitialization ? "catalog" : "media")
                      << '\n';
            trace_csv_write_served("sent", send_seq, trace_elapsed_ms(std::chrono::steady_clock::now()), object);
        }
        return TransportStatus::success();
    };

    while (true) {
        status = dispatch_peer_stopped_media_streams(transport,
                                                     sender_by_track);
        if (!status.ok) {
            return status;
        }
        status = run_pass(cycle_start_index, nullptr);
        if (!status.ok) {
            return status;
        }

        if (!loop_state.enabled) {
            break;
        }

        cycle_start_index = plan.objects.size();
        for (const auto& [track_name, info] : loop_state.tracks) {
            static_cast<void>(track_name);
            if (info.has_loopable_objects) {
                cycle_start_index = std::min(cycle_start_index, info.first_loop_object_index);
            }
        }
        if (cycle_start_index >= plan.objects.size()) {
            break;
        }
        // Nothing was (or can be) sent this cycle: wait for a forward update
        // rather than restarting immediately, or fall through to the
        // downgraded-track handling below.
        status = await_forward();
        if (!status.ok) {
            return status;
        }
        if (!any_forwarding()) {
            break;
        }
        ++loop_cycle;
    }

    // A relay answers PUBLISH_OK forward=0 until a subscriber shows up, so a
    // track can be switched to forward=1 only after its single pass was
    // skipped. Replay such tracks from the start of the plan. A looping
    // publish needs none of this: its next cycle picks the track up.
    if (!loop_state.enabled &&
        (is_draft18_or_later(plan.draft.version) || plan.draft.version == DraftVersion::kDraft16)) {
        std::set<std::string> replayed;
        const auto not_forwarding = [&]() {
            std::size_t count = 0;
            for (const auto& track : tracks) {
                const auto request_id = request_id_by_track.at(track.name);
                if (!replayed.contains(track.name) && publish_ok_by_request_id.at(request_id).forward == 0 &&
                    !terminated_publish_request_ids.contains(request_id)) {
                    ++count;
                }
            }
            return count;
        };
        auto deadline = std::chrono::steady_clock::now() + subscriber_timeout;
        while (not_forwarding() != 0 && std::chrono::steady_clock::now() < deadline) {
            status = poll_forward_updates();
            if (!status.ok) {
                return status;
            }
            // A control message that is not an update (a downstream SUBSCRIBE)
            // is waiting; serve_subscriptions below takes it from here.
            if (plan.draft.version == DraftVersion::kDraft16 && !pending_control_bytes.empty()) {
                break;
            }
            std::set<std::string> flipped;
            for (const auto& track : tracks) {
                const auto request_id = request_id_by_track.at(track.name);
                if (!replayed.contains(track.name) && publish_ok_by_request_id.at(request_id).forward != 0 &&
                    downgraded_tracks_by_name.contains(track.name)) {
                    flipped.insert(track.name);
                }
            }
            if (flipped.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            std::cerr << "[moqt-session] replaying " << flipped.size()
                      << " track(s) switched to forward=1 after the first pass" << '\n';
            for (const auto& name : flipped) {
                downgraded_tracks_by_name.erase(name);
                replayed.insert(name);
            }
            // The replay starts at the head of the plan, so pace it from now.
            pacing_start = std::chrono::steady_clock::now();
            first_media_time_set = false;
            status = run_pass(0, &flipped);
            if (!status.ok) {
                return status;
            }
            deadline = std::chrono::steady_clock::now() + subscriber_timeout;
        }
    }

    for (const auto& track : tracks) {
        const auto publish_ok_it = publish_ok_by_request_id.find(request_id_by_track.at(track.name));
        if (publish_ok_it == publish_ok_by_request_id.end()) {
            return TransportStatus::failure("missing PUBLISH_OK for published track");
        }
        if (publish_ok_it->second.forward == 0) {
            downgraded_tracks_by_name.emplace(track.name, track);
            continue;
        }
        if (loop_state.enabled && track_can_loop(loop_state, track.name)) {
            continue;
        }
        status = write_publish_done_for_request(transport,
                                                plan.draft.version,
                                                control_stream_id,
                                                publish_stream_ids,
                                                request_id_by_track.at(track.name),
                                                sender_by_track[track.name].stream_count());
        if (!status.ok) {
            return status;
        }
    }

    if (!downgraded_tracks_by_name.empty()) {
        std::cerr << "[moqt-session] waiting for downstream SUBSCRIBE on "
                  << downgraded_tracks_by_name.size() << " track(s) after forward=0 reply" << '\n';
        status = serve_subscriptions(transport,
                                     published_sink,
                                     largest_sent,
                                     control_stream_id,
                                     namespace_stream_id,
                                     control_stream_id,
                                     plan,
                                     loop_state,
                                     downgraded_tracks_by_name,
                                     plan.draft.version,
                                     track_namespace,
                                     paced,
                                     subscriber_timeout,
                                     pending_control_bytes,
                                     false,
                                     nullptr,
                                     nullptr,
                                     0,
                                     local_max_request_id,
                                     2,
                                     authorization_token,
                                     now_function,
                                     &peer_request_ids,
                                     track_properties);
        if (!status.ok) {
            return status;
        }
    }

    if (loop_state.enabled) {
        return finish_after_media_event_dispatch(
            transport, sender_by_track, TransportStatus::success());
    }

    return finish_after_media_event_dispatch(
        transport,
        sender_by_track,
        write_namespace_done_for_request(transport,
                                         plan.draft.version,
                                         control_stream_id,
                                         namespace_stream_id,
                                         {
                                             .draft = plan.draft.version,
                                             .track_namespace = std::string(track_namespace),
                                             .request_id = 0,
                                             .authorization_token = std::nullopt,
                                         }));
}

// The settings a PUBLISH_OK leaves a publication with. From draft 21 it states
// no Forward State, so a publication sent paused stays paused.
void apply_publication_ok(const PublishOk& publish_ok,
                          openmoq::publisher::DraftVersion draft,
                          bool sent_paused,
                          SubscribeMessage& settings) {
    apply_publish_ok_settings(publish_ok, settings);
    if (sent_paused && openmoq::publisher::is_draft21_or_later(draft)) {
        settings.forward = 0;
    }
}

// Sends a paused PUBLISH for each track (drafts 18 and later) and records it
// as dormant, to be served once the relay resumes it.
TransportStatus publish_tracks_paused(PublisherTransport& transport,
                                      openmoq::publisher::DraftVersion draft,
                                      std::span<const PublishedTrack> tracks,
                                      std::uint64_t first_request_id,
                                      std::uint64_t peer_max_request_id,
                                      std::string_view track_namespace,
                                      const TrackAuthorization& authorization_token,
                                      const openmoq::publisher::TrackProperties& track_properties,
                                      PausedPublications& publications,
                                      std::map<std::uint64_t, DormantPublishedTrack>& dormant) {
    std::uint64_t request_id = first_request_id;
    for (const auto& track : tracks) {
        if (uses_peer_max_request_id(draft) && request_id > peer_max_request_id) {
            return TransportStatus::failure("peer max_request_id is too small for publish requests");
        }
        const AuthorizationValues track_auth = authorization_token ? authorization_token(track.name) : AuthorizationValues{};
        TrackMessage message{
            .draft = draft,
            .track_name = track.name,
            .track_namespace = std::string(track_namespace),
            .request_id = request_id,
            .track_alias = track.alias,
            .largest_group_id = track.largest_group_id,
            .largest_object_id = track.largest_object_id,
            .content_exists = track.content_exists,
            .authorization_token = track_auth.token,
            .dpop_proof = track_auth.proof,
            .track_properties = track_properties.signalled(track.name),
        };
        message.forward = false;
        PublishOk publish_ok;
        std::uint64_t stream_id = 0;
        std::vector<std::uint8_t> trailing;
        const TransportStatus status = send_request_stream_and_wait(
            transport, draft, encode_track_message(message), true, &publish_ok, &stream_id, &trailing);
        if (!status.ok) {
            return status;
        }
        publications.request_id_by_track.insert_or_assign(track.name, request_id);
        publications.stream_by_request_id.insert_or_assign(request_id, stream_id);
        publications.pending_bytes.insert_or_assign(request_id, std::move(trailing));
        // Up to draft 20 PUBLISH_OK states the Forward State, 1 when it omits
        // it. From draft 21 it states none, so the value sent stands.
        if (!openmoq::publisher::is_draft21_or_later(draft) && publish_ok.forward != 0) {
            publications.forwarding_at_accept.insert(request_id);
        }
        dormant.insert_or_assign(
            request_id,
            DormantPublishedTrack{
                .subscribe =
                    SubscribeMessage{
                        .request_id = request_id,
                        .track_namespace = split_track_namespace_components(track_namespace),
                        .track_name = track.name,
                        .subscriber_priority = publish_ok.subscriber_priority,
                        .group_order = publish_ok.group_order,
                        .forward = 0,
                        .filter_type = publish_ok.filter_type == 0 ? 0x03 : publish_ok.filter_type,
                        .start_group_id = publish_ok.start_group_id,
                        .start_object_id = publish_ok.start_object_id,
                        .end_group_id = publish_ok.end_group_id,
                        .end_object_id = publish_ok.end_object_id,
                        .delivery_timeouts = publish_ok.delivery_timeouts,
                    },
                .track = track,
            });
        std::cerr << "[moqt-session] publish paused track=" << track.name << " request_id=" << request_id << '\n';
        request_id += 2;
    }
    return TransportStatus::success();
}

TransportStatus publish_selected_tracks(PublisherTransport& transport,
                                        std::uint64_t control_stream_id,
                                        const openmoq::publisher::PublishPlan& plan,
                                        const LoopState& loop_state,
                                        std::span<const PublishedTrack> tracks,
                                        std::uint64_t peer_max_request_id,
                                        std::string_view track_namespace,
                                        const TrackAuthorization& authorization_token,
                                        bool paced,
                                        std::vector<std::uint8_t>& pending_control_bytes,
                                        std::map<std::uint64_t, std::uint64_t>& publish_stream_ids,
                                        std::map<std::uint64_t, DormantPublishedTrack>* dormant_published_tracks,
                                        std::map<std::uint64_t, std::uint64_t>* request_id_by_track_alias,
                                        const NowFunction& now_function,
                                        std::uint64_t first_request_id,
                                        std::optional<std::uint64_t> subscribe_tracks_request_id,
                                        const openmoq::publisher::TrackProperties& track_properties) {
    if (tracks.empty()) {
        return TransportStatus::success();
    }

    std::map<std::string, std::uint64_t> request_id_by_track;
    std::map<std::string, PublishedTrack> tracks_by_name;
    std::map<std::uint64_t, PublishOk> publish_ok_by_request_id;
    std::uint64_t next_request_id = first_request_id;

    for (const auto& track : tracks) {
        if (uses_peer_max_request_id(plan.draft.version) && next_request_id > peer_max_request_id) {
            return TransportStatus::failure("peer max_request_id is too small for publish requests");
        }

        request_id_by_track.emplace(track.name, next_request_id);
        tracks_by_name.emplace(track.name, track);
        const AuthorizationValues track_auth = authorization_token ? authorization_token(track.name) : AuthorizationValues{};
        const TrackMessage track_message{
            .draft = plan.draft.version,
            .track_name = track.name,
            .track_namespace = std::string(track_namespace),
            .request_id = next_request_id,
            .track_alias = track.alias,
            .largest_group_id = track.largest_group_id,
            .largest_object_id = track.largest_object_id,
            .content_exists = track.content_exists,
            .authorization_token = track_auth.token,
            .dpop_proof = track_auth.proof,
            .subscribe_tracks_request_id = subscribe_tracks_request_id,
            .track_properties = track_properties.signalled(track.name),
        };
        TransportStatus status = TransportStatus::success();
        if (uses_request_streams(plan.draft.version)) {
            PublishOk publish_ok;
            std::uint64_t track_stream_id = 0;
            status = send_request_stream_and_wait(
                transport, plan.draft.version, encode_track_message(track_message), true, &publish_ok,
                &track_stream_id);
            if (status.ok) {
                publish_ok.request_id = next_request_id;
                publish_ok_by_request_id.insert_or_assign(next_request_id, publish_ok);
                publish_stream_ids.insert_or_assign(next_request_id, track_stream_id);
            }
        } else {
            status = transport.write_stream(control_stream_id, encode_track_message(track_message), false);
        }
        if (!status.ok) {
            return status;
        }
        std::cerr << "[moqt-session] publish selected track namespace=" << track_namespace
                  << " track=" << track.name << " request_id=" << next_request_id
                  << " alias=" << track.alias << '\n';
        next_request_id += 2;
    }

    TransportStatus status = TransportStatus::success();
    if (!uses_request_streams(plan.draft.version)) {
        status = collect_control_acknowledgements(transport,
                                                  control_stream_id,
                                                  plan.draft.version,
                                                  0,
                                                  tracks.size(),
                                                  pending_control_bytes,
                                                  &publish_ok_by_request_id);
        if (!status.ok) {
            return status;
        }
    }

    const auto pacing_start = std::chrono::steady_clock::now();
    std::uint64_t first_media_time_us = 0;
    bool first_media_time_set = false;
    std::map<std::string, SubgroupSenderState> sender_by_track;

    std::size_t loop_cycle = 0;
    std::size_t cycle_start_index = 0;
    while (true) {
        status = dispatch_peer_stopped_media_streams(transport,
                                                     sender_by_track);
        if (!status.ok) {
            return status;
        }
        for (std::size_t object_index = cycle_start_index; object_index < plan.objects.size(); ++object_index) {
            const auto& source_object = plan.objects[object_index];
            const auto track_it = tracks_by_name.find(source_object.track_name);
            if (track_it == tracks_by_name.end()) {
                continue;
            }

            const auto publish_ok_it = publish_ok_by_request_id.find(request_id_by_track.at(source_object.track_name));
            if (publish_ok_it == publish_ok_by_request_id.end()) {
                return TransportStatus::failure("missing PUBLISH_OK for published track");
            }
            if (publish_ok_it->second.forward == 0) {
                if (dormant_published_tracks != nullptr) {
                    dormant_published_tracks->insert_or_assign(
                        request_id_by_track.at(source_object.track_name),
                        DormantPublishedTrack{
                            .subscribe =
                                SubscribeMessage{
                                    .request_id = request_id_by_track.at(source_object.track_name),
                                    .track_namespace = split_track_namespace_components(track_namespace),
                                    .track_name = source_object.track_name,
                                    .subscriber_priority = publish_ok_it->second.subscriber_priority,
                                    .group_order = publish_ok_it->second.group_order,
                                    .forward = publish_ok_it->second.forward,
                                    .filter_type = publish_ok_it->second.filter_type == 0 ? 0x03 : publish_ok_it->second.filter_type,
                                    .start_group_id = publish_ok_it->second.start_group_id,
                                    .start_object_id = publish_ok_it->second.start_object_id,
                                    .end_group_id = publish_ok_it->second.end_group_id,
                                    .end_object_id = publish_ok_it->second.end_object_id,
                                    .delivery_timeouts = publish_ok_it->second.delivery_timeouts,
                                },
                            .track = track_it->second,
                        });
                }
                if (request_id_by_track_alias != nullptr) {
                    request_id_by_track_alias->insert_or_assign(track_it->second.alias,
                                                                request_id_by_track.at(source_object.track_name));
                }
                continue;
            }

            const openmoq::publisher::CmsfObject object =
                make_looped_send_object(source_object, loop_state, loop_cycle);
            const auto payload = object_payload(object);
            if (payload.empty()) {
                return TransportStatus::failure("transport publish requires materialized object payloads");
            }
            if (is_paced_object(object) && !first_media_time_set) {
                first_media_time_us = object.media_time_us;
                first_media_time_set = true;
            }
            const std::uint64_t send_seq = object.kind == openmoq::publisher::CmsfObjectKind::kMedia ? next_send_seq() : 0;
            trace_pacing_decision("before", send_seq, pacing_start, first_media_time_us, object, paced);
            pace_until(pacing_start, first_media_time_us, object, paced);
            trace_pacing_decision("after", send_seq, pacing_start, first_media_time_us, object, paced);

            bool object_published = false;
            status = sender_by_track[source_object.track_name].serve(
                transport,
                plan.draft.version,
                track_it->second.alias,
                send_seq,
                object,
                subgroup_contains_group_largest(plan, object_index),
                is_final_object_in_subgroup(plan, object_index),
                payload,
                publish_ok_it->second.delivery_timeouts,
                now_function,
                &object_published,
                {.subscriber = publish_ok_it->second.subscriber_priority,
                 .publisher = track_properties.effective(source_object.track_name)});
            const TransportStatus event_status =
                dispatch_peer_stopped_media_streams(transport,
                                                    sender_by_track);
            if (!status.ok) {
                return status;
            }
            if (!event_status.ok) {
                return event_status;
            }
            if (!object_published) {
                continue;
            }
            std::cerr << "[moqt-session] sent selected object send_seq=" << send_seq
                      << " now_ms=" << trace_elapsed_ms(std::chrono::steady_clock::now())
                      << " track=" << object.track_name
                      << " group=" << object.group_id
                      << " object=" << object.object_id
                      << " bytes=" << object_payload_size(object)
                      << " kind="
                      << (object.kind == openmoq::publisher::CmsfObjectKind::kInitialization ? "catalog" : "media")
                      << '\n';
            trace_csv_write_served("sent_selected",
                                   send_seq,
                                   trace_elapsed_ms(std::chrono::steady_clock::now()),
                                   object);
        }

        if (!loop_state.enabled) {
            break;
        }

        cycle_start_index = plan.objects.size();
        for (const auto& track : tracks) {
            const TrackLoopInfo* info = find_track_loop_info(loop_state, track.name);
            if (info != nullptr && info->has_loopable_objects) {
                cycle_start_index = std::min(cycle_start_index, info->first_loop_object_index);
            }
        }
        if (cycle_start_index >= plan.objects.size()) {
            break;
        }
        ++loop_cycle;
    }

    for (const auto& track : tracks) {
        const auto publish_ok_it = publish_ok_by_request_id.find(request_id_by_track.at(track.name));
        if (publish_ok_it == publish_ok_by_request_id.end()) {
            return TransportStatus::failure("missing PUBLISH_OK for published track");
        }
        if (publish_ok_it->second.forward == 0) {
            std::cerr << "[moqt-session] selected publish accepted without forwarding track=" << track.name
                      << " request_id=" << request_id_by_track.at(track.name) << '\n';
            continue;
        }
        if (loop_state.enabled && track_can_loop(loop_state, track.name)) {
            continue;
        }
        status = write_publish_done_for_request(transport,
                                                plan.draft.version,
                                                control_stream_id,
                                                publish_stream_ids,
                                                request_id_by_track.at(track.name),
                                                sender_by_track[track.name].stream_count());
        if (!status.ok) {
            return status;
        }
    }

    return finish_after_media_event_dispatch(
        transport, sender_by_track, TransportStatus::success());
}

// RAII guard ensuring the catalog subscription's deferred PUBLISH_DONE (see
// each publish_live() overload's catalog_publish_done_deferred /
// catalog_publish_done_sender local variables) is sent on every exit path
// from publish_live() -- not just the graceful end-of-loop cleanup, but also
// the roughly dozen early `return status;` sites triggered by
// drain_queue()/process_control_messages()/maybe_republish_catalog()/
// read_stream() failures partway through the loop. Before this guard
// existed, those early returns skipped the catalog cleanup entirely,
// silently dropping the completion signal -- exactly the "worse than the
// one-shot default" outcome the deferral was meant to avoid, not cause.
// Hand-editing each early-return site was rejected deliberately: that is
// how one gets missed, and a future `return` added to the loop would
// silently reintroduce the bug. A scope guard, constructed once before the
// loop, fires unconditionally when the enclosing function returns by any
// path -- normal, error, or exception unwinding -- so there is nothing left
// to miss.
class DeferredCatalogPublishDoneGuard {
public:
    DeferredCatalogPublishDoneGuard(bool& deferred, std::function<TransportStatus()>& sender)
        : deferred_(deferred), sender_(sender) {}

    DeferredCatalogPublishDoneGuard(const DeferredCatalogPublishDoneGuard&) = delete;
    DeferredCatalogPublishDoneGuard& operator=(const DeferredCatalogPublishDoneGuard&) = delete;

    // Must not throw: this can run during stack unwinding, and a throwing
    // destructor there would call std::terminate. Any failure sending the
    // PUBLISH_DONE is logged, not propagated -- there is no TransportStatus
    // for a destructor to return to begin with.
    ~DeferredCatalogPublishDoneGuard() {
        if (!deferred_) {
            return;
        }
        try {
            if (sender_) {
                const TransportStatus status = sender_();
                if (!status.ok) {
                    std::cerr << "[moqt-session] warning: failed to send deferred catalog "
                                 "PUBLISH_DONE while exiting: "
                              << status.message << '\n';
                }
            }
        } catch (const std::exception& e) {
            std::cerr << "[moqt-session] warning: exception sending deferred catalog PUBLISH_DONE "
                         "while exiting: "
                      << e.what() << '\n';
        } catch (...) {
            std::cerr << "[moqt-session] warning: unknown exception sending deferred catalog "
                         "PUBLISH_DONE while exiting\n";
        }
        deferred_ = false;
    }

private:
    bool& deferred_;
    std::function<TransportStatus()>& sender_;
};

// Strict RFC 3629 check: rejects overlong forms, surrogates, and code points
// above U+10FFFF. LOC Codec String is defined as UTF-8.
bool is_valid_utf8(std::string_view text) {
    const auto byte = [&text](std::size_t index) { return static_cast<std::uint8_t>(text[index]); };
    for (std::size_t i = 0; i < text.size();) {
        const std::uint8_t lead = byte(i);
        std::size_t length = 0;
        std::uint8_t min_second = 0x80;
        std::uint8_t max_second = 0xbf;
        if (lead < 0x80) {
            ++i;
            continue;
        } else if (lead >= 0xc2 && lead <= 0xdf) {
            length = 2;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            length = 3;
            if (lead == 0xe0) min_second = 0xa0;
            if (lead == 0xed) max_second = 0x9f;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            length = 4;
            if (lead == 0xf0) min_second = 0x90;
            if (lead == 0xf4) max_second = 0x8f;
        } else {
            return false;
        }
        if (text.size() - i < length || byte(i + 1) < min_second || byte(i + 1) > max_second) return false;
        for (std::size_t k = 2; k < length; ++k) {
            if ((byte(i + k) & 0xc0) != 0x80) return false;
        }
        i += length;
    }
    return true;
}

}  // namespace

namespace priority_scheduler_internal {

TransportStatus exercise_terminal_completion_overflow_for_testing(
    PublisherTransport& transport,
    bool renew_peer_stops_after_overflow) {
    std::map<std::string, SubgroupSenderState> senders;
    SubgroupSenderState& sender = senders["terminal-overflow"];
    constexpr std::size_t kSparseRangeCapacity = 256;
    const std::array<std::uint8_t, 1> payload{0x42};
    for (std::size_t index = 0; index <= kSparseRangeCapacity; ++index) {
        const openmoq::publisher::CmsfObject object{
            .kind = openmoq::publisher::CmsfObjectKind::kMedia,
            .track_name = "terminal-overflow",
            .group_id = 17,
            .subgroup_id = index * 2,
            .object_id = 0,
            .media_time_us = 0,
            .media_duration_us = 0,
            .payload = {},
            .owned_payload = {},
        };
        const SubgroupSenderState::ServeResult serve_result = sender.try_serve(
            transport,
            openmoq::publisher::DraftVersion::kDraft16,
            1,
            index,
            object,
            true,
            false,
            payload,
            {},
            steady_now_function(),
            {128, 128});
        if (!serve_result.status.ok) {
            return serve_result.status;
        }
        const TransportStatus dispatch_status =
            finish_after_media_event_dispatch(
                transport, senders, TransportStatus::success());
        if (!dispatch_status.ok) {
            if (renew_peer_stops_after_overflow) {
                sender.renew_peer_stopped_subgroups(transport);
            }
            // Model an otherwise-successful operation exit after the event
            // was already acknowledged. The sender's terminal status must
            // remain observable, including across draft-18-style renewal.
            return finish_after_media_event_dispatch(
                transport, senders, TransportStatus::success());
        }
    }
    return TransportStatus::success();
}

}  // namespace priority_scheduler_internal

namespace live_srt_internal {

TransportStatus exercise_live_srt_publish_flow_for_testing(
    PublisherTransport& transport,
    openmoq::publisher::DraftVersion draft,
    std::size_t* control_poll_count,
    bool trigger_resource_limit,
    std::uint64_t initial_object_timeout_ms,
    std::uint8_t initial_subscriber_priority,
    const NowFunction& now_function,
    const std::function<void()>& after_queue_admission,
    bool final_in_subgroup) {
    std::atomic<bool> stop_requested = false;
    LiveSrtQueueAdapter queue(stop_requested);
    if (trigger_resource_limit) {
        openmoq::publisher::MediaFragment retained_fragment;
        retained_fragment.track_name = "video";
        retained_fragment.duration_us = 2'000'000;
        retained_fragment.is_video_keyframe = true;
        retained_fragment.payload.owned_bytes = {'V'};
        if (admit_live_srt_fragment(
                queue, std::move(retained_fragment), now_function) !=
            openmoq::publisher::LiveMediaAdmission::kAccepted) {
            return TransportStatus::failure(
                "failed to prepare live SRT stalled-admission test");
        }
    }

    std::map<std::string, SubgroupSenderState> sender_by_track;
    SubgroupSenderState& sender = sender_by_track["video"];
    std::map<std::uint64_t, SubscribeMessage> active_subscriptions;
    active_subscriptions.emplace(
        1,
        SubscribeMessage{
            .request_id = 1,
            .track_namespace = {},
            .track_name = "video",
            .subscriber_priority = initial_subscriber_priority,
            .group_order = 1,
            .forward = 1,
            .filter_type = 0x01,
            .end_object_id = std::nullopt,
            .delivery_timeouts =
                {.object_ms = initial_object_timeout_ms,
                 .subgroup_ms = 0},
        });
    std::map<std::uint64_t, std::uint64_t>
        active_subscription_stream_ids{{1, 5}};
    std::vector<std::uint8_t> pending_control_bytes;
    bool control_fin = false;
    LiveSrtPublishFlow::ProcessControlMessages process_control_messages;

    if (trigger_resource_limit) {
        for (std::uint64_t subgroup_id = 0; subgroup_id < 2;
             ++subgroup_id) {
            const std::uint8_t marker =
                subgroup_id == 0 ? 'A' : 'B';
            const openmoq::publisher::CmsfObject prefix_object{
                .kind = openmoq::publisher::CmsfObjectKind::kMedia,
                .track_name = "video",
                .group_id = 1,
                .subgroup_id = subgroup_id,
                .object_id = 0,
                .payload = {},
                .owned_payload = {marker},
            };
            const auto prefix_result = sender.try_serve(
                transport,
                draft,
                1,
                subgroup_id + 1,
                prefix_object,
                true,
                false,
                prefix_object.owned_payload,
                {},
                now_function,
                {.subscriber = initial_subscriber_priority,
                 .publisher = 128});
            if (!prefix_result.status.ok ||
                prefix_result.disposition !=
                    SubgroupSenderState::ServeDisposition::kAccepted) {
                return prefix_result.status.ok
                           ? TransportStatus::failure(
                                 "failed to prepare open SRT subgroup")
                           : prefix_result.status;
            }
        }

        process_control_messages = []() {
            return std::pair{TransportStatus::success(), std::size_t{0}};
        };
        LiveSrtPublishFlow flow(
            transport,
            draft,
            0,
            queue,
            pending_control_bytes,
            control_fin,
            process_control_messages,
            active_subscriptions,
            active_subscription_stream_ids,
            sender_by_track,
            now_function);
        std::size_t finalization_polls = 0;
        const TransportStatus finalization_status = flow.finish_group(
            sender,
            {},
            [&]() {
                ++finalization_polls;
                if (finalization_polls == 1) {
                    return;
                }
                if (control_poll_count != nullptr) {
                    ++*control_poll_count;
                }
                openmoq::publisher::MediaFragment overflow;
                overflow.track_name = "audio";
                overflow.start_time_us = 2'000'000;
                overflow.duration_us = 1;
                overflow.payload.owned_bytes = {'R'};
                static_cast<void>(admit_live_srt_fragment(
                    queue, std::move(overflow), now_function));
            });
        return flow.terminate_resource(finalization_status);
    }

    openmoq::publisher::MediaFragment queued_object;
    queued_object.track_name = "video";
    queued_object.group_id = 1;
    queued_object.object_id = 0;
    queued_object.duration_us = 1;
    queued_object.is_video_keyframe = true;
    queued_object.payload.owned_bytes = {'X'};
    if (admit_live_srt_fragment(
            queue, std::move(queued_object), now_function) !=
        openmoq::publisher::LiveMediaAdmission::kAccepted) {
        return TransportStatus::failure(
            "failed to queue live SRT admission test object");
    }
    if (after_queue_admission) {
        after_queue_admission();
    }
    std::optional<openmoq::publisher::MediaFragment> popped_object =
        queue.try_pop();
    if (!popped_object.has_value()) {
        return TransportStatus::failure(
            "failed to pop live SRT admission test object");
    }
    const auto object_available_at =
        live_srt_fragment_available_at(*popped_object);
    const openmoq::publisher::CmsfObject object{
        .kind = openmoq::publisher::CmsfObjectKind::kMedia,
        .track_name = popped_object->track_name,
        .group_id = popped_object->group_id,
        .subgroup_id = 0,
        .object_id = popped_object->object_id,
        .payload = {},
        .owned_payload = std::move(popped_object->payload.owned_bytes),
    };
    PeerRequestIdValidator peer_request_ids(draft, 100);
    const TransportStatus initial_request_id_status =
        peer_request_ids.validate(transport, 1);
    if (!initial_request_id_status.ok) {
        return initial_request_id_status;
    }
    process_control_messages = [&]()
        -> std::pair<TransportStatus, std::size_t> {
            if (control_poll_count != nullptr) {
                ++*control_poll_count;
            }
            std::size_t message_size = 0;
            if (const auto length_status = check_control_message_length(transport, draft, pending_control_bytes);
                !length_status.ok) {
                return {length_status, 0};
            }
            while (next_control_message(
                pending_control_bytes, draft, message_size)) {
                const std::vector<std::uint8_t> message(
                    pending_control_bytes.begin(),
                    pending_control_bytes.begin() +
                        static_cast<std::ptrdiff_t>(message_size));
                const TransportStatus update_status =
                    process_draft16_control_request_update(
                        transport,
                        message,
                        0,
                        peer_request_ids,
                        [&](std::uint64_t existing_request_id,
                            std::uint64_t response_stream_id,
                            const RequestUpdateMessage& update) {
                            const auto active_it =
                                active_subscriptions.find(
                                    existing_request_id);
                            if (active_it ==
                                active_subscriptions.end()) {
                                return protocol_violation(
                                    transport,
                                    "REQUEST_UPDATE specified an invalid existing subscription");
                            }
                            apply_request_update(
                                active_it->second, update);
                            return transport.write_stream(
                                response_stream_id,
                                encode_request_ok_message(
                                    draft, update.request_id),
                                false);
                        });
                if (!update_status.ok) {
                    return {update_status, 0};
                }
                pending_control_bytes.erase(
                    pending_control_bytes.begin(),
                    pending_control_bytes.begin() +
                        static_cast<std::ptrdiff_t>(message_size));
            }
            return {TransportStatus::success(), 0};
        };
    LiveSrtPublishFlow flow(
        transport,
        draft,
        0,
        queue,
        pending_control_bytes,
        control_fin,
        process_control_messages,
        active_subscriptions,
        active_subscription_stream_ids,
        sender_by_track,
        now_function);
    bool published = false;
    const TransportStatus status = flow.serve_object(
        sender,
        1,
        1,
        object,
        object.owned_payload,
        object_available_at,
        [&]() {
            return LiveSrtSchedulingOptions{
                .delivery_timeouts = delivery_timeouts_for_track(
                    active_subscriptions, "video"),
                .priority =
                    {.subscriber = subscriber_priority_for_track(
                         active_subscriptions, "video"),
                     .publisher = 128},
            };
        },
        [&]() {
            return live_object_matches_request_union(
                object, draft, active_subscriptions);
        },
        &published,
        final_in_subgroup);
    if (!is_live_srt_resource_limit(status)) {
        return status;
    }
    return flow.terminate_resource(status);
}

}  // namespace live_srt_internal

MoqtSession::MoqtSession(PublisherTransport& transport,
                         std::string track_namespace,
                         bool auto_forward,
                         bool publish_catalog,
                         bool paced,
                         std::chrono::seconds subscriber_timeout,
                         openmoq::publisher::cat4moq::AuthorizationConfig authorization,
                         NowFunction now_function)
    : MoqtSession(transport,
                  std::move(track_namespace),
                  auto_forward,
                  publish_catalog,
                  paced,
                  false,
                  subscriber_timeout,
                  std::move(authorization),
                  std::move(now_function)) {}

MoqtSession::MoqtSession(PublisherTransport& transport,
                         std::string track_namespace,
                         bool auto_forward,
                         bool publish_catalog,
                         bool paced,
                         bool loop,
                         std::chrono::seconds subscriber_timeout,
                         openmoq::publisher::cat4moq::AuthorizationConfig authorization,
                         NowFunction now_function)
    : transport_(transport),
      track_namespace_(std::move(track_namespace)),
      auto_forward_(auto_forward),
      publish_catalog_(publish_catalog),
      paced_(paced),
      loop_(loop),
      subscriber_timeout_(subscriber_timeout),
      authorization_(std::move(authorization)),
      now_function_(now_function ? std::move(now_function) : steady_now_function()) {}

void MoqtSession::reset_publish_stats() {
    // Only the session's own totals restart: the shared per-track counters
    // span every session of a Publisher.
    publish_stats_.bytes_published.store(0, std::memory_order_relaxed);
    publish_stats_.objects_published.store(0, std::memory_order_relaxed);
    publish_stats_.groups_published.store(0, std::memory_order_relaxed);
    last_group_by_track_.clear();
    largest_sent_by_track_.clear();
}

void MoqtSession::record_published_object(const std::string& track_name,
                                          std::uint64_t group_id,
                                          std::uint64_t object_id,
                                          std::size_t payload_bytes) {
    const std::pair<std::size_t, std::size_t> sent{static_cast<std::size_t>(group_id),
                                                   static_cast<std::size_t>(object_id)};
    auto [largest_it, first_sent] = largest_sent_by_track_.emplace(track_name, sent);
    if (!first_sent) {
        largest_it->second = std::max(largest_it->second, sent);
    }
    publish_stats_.bytes_published.fetch_add(static_cast<std::uint64_t>(payload_bytes), std::memory_order_relaxed);
    publish_stats_.objects_published.fetch_add(1, std::memory_order_relaxed);
    auto [it, inserted] = last_group_by_track_.emplace(track_name, group_id);
    if (inserted || it->second != group_id) {
        publish_stats_.groups_published.fetch_add(1, std::memory_order_relaxed);
        it->second = group_id;
    }
    counters_->record_published(track_name, group_id, payload_bytes);
}

std::optional<std::pair<std::size_t, std::size_t>> MoqtSession::largest_sent_object(
    const std::string& track_name) const {
    const auto it = largest_sent_by_track_.find(track_name);
    if (it == largest_sent_by_track_.end()) {
        return std::nullopt;
    }
    return it->second;
}

MoqtSession::PublishStats MoqtSession::publish_stats() const {
    return PublishStats{
        .bytes_published = publish_stats_.bytes_published.load(std::memory_order_relaxed),
        .objects_published = publish_stats_.objects_published.load(std::memory_order_relaxed),
        .groups_published = publish_stats_.groups_published.load(std::memory_order_relaxed),
    };
}

void MoqtSession::remember_catalog_delivery_timeouts(DeliveryTimeouts delivery_timeouts) {
    std::lock_guard<std::mutex> lock(catalog_delivery_timeouts_mutex_);
    catalog_delivery_timeouts_ = delivery_timeouts;
}

DeliveryTimeouts MoqtSession::catalog_delivery_timeouts_snapshot() const {
    std::lock_guard<std::mutex> lock(catalog_delivery_timeouts_mutex_);
    return catalog_delivery_timeouts_;
}

TransportStatus MoqtSession::send_catalog_objects(
    openmoq::publisher::DraftVersion draft_version,
    std::uint64_t track_alias,
    const std::vector<openmoq::publisher::CatalogObject>& objects,
    DeliveryTimeouts delivery_timeouts,
    std::size_t* streams_opened) {
    if (streams_opened != nullptr) {
        *streams_opened = 0;
    }
    for (const auto& object : objects) {
        // Precondition this function relies on, not an invariant that always
        // holds: a fresh SubgroupSenderState per call only opens a stream
        // correctly for object_id 0, the start of a subgroup.
        // CatalogPublisher::publish() returns deltas at object_id >= 1 in the
        // CURRENT group (MSF section 5.3) -- nothing in this codebase drives
        // that path onto the wire today (see docs/status.md), but the type
        // does not forbid it, and send_catalog() (this function's only
        // caller alongside force_independent()/end_broadcast(), which always
        // emit object_id 0) calls publish() directly. A subgroup maps to
        // exactly one MOQT stream, so a delta object would need to continue
        // an already-open stream, not start a fresh one via a new
        // SubgroupSenderState -- that would open a second stream for the
        // same (group, subgroup) key. Fail loudly rather than silently do
        // that if a future producer ever starts emitting deltas.
        if (object.object_id != 0) {
            return TransportStatus::failure(
                "send_catalog_objects only supports independent catalogs (object_id 0); a "
                "delta object would need to continue an already-open stream, not start a new "
                "one");
        }
        const openmoq::publisher::CmsfObject catalog_object{
            .kind = openmoq::publisher::CmsfObjectKind::kInitialization,
            .track_name = "catalog",
            .group_id = object.group_id,
            .subgroup_id = object.subgroup_id,
            .object_id = object.object_id,
            .media_time_us = 0,
            .media_duration_us = 0,
            .payload = {},
            .owned_payload = std::vector<std::uint8_t>(object.payload.begin(), object.payload.end()),
        };
        SubgroupSenderState catalog_sender;
        bool object_published = false;
        const TransportStatus status = catalog_sender.serve(
            transport_, draft_version, track_alias, 0,
            catalog_object, true, true,
            std::span<const std::uint8_t>(catalog_object.owned_payload),
            delivery_timeouts,
            now_function_,
            &object_published,
            {.subscriber = 128, .publisher = track_properties_.effective("catalog")});
        if (streams_opened != nullptr) {
            *streams_opened += catalog_sender.stream_count();
        }
        if (!status.ok) {
            return status;
        }
        if (object_published) {
            record_published_object("catalog", object.group_id, object.object_id, object.payload.size());
            std::lock_guard<std::mutex> lock(last_catalog_object_mutex_);
            retain_sent_catalog_locked(object);
        }
    }
    return TransportStatus::success();
}

namespace {

// Draft-22 §3.4: the fill range is the LOCATION_FILTER inside FILL_PARAMETERS,
// or the subscription's own when the fill carries none, evaluated with the
// Fetch rules, so it never extends beyond Largest Object. Reports whether that
// range includes `location`, the Largest Object itself.
bool fill_range_includes_largest(const SubscribeMessage& subscribe,
                                 std::pair<std::uint64_t, std::uint64_t> location) {
    const auto& form = subscribe.fill_location_filter ? subscribe.fill_location_filter : subscribe.location_filter;
    if (!form) return true;  // no Location filter: the whole track
    const std::pair<std::uint64_t, std::uint64_t> start{form->start_group, form->start_object};
    switch (form->type) {
        case 0x00:  // None
            return true;
        case 0x01:  // Relative Start {Largest.Group + 1 - StartGroup, 0}
            return form->start_group >= 1;
        case 0x02:  // Absolute Start
            return start <= location;
        case 0x03:  // Absolute Start, Group End
            return start <= location && location.first <= form->start_group + form->end_group_delta;
        case 0x04:  // Absolute Range
            return start <= location &&
                   location <= std::pair{form->start_group + form->end_group_delta, form->end_object};
        default:  // 0x05 Next Object: starts after Largest Object
            return false;
    }
}

}  // namespace

TransportStatus MoqtSession::serve_catalog_fill(openmoq::publisher::DraftVersion draft_version,
                                                const SubscribeMessage& subscribe,
                                                bool& served) {
    served = false;
    if (!openmoq::publisher::is_draft21_or_later(draft_version) || !subscribe.fill_requested ||
        subscribe.forward != 1) {
        return TransportStatus::success();
    }
    std::optional<openmoq::publisher::CatalogObject> object;
    {
        std::lock_guard<std::mutex> lock(last_catalog_object_mutex_);
        object = last_catalog_object_;
    }
    if (!object || !fill_range_includes_largest(subscribe, {object->group_id, object->object_id})) {
        return TransportStatus::success();
    }
    // A fill failure never affects the subscription (§3.4.1), so transport
    // errors here are logged rather than ending the session, and served stays
    // false so the caller can still deliver the catalog on the subscription.
    std::uint64_t stream_id = 0;
    TransportStatus status = transport_.open_stream(StreamDirection::kUnidirectional, stream_id);
    if (!status.ok) {
        std::cerr << "[moqt-session] warning: could not open catalog fill fetch stream for request_id="
                  << subscribe.request_id << ": " << status.message << '\n';
        return TransportStatus::success();
    }
    std::vector<std::uint8_t> bytes = encode_fetch_header(draft_version, subscribe.request_id);
    const std::vector<std::uint8_t> fetch_object = encode_fetch_object(
        draft_version, object->group_id, object->object_id, track_properties_.effective("catalog"),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(object->payload.data()),
                                      object->payload.size()));
    bytes.insert(bytes.end(), fetch_object.begin(), fetch_object.end());
    status = transport_.write_stream(stream_id, bytes, true);
    if (!status.ok) {
        std::cerr << "[moqt-session] warning: could not write catalog fill for request_id="
                  << subscribe.request_id << ": " << status.message << '\n';
        static_cast<void>(transport_.reset_stream(stream_id, 0x00));
        return TransportStatus::success();
    }
    served = true;
    return TransportStatus::success();
}

namespace {

AuthorizationValues resolve_authorization_values(const cat4moq::AuthorizationConfig& config,
                                                 const cat4moq::Resource& resource, DraftVersion draft) {
    AuthorizationValues values;
    const auto resolved = cat4moq::resolve_authorization_and_proof(config, resource, draft);
    if (resolved.token) {
        values.token = resolved.token->bytes;
        if (resolved.proof) values.proof = resolved.proof->bytes;
    }
    return values;
}

}  // namespace

AuthorizationValues MoqtSession::setup_authorization(DraftVersion draft) const {
    return resolve_authorization_values(authorization_, {cat4moq::Action::kClientSetup, {}, {}}, draft);
}

AuthorizationValues MoqtSession::action_authorization(
    DraftVersion draft, cat4moq::Action action, std::optional<std::string> track_name) const {
    cat4moq::Resource resource{action, {}, std::move(track_name)};
    std::size_t start = 0;
    while (start < track_namespace_.size()) {
        const auto slash = track_namespace_.find('/', start);
        const auto end = slash == std::string::npos ? track_namespace_.size() : slash;
        if (end > start) resource.track_namespace.emplace_back(track_namespace_.substr(start, end - start));
        start = end + 1;
    }
    if (resource.track_namespace.empty()) resource.track_namespace.push_back(track_namespace_);
    return resolve_authorization_values(authorization_, resource, draft);
}

TransportStatus MoqtSession::connect(const EndpointConfig& endpoint, const TlsConfig& tls) {
    endpoint_ = endpoint;
    // A new connection starts un-stopped: close() on a previous connection of
    // a reused session must not end this publish immediately.
    stop_requested_.store(false, std::memory_order_release);
    setup_complete_ = false;
    peer_max_request_id_ = 0;
    pending_control_bytes_.clear();
    reset_publish_stats();
    TransportStatus status = transport_.configure(endpoint, tls);
    if (!status.ok) {
        return status;
    }

    status = transport_.connect();
    if (!status.ok) {
        return status;
    }

    if (trace_enabled()) {
        std::cerr << "[moqt-session] transport connected id=" << transport_.connection_id()
                  << " transport="
                  << (endpoint.transport == openmoq::publisher::transport::TransportKind::kWebTransport ? "webtransport"
                                                                                                         : "raw")
                  << std::endl;
    }

    return TransportStatus::success();
}

void MoqtSession::record_loc_decoder_configs(
    const std::vector<openmoq::publisher::TrackDescription>& tracks,
    const std::vector<openmoq::publisher::TrackInitialization>& initializations) {
    track_properties_.clear_decoder_configs();
    if (msf_version_ != MsfVersion::k02) return;
    for (const auto& track : tracks) {
        if (track.packaging != "loc") continue;
        const auto init = std::find_if(initializations.begin(), initializations.end(),
                                       [&](const auto& item) { return item.track_name == track.track_name; });
        if (init == initializations.end()) continue;
        track_properties_.set_decoder_config(track.track_name, track.handler_type == "vide", init->codec_payload);
    }
}

TransportStatus MoqtSession::publish(const openmoq::publisher::PublishPlan& plan) try {
    const RelayAnswerScope relay_answer_scope(*counters_);
    try {
        for (const auto& track : plan.tracks) {
            if (track.packaging == "loc" && !is_draft18_or_later(plan.draft.version)) {
                return TransportStatus::failure("LOC requires draft 18 or later");
            }
        }
        for (const auto& object : plan.objects) {
            if (!object.properties.empty() && !is_draft18_or_later(plan.draft.version)) {
                return TransportStatus::failure("object properties require draft 18");
            }
            openmoq::publisher::serialize_object_properties(object.properties);
        }
    } catch (const std::exception& error) {
        return TransportStatus::failure(error.what());
    }
    for (const auto& track : plan.tracks) {
        if (track.packaging != "locmaf" && track.packaging != "loc") continue;
        for (const auto& object : plan.objects) {
            if (object.track_name == track.track_name && object.subgroup_id != 0) {
                return TransportStatus::failure("LOC/LOCMAF requires a single subgroup (zero) per group");
            }
        }
    }
    if (transport_.state() != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }
    for (const auto& track : plan.tracks) {
        track_properties_.assign(track.track_name,
                                 openmoq::publisher::track_kind(track.track_name, track.handler_type));
    }
    record_loc_decoder_configs(plan.tracks, plan.track_initializations);

    TransportStatus status = ensure_setup(plan.draft.version);
    if (!status.ok) {
        if (trace_enabled()) {
            std::cerr << "[moqt-session] setup failed error=" << status.message << std::endl;
        }
        return status;
    }
    std::cout << "connection_id=" << transport_.connection_id() << '\n' << std::flush;
    const auto action_auth = action_authorization(plan.draft.version, cat4moq::Action::kPublishNamespace);

    const TrackAuthorization track_authorization = [this, draft = plan.draft.version](std::string_view name) {
        return action_authorization(draft, cat4moq::Action::kPublish, std::string(name));
    };
    const std::vector<PublishedTrack> tracks = build_published_tracks(plan);
    const LoopState loop_state = build_loop_state(plan, loop_);

    NamespaceMessage namespace_message{
        .draft = plan.draft.version,
        .track_namespace = track_namespace_,
        .request_id = 0,
        .authorization_token = action_auth.token,
        .dpop_proof = action_auth.proof,
    };
    if (uses_request_streams(plan.draft.version)) {
        status = send_request_stream_and_wait(
            transport_, plan.draft.version, encode_namespace_message(namespace_message), false, nullptr,
            &namespace_stream_id_);
        if (status.ok) {
            namespace_accepted_.store(true);
            namespace_stream_open_ = true;
        }
    } else {
        status = write_frame(control_stream_id_, encode_namespace_message(namespace_message), false);
        if (status.ok) {
            status = collect_control_acknowledgements(
                transport_, control_stream_id_, plan.draft.version, 1, 0, pending_control_bytes_);
            if (status.ok) {
                namespace_accepted_.store(true);
            }
        }
    }
    if (!status.ok) {
        return status;
    }
    std::cerr << "[moqt-session] namespace published namespace=" << track_namespace_ << " tracks=" << tracks.size()
              << " mode=" << (auto_forward_ ? "forward" : "await-subscribe") << '\n';

    std::map<std::string, PublishedTrack> tracks_by_name;
    for (auto track : tracks) {
        tracks_by_name.emplace(track.name, track);
    }

    auto stats_sink = [this](const std::string& track, std::uint64_t group, std::uint64_t object, std::size_t bytes) {
        this->record_published_object(track, group, object, bytes);
    };
    const LargestSentLookup largest_sent = [this](const std::string& track) {
        return this->largest_sent_object(track);
    };

    if (auto_forward_) {
        status = forward_published_tracks(
            transport_,
            stats_sink,
            largest_sent,
            control_stream_id_,
            namespace_stream_id_,
            peer_control_stream_id_,
            plan,
            loop_state,
            tracks,
            peer_max_request_id_,
            advertised_max_request_id(endpoint_->transport),
            track_namespace_,
            track_authorization,
            paced_,
            subscriber_timeout_,
            pending_control_bytes_,
            publish_stream_id_by_request_id_,
            now_function_,
            track_properties_);
        if (status.ok && uses_request_streams(plan.draft.version) && !loop_state.enabled) {
            namespace_stream_open_ = false;
        }
        return status;
    }

    // --preannounce-tracks without forwarding: announce the tracks paused and
    // send each once the relay resumes it. Drafts 18 and later.
    if (preannounce_tracks_ && is_draft18_or_later(plan.draft.version)) {
        std::map<std::uint64_t, DormantPublishedTrack> dormant_published_tracks;
        std::map<std::uint64_t, std::uint64_t> request_id_by_track_alias;
        std::vector<PublishedTrack> catalog_tracks;
        std::vector<PublishedTrack> paused_tracks;
        for (const auto& track : tracks) {
            (publish_catalog_ && track.name == "catalog" ? catalog_tracks : paused_tracks).push_back(track);
        }
        if (!catalog_tracks.empty()) {
            status = publish_selected_tracks(transport_, control_stream_id_, plan, loop_state, catalog_tracks,
                                             peer_max_request_id_, track_namespace_, track_authorization, paced_,
                                             pending_control_bytes_, publish_stream_id_by_request_id_,
                                             &dormant_published_tracks, &request_id_by_track_alias,
                                             now_function_, 2, std::nullopt, track_properties_);
            if (!status.ok) {
                return status;
            }
        }
        PausedPublications publications;
        const std::uint64_t first_paused_request_id = 2 + (catalog_tracks.size() * 2);
        status = publish_tracks_paused(transport_, plan.draft.version, paused_tracks, first_paused_request_id,
                                       peer_max_request_id_, track_namespace_, track_authorization,
                                       track_properties_, publications, dormant_published_tracks);
        if (!status.ok) {
            return status;
        }
        return serve_subscriptions(transport_, stats_sink, largest_sent, control_stream_id_,
                                   namespace_stream_id_, peer_control_stream_id_, plan, loop_state,
                                   tracks_by_name, plan.draft.version, track_namespace_, paced_,
                                   subscriber_timeout_, pending_control_bytes_, true,
                                   &dormant_published_tracks, &request_id_by_track_alias,
                                   peer_max_request_id_, advertised_max_request_id(endpoint_->transport),
                                   first_paused_request_id + (paused_tracks.size() * 2), track_authorization,
                                   now_function_, nullptr, track_properties_, &publications);
    }

    if (publish_catalog_) {
        std::map<std::uint64_t, DormantPublishedTrack> dormant_published_tracks;
        std::map<std::uint64_t, std::uint64_t> request_id_by_track_alias;
        std::vector<PublishedTrack> selected_tracks;
        for (const auto& track : tracks) {
            if (track.name == "catalog") {
                selected_tracks.push_back(track);
            }
        }
        if (!selected_tracks.empty()) {
            status = publish_selected_tracks(transport_,
                                             control_stream_id_,
                                             plan,
                                             loop_state,
                                             selected_tracks,
                                             peer_max_request_id_,
                                             track_namespace_,
                                             track_authorization,
                                             paced_,
                                             pending_control_bytes_,
                                             publish_stream_id_by_request_id_,
                                             &dormant_published_tracks,
                                             &request_id_by_track_alias,
                                             now_function_,
                                             2,
                                             std::nullopt,
                                             track_properties_);
            if (!status.ok) {
                return status;
            }

            return serve_subscriptions(transport_,
                                       stats_sink,
                                       largest_sent,
                                       control_stream_id_,
                                       namespace_stream_id_,
                                       peer_control_stream_id_,
                                       plan,
                                       loop_state,
                                       tracks_by_name,
                                       plan.draft.version,
                                       track_namespace_,
                                       paced_,
                                       subscriber_timeout_,
                                       pending_control_bytes_,
                                       true,
                                       &dormant_published_tracks,
                                       &request_id_by_track_alias,
                                       peer_max_request_id_,
                                       advertised_max_request_id(endpoint_->transport),
                                       2 + (selected_tracks.size() * 2),
                                       track_authorization,
                                       now_function_,
                                       nullptr,
                                       track_properties_);
        }
    }

    std::cerr << "[moqt-session] awaiting SUBSCRIBE for tracks:";
    for (const auto& track : tracks) {
        std::cerr << ' ' << track.name;
    }
    std::cerr << '\n';

    return serve_subscriptions(transport_,
                               stats_sink,
                               largest_sent,
                               control_stream_id_,
                               namespace_stream_id_,
                               peer_control_stream_id_,
                               plan,
                               loop_state,
                               tracks_by_name,
                               plan.draft.version,
                               track_namespace_,
                               paced_,
                               subscriber_timeout_,
                               pending_control_bytes_,
                               true,
                               nullptr,
                               nullptr,
                               peer_max_request_id_,
                               advertised_max_request_id(endpoint_->transport),
                               2,
                               track_authorization,
                               now_function_,
                               nullptr,
                               track_properties_);
} catch (const cat4moq::AuthorizationError& error) {
    return TransportStatus::failure(error.what());
}

namespace {
using LiveLocEncoders = std::map<std::string, std::unique_ptr<openmoq::publisher::LocTrackEncoder>>;
using LiveLocmafEncoders = std::map<std::string, std::unique_ptr<openmoq::publisher::LocmafEncoder>>;

openmoq::publisher::LiveCatalog prepare_live_catalog(
    std::vector<openmoq::publisher::TrackDescription>& tracks,
    std::span<const std::uint8_t> init, MediaPackaging packaging,
    LiveLocmafEncoders& encoders, LiveLocEncoders& loc_encoders,
    openmoq::publisher::LocmafVersion locmaf_version,
    std::optional<std::uint32_t> video_alt_group = std::nullopt,
    MsfVersion msf_version = MsfVersion::k02,
    std::uint32_t audio_group_frames = 1,
    const std::vector<openmoq::publisher::TrackDescription>& timeline_tracks = {}) {
    if (packaging == MediaPackaging::kLoc) {
        openmoq::publisher::ParsedMp4 parsed;
        parsed.bytes.assign(init.begin(), init.end());
        parsed.top_level_boxes = openmoq::publisher::parse_mp4_boxes(parsed.bytes);
        parsed.tracks = tracks;
        openmoq::publisher::validate_loc_init(parsed, true);
        for (auto& track : tracks) {
            loc_encoders.emplace(track.track_name,
                                 std::make_unique<openmoq::publisher::LocTrackEncoder>(track, audio_group_frames));
            track.packaging = "loc";
        }
    }
    auto catalog = openmoq::publisher::build_live_catalog(tracks, init, true, {}, video_alt_group, msf_version, timeline_tracks);
    if (packaging != MediaPackaging::kLocmaf) return catalog;
    for (auto& track : tracks) {
        const auto found = std::find_if(catalog.track_initializations.begin(),
            catalog.track_initializations.end(), [&](const auto& item) {
                return item.track_name == track.track_name;
            });
        if (found == catalog.track_initializations.end()) continue;
        try {
            // The encoder and the catalog entry both read the track's version.
            track.locmaf_version = locmaf_version;
            encoders.emplace(track.track_name,
                std::make_unique<openmoq::publisher::LocmafEncoder>(found->init_segment, track.locmaf_version));
            track.packaging = "locmaf";
        } catch (const openmoq::publisher::LocmafIneligible& error) {
            std::cerr << "[moqt-session] LOCMAF init ineligible, retaining CMAF for "
                      << track.track_name << ": " << error.what() << '\n';
        }
    }
    return openmoq::publisher::build_live_catalog(tracks, init, true, {}, video_alt_group, msf_version, timeline_tracks);
}

class LiveSrtLocConverter {
public:
    LiveSrtLocConverter(const std::vector<openmoq::publisher::TrackDescription>& tracks,
                        LiveLocEncoders& encoders) : tracks_(tracks), encoders_(encoders) {}

    std::vector<openmoq::publisher::MediaFragment> push(const openmoq::publisher::MediaFragment& fragment) {
        using namespace openmoq::publisher;
        if (!fragment.source_timing) throw std::runtime_error("LOC SRT requires original PES timestamps");
        const auto& timing = *fragment.source_timing;
        std::span<const std::uint8_t> moof, mdat;
        for (const auto& box : parse_mp4_boxes(fragment.payload.owned_bytes)) {
            if (box.type == "moof") moof = slice_bytes(fragment.payload.owned_bytes, box.span);
            if (box.type == "mdat") mdat = slice_bytes(fragment.payload.owned_bytes, box.span);
        }
        auto samples = read_fragment_samples(moof, mdat, tracks_, true);
        if (samples.size() != 1 || samples.front().track_name != fragment.track_name || timing.timescale != 90000) {
            throw std::runtime_error("LOC SRT requires exactly one sample with 90 kHz source timing");
        }
        auto sample = std::move(samples.front());
        sample.timescale = timing.timescale;
        sample.decode_time = timing.decode_time;
        sample.presentation_time = timing.presentation_time;
        const auto track = std::find_if(tracks_.begin(), tracks_.end(), [&](const auto& item) { return item.track_name == sample.track_name; });
        if (track->handler_type != "vide") {
            if (timing.codec_config != openmoq::publisher::loc_codec_config(*track)) {
                throw std::runtime_error("LOC SRT AAC configuration differs from announced track");
            }
            if (timing.duration == 0 || timing.duration > UINT32_MAX) throw std::runtime_error("LOC SRT invalid AAC duration");
            // PES starts reset the rational AAC phase. A conservative duration
            // avoids a one-tick overlap while preserving original DTS and PTS.
            const auto duration = std::min<std::uint64_t>(timing.duration, 90000ULL * 1024 / track->timescale);
            if (duration == 0) throw std::runtime_error("LOC SRT invalid AAC timescale");
            sample.duration = static_cast<std::uint32_t>(duration);
            return encode(sample, fragment.creation_time_us);
        }
        std::vector<MediaFragment> output;
        const auto pending = pending_.find(sample.track_name);
        if (pending != pending_.end()) {
            if (sample.decode_time <= pending->second.sample.decode_time) throw std::runtime_error("LOC SRT DTS regressed or repeated");
            if (timing.sequence != pending->second.sequence + 1) {
                encoders_.at(sample.track_name)->require_random_access();
            } else {
                const auto duration = sample.decode_time - pending->second.sample.decode_time;
                if (duration > UINT32_MAX) throw std::runtime_error("LOC SRT video duration overflow");
                pending->second.sample.duration = static_cast<std::uint32_t>(duration);
                last_duration_[sample.track_name] = pending->second.sample.duration;
                output = encode(pending->second.sample, pending->second.creation_time_us);
            }
        }
        const auto name = sample.track_name;
        pending_.insert_or_assign(name, Pending{std::move(sample), fragment.creation_time_us, timing.sequence});
        return output;
    }

    std::vector<openmoq::publisher::MediaFragment> finish() {
        std::vector<openmoq::publisher::MediaFragment> output;
        for (auto& [name, pending] : pending_) {
            const auto duration = last_duration_.find(name);
            if (duration == last_duration_.end()) throw std::runtime_error("LOC SRT final video sample has no measured DTS duration");
            // The final sample has no successor; reuse its last measured decode interval.
            pending.sample.duration = duration->second;
            auto tail = encode(pending.sample, pending.creation_time_us);
            output.insert(output.end(), std::make_move_iterator(tail.begin()), std::make_move_iterator(tail.end()));
        }
        pending_.clear();
        return output;
    }
private:
    std::vector<openmoq::publisher::MediaFragment> encode(const openmoq::publisher::EncodedSample& sample, std::uint64_t created) {
        auto output = encoders_.at(sample.track_name)->encode(std::span(&sample, 1));
        for (auto& fragment : output) fragment.creation_time_us = created;
        return output;
    }
    struct Pending {
        openmoq::publisher::EncodedSample sample;
        std::uint64_t creation_time_us;
        std::uint64_t sequence;
    };
    const std::vector<openmoq::publisher::TrackDescription>& tracks_;
    LiveLocEncoders& encoders_;
    std::map<std::string, Pending> pending_;
    std::map<std::string, std::uint32_t> last_duration_;
};

TransportStatus encode_live_fragment(openmoq::publisher::MediaFragment& fragment,
                                     LiveLocmafEncoders& encoders) {
    const auto found = encoders.find(fragment.track_name);
    if (found == encoders.end()) return TransportStatus::success();
    try {
        // Live queue trimming and admission can discard arbitrary objects. Each
        // delivered object must therefore be independently reconstructible.
        fragment.payload.owned_bytes = found->second->encode(
            fragment.payload.owned_bytes, fragment.group_id, fragment.object_id, true);
        return TransportStatus::success();
    } catch (const std::exception& error) {
        return TransportStatus::failure("LOCMAF live encoding failed for " +
                                        fragment.track_name + ": " + error.what());
    }
}
}  // namespace

namespace live_srt_internal {
std::string no_srt_tracks_message(MediaPackaging packaging) {
    if (packaging == MediaPackaging::kLoc) {
        return "no supported live tracks available from SRT source; LOC over SRT supports H.264 or HEVC video "
               "and AAC audio in MPEG-TS";
    }
    return "no live tracks available from SRT source";
}
std::vector<openmoq::publisher::MediaFragment> encode_loc_fragments_for_testing(
    std::span<const openmoq::publisher::MediaFragment> fragments,
    const std::vector<openmoq::publisher::TrackDescription>& tracks,
    std::uint32_t audio_group_frames) {
    LiveLocEncoders encoders;
    for (auto track : tracks) {
        track.timescale = 90000;
        encoders.emplace(track.track_name,
                         std::make_unique<openmoq::publisher::LocTrackEncoder>(track, audio_group_frames));
    }
    LiveSrtLocConverter converter(tracks, encoders);
    std::vector<openmoq::publisher::MediaFragment> result;
    for (const auto& fragment : fragments) {
        auto output = converter.push(fragment);
        result.insert(result.end(), std::make_move_iterator(output.begin()), std::make_move_iterator(output.end()));
    }
    auto tail = converter.finish();
    result.insert(result.end(), std::make_move_iterator(tail.begin()), std::make_move_iterator(tail.end()));
    return result;
}
} // namespace live_srt_internal

TransportStatus MoqtSession::apply_live_group_floors(std::uint64_t resume_group_floor,
                                                     std::uint64_t resume_catalog_group_floor) {
    // MoqTransport section 2.5: initial_group_id_ lets a restarted publisher
    // start above the Group IDs it used before, on every draft. Resume floors,
    // from a draft-22 migration or a retry after a failed session, only ever
    // raise it. The catalog is a track in the same namespace, so it starts
    // from the same base.
    const std::uint64_t media_floor = std::max(initial_group_id_, resume_group_floor);
    const std::uint64_t catalog_floor = std::max(initial_group_id_, resume_catalog_group_floor);
    if (media_floor > kMaxGroupId || catalog_floor > kMaxGroupId ||
        media_floor > std::numeric_limits<std::size_t>::max()) {
        return TransportStatus::failure("live initial Group ID exceeds 2^62-1");
    }
    live_resume_group_floor_ = media_floor;
    // publish_live() resets catalog_publisher_ later, which returns its group
    // counter to this value.
    catalog_publisher_.set_initial_group_id(catalog_floor);
    return TransportStatus::success();
}

TransportStatus MoqtSession::publish_live(const LiveIngestOptions& ingest,
                                          std::istream* stdin_input,
                                          openmoq::publisher::DraftVersion draft_version,
                                          bool split_cmaf_chunks,
                                          bool stream_per_object) try {
    const RelayAnswerScope relay_answer_scope(*counters_);
    if (media_packaging_ == MediaPackaging::kLoc &&
        (!is_draft18_or_later(draft_version) || !split_cmaf_chunks || stream_per_object)) {
        return TransportStatus::failure("LOC requires draft 18 or later, split chunks, and GOP subgroup streams");
    }
    if (media_packaging_ == MediaPackaging::kLocmaf && stream_per_object) {
        return TransportStatus::failure("LOCMAF requires a single subgroup stream per group");
    }
    if (ingest.use_stdin && !ingest.srt_callers.empty()) {
        return TransportStatus::failure("mixed stdin+SRT ingest is not supported; use either stdin or srt");
    }
    if (ingest.use_stdin && stdin_input == nullptr) {
        return TransportStatus::failure("live ingest requested stdin but no stdin stream was provided");
    }
    if (!ingest.use_stdin && ingest.srt_callers.empty()) {
        return TransportStatus::failure("live ingest requires at least one active source");
    }
    if (ingest.use_stdin) {
        return publish_live(*stdin_input, draft_version, split_cmaf_chunks, stream_per_object, ingest.resume_bytes,
                            ingest.resume_group_floor, ingest.resume_catalog_group_floor);
    }

    // SRT-only path below.
    if (const auto floor_status = apply_live_group_floors(
            ingest.resume_group_floor, ingest.resume_catalog_group_floor);
        !floor_status.ok) {
        return floor_status;
    }
    if (transport_.state() != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }

    TransportStatus status = ensure_setup(draft_version);
    if (!status.ok) {
        return status;
    }
    std::cout << "connection_id=" << transport_.connection_id() << '\n' << std::flush;
    const auto action_auth = action_authorization(draft_version, cat4moq::Action::kPublishNamespace);
    PeerRequestIdValidator peer_request_ids(
        draft_version, advertised_max_request_id(endpoint_->transport));

    // MoqtSession is not otherwise reused across broadcasts in this project
    // (publisher_api.cpp constructs a fresh session per publish), but nothing
    // enforces that. Reset catalog_publisher_ and its alias bookkeeping
    // unconditionally so a second publish_live() call on the same instance
    // starts a clean broadcast rather than finding `last_` already set from a
    // prior one -- which would make catalogs_equal() silently send no
    // catalog at all to this broadcast's subscribers.
    catalog_publisher_.reset();
    {
        std::lock_guard<std::mutex> lock(last_catalog_object_mutex_);
        last_catalog_object_.reset();
        previous_catalog_object_.reset();
    }
    catalog_track_alias_known_ = false;
    remember_catalog_delivery_timeouts({});
    last_catalog_published_at_ = std::chrono::steady_clock::time_point{};

    // Shared with the SRT ingest, so close() from another thread also ends
    // codec discovery and the publish loop below.
    std::atomic<bool>& stop_requested = stop_requested_;
    auto queue = std::make_shared<LiveSrtQueueAdapter>(stop_requested);

    std::vector<openmoq::publisher::LiveSrtCallerRuntimeConfig> srt_callers;
    srt_callers.reserve(ingest.srt_callers.size());
    for (const auto& caller : ingest.srt_callers) {
        openmoq::publisher::LiveSrtCallerRuntimeConfig config;
        config.id = caller.id;
        config.endpoint = caller.endpoint;
        config.mode = caller.mode;
        config.fragment_on_keyframe = caller.fragment_on_keyframe;
        config.empty_moov = caller.empty_moov;
        config.default_base_moof = caller.default_base_moof;
        config.separate_moof_per_track = caller.separate_moof_per_track;
        config.target_fragment_duration_ms = caller.target_fragment_duration_ms;
        config.latency_ms = caller.latency_ms;
        config.auto_detect_program = caller.auto_detect_program;
        config.program_number = caller.program_number.value_or(0);
        config.has_program_number = caller.program_number.has_value();
        config.video_pid = caller.video_pid.value_or(0);
        config.has_video_pid = caller.video_pid.has_value();
        config.audio_pid = caller.audio_pid.value_or(0);
        config.has_audio_pid = caller.audio_pid.has_value();
        srt_callers.push_back(std::move(config));
    }

    const NowFunction live_srt_now_function = now_function_;
    openmoq::publisher::LiveSrtIngestManager srt_manager(
        std::move(srt_callers),
        [queue, live_srt_now_function](
            openmoq::publisher::MediaFragment&& fragment) {
            static_cast<void>(admit_live_srt_fragment(
                *queue, std::move(fragment), live_srt_now_function));
        },
        stop_requested);

    status = srt_manager.start();
    if (!status.ok) {
        return status;
    }
    const auto& srt_bootstrap = srt_manager.bootstrap();
    auto tracks = srt_bootstrap.tracks;

    if (tracks.empty()) {
        stop_requested = true;
        srt_manager.join();
        return TransportStatus::failure(live_srt_internal::no_srt_tracks_message(media_packaging_));
    }
    for (const auto& track : tracks) {
        track_properties_.assign(track.track_name,
                                 openmoq::publisher::track_kind(track.track_name, track.handler_type));
    }

    const std::vector<std::uint8_t> synthetic_init =
        openmoq::publisher::LiveSrtIngestManager::build_synthetic_init_segment(tracks);
    LiveLocmafEncoders locmaf_encoders;
    LiveLocEncoders loc_encoders;
    openmoq::publisher::LiveCatalog live_catalog;
    // Timeline tracks are announced and gated like media tracks.
    std::vector<std::string> live_media_track_names;
    for (const auto& track : tracks) live_media_track_names.push_back(track.track_name);
    std::vector<openmoq::publisher::TrackDescription> timeline_tracks;
    if (msf_timeline_) {
        timeline_tracks = openmoq::publisher::live_timeline_catalog_tracks(
            live_media_track_names, msf_timeline_per_track_, static_cast<std::uint32_t>(tracks.size()) + 1);
    }
    std::vector<std::string> published_track_names = live_media_track_names;
    for (const auto& timeline : timeline_tracks) published_track_names.push_back(timeline.track_name);
    try {
        live_catalog = prepare_live_catalog(tracks, synthetic_init, media_packaging_, locmaf_encoders, loc_encoders,
                                            locmaf_version_, std::nullopt, msf_version_, audio_group_frames_,
                                            timeline_tracks);
        if (media_packaging_ == MediaPackaging::kLoc) {
            for (auto track : tracks) {
                track.timescale = 90000;
                loc_encoders[track.track_name] =
                    std::make_unique<openmoq::publisher::LocTrackEncoder>(track, audio_group_frames_);
            }
        }
    } catch (const std::exception& error) {
        stop_requested = true;
        srt_manager.join();
        return TransportStatus::failure(std::string("live catalog build failed: ") + error.what());
    }
    record_loc_decoder_configs(tracks, live_catalog.track_initializations);

    std::thread srt_join_thread([&srt_manager, queue]() {
        srt_manager.join();
        queue->mark_eof();
    });

    NamespaceMessage namespace_message{
        .draft = draft_version,
        .track_namespace = track_namespace_,
        .request_id = 0,
        .authorization_token = action_auth.token,
        .dpop_proof = action_auth.proof,
    };
    if (is_draft18_or_later(draft_version)) {
        status = send_request_stream_and_wait(
            transport_, draft_version, encode_namespace_message(namespace_message), false, nullptr,
            &namespace_stream_id_);
        if (status.ok) {
            namespace_accepted_.store(true);
        }
    } else {
        status = write_frame(control_stream_id_, encode_namespace_message(namespace_message), false);
        if (status.ok) {
            status = collect_control_acknowledgements(
                transport_, control_stream_id_, draft_version, 1, 0, pending_control_bytes_);
            if (status.ok) {
                namespace_accepted_.store(true);
            }
        }
    }
    if (!status.ok) {
        stop_requested = true;
        if (srt_join_thread.joinable()) srt_join_thread.join();
        return status;
    }

    std::map<std::string, std::uint64_t> alias_by_track;
    std::uint64_t next_alias = 0;
    alias_by_track.emplace("catalog", next_alias++);
    for (const auto& track_name : published_track_names) {
        alias_by_track.emplace(track_name, next_alias++);
    }
    catalog_track_alias_ = alias_by_track.at("catalog");
    catalog_track_alias_known_ = true;

    // draft-ietf-moq-transport-19 section 10.11: "A sender MUST NOT send
    // PUBLISH_DONE until it has closed all streams it will ever open ... for
    // a subscription." end_broadcast() can open a further independent-catalog
    // stream on this same alias at any point before the session ends --
    // regardless of catalog_republish_interval_ -- so PUBLISH_DONE for the
    // catalog subscription can never be sent at SUBSCRIBE time: it is always
    // deferred to this loop's own exit below (search
    // catalog_publish_done_deferred), by which point catalog_publisher_ can
    // no longer open a new stream (either genuinely finished, or ended via a
    // concurrent end_broadcast()). catalog_stream_count accumulates the
    // total number of catalog streams opened, for that deferred
    // PUBLISH_DONE's stream_count field. catalog_publish_done_sender holds
    // how to actually send it (set alongside catalog_publish_done_deferred
    // below, once the catalog subscription's request id and response stream
    // are known); catalog_publish_done_guard is what actually fires it on
    // every exit from this function, not just the graceful cleanup further
    // down -- see the guard class's own comment for why a scope guard is used
    // instead of hand-editing every early return.
    bool catalog_publish_done_deferred = false;
    std::uint64_t catalog_stream_count = 0;
    DeliveryTimeouts catalog_delivery_timeouts;
    std::function<TransportStatus()> catalog_publish_done_sender;
    DeferredCatalogPublishDoneGuard catalog_publish_done_guard(catalog_publish_done_deferred,
                                                               catalog_publish_done_sender);

    // Replaces the old one-shot `catalog_sent` latch: catalog_publisher_ owns
    // the group/object sequencing (MSF section 5) and, on the first call,
    // returns exactly the one independent-catalog object the old code sent by
    // hand; on any later call with an unchanged catalog it returns nothing,
    // so send_catalog() answers a later catalog SUBSCRIBE itself (see its
    // `joining` argument) rather than re-sending through publish().
    //
    // The track's Largest Object as this publisher produced it, whether or
    // not this session sent it (§9.20.17): media is noted as it is dequeued
    // and the catalog as it is emitted, so SUBSCRIBE_OK and REQUEST_UPDATE_OK
    // stay current while a subscription is paused or absent.
    LargestObjectByTrack largest_object_by_track;

    // `joining` is the catalog SUBSCRIBE being answered, if any. A subscriber
    // that joins after the catalog was sent still needs it (MSF section 5):
    // a draft-21+ fill that covers the current catalog group is served on its
    // fill fetch stream, and otherwise the unchanged catalog goes out as a
    // new independent group, which a Next Object subscription receives.
    auto send_catalog = [&](std::uint64_t track_alias,
                            const SubscribeMessage* joining = nullptr) -> TransportStatus {
        std::vector<openmoq::publisher::CatalogObject> objects;
        // The fill covers the catalog object that was current when the
        // SUBSCRIBE_OK reported its Largest Object, so serve it before a changed
        // catalog replaces it. A changed catalog is then still sent on the
        // subscription below.
        bool fill_served = false;
        if (joining != nullptr) {
            const TransportStatus fill_status = serve_catalog_fill(draft_version, *joining, fill_served);
            if (!fill_status.ok) {
                return fill_status;
            }
        }
        try {
            objects = catalog_publisher_.publish(live_catalog.msf_catalog);
            if (objects.empty() && joining != nullptr) {
                if (fill_served) {
                    return TransportStatus::success();
                }
                objects = catalog_publisher_.force_independent();
            }
        } catch (const std::runtime_error&) {
            // Publisher::end_broadcast() is documented to call
            // MoqtSession::end_broadcast() without holding a lock across it,
            // specifically so it can run concurrently with an in-progress
            // publish_live() -- so catalog_publisher_ may have already ended
            // on another thread. Treat that as "nothing to send" rather than
            // let the exception escape this TransportStatus-returning path.
            return TransportStatus::success();
        }
        if (objects.empty()) {
            return TransportStatus::success();
        }
        for (const auto& object : objects) {
            note_largest_live_object(largest_object_by_track, "catalog",
                                     static_cast<std::size_t>(object.group_id),
                                     static_cast<std::size_t>(object.object_id));
        }
        std::size_t streams_opened = 0;
        const TransportStatus status = send_catalog_objects(
            draft_version,
            track_alias,
            objects,
            catalog_delivery_timeouts,
            &streams_opened);
        if (status.ok) {
            last_catalog_published_at_ = std::chrono::steady_clock::now();
            catalog_stream_count += streams_opened;
        }
        return status;
    };

    // MSF section 5.3 cache-expiry republication: when configured, re-emit
    // an independent catalog on its own interval regardless of whether the
    // content changed. A no-op until the first send_catalog() call sets
    // last_catalog_published_at_.
    auto maybe_republish_catalog = [&]() -> TransportStatus {
        if (catalog_republish_interval_.count() <= 0) {
            return TransportStatus::success();
        }
        if (last_catalog_published_at_.time_since_epoch().count() == 0) {
            return TransportStatus::success();
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - last_catalog_published_at_ < catalog_republish_interval_) {
            return TransportStatus::success();
        }
        std::vector<openmoq::publisher::CatalogObject> objects;
        try {
            objects = catalog_publisher_.force_independent();
        } catch (const std::runtime_error&) {
            // See send_catalog's identical guard: a concurrent
            // end_broadcast() may have already ended catalog_publisher_.
            return TransportStatus::success();
        }
        if (objects.empty()) {
            return TransportStatus::success();
        }
        for (const auto& object : objects) {
            note_largest_live_object(largest_object_by_track, "catalog",
                                     static_cast<std::size_t>(object.group_id),
                                     static_cast<std::size_t>(object.object_id));
        }
        std::size_t streams_opened = 0;
        const TransportStatus status = send_catalog_objects(
            draft_version,
            catalog_track_alias_,
            objects,
            catalog_delivery_timeouts,
            &streams_opened);
        if (status.ok) {
            last_catalog_published_at_ = now;
            catalog_stream_count += streams_opened;
        }
        return status;
    };

    std::map<std::string, SubgroupSenderState> sender_by_track;
    std::map<std::string, std::uint64_t> last_group_id_by_track;
    std::set<std::string> loc_waiting_for_group;
    std::map<std::uint64_t, SubscribeMessage> active_subscriptions;
    std::map<std::uint64_t, std::string> joinable_subscriptions;
    std::map<std::uint64_t, std::uint64_t> active_subscription_stream_ids;
    std::map<std::uint64_t, std::vector<std::uint8_t>>
        pending_subscription_request_bytes;
    std::set<std::string> subscribed_tracks;
    std::vector<std::vector<std::string>> established_namespace_prefixes;
    std::map<std::string, std::uint64_t> published_request_ids;
    std::map<std::uint64_t, std::uint64_t> published_stream_ids;
    std::map<std::uint64_t, std::vector<std::uint8_t>> pending_published_request_bytes;
    std::set<std::uint64_t> terminated_published_requests;
    std::uint64_t next_published_request_id = 2;
    std::function<std::pair<TransportStatus, std::size_t>()>
        process_control_messages;
    bool control_fin = false;
    LiveSrtPublishFlow live_srt_flow(
        transport_,
        draft_version,
        control_stream_id_,
        *queue,
        pending_control_bytes_,
        control_fin,
        process_control_messages,
        active_subscriptions,
        active_subscription_stream_ids,
        sender_by_track,
        now_function_);

    LiveSrtLocConverter loc_converter(tracks, loc_encoders);
    std::deque<openmoq::publisher::MediaFragment> loc_ready;
    bool loc_finished = false;
    // Growing media timeline (MSF 7.3), fed with each media Object once it is
    // published so a record never lists an Object a subscriber was not sent.
    std::optional<openmoq::publisher::LiveTimelineFeeder> timeline_feeder;
    if (!timeline_tracks.empty()) {
        openmoq::publisher::LiveTimelineOptions timeline_options;
        timeline_options.per_track = msf_timeline_per_track_;
        timeline_options.msf_version = msf_version_;
        timeline_options.initial_group_id = static_cast<std::size_t>(live_resume_group_floor_);
        timeline_feeder.emplace(live_media_track_names, timeline_options);
    }
    std::deque<openmoq::publisher::MediaFragment> timeline_fragments;
    bool timeline_flushed = false;
    const auto queue_timeline_objects = [&](std::vector<openmoq::publisher::LiveObject> objects) {
        for (auto& object : objects) {
            openmoq::publisher::MediaFragment timeline_fragment;
            timeline_fragment.group_id = object.group_id;
            timeline_fragment.object_id = object.object_id;
            timeline_fragment.track_name = object.track_name;
            timeline_fragment.start_time_us = object.media_time_us;
            timeline_fragment.duration_us = object.media_duration_us;
            timeline_fragment.creation_time_us = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            timeline_fragment.payload.owned_bytes = std::move(object.payload);
            timeline_fragments.push_back(std::move(timeline_fragment));
        }
    };
    auto drain_queue = [&]() -> TransportStatus {
        while (true) {
            const TransportStatus queue_status =
                live_srt_flow.publishing_status(
                    TransportStatus::success());
            if (!queue_status.ok) {
                return queue_status;
            }
            std::optional<openmoq::publisher::MediaFragment> queued_fragment;
            bool is_timeline_fragment = false;
            if (!timeline_fragments.empty()) {
                queued_fragment = std::move(timeline_fragments.front());
                timeline_fragments.pop_front();
                is_timeline_fragment = true;
            } else if (media_packaging_ == MediaPackaging::kLoc) {
                try {
                    while (loc_ready.empty()) {
                        auto original = queue->try_pop();
                        std::vector<openmoq::publisher::MediaFragment> converted;
                        if (original) converted = loc_converter.push(*original);
                        else if (queue->done() && !loc_finished) {
                            converted = loc_converter.finish();
                            loc_finished = true;
                        } else break;
                        for (auto& item : converted) loc_ready.push_back(std::move(item));
                    }
                    if (!loc_ready.empty()) {
                        queued_fragment = std::move(loc_ready.front());
                        loc_ready.pop_front();
                    }
                } catch (const std::exception& error) {
                    return TransportStatus::failure(std::string("LOC SRT encoding failed: ") + error.what());
                }
            } else queued_fragment = queue->try_pop();
            if (!queued_fragment.has_value()) {
                // Nothing queued: release records for a stopped track, or all of
                // them at the end of the input, then drain what that produced.
                if (timeline_feeder) {
                    if (queue->done() && !timeline_flushed) {
                        timeline_flushed = true;
                        queue_timeline_objects(timeline_feeder->flush());
                    } else if (!queue->done()) {
                        queue_timeline_objects(timeline_feeder->flush_idle());
                    }
                }
                if (timeline_fragments.empty()) break;
                continue;
            }
            openmoq::publisher::MediaFragment fragment =
                std::move(*queued_fragment);
            if (!is_timeline_fragment) {
                if (fragment.group_id > kMaxGroupId - live_resume_group_floor_)
                    return TransportStatus::failure("live SRT input exhausted group IDs");
                fragment.group_id += live_resume_group_floor_;
            }
            const auto object_available_at =
                live_srt_fragment_available_at(fragment);

            note_largest_live_object(largest_object_by_track,
                                     fragment.track_name,
                                     fragment.group_id,
                                     fragment.object_id);

            if (!auto_forward_ && !subscribed_tracks.count(fragment.track_name)) {
                if (!fragment.properties.empty()) loc_waiting_for_group.insert(fragment.track_name);
                continue;
            }

            const auto alias_it = alias_by_track.find(fragment.track_name);
            if (alias_it == alias_by_track.end()) {
                continue;
            }
            if (!fragment.properties.empty() && fragment.object_id != 0) {
                const auto delivered = last_group_id_by_track.find(fragment.track_name);
                if (loc_waiting_for_group.contains(fragment.track_name) || delivered == last_group_id_by_track.end() || delivered->second != fragment.group_id) continue;
            }

            if (fragment.object_id == 0) loc_waiting_for_group.erase(fragment.track_name);
            const TransportStatus encode_status = encode_live_fragment(fragment, locmaf_encoders);
            if (!encode_status.ok) return encode_status;

            const openmoq::publisher::CmsfObject object{
                .kind = openmoq::publisher::CmsfObjectKind::kMedia,
                .track_name = fragment.track_name,
                .group_id = fragment.group_id,
                .subgroup_id = 0,
                .object_id = fragment.object_id,
                .media_time_us = fragment.start_time_us,
                .media_duration_us = fragment.duration_us,
                .payload = {},
                .owned_payload = fragment.payload.owned_bytes,
                .properties = fragment.properties,
            };
            if (!live_object_matches_request_union(
                    object,
                    draft_version,
                    active_subscriptions)) {
                if (!fragment.properties.empty()) loc_waiting_for_group.insert(fragment.track_name);
                continue;
            }

            auto& sender = sender_by_track[fragment.track_name];
            const DeliveryTimeouts delivery_timeouts =
                delivery_timeouts_for_track(active_subscriptions, fragment.track_name);
            const auto group_it = last_group_id_by_track.find(fragment.track_name);
            if (group_it != last_group_id_by_track.end() && group_it->second != static_cast<std::uint64_t>(fragment.group_id)) {
                TransportStatus finish_status =
                    live_srt_flow.finish_group(
                        sender, delivery_timeouts);
                if (!finish_status.ok) {
                    return finish_status;
                }
            }

            const std::uint64_t send_seq = next_send_seq();
            const std::span<const std::uint8_t> payload(fragment.payload.owned_bytes);
            bool object_published = false;
            const TransportStatus write_status =
                live_srt_flow.serve_object(
                    sender,
                    alias_it->second,
                    send_seq,
                    object,
                    payload,
                    object_available_at,
                    [&]() {
                        return LiveSrtSchedulingOptions{
                            .delivery_timeouts = delivery_timeouts_for_track(
                                active_subscriptions,
                                fragment.track_name),
                            .priority =
                                {.subscriber = subscriber_priority_for_track(
                                     active_subscriptions,
                                     fragment.track_name),
                                 .publisher = track_properties_.effective(fragment.track_name)},
                        };
                    },
                    [&]() {
                        return (auto_forward_ ||
                                subscribed_tracks.count(
                                    fragment.track_name) != 0) &&
                               live_object_matches_request_union(
                                   object,
                                   draft_version,
                                   active_subscriptions);
                    },
                    &object_published,
                    fragment.ends_group);
            if (!write_status.ok) {
                return write_status;
            }
            if (!object_published) {
                if (!fragment.properties.empty()) loc_waiting_for_group.insert(fragment.track_name);
                continue;
            }
            last_group_id_by_track[fragment.track_name] = static_cast<std::uint64_t>(fragment.group_id);
            record_published_object(fragment.track_name,
                                    static_cast<std::uint64_t>(fragment.group_id),
                                    static_cast<std::uint64_t>(fragment.object_id),
                                    fragment.payload.owned_bytes.size());
            if (timeline_feeder && !is_timeline_fragment) {
                openmoq::publisher::LiveObject observed;
                observed.track_name = fragment.track_name;
                observed.group_id = fragment.group_id;
                observed.object_id = fragment.object_id;
                observed.media_time_us = fragment.start_time_us;
                observed.media_duration_us = fragment.duration_us;
                observed.earliest_presentation_time_us = fragment.earliest_presentation_time_us;
                timeline_feeder->observe(observed);
                queue_timeline_objects(timeline_feeder->take_ready());
            }
            if (is_timeline_fragment) {
                std::cerr << "[moqt-session] published timeline track=" << fragment.track_name
                          << " group=" << fragment.group_id << " obj=" << fragment.object_id
                          << " bytes=" << fragment.payload.owned_bytes.size() << std::endl;
            }
            if (publish_stats_.objects_published.load(std::memory_order_relaxed) % 100 == 1) {
                std::cerr << "[moqt-session] published track=" << fragment.track_name
                          << " group=" << fragment.group_id << " obj=" << fragment.object_id
                          << " bytes=" << fragment.payload.owned_bytes.size()
                          << " total_objects=" << publish_stats_.objects_published.load(std::memory_order_relaxed)
                          << " total_groups=" << publish_stats_.groups_published.load(std::memory_order_relaxed) << std::endl;
            }
        }
        return TransportStatus::success();
    };

    const auto apply_subscriber_request_update =
        [&](std::uint64_t existing_request_id,
            std::uint64_t response_stream_id,
            const RequestUpdateMessage& update) -> TransportStatus {
            const auto active_it =
                active_subscriptions.find(existing_request_id);
            if (active_it == active_subscriptions.end()) {
                return protocol_violation(
                    transport_,
                    "REQUEST_UPDATE specified an invalid existing subscription");
            }
            if (update.new_group_request.has_value()) {
                return protocol_violation(
                    transport_,
                    "REQUEST_UPDATE NEW_GROUP requires negotiated DYNAMIC_GROUPS");
            }
            const std::string track_name = active_it->second.track_name;
            const bool renew_peer_stopped_subgroups =
                request_update_renews_peer_stopped_subgroups(
                    draft_version, active_it->second, update);
            apply_request_update(active_it->second, update);
            if (renew_peer_stopped_subgroups) {
                sender_by_track[track_name].renew_peer_stopped_subgroups(
                    transport_);
            }
            note_delivery_timeouts(
                transport_, active_it->second.delivery_timeouts);
            const bool forward = std::any_of(
                active_subscriptions.begin(),
                active_subscriptions.end(),
                [&](const auto& entry) {
                    return entry.second.track_name == track_name &&
                           entry.second.forward != 0;
                });
            if (track_name == "catalog") {
                catalog_delivery_timeouts = delivery_timeouts_for_track(
                    active_subscriptions, "catalog");
                remember_catalog_delivery_timeouts(
                    catalog_delivery_timeouts);
                if (forward) {
                    const auto alias_it = alias_by_track.find(track_name);
                    if (alias_it != alias_by_track.end()) {
                        const TransportStatus catalog_status =
                            send_catalog(alias_it->second);
                        if (!catalog_status.ok) {
                            return catalog_status;
                        }
                    }
                }
            } else if (forward) {
                subscribed_tracks.insert(track_name);
            } else {
                subscribed_tracks.erase(track_name);
            }
            const std::vector<std::uint8_t> response =
                encode_live_request_ok_message(draft_version,
                                               update.request_id,
                                               track_name,
                                               largest_object_by_track);
            const TransportStatus response_status = transport_.write_stream(
                response_stream_id, response, false);
            if (!response_status.ok) {
                return response_status;
            }
            open_failed_fill_stream(transport_,
                                           draft_version,
                                           update.fill_requested, update.request_id,
                                           active_it->second.forward,
                                           largest_object_by_track.contains(track_name));
            return TransportStatus::success();
        };

    // Publishes every track not yet published: for SUBSCRIBE_TRACKS, or paused
    // ahead of any subscriber (--preannounce-tracks without forwarding).
    const auto publish_discovered_tracks = [&](std::optional<std::uint64_t> subscribe_tracks_request_id,
                                               bool paused = false) -> TransportStatus {
        for (const auto& [name, alias] : alias_by_track) {
            if (published_request_ids.contains(name)) continue;
            AuthorizationValues authorization;
            try {
                authorization = action_authorization(draft_version, cat4moq::Action::kPublish, name);
            } catch (const cat4moq::AuthorizationError& error) {
                return TransportStatus::failure(error.what());
            }
            TrackMessage message{
                .draft = draft_version, .track_name = name, .track_namespace = track_namespace_,
                .request_id = next_published_request_id, .track_alias = alias,
                .content_exists = largest_object_by_track.contains(name),
                .authorization_token = authorization.token, .dpop_proof = authorization.proof,
                .subscribe_tracks_request_id = subscribe_tracks_request_id,
                .track_properties = track_properties_.signalled(name),
            };
            message.forward = !paused;
            if (const auto largest = largest_sent_object(name)) {
                message.largest_group_id = largest->first;
                message.largest_object_id = largest->second;
            }
            PublishOk response;
            std::uint64_t stream_id = 0;
            const auto status = send_request_stream_and_wait(
                transport_, draft_version, encode_track_message(message), true, &response,
                &stream_id, &pending_published_request_bytes[next_published_request_id]);
            if (!status.ok) return status;
            SubscribeMessage subscription;
            subscription.request_id = next_published_request_id;
            subscription.track_name = name;
            apply_publication_ok(response, draft_version, paused, subscription);
            active_subscriptions.emplace(next_published_request_id, subscription);
            published_request_ids.emplace(name, next_published_request_id);
            published_stream_ids.emplace(next_published_request_id, stream_id);
            note_delivery_timeouts(transport_, response.delivery_timeouts);
            if (name == "catalog") {
                catalog_delivery_timeouts = delivery_timeouts_for_track(active_subscriptions, name);
                remember_catalog_delivery_timeouts(catalog_delivery_timeouts);
                if (subscription.forward != 0) {
                    const auto sent = send_catalog(alias);
                    if (!sent.ok) return sent;
                }
                catalog_publish_done_deferred = true;
                catalog_publish_done_sender = [&, request_id = next_published_request_id, stream_id]() {
                    return transport_.write_stream(stream_id,
                        encode_publish_done_message(draft_version, request_id, catalog_stream_count), true);
                };
            } else if (subscription.forward != 0) subscribed_tracks.insert(name);
            next_published_request_id += 2;
        }
        return TransportStatus::success();
    };

    const auto poll_subscriber_updates = [&](std::set<std::uint64_t>& goaways) {
        std::map<std::uint64_t, SubscribeMessage> peer_subscriptions;
        for (const auto& [id, subscription] : active_subscriptions)
            if (active_subscription_stream_ids.contains(id)) peer_subscriptions.emplace(id, subscription);
        return poll_retained_subscribe_request_updates(transport_, draft_version, goaways,
            peer_subscriptions, active_subscription_stream_ids, pending_subscription_request_bytes,
            peer_request_ids, apply_subscriber_request_update);
    };

    DiscoveryRequests discovery_requests;
    PeerUnidirectionalStreams peer_unidirectional_streams;
    SessionControlReader session_control;
    std::set<std::uint64_t> request_goaways;
    if (is_draft22_or_later(draft_version))
        discovery_requests.retain(namespace_stream_id_, 0x06, {}, 0);
    process_control_messages = [&]() -> std::pair<TransportStatus, std::size_t> {
        // PUBLISH-initiated subscriptions are in active_subscriptions too, so
        // a track the PUBLISH still forwards stays forwarded. Their request
        // streams are in published_stream_ids rather than
        // active_subscription_stream_ids, so a STOP_SENDING on one is handled
        // by poll_retained_publish_request_updates() below.
        TransportStatus teardown_status = TransportStatus::success();
        for (const auto& ended : end_peer_stopped_subscriptions(
                 transport_, draft_version, active_subscriptions, active_subscription_stream_ids,
                 pending_subscription_request_bytes, nullptr)) {
            const bool still_forwarded = std::any_of(
                active_subscriptions.begin(), active_subscriptions.end(), [&](const auto& entry) {
                    return entry.second.track_name == ended.track_name && entry.second.forward != 0;
                });
            if (ended.track_name == "catalog") {
                // No PUBLISH_DONE is owed for a subscription the subscriber ended.
                const bool catalog_subscribed = std::any_of(
                    active_subscriptions.begin(), active_subscriptions.end(),
                    [](const auto& entry) { return entry.second.track_name == "catalog"; });
                if (!catalog_subscribed) catalog_publish_done_deferred = false;
                continue;
            }
            if (!still_forwarded) {
                subscribed_tracks.erase(ended.track_name);
            }
            const TransportStatus cancel_status = cancel_unforwarded_track_subgroups(
                transport_, auto_forward_, subscribed_tracks, sender_by_track, ended.track_name);
            if (!cancel_status.ok && teardown_status.ok) teardown_status = cancel_status;
        }
        if (!teardown_status.ok) return {teardown_status, 0};
        const auto control_status = session_control.poll(transport_, draft_version, peer_control_stream_id_, pending_control_bytes_);
        if (!control_status.ok) return {control_status, 0};
        const auto uni_status = peer_unidirectional_streams.poll(transport_, draft_version);
        if (!uni_status.ok) return {uni_status, 0};
        const auto retained_status = discovery_requests.poll(transport_, draft_version, peer_request_ids, publish_discovered_tracks, track_namespace_);
        if (!retained_status.ok) return {retained_status, 0};

        const auto published_status = poll_retained_publish_request_updates(
            transport_, draft_version, request_goaways, published_request_ids, published_stream_ids,
            pending_published_request_bytes, terminated_published_requests, peer_request_ids,
            [&](const std::string&, std::uint64_t id, std::uint64_t stream, const RequestUpdateMessage& update) {
                return apply_subscriber_request_update(id, stream, update);
            }, [&](const std::string& name, std::uint64_t id, bool stopped) -> TransportStatus {
                active_subscriptions.erase(id);
                const bool forwarding = std::any_of(active_subscriptions.begin(), active_subscriptions.end(),
                    [&](const auto& entry) { return entry.second.track_name == name && entry.second.forward != 0; });
                if (!forwarding) subscribed_tracks.erase(name);
                if (!stopped) return TransportStatus::success();
                if (name == "catalog") {
                    // No PUBLISH_DONE is owed for a subscription the subscriber ended.
                    const bool catalog_subscribed = std::any_of(
                        active_subscriptions.begin(), active_subscriptions.end(),
                        [](const auto& entry) { return entry.second.track_name == "catalog"; });
                    if (!catalog_subscribed) catalog_publish_done_deferred = false;
                    return TransportStatus::success();
                }
                // The subscriber's STOP_SENDING ends the subscription even when
                // auto-forward would keep an unsubscribed track flowing.
                return cancel_unforwarded_track_subgroups(
                    transport_, false, subscribed_tracks, sender_by_track, name);
            });
        if (!published_status.ok) return {published_status, 0};

        std::size_t new_subs = 0;
        TransportStatus update_status =
            poll_subscriber_updates(request_goaways);
        if (!update_status.ok) {
            return {update_status, 0};
        }

        if (uses_request_streams(draft_version)) {
            while (true) {
                std::uint64_t request_stream_id = 0;
                const TransportStatus accept_status =
                    transport_.accept_stream(
                        StreamDirection::kBidirectional,
                        request_stream_id,
                        std::chrono::milliseconds(0));
                if (!accept_status.ok) {
                    if (accept_status.message ==
                        "timed out waiting for stream data") {
                        break;
                    }
                    return {accept_status, 0};
                }
                const TransportStatus priority_status =
                    assign_request_stream_priority(
                        transport_, draft_version, request_stream_id);
                if (!priority_status.ok) {
                    return {priority_status, 0};
                }

                std::vector<std::uint8_t> request_bytes;
                std::vector<std::uint8_t> trailing_request_bytes;
                const TransportStatus read_status =
                    read_request_stream_message(
                        transport_,
                        request_stream_id,
                        draft_version,
                        subscriber_timeout_,
                        request_bytes,
                        &trailing_request_bytes);
                if (!read_status.ok) {
                    return {read_status, 0};
                }
                std::size_t request_offset = 0;
                std::uint64_t request_type = 0;
                if (!decode_moqint(
                        request_bytes,
                        request_offset,
                        draft_version,
                        request_type)) {
                    return {protocol_violation(
                                transport_,
                                "failed to parse request stream type"),
                            0};
                }
                if (request_type == 0x50) {
                    SubscribeNamespaceMessage request;
                    if (!decode_subscribe_namespace_message(
                            request_bytes, draft_version, request)) {
                        return {protocol_violation(
                                    transport_,
                                    "received invalid SUBSCRIBE_NAMESPACE"),
                                0};
                    }
                    const auto token_status = authorization_token_status(transport_,
                        request.malformed_authorization_token, request.authorization_token_cache_overflow,
                        request.unknown_authorization_token_alias);
                    if (!token_status.ok) return {token_status, 0};
                    const TransportStatus request_id_status =
                        peer_request_ids.validate(
                            transport_, request.request_id);
                    if (!request_id_status.ok) {
                        return {request_id_status, 0};
                    }
                    const bool overlap = draft_version == DraftVersion::kDraft22
                        ? discovery_requests.overlaps_namespaces(request.track_namespace_prefix) : std::any_of(established_namespace_prefixes.begin(),
                        established_namespace_prefixes.end(), [&](const auto& prefix) {
                            return namespace_prefixes_overlap(request.track_namespace_prefix, prefix);
                        });
                    // Draft-23 allows overlapping namespace subscriptions (§4.2).
                    if (overlap && !is_draft23_or_later(draft_version)) {
                        const auto rejected = transport_.write_stream(request_stream_id,
                            encode_request_error_message(draft_version, request.request_id, 0x30, 0,
                                                         "namespace prefix overlap"), true);
                        if (!rejected.ok) return {rejected, 0};
                        continue;
                    }
                    const TransportStatus response_status =
                        transport_.write_stream(
                            request_stream_id,
                            encode_request_ok_message(
                                draft_version, request.request_id),
                            false);
                    if (!response_status.ok) {
                        return {response_status, 0};
                    }
                    if (namespace_prefix_matches(request.track_namespace_prefix, track_namespace_, draft_version == DraftVersion::kDraft16)) {
                        const auto notification = discovery_requests.notify_namespace(transport_, draft_version,
                            request_stream_id, request.track_namespace_prefix, track_namespace_);
                        if (!notification.ok) return {notification, 0};
                    }
                    discovery_requests.retain(request_stream_id, 0x50, request.track_namespace_prefix, 0,
                                              std::move(trailing_request_bytes));
                    established_namespace_prefixes.push_back(std::move(request.track_namespace_prefix));
                    continue;
                }
                if (request_type == 0x51) {
                    SubscribeTracksMessage request;
                    if (!decode_subscribe_tracks_message(request_bytes, draft_version, request))
                        return {protocol_violation(transport_, "received invalid SUBSCRIBE_TRACKS"), 0};
                    const auto token_status = authorization_token_status(transport_,
                        request.malformed_authorization_token, request.authorization_token_cache_overflow,
                        request.unknown_authorization_token_alias);
                    if (!token_status.ok) return {token_status, 0};
                    const auto id_status = peer_request_ids.validate(transport_, request.request_id);
                    if (!id_status.ok) return {id_status, 0};
                    std::uint64_t error = 0;
                    if (is_draft22_or_later(draft_version) && discovery_requests.overlaps_tracks(request.track_namespace_prefix))
                        error = subscribe_tracks_overlap_error_code(draft_version);
                    else if (declines_subscribe_tracks_filter(draft_version, request)) error = kRequestErrorInvalidFilter;
                    else if (!namespace_prefix_matches(request.track_namespace_prefix, track_namespace_, draft_version == DraftVersion::kDraft16)) error = 0x2;
                    if (error != 0) {
                        const auto rejected = transport_.write_stream(request_stream_id,
                            encode_request_error_message(draft_version, request.request_id, error, 0,
                                                         "SUBSCRIBE_TRACKS rejected"), true);
                        if (!rejected.ok) return {rejected, 0};
                        continue;
                    }
                    const auto accepted = transport_.write_stream(request_stream_id,
                        encode_request_ok_message(draft_version, request.request_id), false);
                    if (!accepted.ok) return {accepted, 0};
                    discovery_requests.retain(request_stream_id, 0x51, request.track_namespace_prefix, request.forward,
                                              std::move(trailing_request_bytes), request.request_id, request.forward != 0);
                    if (request.forward != 0 && namespace_prefix_matches(request.track_namespace_prefix, track_namespace_, draft_version == DraftVersion::kDraft16)) {
                        const auto published = publish_discovered_tracks(request.request_id);
                        if (!published.ok) return {published, 0};
                    }
                    continue;
                }
                if (is_draft18_or_later(draft_version) &&
                    (request_type == 0x16 || request_type == 0x0d)) {
                    const auto response_status = serve_track_status_or_fetch(
                        transport_, draft_version, request_type, request_stream_id, request_bytes, peer_request_ids,
                        track_namespace_,
                        [&](const std::string& name) -> std::optional<LargestObject> {
                            if (!alias_by_track.contains(name)) return std::nullopt;
                            return subscribe_ok_largest(draft_version, name,
                                                        live_largest_object(largest_object_by_track, name), false);
                        },
                        joinable_subscriptions,
                        [&]() -> std::vector<CatalogFetchObject> {
                            std::vector<CatalogFetchObject> out;
                            for (const auto& object : retained_catalog_objects()) {
                                out.push_back(CatalogFetchObject{object.group_id, object.object_id,
                                                                 {object.payload.begin(), object.payload.end()},
                                                                 track_properties_.effective("catalog")});
                            }
                            return out;
                        },
                        track_properties_);
                    if (!response_status.ok) return {response_status, 0};
                    continue;
                }
                if (const auto refused = refuse_publish_namespace(transport_, draft_version, request_type, request_stream_id,
                                                                  request_bytes, peer_request_ids)) {
                    if (!refused->ok) return {*refused, 0};
                    continue;  // a PUBLISH_NAMESPACE, refused: the session goes on
                }
                SubscribeMessage subscribe;
                if (request_type != 0x03 ||
                    !decode_subscribe_message(
                        request_bytes, draft_version, subscribe)) {
                    return {unsupported_request_violation(
                                transport_, draft_version, request_type, request_bytes,
                                "received unsupported request stream"),
                            0};
                }
                const auto token_status = authorization_token_status(transport_,
                    subscribe.malformed_authorization_token, subscribe.authorization_token_cache_overflow,
                    subscribe.unknown_authorization_token_alias);
                if (!token_status.ok) return {token_status, 0};
                const TransportStatus request_id_status =
                    peer_request_ids.validate(
                        transport_, subscribe.request_id);
                if (!request_id_status.ok) {
                    return {request_id_status, 0};
                }
                if (subscribe.has_unnegotiated_range_filter) {
                    const auto rejected = transport_.write_stream(request_stream_id,
                        encode_request_error_message(draft_version, subscribe.request_id, kRequestErrorInvalidFilter, 0,
                                                     "range filter exceeds negotiated limit"), true);
                    if (!rejected.ok) return {rejected, 0};
                    continue;
                }
                if (!namespace_matches(subscribe.track_namespace, track_namespace_)) {
                    const auto rejected = transport_.write_stream(request_stream_id,
                        encode_request_error_message(draft_version, subscribe.request_id, 0x2, 0,
                                                     "namespace does not exist"), true);
                    if (!rejected.ok) return {rejected, 0};
                    continue;
                }
                const auto track_it =
                    alias_by_track.find(subscribe.track_name);
                if (track_it == alias_by_track.end()) {
                    const TransportStatus response_status =
                        transport_.write_stream(
                            request_stream_id,
                            encode_request_error_message(
                                draft_version,
                                subscribe.request_id,
                                0x2,
                                0,
                                "track does not exist"),
                            true);
                    if (!response_status.ok) {
                        return {response_status, 0};
                    }
                    continue;
                }
                const auto largest = subscribe_ok_largest(
                    draft_version, subscribe.track_name, live_largest_object(largest_object_by_track, subscribe.track_name), false);
                const TransportStatus response_status =
                    transport_.write_stream(
                        request_stream_id,
                        encode_subscribe_ok_with_largest(
                            draft_version,
                            subscribe.request_id,
                            track_it->second,
                            largest, track_properties_.signalled(subscribe.track_name)),
                        false);
                if (!response_status.ok) {
                    return {response_status, 0};
                }
                joinable_subscriptions.insert_or_assign(subscribe.request_id, subscribe.track_name);
                // A draft-22 catalog fill is served by send_catalog() below.
                open_failed_fill_stream(transport_, draft_version,
                                        subscribe.fill_requested && !serves_catalog_fills(draft_version, subscribe),
                                        subscribe.request_id, subscribe.forward, largest.has_value());
                active_subscriptions.insert_or_assign(
                    subscribe.request_id, subscribe);
                active_subscription_stream_ids.insert_or_assign(
                    subscribe.request_id, request_stream_id);
                pending_subscription_request_bytes.insert_or_assign(
                    subscribe.request_id,
                    std::move(trailing_request_bytes));
                note_delivery_timeouts(
                    transport_, subscribe.delivery_timeouts);
                ++new_subs;
                if (subscribe.track_name == "catalog") {
                    catalog_delivery_timeouts = delivery_timeouts_for_track(
                        active_subscriptions, "catalog");
                    remember_catalog_delivery_timeouts(
                        catalog_delivery_timeouts);
                    if (subscription_forwards_objects(
                            draft_version, subscribe.forward)) {
                        const TransportStatus catalog_status =
                            send_catalog(track_it->second, &subscribe);
                        if (!catalog_status.ok) {
                            return {catalog_status, 0};
                        }
                    }
                    catalog_publish_done_deferred = true;
                    catalog_publish_done_sender =
                        [&, request_id = subscribe.request_id,
                         response_stream_id = request_stream_id]() {
                            return transport_.write_stream(
                                response_stream_id,
                                encode_publish_done_message(
                                    draft_version,
                                    request_id,
                                    catalog_stream_count),
                                uses_request_streams(draft_version));
                        };
                } else if (subscription_forwards_objects(
                               draft_version, subscribe.forward)) {
                    subscribed_tracks.insert(subscribe.track_name);
                }
                const TransportStatus retained_update_status =
                    poll_subscriber_updates(request_goaways);
                if (!retained_update_status.ok) {
                    return {retained_update_status, 0};
                }
            }
        }

        std::size_t message_size = 0;
        if (const auto length_status = check_control_message_length(transport_, draft_version, pending_control_bytes_);
            !length_status.ok) return {length_status, 0};
        while (next_control_message(pending_control_bytes_, draft_version, message_size)) {
            const std::vector<std::uint8_t> message_bytes(
                pending_control_bytes_.begin(),
                pending_control_bytes_.begin() + static_cast<std::ptrdiff_t>(message_size));
            std::size_t offset = 0;
            std::uint64_t message_type = 0;
            if (!decode_varint(message_bytes, offset, message_type)) {
                return {TransportStatus::failure("failed to parse control request type"), 0};
            }

            if (is_draft16_unsupported_request(draft_version, message_type)) {
                const TransportStatus rejected = reject_draft16_unsupported_request(
                    transport_, control_stream_id_, message_bytes, peer_request_ids);
                if (!rejected.ok) return {rejected, 0};
                pending_control_bytes_.erase(
                    pending_control_bytes_.begin(),
                    pending_control_bytes_.begin() + static_cast<std::ptrdiff_t>(message_size));
                continue;
            }

            if ((is_draft18_or_later(draft_version) &&
                 message_type == 0x02) ||
                (uses_request_streams(draft_version) &&
                 (message_type == 0x03 || message_type == 0x06 ||
                  message_type == 0x50 || message_type == 0x16 ||
                  message_type == 0x1d || message_type == 0x51))) {
                return {protocol_violation(
                            transport_,
                            "draft-18 request message received on control stream"),
                        0};
            }

            if (message_type == 0x02 &&
                draft_version == DraftVersion::kDraft16) {
                const TransportStatus request_update_status =
                    process_draft16_control_request_update(
                        transport_,
                        message_bytes,
                        control_stream_id_,
                        peer_request_ids,
                        apply_subscriber_request_update);
                if (!request_update_status.ok) {
                    return {request_update_status, 0};
                }
            } else if (message_type == 0x03) {
                SubscribeMessage subscribe;
                if (!decode_subscribe_message(message_bytes, draft_version, subscribe)) {
                    return {TransportStatus::failure("received invalid SUBSCRIBE"), 0};
                }
                const TransportStatus request_id_status =
                    peer_request_ids.validate(transport_, subscribe.request_id);
                if (!request_id_status.ok) {
                    return {request_id_status, 0};
                }
                note_delivery_timeouts(transport_, subscribe.delivery_timeouts);

                const auto track_it = alias_by_track.find(subscribe.track_name);
                if (track_it == alias_by_track.end()) {
                    auto ws = transport_.write_stream(control_stream_id_,
                        encode_subscribe_error_message(subscribe.request_id, 0x2, "track does not exist"), false);
                    if (!ws.ok) {
                        return {ws, 0};
                    }
                } else {
                    auto ws = transport_.write_stream(control_stream_id_,
                        encode_subscribe_ok_message(draft_version, subscribe.request_id,
                                                    track_it->second, 0, 0, false,
                                                    track_properties_.signalled(subscribe.track_name)), false);
                    if (!ws.ok) {
                        return {ws, 0};
                    }
                    active_subscriptions.emplace(subscribe.request_id, subscribe);
                    active_subscription_stream_ids.insert_or_assign(
                        subscribe.request_id, control_stream_id_);
                    ++new_subs;

                    if (subscribe.track_name == "catalog") {
                        catalog_delivery_timeouts = delivery_timeouts_for_track(
                            active_subscriptions, "catalog");
                        remember_catalog_delivery_timeouts(catalog_delivery_timeouts);
                        if (subscription_forwards_objects(
                                draft_version, subscribe.forward)) {
                            ws = send_catalog(track_it->second, &subscribe);
                            if (!ws.ok) {
                                return {ws, 0};
                            }
                        }
                        // section 10.11 MUST NOT: end_broadcast() can open a
                        // further catalog stream on this alias at any point
                        // before the session ends, regardless of
                        // catalog_republish_interval_, so PUBLISH_DONE for the
                        // catalog subscription is always deferred to this
                        // loop's own exit (or, on an early error return, to
                        // catalog_publish_done_guard) -- never sent
                        // immediately at SUBSCRIBE time.
                        catalog_publish_done_deferred = true;
                        catalog_publish_done_sender = [&, request_id = subscribe.request_id]() -> TransportStatus {
                            return transport_.write_stream(
                                control_stream_id_,
                                encode_publish_done_message(draft_version, request_id, catalog_stream_count),
                                false);
                        };
                    } else if (subscription_forwards_objects(
                                   draft_version, subscribe.forward)) {
                        subscribed_tracks.insert(subscribe.track_name);
                    }
                }
            } else if (message_type == 0x11) {
                SubscribeNamespaceMessage subscribe_namespace;
                if (decode_subscribe_namespace_message(message_bytes, draft_version, subscribe_namespace)) {
                    const TransportStatus request_id_status =
                        peer_request_ids.validate(
                            transport_, subscribe_namespace.request_id);
                    if (!request_id_status.ok) {
                        return {request_id_status, 0};
                    }
                    auto ws = transport_.write_stream(control_stream_id_,
                        encode_subscribe_namespace_ok_message(draft_version, subscribe_namespace.request_id), false);
                    if (!ws.ok) {
                        return {ws, 0};
                    }
                }
            }

            pending_control_bytes_.erase(
                pending_control_bytes_.begin(),
                pending_control_bytes_.begin() + static_cast<std::ptrdiff_t>(message_size));
        }
        return {TransportStatus::success(), new_subs};
    };

    bool closed = false;
    TransportStatus preannounce_status = TransportStatus::success();
    if (preannounce_tracks_ && !auto_forward_ && is_draft18_or_later(draft_version)) {
        preannounce_status = publish_discovered_tracks(std::nullopt, true);
    }
    while (true) {
        if (!preannounce_status.ok) {
            status = preannounce_status;
            break;
        }
        // A set flag without the queue's resource limit means close() ran.
        if (stop_requested && queue->publishing_status(TransportStatus::success()).ok) {
            closed = true;
            break;
        }
        const bool is_eof = queue->done();

        status = drain_queue();
        if (!status.ok) {
            break;
        }

        auto [ctrl_status, _new_subs] = process_control_messages();
        if (!ctrl_status.ok) {
            status = ctrl_status;
            break;
        }

        status = maybe_republish_catalog();
        if (!status.ok) {
            break;
        }

        std::vector<std::uint8_t> chunk;
        bool immediate_fin = false;
        const TransportStatus read_status =
            transport_.read_stream(control_stream_id_, chunk, immediate_fin, std::chrono::milliseconds(0));
        if (read_status.ok) {
            pending_control_bytes_.insert(pending_control_bytes_.end(), chunk.begin(), chunk.end());
            control_fin = immediate_fin;
        }

        if (control_fin || is_eof) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    stop_requested = true;
    if (srt_join_thread.joinable()) {
        srt_join_thread.join();
    }
    if (closed) {
        return TransportStatus::success();
    }
    status = live_srt_flow.publishing_status(std::move(status));

    if (is_live_srt_resource_limit(status)) {
        return live_srt_flow.terminate_resource(std::move(status));
    }

    for (auto& [track_name, sender] : sender_by_track) {
        const DeliveryTimeouts delivery_timeouts =
            delivery_timeouts_for_track(active_subscriptions, track_name);
        TransportStatus finish_status =
            live_srt_flow.finish_group(sender, delivery_timeouts);
        if (!finish_status.ok && status.ok) {
            status = finish_status;
        }
    }

    if (is_live_srt_resource_limit(status)) {
        return live_srt_flow.terminate_resource(std::move(status));
    }

    if (!status.ok) {
        return status;
    }

    for (const auto& [request_id, subscribe] : active_subscriptions) {
        if (subscribe.track_name == "catalog") {
            // By now catalog_publisher_ can no longer open a new stream for
            // this subscription -- either the loop above is genuinely done
            // (no more catalog sends will happen), or a concurrent
            // end_broadcast() already ended catalog_publisher_ and every
            // subsequent maybe_republish_catalog()/send_catalog() call has
            // been a no-op. Section 10.11's MUST NOT is satisfied either way.
            if (catalog_publish_done_deferred) {
                status = write_publish_done_for_request(transport_, draft_version, control_stream_id_,
                    active_subscription_stream_ids.contains(request_id) ? active_subscription_stream_ids : published_stream_ids,
                    request_id, catalog_stream_count);
                if (!status.ok) {
                    return status;
                }
                catalog_publish_done_deferred = false;
            }
            continue;
        }
        status = write_publish_done_for_request(transport_, draft_version, control_stream_id_,
            active_subscription_stream_ids.contains(request_id) ? active_subscription_stream_ids : published_stream_ids,
            request_id, sender_by_track[subscribe.track_name].stream_count());
        if (!status.ok) {
            return status;
        }
    }

    return live_srt_flow.publishing_status(
        write_namespace_done_for_request(transport_, draft_version, control_stream_id_,
                                         namespace_stream_id_, namespace_message));
} catch (const cat4moq::AuthorizationError& error) {
    return TransportStatus::failure(error.what());
}

// Reads live input for publish_live, appending to the streaming reader and
// returning the byte count (0 on end of stream or stop request). For real
// stdin on POSIX, reads the fd directly behind a bounded poll: istream::read
// would park until a full chunk arrives, which made shutdown joins hang on a
// feeder that is alive but idle, and mixing istream reads with raw fd reads
// would lose bytes buffered inside cin/stdio — so every stdin byte in this
// flow must come through here. A null stop means wait indefinitely for data.
std::size_t read_live_input(std::istream& input,
                            openmoq::publisher::StreamingMp4Reader& reader,
                            const std::atomic<bool>* stop) {
#if !defined(_WIN32)
    if (&input == &std::cin) {
        constexpr int kStdinPollTimeoutMsec = 100;
        std::array<std::uint8_t, 16384> buffer;
        while (stop == nullptr || !stop->load(std::memory_order_acquire)) {
            pollfd poll_fd{};
            poll_fd.fd = STDIN_FILENO;
            poll_fd.events = POLLIN;
            const int ready = ::poll(&poll_fd, 1, kStdinPollTimeoutMsec);
            if (ready <= 0) {
                continue;
            }
            const ssize_t count = ::read(STDIN_FILENO, buffer.data(), buffer.size());
            if (count < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                return 0;
            }
            if (count == 0) {
                return 0;
            }
            reader.append(buffer.data(), static_cast<std::size_t>(count));
            return static_cast<std::size_t>(count);
        }
        return 0;
    }
#endif
    return reader.read_from(input);
}

TransportStatus MoqtSession::publish_live(std::istream& input,
                                           openmoq::publisher::DraftVersion draft_version,
                                           bool split_cmaf_chunks,
                                           bool stream_per_object,
                                           std::span<const std::uint8_t> resume_bytes,
                                           std::uint64_t resume_group_floor,
                                           std::uint64_t resume_catalog_group_floor) try {
    const RelayAnswerScope relay_answer_scope(*counters_);
    if (const auto floor_status = apply_live_group_floors(
            resume_group_floor, resume_catalog_group_floor);
        !floor_status.ok) {
        return floor_status;
    }
    if (media_packaging_ == MediaPackaging::kLoc &&
        (!is_draft18_or_later(draft_version) || !split_cmaf_chunks || stream_per_object)) {
        return TransportStatus::failure("LOC requires draft 18 or later, split chunks, and GOP subgroup streams");
    }
    if (media_packaging_ == MediaPackaging::kLocmaf && stream_per_object) {
        return TransportStatus::failure("LOCMAF requires a single subgroup stream per group");
    }
    if (transport_.state() != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }

    TransportStatus status = ensure_setup(draft_version);
    if (!status.ok) {
        return status;
    }
    std::cout << "connection_id=" << transport_.connection_id() << '\n' << std::flush;
    const auto action_auth = action_authorization(draft_version, cat4moq::Action::kPublishNamespace);
    PeerRequestIdValidator peer_request_ids(
        draft_version, advertised_max_request_id(endpoint_->transport));

    // MoqtSession is not otherwise reused across broadcasts in this project
    // (publisher_api.cpp constructs a fresh session per publish), but nothing
    // enforces that. Reset catalog_publisher_ and its alias bookkeeping
    // unconditionally so a second publish_live() call on the same instance
    // starts a clean broadcast rather than finding `last_` already set from a
    // prior one -- which would make catalogs_equal() silently send no
    // catalog at all to this broadcast's subscribers.
    catalog_publisher_.reset();
    {
        std::lock_guard<std::mutex> lock(last_catalog_object_mutex_);
        last_catalog_object_.reset();
        previous_catalog_object_.reset();
    }
    catalog_track_alias_known_ = false;
    remember_catalog_delivery_timeouts({});
    last_catalog_published_at_ = std::chrono::steady_clock::time_point{};

    // Phase 1: Read stdin until we have ftyp + moov (track discovery).
    openmoq::publisher::StreamingMp4Reader reader;
    std::vector<std::uint8_t> ftyp_bytes;
    std::vector<std::uint8_t> moov_bytes;
    std::vector<openmoq::publisher::TrackDescription> tracks;
    std::vector<openmoq::publisher::Mp4Box> init_top_level_boxes;

    std::cerr << "[moqt-session] live: waiting for ftyp+moov from stdin...\n";

    if (!resume_bytes.empty()) reader.append(resume_bytes.data(), resume_bytes.size());
    while (ftyp_bytes.empty() || moov_bytes.empty()) {
        while (auto box = reader.next_box()) {
            if (box->type == "ftyp") {
                ftyp_bytes = std::move(box->bytes);
            } else if (box->type == "moov") {
                moov_bytes = std::move(box->bytes);
                break;  // Stop consuming boxes; remaining data is for Phase 4.
            }
            // Skip other pre-moov boxes (e.g. free, styp)
        }        if (!ftyp_bytes.empty() && !moov_bytes.empty()) break;
        const std::size_t bytes_read = read_live_input(input, reader, &stop_requested_);
        if (bytes_read == 0 && stop_requested_.load(std::memory_order_acquire)) {
            return TransportStatus::success();
        }
        if (bytes_read == 0 && ftyp_bytes.empty()) {
            return TransportStatus::failure("stdin EOF before ftyp box");
        }
        if (bytes_read == 0 && moov_bytes.empty()) {
            return TransportStatus::failure("stdin EOF before moov box");
        }

    }

    // Build initialization segment (ftyp + moov)
    std::vector<std::uint8_t> init_segment;
    init_segment.reserve(ftyp_bytes.size() + moov_bytes.size());
    init_segment.insert(init_segment.end(), ftyp_bytes.begin(), ftyp_bytes.end());
    init_segment.insert(init_segment.end(), moov_bytes.begin(), moov_bytes.end());

    // A failure before the stdin thread starts must still hand a retry the
    // media that followed the init segment, which the reader holds unparsed.
    live_resume_bytes_ = init_segment;
    {
        const auto unparsed = reader.pending_bytes();
        live_resume_bytes_.insert(live_resume_bytes_.end(), unparsed.begin(), unparsed.end());
    }
    init_top_level_boxes = openmoq::publisher::parse_mp4_boxes(init_segment);
    tracks = openmoq::publisher::extract_tracks(init_top_level_boxes, init_segment);
    if (tracks.empty()) {
        return TransportStatus::failure("no tracks found in moov box");
    }
    for (const auto& track : tracks) {
        track_properties_.assign(track.track_name,
                                 openmoq::publisher::track_kind(track.track_name, track.handler_type));
    }

    // MSF 5.2.20 framerate: an empty_moov init segment has no sample
    // durations (its stts is empty), so read ahead to collect video sample
    // durations from the first fragments before building the catalog, until
    // each estimate settles: the first sample alone can be irregular. The boxes
    // read are replayed for Phase 4. The look-ahead is bounded so a stream
    // without video fragments still publishes, just without framerate.
    if (std::any_of(tracks.begin(), tracks.end(), openmoq::publisher::needs_fragment_frame_rate)) {
        constexpr std::size_t kMaxLookaheadFragments = 2 * openmoq::publisher::kFrameRateSampleCount;
        openmoq::publisher::FragmentSampleDurations durations;
        std::vector<std::uint8_t> lookahead;
        std::size_t fragments_seen = 0;
        while (fragments_seen < kMaxLookaheadFragments &&
               !openmoq::publisher::frame_rates_settled(tracks, durations)) {
            auto box = reader.next_box();
            if (!box) {
                const std::size_t bytes_read = read_live_input(input, reader, &stop_requested_);
                if (bytes_read == 0 && stop_requested_.load(std::memory_order_acquire)) {
                    return TransportStatus::success();
                }
                if (bytes_read == 0) break;
                continue;
            }
            if (box->type == "moof") {
                ++fragments_seen;
                openmoq::publisher::collect_fragment_sample_durations(
                    tracks, openmoq::publisher::parse_mp4_boxes(box->bytes), box->bytes, durations);
            }
            lookahead.insert(lookahead.end(), box->bytes.begin(), box->bytes.end());
        }
        openmoq::publisher::apply_fragment_frame_rates(tracks, durations);
        const auto pending = reader.pending_bytes();
        lookahead.insert(lookahead.end(), pending.begin(), pending.end());
        reader = openmoq::publisher::StreamingMp4Reader{};
        reader.append(lookahead.data(), lookahead.size());
    }

    std::cerr << "[moqt-session] live: discovered " << tracks.size() << " track(s): "
              << openmoq::publisher::summarize_tracks(tracks) << '\n';

    // Build catalog and init data. A protected track with no pssh anywhere in
    // the init segment (CMSF 4.1.2: an absent contentProtectionRefIDs means
    // "not protected") makes build_live_catalog throw std::runtime_error
    // rather than silently omitting the protection entry. Catch it here and
    // return a failure status instead of letting it unwind past this
    // function: the caller (Publisher::publish_live in publisher_api.cpp)
    // only runs its normal teardown -- close(0) + clear_active_session(),
    // which populates stats_.last_error and closes the MOQT session cleanly
    // -- when publish_live() returns rather than throws.
    LiveLocmafEncoders locmaf_encoders;
    LiveLocEncoders loc_encoders;
    openmoq::publisher::LiveCatalog live_catalog;
    // Timeline tracks are published like media tracks: this lists every track
    // the session announces and gates, media first.
    std::vector<std::string> live_media_track_names;
    for (const auto& track : tracks) live_media_track_names.push_back(track.track_name);
    std::vector<openmoq::publisher::TrackDescription> timeline_tracks;
    if (msf_timeline_) {
        timeline_tracks = openmoq::publisher::live_timeline_catalog_tracks(
            live_media_track_names, msf_timeline_per_track_, static_cast<std::uint32_t>(tracks.size()) + 1);
    }
    std::vector<std::string> published_track_names = live_media_track_names;
    for (const auto& timeline : timeline_tracks) published_track_names.push_back(timeline.track_name);
    try {
        live_catalog = prepare_live_catalog(tracks, init_segment, media_packaging_, locmaf_encoders, loc_encoders,
                                            locmaf_version_, video_alt_group_, msf_version_, audio_group_frames_,
                                            timeline_tracks);
    } catch (const std::runtime_error& error) {
        return TransportStatus::failure(std::string("live catalog build failed: ") + error.what());
    }
    record_loc_decoder_configs(tracks, live_catalog.track_initializations);

    // Phase 2: Publish namespace + PUBLISH all tracks
    NamespaceMessage namespace_message{
        .draft = draft_version,
        .track_namespace = track_namespace_,
        .request_id = 0,
        .authorization_token = action_auth.token,
        .dpop_proof = action_auth.proof,
    };
    if (uses_request_streams(draft_version)) {
        status = send_request_stream_and_wait(
            transport_, draft_version, encode_namespace_message(namespace_message), false, nullptr,
            &namespace_stream_id_);
        if (status.ok) {
            namespace_accepted_.store(true);
            namespace_stream_open_ = true;
        }
        if (!status.ok) {
            return status;
        }
    } else {
        status = write_frame(control_stream_id_, encode_namespace_message(namespace_message), false);
        if (!status.ok) {
            // The write itself failed -- the transport is broken. Always fatal.
            return status;
        }
        status = collect_control_acknowledgements(
            transport_, control_stream_id_, draft_version, 1, 0, pending_control_bytes_);
        if (status.ok) {
            namespace_accepted_.store(true);
        }
        if (!status.ok) {
            if (status.message != "timed out waiting for stream data") {
                // A real transport failure (connection closed/reset, malformed
                // response, peer rejection, ...) -- still fatal.
                return status;
            }
            // Only the per-read wait (collect_control_acknowledgements's 2s
            // read_stream timeout) elapsed with no PUBLISH_NAMESPACE_OK/
            // REQUEST_OK; the connection itself is healthy. Per the live-publish
            // contract, a missing/late namespace acknowledgement must not tear
            // the session down: moqxr stays ready, publishes its tracks, and
            // waits for subscriptions until the RTMP source itself ends. Any
            // ack that does arrive later is still sitting in
            // pending_control_bytes_ (collect_control_acknowledgements
            // preserves it even on this early return) and will be parsed
            // harmlessly -- and silently, since it isn't one of the message
            // types process_control_messages() acts on -- once the
            // await-subscriptions loop below starts draining control bytes.
            std::cerr << "[moqt-session] live: no namespace acknowledgement within timeout; "
                         "continuing without waiting further (relay may ack late or not at all)\n";
        }
    }

    // Build track alias map (self-assigned, matching legacy serve_subscriptions behavior)
    std::map<std::string, std::uint64_t> alias_by_track;
    std::uint64_t next_alias = 0;
    alias_by_track.emplace("catalog", next_alias++);
    for (const auto& track_name : published_track_names) {
        alias_by_track.emplace(track_name, next_alias++);
    }
    catalog_track_alias_ = alias_by_track.at("catalog");
    catalog_track_alias_known_ = true;

    // Map PUBLISH request_ids to track names so we can handle PUBLISH_OK from
    // relays that accept tracks via PUBLISH_OK without forwarding SUBSCRIBE.
    std::map<std::uint64_t, std::string> publish_request_id_to_track;

    // Preannounce media tracks so relay implementations that need explicit
    // PUBLISH before subscribing can discover them. Do not wait for PUBLISH_OK
    // here: some relays first send SUBSCRIBE or stay idle until a subscriber
    // appears, and live await-subscribe mode must keep draining control bytes.
    //
    // In forward mode this is not optional: draft-ietf-moq-transport-16
    // section 9.13 defines "start transmitting objects immediately, possibly
    // before PUBLISH_OK" as the FORWARD=1 behaviour of a PUBLISH. The PUBLISH
    // is what tells the relay which track alias the data streams carry;
    // pushing objects without it leaves the relay holding data for an alias it
    // cannot resolve until its own SUBSCRIBE round-trips, and the first group
    // of every track is at the relay's mercy. Draft-17/18 send the PUBLISH on
    // request streams instead, see the forward-mode loop below.
    if (!uses_request_streams(draft_version)) {
        std::uint64_t pub_req_id = 2;
        for (const auto& published_name : published_track_names) {
            const auto track_auth = action_authorization(draft_version, cat4moq::Action::kPublish, published_name);
            const TrackMessage track_msg{
                .draft = draft_version,
                .track_name = published_name,
                .track_namespace = track_namespace_,
                .request_id = pub_req_id,
                .track_alias = alias_by_track.at(published_name),
                .largest_group_id = 0,
                .largest_object_id = 0,
                .content_exists = true,
                .authorization_token = track_auth.token,
                .dpop_proof = track_auth.proof,
                .track_properties = track_properties_.signalled(published_name),
            };
            status = transport_.write_stream(control_stream_id_, encode_track_message(track_msg), false);
            if (!status.ok) {
                return status;
            }
            std::cerr << "[moqt-session] live: PUBLISH track=" << published_name
                      << " request_id=" << pub_req_id << '\n';
            publish_request_id_to_track.emplace(pub_req_id, published_name);
            pub_req_id += 2;
        }
    }

    std::cerr << "[moqt-session] live: awaiting subscriptions, mode="
              << (auto_forward_ ? "forward" : "await-subscribe") << '\n';
    const std::uint64_t live_control_read_stream_id =
        uses_request_streams(draft_version) ? peer_control_stream_id_ : control_stream_id_;

    // Phase 3: Catalog will be sent when a SUBSCRIBE arrives for it.
    // The relay forwards SUBSCRIBE to us; we respond with SUBSCRIBE_OK,
    // send data, then PUBLISH_DONE -- matching the legacy serve_subscriptions flow.
    //
    // Replaces the old one-shot `catalog_sent` latch: catalog_publisher_ owns
    // the group/object sequencing (MSF section 5) and, on the first call,
    // returns exactly the one independent-catalog object the old code sent by
    // hand; on any later call with an unchanged catalog it returns nothing,
    // so send_catalog() answers a later catalog SUBSCRIBE itself (see its
    // `joining` argument) rather than re-sending through publish().
    //
    // draft-ietf-moq-transport-19 section 10.11: "A sender MUST NOT send
    // PUBLISH_DONE until it has closed all streams it will ever open ... for
    // a subscription." end_broadcast() can open a further independent-catalog
    // stream on this same alias at any point before the session ends --
    // regardless of catalog_republish_interval_ -- so PUBLISH_DONE for the
    // catalog subscription can never be sent at SUBSCRIBE time: it is always
    // deferred to this loop's own exit below (search
    // catalog_publish_done_deferred), by which point catalog_publisher_ can
    // no longer open a new stream (either genuinely finished, or ended via a
    // concurrent end_broadcast()). catalog_stream_count accumulates the
    // total number of catalog streams opened, for that deferred
    // PUBLISH_DONE's stream_count field. catalog_publish_done_sender holds
    // how to actually send it (set alongside catalog_publish_done_deferred at
    // whichever of the three SUBSCRIBE-handling branches below defers it);
    // catalog_publish_done_guard is what actually fires it on every exit from
    // this function, not just the graceful cleanup further down -- see the
    // guard class's own comment for why a scope guard is used instead of
    // hand-editing every early return.
    bool catalog_publish_done_deferred = false;
    std::uint64_t catalog_stream_count = 0;
    DeliveryTimeouts catalog_delivery_timeouts;
    std::function<TransportStatus()> catalog_publish_done_sender;
    DeferredCatalogPublishDoneGuard catalog_publish_done_guard(catalog_publish_done_deferred,
                                                               catalog_publish_done_sender);

    // The track's Largest Object as this publisher produced it, whether or
    // not this session sent it (§9.20.17): media is noted as it is dequeued
    // and the catalog as it is emitted, so SUBSCRIBE_OK and REQUEST_UPDATE_OK
    // stay current while a subscription is paused or absent.
    LargestObjectByTrack largest_object_by_track;

    // `joining` is the catalog SUBSCRIBE being answered, if any. A subscriber
    // that joins after the catalog was sent still needs it (MSF section 5):
    // a draft-21+ fill that covers the current catalog group is served on its
    // fill fetch stream, and otherwise the unchanged catalog goes out as a
    // new independent group, which a Next Object subscription receives.
    auto send_catalog = [&](std::uint64_t track_alias,
                            const SubscribeMessage* joining = nullptr) -> TransportStatus {
        std::vector<openmoq::publisher::CatalogObject> objects;
        // The fill covers the catalog object that was current when the
        // SUBSCRIBE_OK reported its Largest Object, so serve it before a changed
        // catalog replaces it. A changed catalog is then still sent on the
        // subscription below.
        bool fill_served = false;
        if (joining != nullptr) {
            const TransportStatus fill_status = serve_catalog_fill(draft_version, *joining, fill_served);
            if (!fill_status.ok) {
                return fill_status;
            }
        }
        try {
            objects = catalog_publisher_.publish(live_catalog.msf_catalog);
            if (objects.empty() && joining != nullptr) {
                if (fill_served) {
                    return TransportStatus::success();
                }
                objects = catalog_publisher_.force_independent();
            }
        } catch (const std::runtime_error&) {
            // Publisher::end_broadcast() is documented to call
            // MoqtSession::end_broadcast() without holding a lock across it,
            // specifically so it can run concurrently with an in-progress
            // publish_live() -- so catalog_publisher_ may have already ended
            // on another thread. Treat that as "nothing to send" rather than
            // let the exception escape this TransportStatus-returning path.
            return TransportStatus::success();
        }
        if (objects.empty()) {
            return TransportStatus::success();
        }
        for (const auto& object : objects) {
            note_largest_live_object(largest_object_by_track, "catalog",
                                     static_cast<std::size_t>(object.group_id),
                                     static_cast<std::size_t>(object.object_id));
        }
        std::size_t streams_opened = 0;
        const TransportStatus status = send_catalog_objects(
            draft_version,
            track_alias,
            objects,
            catalog_delivery_timeouts,
            &streams_opened);
        if (status.ok) {
            last_catalog_published_at_ = std::chrono::steady_clock::now();
            catalog_stream_count += streams_opened;
            std::cerr << "[moqt-session] live: catalog published (" << objects.back().payload.size() << " bytes)\n";
        }
        return status;
    };

    // MSF section 5.3 cache-expiry republication: when configured, re-emit
    // an independent catalog on its own interval regardless of whether the
    // content changed. A no-op until the first send_catalog() call sets
    // last_catalog_published_at_.
    auto maybe_republish_catalog = [&]() -> TransportStatus {
        if (catalog_republish_interval_.count() <= 0) {
            return TransportStatus::success();
        }
        if (last_catalog_published_at_.time_since_epoch().count() == 0) {
            return TransportStatus::success();
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - last_catalog_published_at_ < catalog_republish_interval_) {
            return TransportStatus::success();
        }
        std::vector<openmoq::publisher::CatalogObject> objects;
        try {
            objects = catalog_publisher_.force_independent();
        } catch (const std::runtime_error&) {
            // See send_catalog's identical guard: a concurrent
            // end_broadcast() may have already ended catalog_publisher_.
            return TransportStatus::success();
        }
        if (objects.empty()) {
            return TransportStatus::success();
        }
        for (const auto& object : objects) {
            note_largest_live_object(largest_object_by_track, "catalog",
                                     static_cast<std::size_t>(object.group_id),
                                     static_cast<std::size_t>(object.object_id));
        }
        std::size_t streams_opened = 0;
        const TransportStatus status = send_catalog_objects(
            draft_version,
            catalog_track_alias_,
            objects,
            catalog_delivery_timeouts,
            &streams_opened);
        if (status.ok) {
            last_catalog_published_at_ = now;
            catalog_stream_count += streams_opened;
        }
        return status;
    };

    // Phase 4: Stream media from stdin.
    // Use a reader thread so we can also handle control messages.
    struct LiveMediaQueue {
        std::mutex mutex;
        std::deque<openmoq::publisher::MediaFragment> fragments;
        bool eof = false;
        std::string error;
    };
    auto queue = std::make_shared<LiveMediaQueue>();

    std::atomic<bool> stdin_stop{false};
    const bool retain_locmaf_boxes = !locmaf_encoders.empty();
    std::vector<std::uint8_t> pending_input_moof;
    std::vector<std::uint8_t> pending_input_chunk;
    std::thread stdin_thread([&reader, &input, &tracks, &loc_encoders, queue, &stdin_stop,
                             &pending_input_moof, &pending_input_chunk, retain_locmaf_boxes,
                             group_floor = live_resume_group_floor_]() {
        auto& pending_moof = pending_input_moof;
        auto& pending_chunk = pending_input_chunk;
        std::map<std::string, std::size_t> dropped_loc_groups;
        // Each video track numbers its own groups from group_floor, starting a
        // group at each of its own keyframes, so the alternates of an input
        // with aligned keyframes share one Group ID per keyframe instant (MSF
        // section 4). Every other track follows the first video track's
        // current group. A track with no group yet has published nothing.
        struct TrackGroup {
            std::size_t group_id = 0;
            std::size_t next_object_id = 0;
        };
        std::map<std::string, TrackGroup> group_by_track;
        const auto start_group = [&](const std::string& track_name, std::size_t group_id) {
            group_by_track[track_name] = TrackGroup{.group_id = group_id, .next_object_id = 0};
        };
        const auto next_group_id = [&](const std::string& track_name) -> std::size_t {
            const auto found = group_by_track.find(track_name);
            if (found == group_by_track.end()) return static_cast<std::size_t>(group_floor);
            if (found->second.group_id >= kMaxGroupId)
                throw std::overflow_error("live input exhausted group IDs");
            return found->second.group_id + 1;
        };
        const auto lead_video = std::find_if(tracks.begin(), tracks.end(), [](const auto& track) {
            return track.handler_type == "vide";
        });
        const std::string lead_video_name = lead_video != tracks.end() ? lead_video->track_name : std::string{};
        const bool locmaf_audio_only = retain_locmaf_boxes && lead_video == tracks.end();

        try {
            bool first_pass = true;
            while (true) {
                if (stdin_stop.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lock(queue->mutex);
                    queue->eof = true;
                    break;
                }
                // Parse boxes already buffered (the framerate look-ahead or
                // resume bytes) before the first read, which blocks until the
                // input produces more.
                const bool parse_buffered = first_pass && !reader.pending_bytes().empty();
                first_pass = false;
                const std::size_t bytes_read =
                    parse_buffered ? reader.pending_bytes().size() : read_live_input(input, reader, &stdin_stop);

                while (auto box = reader.next_box()) {
                    if (!loc_encoders.empty() && (box->type == "moov" || box->type == "ftyp")) {
                        throw std::runtime_error("LOC live input does not support initialization changes");
                    }
                    if (!loc_encoders.empty() && box->bytes.size() > 16 * 1024 * 1024) {
                        throw std::runtime_error("LOC live input box exceeds 16 MiB");
                    }
                    if (retain_locmaf_boxes) {
                        if (box->bytes.size() > 16 * 1024 * 1024 - pending_chunk.size()) {
                            std::lock_guard<std::mutex> lock(queue->mutex);
                            queue->error = "LOCMAF live chunk exceeds 16 MiB";
                            queue->eof = true;
                            return;
                        }
                        if (box->type != "mdat") {
                            pending_chunk.insert(pending_chunk.end(), box->bytes.begin(), box->bytes.end());
                        }
                    }
                    if (box->type == "moof") {
                        pending_moof = std::move(box->bytes);
                    } else if (box->type == "mdat") {
                        if (pending_moof.empty()) {
                            std::cerr << "[moqt-session] live: mdat without preceding moof, skipping\n";
                            continue;
                        }
                        try {
                            if (!loc_encoders.empty()) {
                                const auto samples = openmoq::publisher::read_fragment_samples(pending_moof, box->bytes, tracks);
                                for (const auto& sample : samples) {
                                    auto fragments = loc_encoders.at(sample.track_name)->encode(std::span(&sample, 1));
                                    std::lock_guard<std::mutex> lock(queue->mutex);
                                    for (auto& fragment : fragments) {
                                        if (fragment.group_id > kMaxGroupId - group_floor)
                                            throw std::runtime_error("live LOC input exhausted group IDs");
                                        fragment.group_id += group_floor;
                                        const auto dropped = dropped_loc_groups.find(fragment.track_name);
                                        if (dropped != dropped_loc_groups.end() && fragment.group_id <= dropped->second) continue;
                                        queue->fragments.push_back(std::move(fragment));
                                    }
                                    // Drop complete track groups, never a dependency prefix.
                                    auto queued_bytes = [&]() {
                                        std::size_t size = 0;
                                        for (const auto& item : queue->fragments) size += item.payload.owned_bytes.size();
                                        return size;
                                    };
                                    while (queue->fragments.size() > 512 || queued_bytes() > 16 * 1024 * 1024) {
                                        const auto name = queue->fragments.front().track_name;
                                        const auto group = queue->fragments.front().group_id;
                                        dropped_loc_groups[name] = group;
                                        std::erase_if(queue->fragments, [&](const auto& item) {
                                            return item.track_name == name && item.group_id == group;
                                        });
                                    }
                                }
                                pending_moof.clear();
                                continue;
                            }
                            if (retain_locmaf_boxes) {
                                const auto boxes = openmoq::publisher::parse_mp4_boxes(pending_moof);
                                if (boxes.size() != 1 || std::count_if(
                                        boxes.front().children.begin(), boxes.front().children.end(),
                                        [](const auto& child) { return child.type == "traf"; }) != 1) {
                                    throw std::runtime_error(
                                        "LOCMAF requires one traf per moof; demux or use separate_moof");
                                }
                            }
                            // ffmpeg without +separate_moof packs every track into one moof;
                            // the fragment builder handles one traf, so split first.
                            auto parts = retain_locmaf_boxes
                                ? std::vector<openmoq::publisher::LiveFragmentPart>{{pending_moof, box->bytes}}
                                : openmoq::publisher::split_live_fragment_by_traf(pending_moof, box->bytes, tracks);
                            for (auto& part : parts) {
                                // Build fragment (group_id=0 placeholder, we'll assign below)
                                auto fragment = openmoq::publisher::build_live_fragment(
                                    part.moof, part.mdat, tracks, 0);
                                const auto track = std::find_if(tracks.begin(), tracks.end(), [&](const auto& item) {
                                    return item.track_name == fragment.track_name;
                                });
                                if (track != tracks.end() && track->packaging == "locmaf") {
                                    pending_chunk.insert(pending_chunk.end(), part.mdat.begin(), part.mdat.end());
                                    fragment.payload.owned_bytes = std::move(pending_chunk);
                                }
                                pending_chunk.clear();

                                const bool is_video = track != tracks.end() && track->handler_type == "vide";
                                if (locmaf_audio_only) {
                                    // Without video, every LOCMAF object starts a group.
                                    start_group(fragment.track_name, next_group_id(fragment.track_name));
                                } else if (fragment.is_video_keyframe) {
                                    start_group(fragment.track_name, next_group_id(fragment.track_name));
                                } else if (!is_video) {
                                    const auto lead = group_by_track.find(lead_video_name);
                                    const auto own = group_by_track.find(fragment.track_name);
                                    if (lead != group_by_track.end() &&
                                        (own == group_by_track.end() || own->second.group_id != lead->second.group_id)) {
                                        start_group(fragment.track_name, lead->second.group_id);
                                    }
                                }

                                const auto group = group_by_track.find(fragment.track_name);
                                if (group == group_by_track.end()) {
                                    // Drop video before its track's first keyframe (can't decode
                                    // without IDR) and other tracks before the first video group.
                                    pending_moof.clear();
                                    continue;
                                }
                                fragment.group_id = group->second.group_id;
                                fragment.object_id = group->second.next_object_id++;

                                {
                                    std::lock_guard<std::mutex> lock(queue->mutex);
                                    queue->fragments.push_back(std::move(fragment));
                                    // Trim queue: keep only fragments from each track's latest
                                    // 2 groups. This prevents unbounded backlog when ffmpeg
                                    // encodes faster than realtime, while keeping enough data
                                    // for A/V sync (audio from the previous group). Per track,
                                    // because each video track numbers its own groups.
                                    std::erase_if(queue->fragments, [&](const auto& queued) {
                                        const auto latest = group_by_track.find(queued.track_name);
                                        return latest != group_by_track.end() &&
                                               queued.group_id + 1 < latest->second.group_id;
                                    });
                                }
                            }
                        } catch (const std::overflow_error&) {
                            // Group exhaustion must stop CMAF input too, rather than skip a keyframe.
                            throw;
                        } catch (const std::exception& e) {
                            if (retain_locmaf_boxes || !loc_encoders.empty()) {
                                std::lock_guard<std::mutex> lock(queue->mutex);
                                queue->error = std::string("live sample parse failed: ") + e.what();
                                queue->eof = true;
                                return;
                            }
                            std::cerr << "[moqt-session] live: fragment parse error: " << e.what() << '\n';
                        }
                        pending_moof.clear();
                        pending_chunk.clear();
                    }
                    // Skip other box types (styp, free, etc.)
                }

                if (bytes_read == 0) {
                    std::lock_guard<std::mutex> lock(queue->mutex);
                    queue->eof = true;
                    break;
                }
            }
        } catch (const std::exception& error) {
            std::lock_guard<std::mutex> lock(queue->mutex);
            queue->error = std::string("live input reader failed: ") + error.what();
            queue->eof = true;
        }
    });

    bool resume_captured = false;
    const auto join_stdin_thread = [&]() {
        stdin_stop.store(true, std::memory_order_release);
        if (stdin_thread.joinable()) stdin_thread.join();
        if (resume_captured) return;
        resume_captured = true;
        live_resume_bytes_ = init_segment;
        // Preserve the same bounded unsent CMAF queue across session migration.
        if (loc_encoders.empty()) {
            std::lock_guard<std::mutex> lock(queue->mutex);
            for (const auto& fragment : queue->fragments) {
                const auto& bytes = fragment.payload.owned_bytes;
                live_resume_bytes_.insert(live_resume_bytes_.end(), bytes.begin(), bytes.end());
            }
        }
        const auto& prefix = retain_locmaf_boxes ? pending_input_chunk : pending_input_moof;
        live_resume_bytes_.insert(live_resume_bytes_.end(), prefix.begin(), prefix.end());
        const auto remaining = reader.pending_bytes();
        live_resume_bytes_.insert(live_resume_bytes_.end(), remaining.begin(), remaining.end());
    };

    // Main loop: drain queue and publish fragments
    std::map<std::string, SubgroupSenderState> sender_by_track;
    std::map<std::string, std::uint64_t> last_group_id_by_track;
    std::set<std::string> loc_waiting_for_group;
    std::map<std::uint64_t, SubscribeMessage> active_subscriptions;
    std::map<std::uint64_t, std::string> joinable_subscriptions;
    std::set<std::pair<std::vector<std::string>, std::string>> established_subscription_tracks;
    std::vector<std::vector<std::string>> established_namespace_prefixes;
    DiscoveryRequests discovery_requests;
    PeerUnidirectionalStreams peer_unidirectional_streams;
    SessionControlReader session_control;
    std::set<std::uint64_t> request_goaways;
    std::map<std::uint64_t, std::uint64_t> active_subscription_stream_ids;
    std::map<std::uint64_t, std::vector<std::uint8_t>>
        pending_subscription_request_bytes;
    std::set<std::string> subscribed_tracks;
    std::map<std::string, std::uint64_t> subscribe_tracks_publish_request_ids;
    std::map<std::string, DeliveryTimeouts> published_track_delivery_timeouts;
    std::map<std::string, SubscribeMessage> published_track_settings;
    std::map<std::uint64_t, std::vector<std::uint8_t>>
        pending_publish_request_bytes;
    std::set<std::uint64_t> terminated_publish_request_ids;
    std::uint64_t next_subscribe_tracks_publish_request_id = 2;

    // A PUBLISH-initiated subscription is gated by the union of the subscriber's
    // own SUBSCRIBEs for the track and the PUBLISH's Forward State (draft-16 /
    // draft-18 section 5.1): objects flow while any of them forwards.
    const auto refresh_published_track_forwarding =
        [&](const std::string& track_name) {
            const bool subscriber_forward = std::any_of(
                active_subscriptions.begin(),
                active_subscriptions.end(),
                [&](const auto& entry) {
                    return entry.second.track_name == track_name &&
                           entry.second.forward != 0;
                });
            const auto published_it =
                published_track_settings.find(track_name);
            const bool publisher_forward =
                published_it != published_track_settings.end() &&
                published_it->second.forward != 0;
            if (subscriber_forward || publisher_forward) {
                subscribed_tracks.insert(track_name);
            } else {
                subscribed_tracks.erase(track_name);
            }
        };

    // Ends the subscriptions whose request streams the peer stopped. Runs
    // before dispatch_peer_stopped_media_streams() acknowledges those stops,
    // and before a SUBSCRIBE is checked for a duplicate.
    const auto end_stopped_subscriptions = [&]() -> TransportStatus {
        TransportStatus first_failure = TransportStatus::success();
        for (const auto& ended : end_peer_stopped_subscriptions(
                 transport_, draft_version, active_subscriptions, active_subscription_stream_ids,
                 pending_subscription_request_bytes, &established_subscription_tracks)) {
            if (ended.track_name == "catalog") {
                // No PUBLISH_DONE is owed for a subscription the subscriber ended.
                const bool catalog_subscribed = std::any_of(
                    active_subscriptions.begin(), active_subscriptions.end(),
                    [](const auto& entry) { return entry.second.track_name == "catalog"; });
                if (!catalog_subscribed) catalog_publish_done_deferred = false;
                continue;
            }
            refresh_published_track_forwarding(ended.track_name);
            const TransportStatus cancel_status = cancel_unforwarded_track_subgroups(
                transport_, auto_forward_, subscribed_tracks, sender_by_track, ended.track_name);
            if (!cancel_status.ok && first_failure.ok) first_failure = cancel_status;
        }
        return first_failure;
    };
    const auto dispatch_peer_stops = [&]() -> TransportStatus {
        const TransportStatus teardown_status = end_stopped_subscriptions();
        return teardown_status.ok ? dispatch_peer_stopped_media_streams(transport_, sender_by_track)
                                  : teardown_status;
    };

    // Growing media timeline (MSF 7.3): fed with each media Object once it is
    // published, so a record never lists an Object a subscriber was not sent.
    std::optional<openmoq::publisher::LiveTimelineFeeder> timeline_feeder;
    if (!timeline_tracks.empty()) {
        openmoq::publisher::LiveTimelineOptions timeline_options;
        timeline_options.per_track = msf_timeline_per_track_;
        timeline_options.msf_version = msf_version_;
        timeline_options.initial_group_id = static_cast<std::size_t>(live_resume_group_floor_);
        timeline_feeder.emplace(live_media_track_names, timeline_options);
    }
    std::deque<openmoq::publisher::MediaFragment> timeline_fragments;
    bool timeline_flushed = false;
    const auto queue_timeline_objects = [&](std::vector<openmoq::publisher::LiveObject> objects) {
        for (auto& object : objects) {
            openmoq::publisher::MediaFragment fragment;
            fragment.group_id = object.group_id;
            fragment.object_id = object.object_id;
            fragment.track_name = object.track_name;
            fragment.start_time_us = object.media_time_us;
            fragment.duration_us = object.media_duration_us;
            fragment.payload.owned_bytes = std::move(object.payload);
            timeline_fragments.push_back(std::move(fragment));
        }
    };

    auto drain_queue = [&]() -> TransportStatus {
        // Send all available fragments. The queue is bounded by stdin_thread's
        // trim logic (keeps at most the latest 2 groups), so we never burst
        // more than ~4 fragments (2 groups × 2 tracks) at a time.
        // No pacing needed: trimming prevents backlog accumulation and
        // ffmpeg's realtime encoding rate naturally limits throughput.
        while (true) {
            const TransportStatus event_status =
                dispatch_peer_stops();
            if (!event_status.ok) {
                return event_status;
            }
            openmoq::publisher::MediaFragment fragment;
            bool is_timeline_fragment = false;
            if (!timeline_fragments.empty()) {
                fragment = std::move(timeline_fragments.front());
                timeline_fragments.pop_front();
                is_timeline_fragment = true;
            } else {
                bool at_end = false;
                {
                    std::lock_guard<std::mutex> lock(queue->mutex);
                    if (!queue->error.empty()) return TransportStatus::failure(queue->error);
                    if (queue->fragments.empty()) {
                        at_end = queue->eof;
                    } else {
                        fragment = std::move(queue->fragments.front());
                        queue->fragments.pop_front();
                    }
                }
                if (fragment.track_name.empty()) {
                    // Nothing queued: release records for a stopped track, or all of
                    // them at the end of the input, then drain what that produced.
                    if (timeline_feeder) {
                        if (at_end && !timeline_flushed) {
                            timeline_flushed = true;
                            queue_timeline_objects(timeline_feeder->flush());
                        } else if (!at_end) {
                            queue_timeline_objects(timeline_feeder->flush_idle());
                        }
                    }
                    if (timeline_fragments.empty()) break;
                    continue;
                }
            }

            note_largest_live_object(largest_object_by_track,
                                     fragment.track_name,
                                     fragment.group_id,
                                     fragment.object_id);

            // In auto-forward mode, publish media immediately even before a downstream
            // SUBSCRIBE arrives. Keep subscription gating for await-subscribe mode.
            if (!auto_forward_ && !subscribed_tracks.count(fragment.track_name)) {
                if (!fragment.properties.empty()) loc_waiting_for_group.insert(fragment.track_name);
                continue;
            }

            const auto alias_it = alias_by_track.find(fragment.track_name);
            if (alias_it == alias_by_track.end()) {
                continue;
            }
            if (!fragment.properties.empty() && fragment.object_id != 0) {
                const auto delivered = last_group_id_by_track.find(fragment.track_name);
                if (loc_waiting_for_group.contains(fragment.track_name) || delivered == last_group_id_by_track.end() || delivered->second != fragment.group_id) continue;
            }

            if (fragment.object_id == 0) loc_waiting_for_group.erase(fragment.track_name);
            const TransportStatus encode_status = encode_live_fragment(fragment, locmaf_encoders);
            if (!encode_status.ok) return encode_status;

            const openmoq::publisher::CmsfObject object{
                .kind = openmoq::publisher::CmsfObjectKind::kMedia,
                .track_name = fragment.track_name,
                .group_id = fragment.group_id,
                .subgroup_id = 0,
                .object_id = fragment.object_id,
                .media_time_us = fragment.start_time_us,
                .media_duration_us = fragment.duration_us,
                .payload = {},
                .owned_payload = fragment.payload.owned_bytes,
                .properties = fragment.properties,
            };
            const auto published_settings_it =
                published_track_settings.find(fragment.track_name);
            if (!live_object_matches_request_union(
                    object,
                    draft_version,
                    active_subscriptions,
                    published_settings_it != published_track_settings.end()
                        ? &published_settings_it->second
                        : nullptr)) {
                if (!fragment.properties.empty()) loc_waiting_for_group.insert(fragment.track_name);
                continue;
            }

            auto& sender = sender_by_track[fragment.track_name];
            const auto publisher_timeout_it =
                published_track_delivery_timeouts.find(fragment.track_name);
            const DeliveryTimeouts delivery_timeouts = delivery_timeouts_for_track(
                active_subscriptions,
                fragment.track_name,
                publisher_timeout_it != published_track_delivery_timeouts.end()
                    ? publisher_timeout_it->second
                    : DeliveryTimeouts{});
            const auto group_it = last_group_id_by_track.find(fragment.track_name);
            if (group_it != last_group_id_by_track.end() && group_it->second != static_cast<std::uint64_t>(fragment.group_id)) {
                TransportStatus finish_status = sender.finish_group(
                    transport_, draft_version, delivery_timeouts, now_function_);
                if (!finish_status.ok) {
                    return finish_status;
                }
            }

            const std::uint64_t send_seq = next_send_seq();
            const std::span<const std::uint8_t> payload(fragment.payload.owned_bytes);
            bool object_published = false;
            TransportStatus write_status = sender.serve(
                transport_, draft_version, alias_it->second, send_seq,
                object, true, stream_per_object || fragment.ends_group, payload, delivery_timeouts,
                now_function_, &object_published,
                {.subscriber = subscriber_priority_for_track(
                     active_subscriptions,
                     fragment.track_name,
                     published_settings_it != published_track_settings.end()
                         ? published_settings_it->second.subscriber_priority
                         : 128),
                 .publisher = track_properties_.effective(fragment.track_name)});
            const TransportStatus post_write_event_status =
                dispatch_peer_stops();
            if (!write_status.ok) {
                return write_status;
            }
            if (!post_write_event_status.ok) {
                return post_write_event_status;
            }
            if (!object_published) {
                if (!fragment.properties.empty()) loc_waiting_for_group.insert(fragment.track_name);
                continue;
            }
            last_group_id_by_track[fragment.track_name] = static_cast<std::uint64_t>(fragment.group_id);
            record_published_object(fragment.track_name,
                                    static_cast<std::uint64_t>(fragment.group_id),
                                    static_cast<std::uint64_t>(fragment.object_id),
                                    fragment.payload.owned_bytes.size());
            if (timeline_feeder && !is_timeline_fragment) {
                openmoq::publisher::LiveObject observed;
                observed.track_name = fragment.track_name;
                observed.group_id = fragment.group_id;
                observed.object_id = fragment.object_id;
                observed.media_time_us = fragment.start_time_us;
                observed.media_duration_us = fragment.duration_us;
                observed.earliest_presentation_time_us = fragment.earliest_presentation_time_us;
                timeline_feeder->observe(observed);
                queue_timeline_objects(timeline_feeder->take_ready());
            }
            std::cerr << "[moqt-session] live: sent track=" << fragment.track_name
                      << " group=" << fragment.group_id
                      << " obj=" << fragment.object_id
                      << " time_us=" << fragment.start_time_us
                      << " bytes=" << fragment.payload.owned_bytes.size()
                      << " sap=" << static_cast<unsigned int>(fragment.sap_type) << '\n';
        }
        return TransportStatus::success();
    };

    // PUBLISH each named track on its own request stream (draft-17/18), waiting
    // for the reply. Idempotent per track: a name already published is skipped,
    // so the forward-mode preannounce (media tracks only) and a later
    // SUBSCRIBE_TRACKS (catalog plus media) compose without duplicate PUBLISHes.
    auto publish_live_tracks = [&](const std::vector<std::string>& live_track_names,
                                   std::optional<std::uint64_t> subscribe_tracks_request_id = std::nullopt,
                                   bool paused = false)
        -> TransportStatus {
        if (!uses_request_streams(draft_version)) {
            return TransportStatus::success();
        }

        for (const auto& track_name : live_track_names) {
            if (subscribe_tracks_publish_request_ids.contains(track_name)) {
                continue;
            }
            const auto alias_it = alias_by_track.find(track_name);
            if (alias_it == alias_by_track.end()) {
                continue;
            }
            AuthorizationValues track_auth;
            try {
                track_auth = action_authorization(draft_version, cat4moq::Action::kPublish, track_name);
            } catch (const cat4moq::AuthorizationError& error) {
                // Return through the caller's reader-thread cleanup path.
                return TransportStatus::failure(error.what());
            }
            TrackMessage track_message{
                .draft = draft_version,
                .track_name = track_name,
                .track_namespace = track_namespace_,
                .request_id = next_subscribe_tracks_publish_request_id,
                .track_alias = alias_it->second,
                .largest_group_id = 0,
                .largest_object_id = 0,
                .content_exists = true,
                .authorization_token = std::move(track_auth.token),
                .dpop_proof = std::move(track_auth.proof),
                .subscribe_tracks_request_id = subscribe_tracks_request_id,
                .track_properties = track_properties_.signalled(track_name),
            };
            track_message.forward = !paused;
            PublishOk publish_ok;
            std::uint64_t track_stream_id = 0;
            const std::uint64_t publish_request_id =
                next_subscribe_tracks_publish_request_id;
            TransportStatus publish_status =
                send_request_stream_and_wait(transport_,
                                             draft_version,
                                             encode_track_message(track_message),
                                             true,
                                             &publish_ok,
                                             &track_stream_id,
                                             &pending_publish_request_bytes[
                                                 publish_request_id]);
            if (!publish_status.ok) {
                return publish_status;
            }
            published_track_delivery_timeouts.insert_or_assign(
                track_name, publish_ok.delivery_timeouts);
            SubscribeMessage settings;
            settings.request_id = publish_request_id;
            settings.track_name = track_name;
            apply_publication_ok(publish_ok, draft_version, paused, settings);
            published_track_settings.insert_or_assign(
                track_name, settings);
            if (track_name == "catalog") {
                catalog_delivery_timeouts = merge_delivery_timeouts(
                    catalog_delivery_timeouts, publish_ok.delivery_timeouts);
                remember_catalog_delivery_timeouts(catalog_delivery_timeouts);
            }
            subscribe_tracks_publish_request_ids.insert_or_assign(
                track_name, publish_request_id);
            publish_stream_id_by_request_id_.insert_or_assign(
                publish_request_id, track_stream_id);
            std::cerr << "[moqt-session] live: PUBLISH track=" << track_name
                      << " request_id=" << publish_request_id
                      << " (request stream)\n";
            next_subscribe_tracks_publish_request_id += 2;
        }
        return TransportStatus::success();
    };

    auto publish_live_tracks_for_subscribe_tracks = [&](std::uint64_t subscribe_tracks_request_id) -> TransportStatus {
        std::vector<std::string> live_track_names = {"catalog"};
        for (const auto& published_name : published_track_names) {
            live_track_names.push_back(published_name);
        }
        return publish_live_tracks(live_track_names, subscribe_tracks_request_id);
    };

    // Applies a REQUEST_UPDATE to a subscription this session established with
    // PUBLISH and answers it with exactly one REQUEST_OK (draft-16 section 9.11,
    // draft-18 section 10.9). On draft-16 the update names the PUBLISH's request
    // id as Existing Request ID on the control stream; on draft-17/18 it arrives
    // on the PUBLISH's own request stream. Both land here.
    const auto apply_published_track_update =
        [&](const std::string& track_name,
            std::uint64_t response_stream_id,
            const RequestUpdateMessage& update) -> TransportStatus {
            if (update.new_group_request.has_value()) {
                return protocol_violation(
                    transport_,
                    "REQUEST_UPDATE NEW_GROUP requires negotiated DYNAMIC_GROUPS");
            }
            auto settings_it = published_track_settings.find(track_name);
            if (settings_it == published_track_settings.end()) {
                // The update overtook PUBLISH_OK: start from the PUBLISH's own
                // defaults (FORWARD omitted = 1, draft-16 section 9.2.2.8).
                SubscribeMessage settings;
                settings.track_name = track_name;
                settings.subscriber_priority = 128;
                settings.forward = 1;
                settings_it = published_track_settings
                                  .insert_or_assign(track_name, settings)
                                  .first;
            }
            const bool renew_peer_stopped_subgroups =
                request_update_renews_peer_stopped_subgroups(
                    draft_version, settings_it->second, update);
            const bool was_forwarding = settings_it->second.forward != 0;
            apply_request_update(settings_it->second, update);
            if (renew_peer_stopped_subgroups) {
                sender_by_track[track_name]
                    .renew_peer_stopped_subgroups(transport_);
            }
            published_track_delivery_timeouts.insert_or_assign(
                track_name, settings_it->second.delivery_timeouts);
            note_delivery_timeouts(
                transport_, settings_it->second.delivery_timeouts);
            refresh_published_track_forwarding(track_name);
            const std::vector<std::uint8_t> response =
                encode_live_request_ok_message(draft_version,
                                               update.request_id,
                                               track_name,
                                               largest_object_by_track);
            const TransportStatus response_status = transport_.write_stream(
                response_stream_id, response, false);
            if (!response_status.ok) {
                return response_status;
            }
            open_failed_fill_stream(transport_,
                                           draft_version,
                                           update.fill_requested, update.request_id,
                                           settings_it->second.forward,
                                           largest_object_by_track.contains(track_name));
            // The catalog is sent when its publication starts forwarding.
            if (track_name == "catalog" && !was_forwarding && settings_it->second.forward != 0) {
                return send_catalog(alias_by_track.at(track_name));
            }
            return TransportStatus::success();
        };

    const auto apply_subscriber_request_update =
        [&](std::uint64_t existing_request_id,
            std::uint64_t response_stream_id,
            const RequestUpdateMessage& update) -> TransportStatus {
            const auto active_it =
                active_subscriptions.find(existing_request_id);
            if (active_it == active_subscriptions.end()) {
                // draft-16 section 9.11: the Existing Request ID may be the
                // request id of a PUBLISH this session sent (a subscriber
                // updating a subscription established with PUBLISH).
                const auto published_it =
                    publish_request_id_to_track.find(existing_request_id);
                if (published_it != publish_request_id_to_track.end()) {
                    return apply_published_track_update(
                        published_it->second, response_stream_id, update);
                }
                return protocol_violation(
                    transport_,
                    "REQUEST_UPDATE specified an invalid existing subscription");
            }
            if (update.new_group_request.has_value()) {
                return protocol_violation(
                    transport_,
                    "REQUEST_UPDATE NEW_GROUP requires negotiated DYNAMIC_GROUPS");
            }
            const std::string track_name = active_it->second.track_name;
            const bool renew_peer_stopped_subgroups =
                request_update_renews_peer_stopped_subgroups(
                    draft_version, active_it->second, update);
            apply_request_update(active_it->second, update);
            if (renew_peer_stopped_subgroups) {
                sender_by_track[track_name].renew_peer_stopped_subgroups(
                    transport_);
            }
            note_delivery_timeouts(
                transport_, active_it->second.delivery_timeouts);

            const bool forward = std::any_of(
                active_subscriptions.begin(),
                active_subscriptions.end(),
                [&](const auto& entry) {
                    return entry.second.track_name == track_name &&
                           entry.second.forward != 0;
                });
            if (track_name == "catalog") {
                catalog_delivery_timeouts = delivery_timeouts_for_track(
                    active_subscriptions,
                    "catalog",
                    catalog_delivery_timeouts);
                remember_catalog_delivery_timeouts(
                    catalog_delivery_timeouts);
                if (forward) {
                    const auto alias_it = alias_by_track.find(track_name);
                    if (alias_it != alias_by_track.end()) {
                        const TransportStatus catalog_status =
                            send_catalog(alias_it->second);
                        if (!catalog_status.ok) {
                            return catalog_status;
                        }
                    }
                }
            } else {
                refresh_published_track_forwarding(track_name);
            }
            const std::vector<std::uint8_t> response =
                encode_live_request_ok_message(draft_version,
                                               update.request_id,
                                               track_name,
                                               largest_object_by_track);
            const TransportStatus response_status = transport_.write_stream(
                response_stream_id, response, false);
            if (!response_status.ok) {
                return response_status;
            }
            open_failed_fill_stream(transport_,
                                           draft_version,
                                           update.fill_requested, update.request_id,
                                           active_it->second.forward,
                                           largest_object_by_track.contains(track_name));
            return TransportStatus::success();
        };

    const auto process_publish_request_updates = [&]() -> TransportStatus {
        return poll_retained_publish_request_updates(
            transport_,
            draft_version,
                request_goaways,
            subscribe_tracks_publish_request_ids,
            publish_stream_id_by_request_id_,
            pending_publish_request_bytes,
            terminated_publish_request_ids,
            peer_request_ids,
            [&](const std::string& track_name,
                std::uint64_t request_id,
                std::uint64_t response_stream_id,
                const RequestUpdateMessage& update) -> TransportStatus {
                static_cast<void>(request_id);
                return apply_published_track_update(
                    track_name, response_stream_id, update);
            },
            [&](const std::string& track_name, std::uint64_t request_id, bool stopped) -> TransportStatus {
                static_cast<void>(request_id);
                if (!stopped) return TransportStatus::success();
                // The PUBLISH's Forward State no longer counts: forwarding now
                // follows the subscriber's own SUBSCRIBEs only.
                published_track_settings.erase(track_name);
                refresh_published_track_forwarding(track_name);
                if (track_name == "catalog") {
                    // No PUBLISH_DONE is owed for a subscription the subscriber ended.
                    const bool catalog_subscribed = std::any_of(
                        active_subscriptions.begin(), active_subscriptions.end(),
                        [](const auto& entry) { return entry.second.track_name == "catalog"; });
                    if (!catalog_subscribed) catalog_publish_done_deferred = false;
                    return TransportStatus::success();
                }
                // The subscriber's STOP_SENDING ends the subscription even when
                // auto-forward would keep an unsubscribed track flowing.
                return cancel_unforwarded_track_subgroups(
                    transport_, false, subscribed_tracks, sender_by_track, track_name);
            });
    };

    // Helper: process pending SUBSCRIBE/SUBSCRIBE_NAMESPACE messages
    // from the control stream. Returns the number of new subscriptions accepted.
    if (is_draft22_or_later(draft_version))
        discovery_requests.retain(namespace_stream_id_, 0x06, {}, 0);
    auto process_control_messages = [&]() -> std::pair<TransportStatus, std::size_t> {
        const auto control_status = session_control.poll(transport_, draft_version, peer_control_stream_id_, pending_control_bytes_);
        if (!control_status.ok) return {control_status, 0};
        const auto uni_status = peer_unidirectional_streams.poll(transport_, draft_version);
        if (!uni_status.ok) return {uni_status, 0};
        const auto retained_status = discovery_requests.poll(transport_, draft_version, peer_request_ids, [&](std::uint64_t subscribe_tracks_request_id) {
            return publish_live_tracks_for_subscribe_tracks(subscribe_tracks_request_id);
        }, track_namespace_);
        if (!retained_status.ok) return {retained_status, 0};

        std::size_t new_subs = 0;
        TransportStatus update_status = process_publish_request_updates();
        if (!update_status.ok) {
            return {update_status, 0};
        }
        update_status =
            poll_retained_subscribe_request_updates(
                transport_,
                draft_version,
                request_goaways,
                active_subscriptions,
                active_subscription_stream_ids,
                pending_subscription_request_bytes,
                peer_request_ids,
                apply_subscriber_request_update);
        if (!update_status.ok) {
            return {update_status, 0};
        }
        if (uses_request_streams(draft_version)) {
            while (true) {
                std::uint64_t request_stream_id = 0;
                TransportStatus accept_status =
                    transport_.accept_stream(StreamDirection::kBidirectional,
                                             request_stream_id,
                                             std::chrono::milliseconds(0));
                if (!accept_status.ok) {
                    if (accept_status.message == "timed out waiting for stream data") {
                        break;
                    }
                    return {accept_status, 0};
                }
                const TransportStatus priority_status =
                    assign_request_stream_priority(transport_, draft_version, request_stream_id);
                if (!priority_status.ok) {
                    return {priority_status, 0};
                }

                std::vector<std::uint8_t> request_bytes;
                std::vector<std::uint8_t> trailing_request_bytes;
                TransportStatus read_status =
                    read_request_stream_message(
                        transport_, request_stream_id, draft_version,
                        subscriber_timeout_, request_bytes,
                        &trailing_request_bytes);
                if (!read_status.ok) {
                    return {read_status, 0};
                }
                trace_control_message(request_bytes, draft_version);

                std::size_t request_offset = 0;
                std::uint64_t request_type = 0;
                if (!decode_moqint(request_bytes, request_offset, draft_version, request_type)) {
                    return {protocol_violation(transport_, "failed to parse request stream type"), 0};
                }

                if (request_type == 0x03) {
                    SubscribeMessage subscribe;
                    if (!decode_subscribe_message(request_bytes, draft_version, subscribe)) {
                        // A request that does not decode is a protocol violation. The draft has no
                        // REQUEST_ERROR code for it, and 0x1 would read as UNAUTHORIZED.
                        return {protocol_violation(transport_, "received invalid SUBSCRIBE"), 0};
                    }
                    const TransportStatus token_status = authorization_token_status(
                        transport_, subscribe.malformed_authorization_token,
                        subscribe.authorization_token_cache_overflow,
                        subscribe.unknown_authorization_token_alias);
                    if (!token_status.ok) return {token_status, 0};
                    const TransportStatus request_id_status =
                        peer_request_ids.validate(transport_, subscribe.request_id);
                    if (!request_id_status.ok) {
                        return {request_id_status, 0};
                    }
                    if (subscribe.has_unnegotiated_range_filter) {
                        const auto rejected = transport_.write_stream(request_stream_id,
                            encode_request_error_message(draft_version, subscribe.request_id, kRequestErrorInvalidFilter, 0, "range filter exceeds negotiated limit"), true);
                        if (!rejected.ok) return {rejected, 0};
                        continue;
                    }
                    note_delivery_timeouts(transport_, subscribe.delivery_timeouts);

                    const auto track_it = alias_by_track.find(subscribe.track_name);
                    if (track_it == alias_by_track.end()) {
                        TransportStatus write_status =
                            transport_.write_stream(request_stream_id,
                                                    encode_request_error_message(
                                                        draft_version, subscribe.request_id,
                                                        does_not_exist_request_error_code(draft_version), 0,
                                                        "track does not exist"),
                                                    true);
                        if (!write_status.ok) {
                            return {write_status, 0};
                        }
                        continue;
                    }
                    const TransportStatus teardown_status = end_stopped_subscriptions();
                    if (!teardown_status.ok) return {teardown_status, 0};
                    const auto subscription_key =
                        std::pair{subscribe.track_namespace, subscribe.track_name};
                    if (draft_version == DraftVersion::kDraft18 &&
                        established_subscription_tracks.contains(subscription_key)) {
                        std::cerr << "[moqt-session] live: rejected subscribe track=" << subscribe.track_name
                                  << " request_id=" << subscribe.request_id
                                  << ": REQUEST_ERROR 0x19 duplicate subscription\n";
                        const TransportStatus duplicate_status = transport_.write_stream(
                            request_stream_id,
                            encode_request_error_message(draft_version, subscribe.request_id,
                                                         0x19, 0, "duplicate subscription"),
                            true);
                        if (!duplicate_status.ok) return {duplicate_status, 0};
                        continue;
                    }

                    const auto largest = subscribe_ok_largest(
                        draft_version, subscribe.track_name, live_largest_object(largest_object_by_track, subscribe.track_name), false);
                    TransportStatus write_status =
                        transport_.write_stream(request_stream_id,
                                                encode_subscribe_ok_with_largest(draft_version,
                                                                                 subscribe.request_id,
                                                                                 track_it->second,
                                                                                 largest, track_properties_.signalled(subscribe.track_name)),
                                                false);
                    if (!write_status.ok) {
                        return {write_status, 0};
                    }
                    established_subscription_tracks.insert(subscription_key);
                    joinable_subscriptions.insert_or_assign(subscribe.request_id, subscribe.track_name);
                    // A draft-22 catalog fill is served by send_catalog() below.
                    open_failed_fill_stream(transport_, draft_version,
                                            subscribe.fill_requested && !serves_catalog_fills(draft_version, subscribe),
                                            subscribe.request_id, subscribe.forward, largest.has_value());
                    active_subscriptions.emplace(subscribe.request_id, subscribe);
                    active_subscription_stream_ids.insert_or_assign(subscribe.request_id, request_stream_id);
                    pending_subscription_request_bytes.insert_or_assign(
                        subscribe.request_id,
                        std::move(trailing_request_bytes));
                    ++new_subs;
                    std::cerr << "[moqt-session] live: accepted subscribe track=" << subscribe.track_name
                              << " request_id=" << subscribe.request_id << '\n';

                    if (subscribe.track_name == "catalog") {
                        catalog_delivery_timeouts = delivery_timeouts_for_track(
                            active_subscriptions,
                            "catalog",
                            catalog_delivery_timeouts);
                        remember_catalog_delivery_timeouts(catalog_delivery_timeouts);
                        if (subscription_forwards_objects(
                                draft_version, subscribe.forward)) {
                            write_status = send_catalog(track_it->second, &subscribe);
                            if (!write_status.ok) {
                                return {write_status, 0};
                            }
                        }
                        // section 10.11 MUST NOT: end_broadcast() can open a
                        // further catalog stream on this alias at any point
                        // before the session ends, regardless of
                        // catalog_republish_interval_, so PUBLISH_DONE for the
                        // catalog subscription is always deferred to this
                        // loop's own exit (or, on an early error return, to
                        // catalog_publish_done_guard) -- never sent
                        // immediately at SUBSCRIBE time.
                        catalog_publish_done_deferred = true;
                        catalog_publish_done_sender = [&, request_id = subscribe.request_id,
                                                       response_stream_id = request_stream_id]() -> TransportStatus {
                            return transport_.write_stream(
                                response_stream_id,
                                encode_publish_done_message(draft_version, request_id, catalog_stream_count),
                                false);
                        };
                    } else if (subscription_forwards_objects(
                                   draft_version, subscribe.forward)) {
                        subscribed_tracks.insert(subscribe.track_name);
                    }
                    const TransportStatus retained_update_status =
                        poll_retained_subscribe_request_updates(
                            transport_,
                            draft_version,
                request_goaways,
                            active_subscriptions,
                            active_subscription_stream_ids,
                            pending_subscription_request_bytes,
                            peer_request_ids,
                            apply_subscriber_request_update);
                    if (!retained_update_status.ok) {
                        return {retained_update_status, 0};
                    }
                    continue;
                }

                if (request_type == 0x50) {
                    SubscribeNamespaceMessage subscribe_namespace;
                    if (!decode_subscribe_namespace_message(request_bytes, draft_version, subscribe_namespace)) {
                        // A request that does not decode is a protocol violation. The draft has no
                        // REQUEST_ERROR code for it, and 0x1 would read as UNAUTHORIZED.
                        return {protocol_violation(transport_, "received invalid SUBSCRIBE_NAMESPACE"), 0};
                    }
                    const TransportStatus token_status = authorization_token_status(
                        transport_, subscribe_namespace.malformed_authorization_token,
                        subscribe_namespace.authorization_token_cache_overflow,
                        subscribe_namespace.unknown_authorization_token_alias);
                    if (!token_status.ok) return {token_status, 0};
                    const TransportStatus request_id_status =
                        peer_request_ids.validate(
                            transport_, subscribe_namespace.request_id);
                    if (!request_id_status.ok) {
                        return {request_id_status, 0};
                    }
                    const bool overlaps_established_namespace = draft_version == DraftVersion::kDraft22
                        ? discovery_requests.overlaps_namespaces(subscribe_namespace.track_namespace_prefix) : std::any_of(
                        established_namespace_prefixes.begin(), established_namespace_prefixes.end(),
                        [&](const std::vector<std::string>& established_prefix) {
                            return namespace_prefixes_overlap(
                                subscribe_namespace.track_namespace_prefix, established_prefix);
                        });
                    // Draft-23 allows overlapping namespace subscriptions (§4.2).
                    if (overlaps_established_namespace && !is_draft23_or_later(draft_version)) {
                        const TransportStatus overlap_status = transport_.write_stream(
                            request_stream_id,
                            encode_request_error_message(draft_version,
                                                         subscribe_namespace.request_id,
                                                         0x30, 0, "namespace prefix overlap"),
                            true);
                        if (!overlap_status.ok) return {overlap_status, 0};
                        continue;
                    }
                    TransportStatus write_status =
                        transport_.write_stream(request_stream_id,
                                                encode_request_ok_message(draft_version, subscribe_namespace.request_id),
                                                false);
                    if (!write_status.ok) {
                        return {write_status, 0};
                    }
                    const auto notification_status = discovery_requests.notify_namespace(
                        transport_, draft_version, request_stream_id, subscribe_namespace.track_namespace_prefix, track_namespace_);
                    if (!notification_status.ok) return {notification_status, 0};
                    discovery_requests.retain(request_stream_id, 0x50,
                        subscribe_namespace.track_namespace_prefix, 0, std::move(trailing_request_bytes));
                    established_namespace_prefixes.push_back(
                        std::move(subscribe_namespace.track_namespace_prefix));
                    continue;
                }

                if (is_draft18_or_later(draft_version) &&
                    (request_type == 0x16 || request_type == 0x0d)) {
                    const auto response_status = serve_track_status_or_fetch(
                        transport_, draft_version, request_type, request_stream_id, request_bytes, peer_request_ids,
                        track_namespace_,
                        [&](const std::string& name) -> std::optional<LargestObject> {
                            if (!alias_by_track.contains(name)) return std::nullopt;
                            return subscribe_ok_largest(draft_version, name,
                                                        live_largest_object(largest_object_by_track, name), false);
                        },
                        joinable_subscriptions,
                        [&]() -> std::vector<CatalogFetchObject> {
                            std::vector<CatalogFetchObject> out;
                            for (const auto& object : retained_catalog_objects()) {
                                out.push_back(CatalogFetchObject{object.group_id, object.object_id,
                                                                 {object.payload.begin(), object.payload.end()},
                                                                 track_properties_.effective("catalog")});
                            }
                            return out;
                        },
                        track_properties_);
                    if (!response_status.ok) return {response_status, 0};
                    continue;
                }

                if (const auto refused = refuse_publish_namespace(transport_, draft_version, request_type, request_stream_id,
                                                                  request_bytes, peer_request_ids)) {
                    if (!refused->ok) return {*refused, 0};
                    continue;  // a PUBLISH_NAMESPACE, refused: the session goes on
                }
                SubscribeTracksMessage subscribe_tracks;
                if (request_type != 0x51 ||
                    !decode_subscribe_tracks_message(request_bytes, draft_version, subscribe_tracks)) {
                    TransportStatus write_status =
                        transport_.write_stream(request_stream_id,
                                                encode_request_error_message(
                                                    draft_version, 0, 0x1, 0, "unsupported request stream"),
                                                true);
                    return {write_status.ok ? unsupported_request_violation(transport_, draft_version, request_type,
                                                                            request_bytes,
                                                                            "received unsupported request stream")
                                            : write_status,
                            0};
                }
                const TransportStatus token_status = authorization_token_status(
                    transport_, subscribe_tracks.malformed_authorization_token,
                    subscribe_tracks.authorization_token_cache_overflow,
                        subscribe_tracks.unknown_authorization_token_alias);
                if (!token_status.ok) return {token_status, 0};
                const TransportStatus request_id_status =
                    peer_request_ids.validate(transport_,
                                              subscribe_tracks.request_id);
                if (!request_id_status.ok) {
                    return {request_id_status, 0};
                }
                if (is_draft22_or_later(draft_version) && discovery_requests.overlaps_tracks(subscribe_tracks.track_namespace_prefix)) {
                    const auto overlap_status = transport_.write_stream(request_stream_id,
                        encode_request_error_message(draft_version, subscribe_tracks.request_id,
                                                     subscribe_tracks_overlap_error_code(draft_version), 0,
                                                     "track prefix overlap"), true);
                    if (!overlap_status.ok) return {overlap_status, 0};
                    continue;
                }
                if (!namespace_prefix_matches(subscribe_tracks.track_namespace_prefix, track_namespace_, draft_version == DraftVersion::kDraft16)) {
                    TransportStatus write_status =
                        transport_.write_stream(request_stream_id,
                                                encode_request_error_message(
                                                    draft_version, 0,
                                                    does_not_exist_request_error_code(draft_version), 0,
                                                    "unsupported namespace prefix"),
                                                true);
                    return {write_status.ok ? TransportStatus::failure("peer requested unsupported namespace prefix")
                                            : write_status,
                            0};
                }

                if (declines_subscribe_tracks_filter(draft_version, subscribe_tracks)) {
                    const TransportStatus decline_status =
                        transport_.write_stream(request_stream_id,
                                                encode_request_error_message(
                                                    draft_version, subscribe_tracks.request_id,
                                                    subscribe_tracks.has_unnegotiated_range_filter
                                                        ? kRequestErrorInvalidFilter
                                                        : kRequestErrorNotSupported,
                                                    0,
                                                    kSubscribeTracksFilterUnsupported),
                                                true);
                    if (!decline_status.ok) {
                        return {decline_status, 0};
                    }
                    continue;
                }

                TransportStatus write_status =
                    transport_.write_stream(request_stream_id,
                                            encode_request_ok_message(draft_version, subscribe_tracks.request_id),
                                            false);
                if (!write_status.ok) {
                    return {write_status, 0};
                }
                discovery_requests.retain(request_stream_id, 0x51,
                    subscribe_tracks.track_namespace_prefix, subscribe_tracks.forward, std::move(trailing_request_bytes),
                    subscribe_tracks.request_id, subscribe_tracks.forward != 0);
                if (subscribe_tracks.forward == 0) {
                    continue;
                }

                TransportStatus publish_status = publish_live_tracks_for_subscribe_tracks(subscribe_tracks.request_id);
                if (!publish_status.ok) {
                    return {publish_status, 0};
                }
                publish_status = process_publish_request_updates();
                if (!publish_status.ok) {
                    return {publish_status, 0};
                }
                const auto catalog_request_id = subscribe_tracks_publish_request_ids.find("catalog");
                const auto catalog_alias = alias_by_track.find("catalog");
                if (catalog_request_id != subscribe_tracks_publish_request_ids.end() &&
                    catalog_alias != alias_by_track.end()) {
                    TransportStatus catalog_status = send_catalog(catalog_alias->second);
                    if (!catalog_status.ok) {
                        return {catalog_status, 0};
                    }
                    // section 10.11 MUST NOT: end_broadcast() can open a
                    // further catalog stream on this alias at any point
                    // before the session ends, regardless of
                    // catalog_republish_interval_, so PUBLISH_DONE is always
                    // deferred to this loop's own exit, via the
                    // subscribe_tracks_publish_request_ids cleanup below (or,
                    // on an early error return, to
                    // catalog_publish_done_guard) -- never sent immediately.
                    catalog_publish_done_deferred = true;
                    catalog_publish_done_sender = [&, request_id = catalog_request_id->second]() -> TransportStatus {
                        return write_publish_done_for_request(transport_, draft_version, control_stream_id_,
                                                              publish_stream_id_by_request_id_, request_id,
                                                              catalog_stream_count);
                    };
                }
                for (const auto& published_name : published_track_names) {
                    subscribed_tracks.insert(published_name);
                    ++new_subs;
                }
            }
        }

        std::size_t message_size = 0;
        if (const auto length_status = check_control_message_length(transport_, draft_version, pending_control_bytes_);
            !length_status.ok) return {length_status, 0};
        while (next_control_message(pending_control_bytes_, draft_version, message_size)) {
            const std::vector<std::uint8_t> message_bytes(
                pending_control_bytes_.begin(),
                pending_control_bytes_.begin() + static_cast<std::ptrdiff_t>(message_size));
            std::size_t offset = 0;
            std::uint64_t message_type = 0;
            if (!decode_moqint(message_bytes, offset, draft_version, message_type)) {
                return {protocol_violation(transport_, "failed to parse control request type"), 0};
            }
            trace_control_message(message_bytes, draft_version);
            if (is_draft18_or_later(draft_version) && message_type != 0x10 && message_type != 0x02 &&
                message_type != 0x03 && message_type != 0x06 && message_type != 0x50 &&
                message_type != 0x16 && message_type != 0x1d && message_type != 0x51) {
                return {session_violation(transport_, draft_version, kUnexpectedMessageErrorCode, "unknown control message"), 0};
            }

            if (is_draft16_unsupported_request(draft_version, message_type)) {
                const TransportStatus rejected = reject_draft16_unsupported_request(
                    transport_, control_stream_id_, message_bytes, peer_request_ids);
                if (!rejected.ok) return {rejected, 0};
                pending_control_bytes_.erase(
                    pending_control_bytes_.begin(),
                    pending_control_bytes_.begin() + static_cast<std::ptrdiff_t>(message_size));
                continue;
            }

            if ((is_draft18_or_later(draft_version) &&
                 message_type == 0x02) ||
                (uses_request_streams(draft_version) &&
                 (message_type == 0x03 || message_type == 0x06 ||
                  message_type == 0x50 || message_type == 0x16 ||
                  message_type == 0x1d || message_type == 0x51))) {
                return {session_violation(transport_, draft_version, kUnexpectedMessageErrorCode,
                                                  "draft-18 request message received on control stream"), 0};
            }

            if (message_type == 0x02 &&
                draft_version == DraftVersion::kDraft16) {
                const TransportStatus request_update_status =
                    process_draft16_control_request_update(
                        transport_,
                        message_bytes,
                        control_stream_id_,
                        peer_request_ids,
                        apply_subscriber_request_update);
                if (!request_update_status.ok) {
                    return {request_update_status, 0};
                }
            } else if (message_type == 0x03) {  // SUBSCRIBE
                SubscribeMessage subscribe;
                if (!decode_subscribe_message(message_bytes, draft_version, subscribe)) {
                    return {protocol_violation(transport_, "received invalid SUBSCRIBE"), 0};
                }
                const TransportStatus request_id_status =
                    peer_request_ids.validate(transport_, subscribe.request_id);
                if (!request_id_status.ok) {
                    return {request_id_status, 0};
                }
                note_delivery_timeouts(transport_, subscribe.delivery_timeouts);

                const auto track_it = alias_by_track.find(subscribe.track_name);
                if (track_it == alias_by_track.end()) {
                    auto ws = transport_.write_stream(control_stream_id_,
                        encode_subscribe_error_message(subscribe.request_id, 0x2, "track does not exist"), false);
                    if (!ws.ok) {
                        return {ws, 0};
                    }
                } else {
                    auto ws = transport_.write_stream(control_stream_id_,
                        encode_subscribe_ok_message(draft_version, subscribe.request_id,
                                                    track_it->second, 0, 0, false,
                                                    track_properties_.signalled(subscribe.track_name)), false);
                    if (!ws.ok) {
                        return {ws, 0};
                    }
                    active_subscriptions.emplace(subscribe.request_id, subscribe);
                    active_subscription_stream_ids.insert_or_assign(subscribe.request_id, control_stream_id_);
                    ++new_subs;
                    std::cerr << "[moqt-session] live: accepted subscribe track=" << subscribe.track_name
                              << " request_id=" << subscribe.request_id << '\n';

                    // draft-ietf-moq-transport-19 section 10.11 forbids
                    // sending PUBLISH_DONE for a subscription until every
                    // stream it will ever open has closed. end_broadcast()
                    // can open a further catalog stream on this alias at any
                    // point before the session ends, regardless of
                    // catalog_republish_interval_, so PUBLISH_DONE for the
                    // catalog subscription is always deferred to this loop's
                    // own exit instead -- see catalog_publish_done_deferred.
                    if (subscribe.track_name == "catalog") {
                        catalog_delivery_timeouts = delivery_timeouts_for_track(
                            active_subscriptions,
                            "catalog",
                            catalog_delivery_timeouts);
                        remember_catalog_delivery_timeouts(catalog_delivery_timeouts);
                        if (subscription_forwards_objects(
                                draft_version, subscribe.forward)) {
                            ws = send_catalog(track_it->second, &subscribe);
                            if (!ws.ok) {
                                return {ws, 0};
                            }
                        }
                        const auto stream_it = active_subscription_stream_ids.find(subscribe.request_id);
                        const std::uint64_t response_stream_id =
                            uses_request_streams(draft_version) &&
                                    stream_it != active_subscription_stream_ids.end()
                                ? stream_it->second
                                : control_stream_id_;
                        catalog_publish_done_deferred = true;
                        catalog_publish_done_sender = [&, request_id = subscribe.request_id,
                                                       response_stream_id]() -> TransportStatus {
                            return transport_.write_stream(
                                response_stream_id,
                                encode_publish_done_message(draft_version, request_id, catalog_stream_count),
                                false);
                        };
                    } else if (subscription_forwards_objects(
                                   draft_version, subscribe.forward)) {
                        // Only add media tracks to subscribed_tracks (not catalog).
                        // This gates drain_queue until media is actually subscribed.
                        subscribed_tracks.insert(subscribe.track_name);
                    }
                }
            } else if (message_type == 0x11) {  // SUBSCRIBE_NAMESPACE
                SubscribeNamespaceMessage subscribe_namespace;
                if (decode_subscribe_namespace_message(message_bytes, draft_version, subscribe_namespace)) {
                    const TransportStatus request_id_status =
                        peer_request_ids.validate(
                            transport_, subscribe_namespace.request_id);
                    if (!request_id_status.ok) {
                        return {request_id_status, 0};
                    }
                    auto ws = transport_.write_stream(control_stream_id_,
                        encode_subscribe_namespace_ok_message(draft_version, subscribe_namespace.request_id), false);
                    if (!ws.ok) {
                        return {ws, 0};
                    }
                }
            } else if (message_type == 0x1e) {  // PUBLISH_OK
                // Relay accepted a PUBLISHed track. Some relays (e.g. moqx) do not
                // forward SUBSCRIBE after PUBLISH_OK; they expect the publisher to
                // start sending data once the track is accepted. Keep the
                // subscriber's settings: PUBLISH_OK establishes the subscription
                // and its FORWARD parameter (omitted = 1) is the Forward State
                // (draft-16 section 5.1). A FORWARD=0 answer parks the track until
                // a REQUEST_UPDATE naming this PUBLISH request id sets forward=1.
                PublishOk publish_ok_msg;
                if (decode_publish_ok(message_bytes, draft_version, publish_ok_msg)) {
                    note_delivery_timeouts(transport_, publish_ok_msg.delivery_timeouts);
                    const auto it = publish_request_id_to_track.find(publish_ok_msg.request_id);
                    if (it != publish_request_id_to_track.end()) {
                        published_track_delivery_timeouts.insert_or_assign(
                            it->second, publish_ok_msg.delivery_timeouts);
                        SubscribeMessage settings;
                        settings.request_id = publish_ok_msg.request_id;
                        settings.track_name = it->second;
                        apply_publish_ok_settings(publish_ok_msg, settings);
                        published_track_settings.insert_or_assign(it->second, settings);
                        refresh_published_track_forwarding(it->second);
                        ++new_subs;
                        std::cerr << "[moqt-session] live: PUBLISH_OK track=" << it->second
                                  << " request_id=" << publish_ok_msg.request_id
                                  << " forward=" << static_cast<int>(publish_ok_msg.forward) << '\n';
                    }
                }
            }
            if (draft_version == DraftVersion::kDraft14 && message_type == 0x1f) {
                PublishError rejection;
                if (!decode_publish_error(message_bytes, draft_version, rejection) ||
                    !publish_request_id_to_track.contains(rejection.request_id)) {
                    return {protocol_violation(transport_, "invalid live PUBLISH_ERROR"), 0};
                }
                note_relay_rejection("publish", rejection.error_code);
                return {TransportStatus::failure("peer rejected live track publish", FailureKind::kEndpointPermanent), 0};
            }
            if (draft_version == DraftVersion::kDraft16 && message_type == 0x05) {
                RequestError rejection;
                if (!decode_request_error(message_bytes, draft_version, rejection) ||
                    (rejection.request_id != 0 && !publish_request_id_to_track.contains(rejection.request_id))) {
                    return {protocol_violation(transport_, "invalid live REQUEST_ERROR"), 0};
                }
                note_relay_rejection(rejection.request_id == 0 ? "publish_namespace" : "publish", rejection.error_code);
                return {TransportStatus::failure("peer rejected live publication", FailureKind::kEndpointPermanent), 0};
            }
            // Skip other message types

            pending_control_bytes_.erase(
                pending_control_bytes_.begin(),
                pending_control_bytes_.begin() + static_cast<std::ptrdiff_t>(message_size));
        }
        return {TransportStatus::success(), new_subs};
    };

    // --preannounce-tracks without forwarding: announce the catalog and media
    // paused, ahead of any subscriber.
    if (preannounce_tracks_ && !auto_forward_ && is_draft18_or_later(draft_version)) {
        std::vector<std::string> track_names;
        for (const auto& [track_name, alias] : alias_by_track) {
            track_names.push_back(track_name);
        }
        TransportStatus preannounce_status = publish_live_tracks(track_names, std::nullopt, true);
        // Up to draft 20 a PUBLISH_OK can ask for forwarding at once.
        for (const auto& track_name : track_names) {
            if (!preannounce_status.ok) break;
            refresh_published_track_forwarding(track_name);
            const auto settings_it = published_track_settings.find(track_name);
            if (track_name == "catalog" && settings_it != published_track_settings.end() &&
                settings_it->second.forward != 0) {
                preannounce_status = send_catalog(alias_by_track.at(track_name));
            }
        }
        if (preannounce_status.ok) {
            preannounce_status = process_publish_request_updates();
        }
        if (!preannounce_status.ok) {
            join_stdin_thread();
            return preannounce_status;
        }
    }

    if (auto_forward_) {
        // Forward mode: publish media as fragments arrive, independent of downstream subscriptions.
        //
        // Draft-17/18: PUBLISH each media track on its own request stream before
        // the first object goes out -- same reasoning as the control-stream
        // preannounce above, through the shared request-stream PUBLISH path so
        // request-id / stream bookkeeping (and PUBLISH_DONE at exit) is common
        // with SUBSCRIBE_TRACKS. The catalog stays SUBSCRIBE-driven, as on the
        // control-stream drafts: it is a one-shot object, and a subscriber that
        // arrives after a proactive push would find nothing new to receive. A
        // Missing acknowledgements remain tolerated only for unauthenticated
        // legacy forward-mode use. Explicit rejection always stops publication.
        if (uses_request_streams(draft_version)) {
            const TransportStatus preannounce_status = publish_live_tracks(published_track_names);
            if (!preannounce_status.ok) {
                if (authorization_.configured() || preannounce_status.failure_kind == FailureKind::kEndpointPermanent ||
                    preannounce_status.message != "timed out waiting for stream data") {
                    join_stdin_thread();
                    return preannounce_status;
                }
                std::cerr << "[moqt-session] live: forward-mode PUBLISH preannounce failed ("
                          << preannounce_status.message << "); continuing without it\n";
            } else {
                const TransportStatus update_status =
                    process_publish_request_updates();
                if (!update_status.ok) {
                    join_stdin_thread();
                    return update_status;
                }
            }
        }
        std::optional<std::chrono::steady_clock::time_point> eof_deadline;
        while (true) {
            // close() from another thread stops the publish without ending
            // the tracks.
            if (stop_requested_.load(std::memory_order_acquire)) {
                join_stdin_thread();
                return TransportStatus::success();
            }
            status = dispatch_peer_stops();
            if (!status.ok) {
                join_stdin_thread();
                return status;
            }
            auto [pre_status, pre_subs] = process_control_messages();
            if (!pre_status.ok) {
                join_stdin_thread();
                return pre_status;
            }

            // Read and process control messages (SUBSCRIBE, SUBSCRIBE_NAMESPACE)
            std::vector<std::uint8_t> chunk;
            bool fin = false;
            const TransportStatus read_status =
                transport_.read_stream(live_control_read_stream_id, chunk, fin, std::chrono::milliseconds(0));
            if (read_status.ok && !chunk.empty()) {
                pending_control_bytes_.insert(pending_control_bytes_.end(), chunk.begin(), chunk.end());
            }
            auto [ctrl_status, new_subs] = process_control_messages();
            if (!ctrl_status.ok) {
                join_stdin_thread();
                return ctrl_status;
            }

            // Drain media continuously in auto-forward mode.
            {
                status = drain_queue();
                if (!status.ok) {
                    join_stdin_thread();
                    return status;
                }
            }

            bool is_eof;
            {
                std::lock_guard<std::mutex> lock(queue->mutex);
                is_eof = queue->eof && queue->fragments.empty();
            }

            status = maybe_republish_catalog();
            if (!status.ok) {
                join_stdin_thread();
                return status;
            }

            // Keep polling control briefly after EOF so downstream can still request
            // one-shot tracks (catalog) before we tear down the session.
            if (is_eof) {
                if (!eof_deadline.has_value()) {
                    eof_deadline = std::chrono::steady_clock::now() + subscriber_timeout_;
                } else if (std::chrono::steady_clock::now() >= *eof_deadline) {
                    break;
                }
            } else {
                eof_deadline.reset();
            }

            // Brief sleep to avoid busy-waiting
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    } else {
        // Await-subscribe mode: wait for subscriptions, then stream
        bool fin = false;
        const auto await_subscribe_deadline = std::chrono::steady_clock::now() + subscriber_timeout_;

        while (true) {
            if (stop_requested_.load(std::memory_order_acquire)) {
                join_stdin_thread();
                return TransportStatus::success();
            }
            status = dispatch_peer_stops();
            if (!status.ok) {
                join_stdin_thread();
                return status;
            }
            bool is_eof;
            {
                std::lock_guard<std::mutex> lock(queue->mutex);
                is_eof = queue->eof && queue->fragments.empty();
            }
            if (is_eof && (!active_subscriptions.empty() || !subscribed_tracks.empty())) {
                // Drain remaining
                status = drain_queue();
                if (!status.ok) {
                    join_stdin_thread();
                    return status;
                }
                break;
            }

            // Flush any control bytes already buffered by collect_control_acknowledgements
            // (e.g. a relay SUBSCRIBE that arrived in the same chunk as ANNOUNCE_OK) before
            // we block on read_stream — otherwise they sit forever while the read hangs.
            if (!pending_control_bytes_.empty()) {
                auto [pre_status, pre_subs] = process_control_messages();
                if (!pre_status.ok) {
                    join_stdin_thread();
                    return pre_status;
                }
            }

            auto [request_status, request_subs] = process_control_messages();
            if (!request_status.ok) {
                join_stdin_thread();
                return request_status;
            }

            // Read control messages
            std::vector<std::uint8_t> chunk;
            bool immediate_fin = false;
            const bool waiting_for_first_subscription =
                active_subscriptions.empty() && subscribed_tracks.empty();
            const auto read_timeout =
                waiting_for_first_subscription && !uses_request_streams(draft_version)
                    ? subscriber_timeout_
                    : (waiting_for_first_subscription ? std::chrono::milliseconds(25)
                                                      : std::chrono::milliseconds(0));
            const TransportStatus read_status =
                transport_.read_stream(live_control_read_stream_id, chunk, immediate_fin, read_timeout);

            if (read_status.ok) {
                pending_control_bytes_.insert(pending_control_bytes_.end(), chunk.begin(), chunk.end());
                fin = immediate_fin;
            } else if (read_status.message == "timed out waiting for stream data" ||
                       read_status.message == "no queued read for stream") {
                if (waiting_for_first_subscription &&
                    (!uses_request_streams(draft_version) ||
                     std::chrono::steady_clock::now() >= await_subscribe_deadline)) {
                    std::cerr << "[moqt-session] live: no downstream SUBSCRIBE before timeout; "
                                 "idle await-subscribe publish exiting"
                              << " namespace=" << track_namespace_
                              << " draft=" << openmoq::publisher::to_string(draft_version)
                              << " timeout_s=" << subscriber_timeout_.count()
                              << " note=expecting relay/internal subscriber subscription"
                              << '\n';
                    break;
                }
            } else {
                join_stdin_thread();
                return read_status;
            }

            // Process control messages
            auto [ctrl_status, new_subs] = process_control_messages();
            if (!ctrl_status.ok) {
                join_stdin_thread();
                return ctrl_status;
            }

            status = maybe_republish_catalog();
            if (!status.ok) {
                join_stdin_thread();
                return status;
            }

            if (fin) {
                break;
            }

            // Drain any available media from the queue
            if (!subscribed_tracks.empty()) {
                status = drain_queue();
                if (!status.ok) {
                    join_stdin_thread();
                    return status;
                }
            }

            if (active_subscriptions.empty() && subscribed_tracks.empty()) {
                continue;
            }

            // Small sleep to prevent busy-waiting
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    join_stdin_thread();
    {
        std::lock_guard<std::mutex> lock(queue->mutex);
        if (!queue->error.empty()) return TransportStatus::failure(queue->error);
    }

    for (auto& [track_name, sender] : sender_by_track) {
        const auto publisher_timeout_it = published_track_delivery_timeouts.find(track_name);
        const DeliveryTimeouts delivery_timeouts = delivery_timeouts_for_track(
            active_subscriptions,
            track_name,
            publisher_timeout_it != published_track_delivery_timeouts.end()
                ? publisher_timeout_it->second
                : DeliveryTimeouts{});
        status = sender.finish_group(
            transport_, draft_version, delivery_timeouts, now_function_);
        if (!status.ok) {
            return status;
        }
    }

    // Send PUBLISH_DONE for each subscribed media track. The catalog
    // subscription's PUBLISH_DONE is always deferred here (see
    // catalog_publish_done_deferred's own comment above for why: section
    // 10.11's MUST NOT -- end_broadcast() can open a further catalog stream
    // at any time before this loop exits). By now catalog_publisher_ can no
    // longer open a new stream for it, so it is safe to close.
    for (const auto& [request_id, subscribe] : active_subscriptions) {
        if (subscribe.track_name == "catalog") {
            if (catalog_publish_done_deferred) {
                const auto stream_it = active_subscription_stream_ids.find(request_id);
                const std::uint64_t response_stream_id =
                    uses_request_streams(draft_version) && stream_it != active_subscription_stream_ids.end()
                        ? stream_it->second
                        : control_stream_id_;
                status = transport_.write_stream(response_stream_id,
                                                 encode_publish_done_message(
                                                     draft_version, request_id, catalog_stream_count),
                                                 false);
                if (!status.ok) {
                    return status;
                }
                catalog_publish_done_deferred = false;
            }
            continue;
        }
        const auto stream_it = active_subscription_stream_ids.find(request_id);
        const std::uint64_t response_stream_id =
            uses_request_streams(draft_version) && stream_it != active_subscription_stream_ids.end()
                ? stream_it->second
                : control_stream_id_;
        status = transport_.write_stream(response_stream_id,
                                         encode_publish_done_message(
                                             draft_version, request_id, sender_by_track[subscribe.track_name].stream_count()),
                                         false);
        if (!status.ok) {
            return status;
        }
    }
    for (const auto& [track_name, request_id] : subscribe_tracks_publish_request_ids) {
        if (track_name == "catalog") {
            if (catalog_publish_done_deferred) {
                status = write_publish_done_for_request(transport_,
                                                        draft_version,
                                                        control_stream_id_,
                                                        publish_stream_id_by_request_id_,
                                                        request_id,
                                                        catalog_stream_count);
                if (!status.ok) {
                    return status;
                }
                catalog_publish_done_deferred = false;
            }
            continue;
        }
        if (!subscribed_tracks.contains(track_name)) {
            continue;
        }
        status = write_publish_done_for_request(transport_,
                                                draft_version,
                                                control_stream_id_,
                                                publish_stream_id_by_request_id_,
                                                request_id,
                                                sender_by_track[track_name].stream_count());
        if (!status.ok) {
            return status;
        }
    }

    std::cerr << "[moqt-session] live: stdin EOF, publishing complete\n";

    return finish_after_media_event_dispatch(
        transport_,
        sender_by_track,
        write_namespace_done_for_request(transport_,
                                         draft_version,
                                         control_stream_id_,
                                         namespace_stream_id_,
                                         namespace_message));
} catch (const cat4moq::AuthorizationError& error) {
    return TransportStatus::failure(error.what());
}

TransportStatus MoqtSession::publish_live_objects(const openmoq::publisher::LiveObjectSource& source,
                                                  openmoq::publisher::DraftVersion draft_version) try {
    const RelayAnswerScope relay_answer_scope(*counters_);
    if (transport_.state() != ConnectionState::kConnected) {
        return TransportStatus::failure("transport is not connected");
    }
    if (source.tracks.empty()) {
        return TransportStatus::failure("live object source has no tracks");
    }
    if (!source.next_object) {
        return TransportStatus::failure("live object source has no object reader");
    }
    for (const auto& track : source.tracks) {
        track_properties_.assign(track.track_name, live_track_kind(track));
    }
    // MSF-02 section 12.2, as record_loc_decoder_configs: a LOC source's
    // init_data is the track's decoder configuration.
    track_properties_.clear_decoder_configs();
    for (const auto& track : source.tracks) {
        if (msf_version_ == MsfVersion::k02 && track.packaging == openmoq::publisher::LivePackaging::kLoc) {
            track_properties_.set_decoder_config(
                track.track_name, track.media_type == openmoq::publisher::LiveMediaType::kVideo, track.init_data);
        }
    }

    std::set<std::string> loc_tracks;
    for (const auto& track : source.tracks) {
        if (track.packaging == openmoq::publisher::LivePackaging::kLoc) loc_tracks.insert(track.track_name);
    }
    if (media_packaging_ == MediaPackaging::kLoc || !loc_tracks.empty()) {
        if (!is_draft18_or_later(draft_version)) return TransportStatus::failure("LOC requires draft 18 or later");
        if (source.catalog_mode == openmoq::publisher::LiveCatalogMode::kSourceObject) {
            return TransportStatus::failure("LOC cannot transform a source-owned catalog");
        }
        for (const auto& track : source.tracks) {
            if (track.track_name == "catalog") continue;
            if (track.packaging != openmoq::publisher::LivePackaging::kLoc || track.codec.empty()) {
                return TransportStatus::failure("LOC object sources require LOC packaging and codec configuration");
            }
            const bool video = track.media_type == openmoq::publisher::LiveMediaType::kVideo;
            const bool audio = track.media_type == openmoq::publisher::LiveMediaType::kAudio;
            const auto* profile = (video || audio) ? openmoq::publisher::find_loc_profile_for_codec(track.codec, video) : nullptr;
            if (profile == nullptr || !profile->accepts_live_track(track.codec, track.init_data, video)) {
                return TransportStatus::failure("LOC requires an explicit audio or video media type with a supported codec (H.264, HEVC, AV1, VP9, AAC or Opus) and matching decoder configuration");
            }
            // An object's Codec String must equal this value, so checking it
            // here also covers every 0x11 property and the catalog codec field.
            if (!is_valid_utf8(track.codec)) {
                return TransportStatus::failure("LOC codec string must be valid UTF-8");
            }
        }
    }

    std::set<std::string> locmaf_tracks;
    for (const auto& track : source.tracks) {
        if (track.packaging == openmoq::publisher::LivePackaging::kLocmaf) {
            locmaf_tracks.insert(track.track_name);
        }
    }
    if (media_packaging_ == MediaPackaging::kLocmaf || !locmaf_tracks.empty()) {
        if (source.catalog_mode == openmoq::publisher::LiveCatalogMode::kSourceObject) {
            return TransportStatus::failure("LOCMAF cannot transform a source-owned catalog");
        }
        for (const auto& track : source.tracks) {
            if (track.track_name != "catalog" &&
                track.packaging == openmoq::publisher::LivePackaging::kRaw) {
                return TransportStatus::failure("LOCMAF requires a source with explicit media packaging");
            }
        }
    }

    // The catalog fill and the Joining FETCH serve this broadcast's latest
    // catalog Object, never one an earlier publish left on this session.
    {
        std::lock_guard<std::mutex> lock(last_catalog_object_mutex_);
        last_catalog_object_.reset();
        previous_catalog_object_.reset();
    }

    TransportStatus status = ensure_setup(draft_version);
    if (!status.ok) {
        return status;
    }
    std::cout << "connection_id=" << transport_.connection_id() << '\n' << std::flush;
    const auto action_auth = action_authorization(draft_version, cat4moq::Action::kPublishNamespace);
    PeerRequestIdValidator peer_request_ids(
        draft_version, advertised_max_request_id(endpoint_->transport));

    NamespaceMessage namespace_message{
        .draft = draft_version,
        .track_namespace = track_namespace_,
        .request_id = 0,
        .authorization_token = action_auth.token,
        .dpop_proof = action_auth.proof,
    };
    if (uses_request_streams(draft_version)) {
        status = send_request_stream_and_wait(
            transport_, draft_version, encode_namespace_message(namespace_message), false, nullptr,
            &namespace_stream_id_);
        if (status.ok) {
            namespace_accepted_.store(true);
            namespace_stream_open_ = true;
        }
    } else {
        status = write_frame(control_stream_id_, encode_namespace_message(namespace_message), false);
        if (status.ok) {
            status = collect_control_acknowledgements(
                transport_, control_stream_id_, draft_version, 1, 0, pending_control_bytes_);
            if (status.ok) {
                namespace_accepted_.store(true);
            }
        }
    }
    if (!status.ok) {
        return status;
    }

    std::map<std::string, std::uint64_t> alias_by_track;
    // Tracks the source ended (LiveObject::ends_track): their names and
    // aliases are not reused.
    std::set<std::string> ended_tracks;
    std::uint64_t next_alias = 0;
    for (const auto& track : source.tracks) {
        if (track.track_name.empty()) {
            return TransportStatus::failure("live object source includes an empty track name");
        }
        if (!alias_by_track.emplace(track.track_name, next_alias).second) {
            return TransportStatus::failure("live object source includes duplicate track name: " + track.track_name);
        }
        ++next_alias;
    }

    // Opt-in preannounce: send a PUBLISH per track before any subscriber exists.
    //
    // Relays split into two camps. Some accept tracks this way, answer PUBLISH_OK
    // and never forward a SUBSCRIBE upstream, so a publisher that waits for one
    // would stall without this. Others resolve the track namespace only once a
    // subscriber appears; an early PUBLISH there is at best ignored and at worst
    // disturbs the namespace registration, after which SUBSCRIBEs are rejected.
    //
    // Off by default, because this path never dispatches PUBLISH_OK: the Forward
    // State in the reply cannot be read, so the request would be made and its
    // answer discarded. Callers whose relay needs it set
    // PublisherConfig::preannounce_tracks (CLI: --preannounce-tracks).
    std::uint64_t next_preannounce_request_id = 2;
    const auto preannounce_track = [&](const std::string& track_name, std::uint64_t alias) -> TransportStatus {
        const auto track_auth = action_authorization(draft_version, cat4moq::Action::kPublish, track_name);
        TrackMessage track_message{
            .draft = draft_version,
            .track_name = track_name,
            .track_namespace = track_namespace_,
            .request_id = next_preannounce_request_id,
            .track_alias = alias,
            .largest_group_id = 0,
            .largest_object_id = 0,
            .content_exists = true,
            .authorization_token = track_auth.token,
            .dpop_proof = track_auth.proof,
            .track_properties = track_properties_.signalled(track_name),
        };
        const TransportStatus write_status =
            transport_.write_stream(control_stream_id_, encode_track_message(track_message), false);
        next_preannounce_request_id += 2;
        return write_status;
    };
    if (!uses_request_streams(draft_version) && preannounce_tracks_) {
        for (const auto& [track_name, alias] : alias_by_track) {
            status = preannounce_track(track_name, alias);
            if (!status.ok) {
                return status;
            }
        }
    }

    const std::uint64_t control_read_stream_id =
        uses_request_streams(draft_version) ? peer_control_stream_id_ : control_stream_id_;
    std::map<std::string, SubgroupSenderState> sender_by_track;
    // Visits every sender, for stream events and the final flush.
    const auto live_senders = [&](const auto& visit) {
        for (auto& entry : sender_by_track) {
            visit(entry.second);
        }
    };
    std::map<std::uint64_t, SubscribeMessage> active_subscriptions;
    // The counts stats() reports, which drop to 0 when the publish ends.
    struct ActiveSubscriptionsReset {
        PublishCounters& counters;
        ~ActiveSubscriptionsReset() {
            counters.set_active_subscriptions(0);
            counters.set_tracks_forwarding(0);
        }
    } active_subscriptions_reset{*counters_};
    std::map<std::uint64_t, std::string> joinable_subscriptions;
    // Draft 18 FETCH of recent media Objects (PublisherConfig::fetch_retention):
    // the Objects kept, each subscription's Joining Location (the Largest
    // Location its SUBSCRIBE_OK reported), and the responses being written.
    FetchRetentionWindow fetch_window(draft_version == openmoq::publisher::DraftVersion::kDraft18
                                          ? fetch_retention_
                                          : openmoq::publisher::FetchRetention{});
    std::map<std::uint64_t, std::optional<RetainedLocation>> joining_location_by_request;
    struct MediaFetchWriter {
        std::string track;
        // Open until the last Object is written: draft 18 cancels a FETCH
        // with STOP_SENDING on it.
        std::uint64_t request_stream_id = 0;
        std::uint64_t data_stream_id = 0;
        std::vector<RetainedLocation> objects;
        std::size_t next = 0;
        bool descending = false;
        std::optional<FetchObjectPrior> prior;
        // The FETCH_HEADER until the first write.
        std::vector<std::uint8_t> pending;
    };
    std::vector<MediaFetchWriter> media_fetches;
    // Tracks that ended with Objects still in fetch_window; see
    // release_ended_tracks().
    std::set<std::string> ended_retained_tracks;
    // A FETCH still open when this publish ends, on any path, is reset with
    // SESSION_CLOSED (draft 18 section 3.3.3) on both of its streams, so the
    // subscriber does not wait for Objects that will not come.
    struct MediaFetchCloser {
        PublisherTransport& transport;
        std::vector<MediaFetchWriter>& writers;
        ~MediaFetchCloser() {
            constexpr std::uint64_t kSessionClosed = 0x3;
            for (const MediaFetchWriter& writer : writers) {
                try {
                    static_cast<void>(transport.reset_stream(writer.data_stream_id, kSessionClosed));
                    static_cast<void>(transport.reset_stream(writer.request_stream_id, kSessionClosed));
                } catch (...) {
                    // A destructor must not throw; the session is ending anyway.
                }
            }
        }
    } media_fetch_closer{transport_, media_fetches};
    std::set<std::pair<std::vector<std::string>, std::string>> established_subscription_tracks;
    std::vector<std::vector<std::string>> established_namespace_prefixes;
    DiscoveryRequests discovery_requests;
    PeerUnidirectionalStreams peer_unidirectional_streams;
    SessionControlReader session_control;
    std::set<std::uint64_t> request_goaways;
    std::map<std::uint64_t, std::uint64_t> active_subscription_stream_ids;
    std::map<std::uint64_t, std::vector<std::uint8_t>>
        pending_subscription_request_bytes;
    std::set<std::string> subscribed_tracks;
    std::map<std::string, std::uint64_t> published_track_request_ids;
    std::map<std::string, DeliveryTimeouts> published_track_delivery_timeouts;
    std::map<std::string, SubscribeMessage> published_track_settings;
    std::map<std::uint64_t, std::vector<std::uint8_t>> pending_publish_request_bytes;
    std::set<std::uint64_t> terminated_publish_request_ids;
    LargestObjectByTrack largest_object_by_track;
    std::uint64_t next_publish_request_id = 2;

    // A catalog subscription (or publication) has not been sent the retained catalog yet.
    bool catalog_subscription_unserved = false;
    // PUBLISH for one track on a request-stream draft.
    auto publish_one_track = [&](const std::string& track_name,
                                 std::uint64_t alias,
                                 std::optional<std::uint64_t> subscribe_tracks_request_id,
                                 bool paused = false) -> TransportStatus {
        const auto track_auth = action_authorization(draft_version, cat4moq::Action::kPublish, track_name);
        TrackMessage track_message{
            .draft = draft_version,
            .track_name = track_name,
            .track_namespace = track_namespace_,
            .request_id = next_publish_request_id,
            .track_alias = alias,
            .largest_group_id = 0,
            .largest_object_id = 0,
            .content_exists = true,
            .authorization_token = track_auth.token,
            .dpop_proof = track_auth.proof,
            .subscribe_tracks_request_id = subscribe_tracks_request_id,
            .track_properties = track_properties_.signalled(track_name),
        };
        track_message.forward = !paused;
        PublishOk publish_ok;
        std::uint64_t stream_id = 0;
        TransportStatus publish_status =
            send_request_stream_and_wait(transport_,
                                         draft_version,
                                         encode_track_message(track_message),
                                         true,
                                         &publish_ok,
                                         &stream_id,
                                         &pending_publish_request_bytes[next_publish_request_id]);
        if (!publish_status.ok) {
            return publish_status;
        }
        published_track_delivery_timeouts.insert_or_assign(track_name, publish_ok.delivery_timeouts);
        SubscribeMessage settings;
        settings.request_id = next_publish_request_id;
        settings.track_name = track_name;
        apply_publication_ok(publish_ok, draft_version, paused, settings);
        published_track_settings.insert_or_assign(track_name, settings);
        if (paused && track_name == "catalog" && settings.forward != 0) {
            catalog_subscription_unserved = true;
        }
        published_track_request_ids.insert_or_assign(track_name, next_publish_request_id);
        publish_stream_id_by_request_id_.insert_or_assign(next_publish_request_id, stream_id);
        if (settings.forward != 0) {
            subscribed_tracks.insert(track_name);
        }
        next_publish_request_id += 2;
        return TransportStatus::success();
    };

    // The SUBSCRIBE_TRACKS request the tracks were published for, which a
    // track added later is published for as well.
    std::optional<std::uint64_t> published_for_subscribe_tracks;
    auto publish_tracks = [&](std::optional<std::uint64_t> subscribe_tracks_request_id = std::nullopt,
                              bool paused = false)
        -> TransportStatus {
        if (!uses_request_streams(draft_version) || !published_track_request_ids.empty()) {
            return TransportStatus::success();
        }
        published_for_subscribe_tracks = subscribe_tracks_request_id;
        for (const auto& [track_name, alias] : alias_by_track) {
            const TransportStatus publish_status =
                publish_one_track(track_name, alias, subscribe_tracks_request_id, paused);
            if (!publish_status.ok) {
                return publish_status;
            }
        }
        return TransportStatus::success();
    };

    const auto effective_delivery_timeouts = [&](std::string_view track_name) {
        const auto publisher_timeout_it =
            published_track_delivery_timeouts.find(std::string(track_name));
        return delivery_timeouts_for_track(
            active_subscriptions,
            track_name,
            publisher_timeout_it != published_track_delivery_timeouts.end()
                ? publisher_timeout_it->second
                : DeliveryTimeouts{});
    };

    const bool preannounce_paused = preannounce_tracks_ && !auto_forward_ && is_draft18_or_later(draft_version);
    if ((auto_forward_ && uses_request_streams(draft_version)) || preannounce_paused) {
        status = publish_tracks(std::nullopt, preannounce_paused);
        if (!status.ok) {
            return status;
        }
    }

    auto accept_subscribe = [&](const SubscribeMessage& subscribe,
                                std::uint64_t response_stream_id) -> TransportStatus {
        const TransportStatus request_id_status =
            peer_request_ids.validate(transport_, subscribe.request_id);
        if (!request_id_status.ok) {
            return request_id_status;
        }
        const auto subscription_key =
            std::pair{subscribe.track_namespace, subscribe.track_name};
        if (draft_version == DraftVersion::kDraft18 &&
            established_subscription_tracks.contains(subscription_key)) {
            std::cerr << "[moqt-session] live: rejected subscribe track=" << subscribe.track_name
                      << " request_id=" << subscribe.request_id << ": REQUEST_ERROR 0x19 duplicate subscription\n";
            return transport_.write_stream(
                response_stream_id,
                encode_request_error_message(draft_version, subscribe.request_id,
                                             0x19, 0, "duplicate subscription"),
                true);
        }
        note_delivery_timeouts(transport_, subscribe.delivery_timeouts);
        const auto track_it = alias_by_track.find(subscribe.track_name);
        if (track_it == alias_by_track.end()) {
            if (uses_request_streams(draft_version)) {
                return transport_.write_stream(response_stream_id,
                                               encode_request_error_message(
                                                   draft_version, subscribe.request_id,
                                                   does_not_exist_request_error_code(draft_version), 0,
                                                   "track does not exist"),
                                               true);
            }
            return transport_.write_stream(response_stream_id,
                                           encode_subscribe_error_message(
                                               subscribe.request_id, 0x2, "track does not exist"),
                                           false);
        }

        // The largest Location read from the source, or for the catalog the
        // largest one sent, which SUBSCRIBE_OK reports and the filter
        // resolves against.
        const auto seen_it = largest_object_by_track.find(subscribe.track_name);
        std::optional<std::pair<std::size_t, std::size_t>> largest;
        if (draft_version != DraftVersion::kDraft14 && seen_it != largest_object_by_track.end()) {
            largest = seen_it->second;
        }
        TransportStatus write_status =
            transport_.write_stream(response_stream_id,
                                    encode_subscribe_ok_with_largest(draft_version,
                                                                     subscribe.request_id,
                                                                     track_it->second,
                                                                     largest, track_properties_.signalled(subscribe.track_name)),
                                    false);
        if (!write_status.ok) {
            return write_status;
        }
        established_subscription_tracks.insert(subscription_key);
        joinable_subscriptions.insert_or_assign(subscribe.request_id, subscribe.track_name);
        joining_location_by_request.insert_or_assign(
            subscribe.request_id,
            largest ? std::optional<RetainedLocation>(RetainedLocation{largest->first, largest->second}) : std::nullopt);
        // A catalog subscriber that comes after the catalog went out still
        // needs it (MSF section 5). As in publish_live(), a draft-21+ fill
        // that covers the catalog is served here, and otherwise
        // send_retained_catalog() sends the catalog in a new Group.
        bool catalog_filled = false;
        if (serves_catalog_fills(draft_version, subscribe)) {
            const TransportStatus fill_status = serve_catalog_fill(draft_version, subscribe, catalog_filled);
            if (!fill_status.ok) {
                return fill_status;
            }
        } else {
            open_failed_fill_stream(transport_, draft_version, subscribe.fill_requested, subscribe.request_id,
                                    subscribe.forward, largest.has_value());
        }
        SubscribeMessage stored = subscribe;
        if (seen_it != largest_object_by_track.end()) {
            if (subscribe.filter_type == 0x01) {
                stored.start_group_id = seen_it->second.first + 1;
                stored.start_object_id = 0;
            } else if (subscribe.filter_type == 0x02) {
                stored.start_group_id = seen_it->second.first;
                stored.start_object_id = seen_it->second.second + 1;
            }
        }
        active_subscriptions.emplace(subscribe.request_id, std::move(stored));
        catalog_subscription_unserved =
            catalog_subscription_unserved || (subscribe.track_name == "catalog" && !catalog_filled);
        active_subscription_stream_ids.insert_or_assign(subscribe.request_id, response_stream_id);
        if (subscription_forwards_objects(
                draft_version, subscribe.forward)) {
            subscribed_tracks.insert(subscribe.track_name);
        }
        return TransportStatus::success();
    };

    const auto refresh_subscriber_forward_permission =
        [&](std::string_view track_name) {
            const bool subscriber_forward = std::any_of(
                active_subscriptions.begin(),
                active_subscriptions.end(),
                [&](const auto& entry) {
                    return entry.second.track_name == track_name &&
                           entry.second.forward != 0;
                });
            const auto published_it =
                published_track_settings.find(std::string(track_name));
            const bool publisher_forward =
                published_it != published_track_settings.end() &&
                published_it->second.forward != 0;
            if (subscriber_forward || publisher_forward) {
                subscribed_tracks.insert(std::string(track_name));
            } else {
                subscribed_tracks.erase(std::string(track_name));
            }
        };

    // The subscriber ended this subscription. Subgroup streams belong to the
    // track, so they are reset only once no subscription forwards it. An
    // unknown request ID is ignored.
    const auto end_subscription = [&](std::uint64_t request_id) -> TransportStatus {
        const auto active_it = active_subscriptions.find(request_id);
        if (active_it == active_subscriptions.end()) {
            return TransportStatus::success();
        }
        const SubscribeMessage ended = std::move(active_it->second);
        std::cerr << "[moqt-session] live: subscriber ended subscription track=" << ended.track_name
                  << " request_id=" << request_id << '\n';
        active_subscriptions.erase(active_it);
        active_subscription_stream_ids.erase(request_id);
        pending_subscription_request_bytes.erase(request_id);
        const bool track_still_subscribed = std::any_of(
            active_subscriptions.begin(), active_subscriptions.end(), [&](const auto& entry) {
                return entry.second.track_namespace == ended.track_namespace &&
                       entry.second.track_name == ended.track_name;
            });
        if (!track_still_subscribed) {
            established_subscription_tracks.erase(std::pair{ended.track_namespace, ended.track_name});
            // No catalog subscription is left to serve.
            catalog_subscription_unserved = catalog_subscription_unserved && ended.track_name != "catalog";
        }
        refresh_subscriber_forward_permission(ended.track_name);
        if (subscribed_tracks.contains(ended.track_name)) {
            return TransportStatus::success();
        }
        const auto sender_it = sender_by_track.find(ended.track_name);
        return sender_it == sender_by_track.end()
                   ? TransportStatus::success()
                   : sender_it->second.cancel_all_open_subgroups(transport_, kCancelledErrorCode);
    };

    // Ends each subscription whose request stream the subscriber cancelled,
    // and resets that stream. Media stream dispatch leaves request-stream
    // stops to this teardown.
    const auto end_cancelled_subscriptions = [&]() -> TransportStatus {
        if (uses_request_streams(draft_version)) {
            std::vector<std::pair<std::uint64_t, std::uint64_t>> cancelled;
            for (const auto& [request_id, stream_id] : active_subscription_stream_ids) {
                if (transport_.media_stream_peer_stopped(stream_id) ||
                    transport_.stream_peer_reset_error(stream_id).has_value()) {
                    cancelled.emplace_back(request_id, stream_id);
                }
            }
            for (const auto& [request_id, stream_id] : cancelled) {
                TransportStatus cancel_status = end_subscription(request_id);
                if (cancel_status.ok) {
                    cancel_status = transport_.reset_stream(stream_id, kCancelledErrorCode);
                }
                if (transport_.media_stream_peer_stopped(stream_id)) {
                    if (const auto code = transport_.media_stream_peer_stop_error(stream_id)) {
                        std::cerr << "[moqt-session] peer STOP_SENDING stream=" << stream_id << " code="
                                  << describe_stream_reset_code(*code) << '\n';
                    }
                    transport_.acknowledge_media_stream_peer_stopped(stream_id);
                }
                if (!cancel_status.ok) {
                    return cancel_status;
                }
            }
        }
        return TransportStatus::success();
    };

    // A draft 18 FETCH of a media track, answered from fetch_window: nullopt
    // when the FETCH is not for a media track, so that the catalog path
    // answers it. The FETCH_OK goes out at once; the Objects follow from
    // pump_media_fetches().
    const auto start_media_fetch = [&](std::uint64_t request_stream_id,
                                       std::span<const std::uint8_t> request_bytes) -> std::optional<TransportStatus> {
        FetchMessage fetch;
        if (!decode_fetch_message(request_bytes, draft_version, fetch)) return std::nullopt;
        const auto is_media = [&](const std::string& name) {
            return name != "catalog" && alias_by_track.contains(name);
        };
        std::string track;
        if (fetch.fetch_type == 0x1) {
            if (!namespace_matches(fetch.track_namespace, track_namespace_) || !is_media(fetch.track_name)) {
                return std::nullopt;
            }
            track = fetch.track_name;
        } else {
            const auto joined = joinable_subscriptions.find(fetch.joining_request_id);
            if (joined == joinable_subscriptions.end() || !is_media(joined->second)) return std::nullopt;
            track = joined->second;
        }
        const TransportStatus token_status = authorization_token_status(
            transport_, fetch.malformed_authorization_token, fetch.authorization_token_cache_overflow,
            fetch.unknown_authorization_token_alias);
        if (!token_status.ok) return token_status;
        const TransportStatus id_status = peer_request_ids.validate(transport_, fetch.request_id);
        if (!id_status.ok) return id_status;
        const auto refuse = [&](std::uint64_t code, std::string_view reason) {
            return transport_.write_stream(
                request_stream_id, encode_request_error_message(draft_version, fetch.request_id, code, 0, reason), true);
        };
        constexpr std::uint64_t kInvalidRange = 0x11;

        // Draft 18 section 10.12.2.1: a Joining FETCH ends at its
        // subscription's Joining Location, inclusive.
        RetainedLocation start{fetch.start_group, fetch.start_object};
        RetainedLocation end{fetch.end_group, fetch.end_object};
        if (fetch.fetch_type != 0x1) {
            const auto joining = joining_location_by_request.find(fetch.joining_request_id);
            if (joining == joining_location_by_request.end() || !joining->second) {
                return refuse(kInvalidRange, "no objects published");
            }
            // Draft 18 section 10.12.2: not on a subscription in Forward State 0.
            const auto joined = active_subscriptions.find(fetch.joining_request_id);
            if (joined != active_subscriptions.end() && joined->second.forward == 0) {
                return refuse(kInvalidRange, "joining subscription does not forward");
            }
            const RetainedLocation location = *joining->second;
            if (fetch.joining_start > location.group_id) {
                return refuse(kInvalidRange, "joining start is past the largest object");
            }
            start = RetainedLocation{
                fetch.fetch_type == 0x2 ? location.group_id - fetch.joining_start : fetch.joining_start, 0};
            end = RetainedLocation{location.group_id, location.object_id + 1};
        }
        const bool descending = fetch.group_order == 0x2;
        auto resolved = resolve_media_fetch(fetch_window, track, start, end, descending);
        if (const auto* refusal = std::get_if<MediaFetchRefusal>(&resolved)) {
            return refuse(refusal->code, refusal->reason);
        }
        MediaFetchRange& range = std::get<MediaFetchRange>(resolved);
        std::uint64_t data_stream_id = 0;
        TransportStatus status = transport_.open_stream(StreamDirection::kUnidirectional, data_stream_id);
        if (!status.ok) return status;
        status = transport_.write_stream(
            request_stream_id,
            encode_fetch_ok_message(draft_version, false, static_cast<std::size_t>(range.end.group_id),
                                    static_cast<std::size_t>(range.end.object_id)),
            false);
        if (!status.ok) return status;
        // Draft 18 section 11.4.4: an evicted start opens the response with an
        // End of Unknown Range marker, the first item, so its IDs are
        // absolute; the first Object then takes the marker's Location as its
        // prior.
        std::vector<std::uint8_t> pending = encode_fetch_header(draft_version, fetch.request_id);
        std::optional<FetchObjectPrior> prior;
        if (range.unknown_through) {
            const std::vector<std::uint8_t> marker = encode_fetch_end_of_range(
                draft_version, range.unknown_through->group_id, range.unknown_through->object_id, true);
            pending.insert(pending.end(), marker.begin(), marker.end());
            prior = FetchObjectPrior{range.unknown_through->group_id, range.unknown_through->object_id, false};
        }
        media_fetches.push_back(MediaFetchWriter{
            .track = std::move(track),
            .request_stream_id = request_stream_id,
            .data_stream_id = data_stream_id,
            .objects = std::move(range.objects),
            .next = 0,
            .descending = descending,
            .prior = prior,
            .pending = std::move(pending),
        });
        return TransportStatus::success();
    };
    // Writes the FETCH responses without holding back live Objects: they go
    // through try_write_object at the lowest transport priority, and only
    // while the media queue is under a quarter full (one Object per call when
    // the transport does not report its queue), so live Objects always find
    // room. An Object that left the window before its turn ends the response
    // with UNKNOWN_OBJECT_STATUS (draft 18 section 10.12.3); a stream the
    // subscriber stopped is dropped.
    const auto pump_media_fetches = [&]() {
        constexpr std::uint64_t kInternalError = 0x0;
        constexpr std::uint64_t kUnknownObjectStatus = 0x6;
        constexpr std::uint8_t kFetchTransportPriority = 255;
        bool wrote = false;
        for (auto writer = media_fetches.begin(); writer != media_fetches.end();) {
            bool finished = false;
            bool failed = false;
            if (writer->objects.empty()) {
                // No Object in the range (draft 18 section 10.12.3): the
                // FETCH_HEADER, and the End of Unknown Range marker when the
                // range was evicted, then a FIN.
                ObjectWriteOptions options;
                options.transport_priority = kFetchTransportPriority;
                const ObjectWriteResult result =
                    transport_.try_write_object(writer->data_stream_id, writer->pending, true, options);
                finished = result.disposition != ObjectWriteDisposition::kWouldBlock;
                failed = result.disposition == ObjectWriteDisposition::kFailed;
            }
            while (writer->next < writer->objects.size()) {
                const RetainedLocation at = writer->objects[writer->next];
                const RetainedObject* object = fetch_window.find(writer->track, at);
                if (object == nullptr) {
                    static_cast<void>(transport_.reset_stream(writer->data_stream_id, kUnknownObjectStatus));
                    finished = true;
                    failed = true;
                    break;
                }
                std::vector<std::uint8_t> bytes = writer->pending;
                try {
                    const std::vector<std::uint8_t> encoded =
                        encode_fetch_object(draft_version, at.group_id, at.object_id, object->publisher_priority,
                                            object->payload, writer->prior, object->subgroup_id, object->properties);
                    bytes.insert(bytes.end(), encoded.begin(), encoded.end());
                } catch (const std::exception& error) {
                    // The window keeps Objects before any live check, so one
                    // can fail to encode (a duplicate property ID): it ends
                    // this FETCH only, as on the live path.
                    std::cerr << "[moqt-session] live: media FETCH Object not encodable track=" << writer->track
                              << ": " << error.what() << '\n';
                    static_cast<void>(transport_.reset_stream(writer->data_stream_id, kInternalError));
                    finished = true;
                    failed = true;
                    break;
                }
                const auto queue = transport_.media_queue_state();
                const bool room = queue ? queue->queued_bytes == 0 ||
                                              queue->queued_bytes + bytes.size() <= queue->capacity / 4
                                        : !wrote;
                if (!room) break;
                const bool last = writer->next + 1 == writer->objects.size();
                ObjectWriteOptions options;
                options.transport_priority = kFetchTransportPriority;
                const ObjectWriteResult result =
                    transport_.try_write_object(writer->data_stream_id, bytes, last, options);
                if (result.disposition == ObjectWriteDisposition::kWouldBlock) break;
                if (result.disposition == ObjectWriteDisposition::kFailed) {
                    // The transport refused the Object without closing the
                    // stream (an Object over its admission budget).
                    static_cast<void>(transport_.reset_stream(writer->data_stream_id, kInternalError));
                    finished = true;
                    failed = true;
                    break;
                }
                wrote = true;
                writer->pending.clear();
                writer->prior = FetchObjectPrior{at.group_id, at.object_id, writer->descending};
                ++writer->next;
                finished = last;
            }
            if (finished) {
                // The data stream is done: close the request stream too, with a
                // FIN after a complete response, else with a reset.
                if (failed || !transport_.write_stream(writer->request_stream_id, {}, true).ok) {
                    static_cast<void>(transport_.reset_stream(writer->request_stream_id, kCancelledErrorCode));
                }
            }
            writer = finished ? media_fetches.erase(writer) : std::next(writer);
        }
    };
    // An ended track takes no new FETCH, so its Objects leave the window and
    // free their bytes for the live tracks. Not at once: a FETCH accepted
    // before the end still reads its Objects from the window.
    const auto release_ended_tracks = [&]() {
        std::erase_if(ended_retained_tracks, [&](const std::string& name) {
            const bool in_use = std::any_of(media_fetches.begin(), media_fetches.end(),
                                            [&](const MediaFetchWriter& writer) { return writer.track == name; });
            if (!in_use) fetch_window.drop_track(name);
            return !in_use;
        });
    };
    // Draft 18 section 5.2 (Fetch State Management): a subscriber cancels a
    // FETCH with STOP_SENDING on its request stream, and may also stop the
    // data stream; the publisher resets both. Runs before the media stop
    // dispatch, which acknowledges, and so forgets, stops it does not own.
    const auto cancel_stopped_media_fetches = [&]() {
        for (auto writer = media_fetches.begin(); writer != media_fetches.end();) {
            const std::uint64_t request_stream = writer->request_stream_id;
            const std::uint64_t data_stream = writer->data_stream_id;
            const bool request_stopped = transport_.media_stream_peer_stopped(request_stream);
            const bool data_stopped = transport_.media_stream_peer_stopped(data_stream);
            if (!request_stopped && !data_stopped && !transport_.stream_peer_reset_error(request_stream)) {
                ++writer;
                continue;
            }
            std::cerr << "[moqt-session] live: subscriber cancelled media FETCH track=" << writer->track << '\n';
            static_cast<void>(transport_.reset_stream(data_stream, kCancelledErrorCode));
            static_cast<void>(transport_.reset_stream(request_stream, kCancelledErrorCode));
            if (request_stopped) transport_.acknowledge_media_stream_peer_stopped(request_stream);
            if (data_stopped) transport_.acknowledge_media_stream_peer_stopped(data_stream);
            writer = media_fetches.erase(writer);
        }
    };
    const auto dispatch_stream_events = [&]() -> TransportStatus {
        cancel_stopped_media_fetches();
        const TransportStatus teardown_status = end_cancelled_subscriptions();
        return teardown_status.ok ? dispatch_peer_stopped_media_streams(transport_, live_senders)
                                  : teardown_status;
    };

    const auto apply_subscriber_request_update =
        [&](std::uint64_t existing_request_id,
            std::uint64_t response_stream_id,
            const RequestUpdateMessage& update) -> TransportStatus {
            const auto active_it =
                active_subscriptions.find(existing_request_id);
            if (active_it == active_subscriptions.end()) {
                return protocol_violation(
                    transport_,
                    "REQUEST_UPDATE specified an invalid existing subscription");
            }
            if (update.new_group_request.has_value()) {
                return protocol_violation(
                    transport_,
                    "REQUEST_UPDATE NEW_GROUP requires negotiated DYNAMIC_GROUPS");
            }

            const std::string track_name = active_it->second.track_name;
            const bool renew_peer_stopped_subgroups =
                request_update_renews_peer_stopped_subgroups(
                    draft_version, active_it->second, update);
            apply_request_update(active_it->second, update);
            if (renew_peer_stopped_subgroups) {
                sender_by_track[track_name].renew_peer_stopped_subgroups(
                    transport_);
            }
            note_delivery_timeouts(
                transport_, active_it->second.delivery_timeouts);
            refresh_subscriber_forward_permission(track_name);
            const std::vector<std::uint8_t> response =
                encode_live_request_ok_message(draft_version,
                                               update.request_id,
                                               track_name,
                                               largest_object_by_track);
            const TransportStatus response_status = transport_.write_stream(
                response_stream_id, response, false);
            if (!response_status.ok) {
                return response_status;
            }
            open_failed_fill_stream(transport_,
                                           draft_version,
                                           update.fill_requested, update.request_id,
                                           active_it->second.forward,
                                           largest_object_by_track.contains(track_name));
            return TransportStatus::success();
        };

    const auto process_subscriber_request_updates = [&]() -> TransportStatus {
        return poll_retained_subscribe_request_updates(
            transport_,
            draft_version,
                request_goaways,
            active_subscriptions,
            active_subscription_stream_ids,
            pending_subscription_request_bytes,
            peer_request_ids,
            apply_subscriber_request_update);
    };

    auto process_publish_request_updates = [&]() -> TransportStatus {
        return poll_retained_publish_request_updates(
            transport_,
            draft_version,
                request_goaways,
            published_track_request_ids,
            publish_stream_id_by_request_id_,
            pending_publish_request_bytes,
            terminated_publish_request_ids,
            peer_request_ids,
            [&](const std::string& track_name,
                std::uint64_t request_id,
                std::uint64_t response_stream_id,
                const RequestUpdateMessage& update) -> TransportStatus {
                static_cast<void>(request_id);
                if (update.new_group_request.has_value()) {
                    return protocol_violation(
                        transport_,
                        "REQUEST_UPDATE NEW_GROUP requires negotiated DYNAMIC_GROUPS");
                }
                const auto settings_it =
                    published_track_settings.find(track_name);
                if (settings_it == published_track_settings.end()) {
                    return TransportStatus::failure(
                        "missing settings for draft-18 PUBLISH request");
                }
                const bool renew_peer_stopped_subgroups =
                    request_update_renews_peer_stopped_subgroups(
                        draft_version, settings_it->second, update);
                const bool was_forwarding = settings_it->second.forward != 0;
                apply_request_update(settings_it->second, update);
                // A catalog publication that starts forwarding needs the retained catalog.
                if (track_name == "catalog" && !was_forwarding && settings_it->second.forward != 0) {
                    catalog_subscription_unserved = true;
                }
                if (renew_peer_stopped_subgroups) {
                    sender_by_track[track_name]
                        .renew_peer_stopped_subgroups(transport_);
                }
                published_track_delivery_timeouts.insert_or_assign(
                    track_name, settings_it->second.delivery_timeouts);
                note_delivery_timeouts(
                    transport_, settings_it->second.delivery_timeouts);
                refresh_subscriber_forward_permission(track_name);
                const std::vector<std::uint8_t> response =
                    encode_live_request_ok_message(draft_version,
                                                   update.request_id,
                                                   track_name,
                                                   largest_object_by_track);
                const TransportStatus response_status = transport_.write_stream(
                    response_stream_id, response, false);
                if (!response_status.ok) {
                    return response_status;
                }
                open_failed_fill_stream(transport_,
                                               draft_version,
                                               update.fill_requested, update.request_id,
                                               settings_it->second.forward,
                                               largest_object_by_track.contains(track_name));
                return TransportStatus::success();
            },
            [&](const std::string& track_name, std::uint64_t request_id, bool stopped) -> TransportStatus {
                static_cast<void>(request_id);
                if (!stopped) return TransportStatus::success();
                // The PUBLISH's Forward State no longer counts: forwarding now
                // follows the subscriber's own SUBSCRIBEs only.
                published_track_settings.erase(track_name);
                refresh_subscriber_forward_permission(track_name);
                // The subscriber's STOP_SENDING ends the subscription even when
                // auto-forward would keep an unsubscribed track flowing.
                return cancel_unforwarded_track_subgroups(
                    transport_, false, subscribed_tracks, sender_by_track, track_name);
            });
    };

    if (is_draft22_or_later(draft_version))
        discovery_requests.retain(namespace_stream_id_, 0x06, {}, 0);
    auto process_control_messages = [&]() -> TransportStatus {
        const auto control_status = session_control.poll(transport_, draft_version, peer_control_stream_id_, pending_control_bytes_);
        if (!control_status.ok) return control_status;
        const auto uni_status = peer_unidirectional_streams.poll(transport_, draft_version);
        if (!uni_status.ok) return uni_status;
        const auto retained_status = discovery_requests.poll(transport_, draft_version, peer_request_ids, [&](std::uint64_t subscribe_tracks_request_id) {
            return publish_tracks(subscribe_tracks_request_id);
        }, track_namespace_);
        if (!retained_status.ok) return retained_status;

        TransportStatus update_status = process_publish_request_updates();
        if (!update_status.ok) {
            return update_status;
        }
        update_status = process_subscriber_request_updates();
        if (!update_status.ok) {
            return update_status;
        }
        if (uses_request_streams(draft_version)) {
            while (true) {
                std::uint64_t request_stream_id = 0;
                TransportStatus accept_status =
                    transport_.accept_stream(StreamDirection::kBidirectional,
                                             request_stream_id,
                                             std::chrono::milliseconds(0));
                if (!accept_status.ok) {
                    if (accept_status.message == "timed out waiting for stream data") {
                        break;
                    }
                    return accept_status;
                }
                const TransportStatus priority_status =
                    assign_request_stream_priority(transport_, draft_version, request_stream_id);
                if (!priority_status.ok) {
                    return priority_status;
                }

                std::vector<std::uint8_t> request_bytes;
                std::vector<std::uint8_t> trailing_request_bytes;
                TransportStatus read_status =
                    read_request_stream_message(
                        transport_, request_stream_id, draft_version,
                        subscriber_timeout_, request_bytes,
                        &trailing_request_bytes);
                if (!read_status.ok) {
                    return read_status;
                }
                trace_control_message(request_bytes, draft_version);

                std::size_t request_offset = 0;
                std::uint64_t request_type = 0;
                if (!decode_moqint(request_bytes, request_offset, draft_version, request_type)) {
                    return protocol_violation(transport_, "failed to parse request stream type");
                }
                if (request_type == 0x03) {
                    SubscribeMessage subscribe;
                    if (!decode_subscribe_message(request_bytes, draft_version, subscribe)) {
                        // A request that does not decode is a protocol violation. The draft has no
                        // REQUEST_ERROR code for it, and 0x1 would read as UNAUTHORIZED.
                        return protocol_violation(transport_, "received invalid SUBSCRIBE");
                    }
                    const TransportStatus token_status = authorization_token_status(
                        transport_, subscribe.malformed_authorization_token,
                        subscribe.authorization_token_cache_overflow,
                        subscribe.unknown_authorization_token_alias);
                    if (!token_status.ok) return token_status;
                    if (!namespace_matches(subscribe.track_namespace, track_namespace_)) {
                        TransportStatus write_status =
                            transport_.write_stream(request_stream_id,
                                                    encode_request_error_message(
                                                        draft_version, subscribe.request_id,
                                                        does_not_exist_request_error_code(draft_version), 0,
                                                        "track does not exist"),
                                                    true);
                        return write_status.ok ? TransportStatus::failure("peer requested unsupported track namespace")
                                               : write_status;
                    }
                    TransportStatus subscribe_status = end_cancelled_subscriptions();
                    if (subscribe_status.ok) {
                        subscribe_status = accept_subscribe(subscribe, request_stream_id);
                    }
                    if (!subscribe_status.ok) {
                        return subscribe_status;
                    }
                    pending_subscription_request_bytes.insert_or_assign(
                        subscribe.request_id,
                        std::move(trailing_request_bytes));
                    const TransportStatus retained_update_status =
                        process_subscriber_request_updates();
                    if (!retained_update_status.ok) {
                        return retained_update_status;
                    }
                    continue;
                }
                if (request_type == 0x50) {
                    SubscribeNamespaceMessage subscribe_namespace;
                    if (!decode_subscribe_namespace_message(request_bytes, draft_version, subscribe_namespace)) {
                        // A request that does not decode is a protocol violation. The draft has no
                        // REQUEST_ERROR code for it, and 0x1 would read as UNAUTHORIZED.
                        return protocol_violation(transport_, "received invalid SUBSCRIBE_NAMESPACE");
                    }
                    const TransportStatus token_status = authorization_token_status(
                        transport_, subscribe_namespace.malformed_authorization_token,
                        subscribe_namespace.authorization_token_cache_overflow,
                        subscribe_namespace.unknown_authorization_token_alias);
                    if (!token_status.ok) return token_status;
                    const TransportStatus request_id_status =
                        peer_request_ids.validate(
                            transport_, subscribe_namespace.request_id);
                    if (!request_id_status.ok) {
                        return request_id_status;
                    }
                    const bool overlaps_established_namespace = draft_version == DraftVersion::kDraft22
                        ? discovery_requests.overlaps_namespaces(subscribe_namespace.track_namespace_prefix) : std::any_of(
                        established_namespace_prefixes.begin(), established_namespace_prefixes.end(),
                        [&](const std::vector<std::string>& established_prefix) {
                            return namespace_prefixes_overlap(
                                subscribe_namespace.track_namespace_prefix, established_prefix);
                        });
                    // Draft-23 allows overlapping namespace subscriptions (§4.2).
                    if (overlaps_established_namespace && !is_draft23_or_later(draft_version)) {
                        const TransportStatus overlap_status = transport_.write_stream(
                            request_stream_id,
                            encode_request_error_message(draft_version,
                                                         subscribe_namespace.request_id,
                                                         0x30, 0, "namespace prefix overlap"),
                            true);
                        if (!overlap_status.ok) return overlap_status;
                        continue;
                    }
                    if (!namespace_prefix_matches(subscribe_namespace.track_namespace_prefix, track_namespace_, draft_version == DraftVersion::kDraft16)) {
                        TransportStatus write_status =
                            transport_.write_stream(request_stream_id,
                                                    encode_request_error_message(
                                                        draft_version, subscribe_namespace.request_id,
                                                        does_not_exist_request_error_code(draft_version), 0,
                                                        "unsupported namespace prefix"),
                                                    true);
                        return write_status.ok ? TransportStatus::failure("peer requested unsupported namespace prefix")
                                               : write_status;
                    }
                    TransportStatus write_status =
                        transport_.write_stream(request_stream_id,
                                                encode_request_ok_message(draft_version, subscribe_namespace.request_id),
                                                false);
                    if (!write_status.ok) {
                        return write_status;
                    }
                    const auto notification_status = discovery_requests.notify_namespace(
                        transport_, draft_version, request_stream_id, subscribe_namespace.track_namespace_prefix, track_namespace_);
                    if (!notification_status.ok) return notification_status;
                    discovery_requests.retain(request_stream_id, 0x50,
                        subscribe_namespace.track_namespace_prefix, 0, std::move(trailing_request_bytes));
                    established_namespace_prefixes.push_back(
                        std::move(subscribe_namespace.track_namespace_prefix));
                    continue;
                }

                if (request_type == 0x16 && fetch_window.enabled()) {
                    if (const auto media_status = start_media_fetch(request_stream_id, request_bytes)) {
                        if (!media_status->ok) return *media_status;
                        continue;
                    }
                }
                if (is_draft18_or_later(draft_version) &&
                    (request_type == 0x16 || request_type == 0x0d)) {
                    const auto response_status = serve_track_status_or_fetch(
                        transport_, draft_version, request_type, request_stream_id, request_bytes, peer_request_ids,
                        track_namespace_,
                        [&](const std::string& name) -> std::optional<LargestObject> {
                            if (!alias_by_track.contains(name)) return std::nullopt;
                            return subscribe_ok_largest(draft_version, name,
                                                        live_largest_object(largest_object_by_track, name), false);
                        },
                        joinable_subscriptions,
                        [&]() -> std::vector<CatalogFetchObject> {
                            std::vector<CatalogFetchObject> out;
                            for (const auto& object : retained_catalog_objects()) {
                                out.push_back(CatalogFetchObject{object.group_id, object.object_id,
                                                                 {object.payload.begin(), object.payload.end()},
                                                                 track_properties_.effective("catalog")});
                            }
                            return out;
                        },
                        track_properties_);
                    if (!response_status.ok) return response_status;
                    continue;
                }

                if (const auto refused = refuse_publish_namespace(transport_, draft_version, request_type, request_stream_id,
                                                                  request_bytes, peer_request_ids)) {
                    if (!refused->ok) return *refused;
                    continue;  // a PUBLISH_NAMESPACE, refused: the session goes on
                }
                SubscribeTracksMessage subscribe_tracks;
                if (request_type != 0x51 ||
                    !decode_subscribe_tracks_message(request_bytes, draft_version, subscribe_tracks)) {
                    TransportStatus write_status =
                        transport_.write_stream(request_stream_id,
                                                encode_request_error_message(
                                                    draft_version, 0, 0x1, 0, "unsupported request stream"),
                                                true);
                    return write_status.ok ? unsupported_request_violation(transport_, draft_version, request_type,
                                                                           request_bytes,
                                                                           "received unsupported request stream")
                                           : write_status;
                }
                const TransportStatus token_status = authorization_token_status(
                    transport_, subscribe_tracks.malformed_authorization_token,
                    subscribe_tracks.authorization_token_cache_overflow,
                        subscribe_tracks.unknown_authorization_token_alias);
                if (!token_status.ok) return token_status;
                const TransportStatus request_id_status =
                    peer_request_ids.validate(transport_,
                                              subscribe_tracks.request_id);
                if (!request_id_status.ok) {
                    return request_id_status;
                }
                if (is_draft22_or_later(draft_version) && discovery_requests.overlaps_tracks(subscribe_tracks.track_namespace_prefix)) {
                    const auto overlap_status = transport_.write_stream(request_stream_id,
                        encode_request_error_message(draft_version, subscribe_tracks.request_id,
                                                     subscribe_tracks_overlap_error_code(draft_version), 0,
                                                     "track prefix overlap"), true);
                    if (!overlap_status.ok) return overlap_status;
                    continue;
                }
                if (!namespace_prefix_matches(subscribe_tracks.track_namespace_prefix, track_namespace_, draft_version == DraftVersion::kDraft16)) {
                    TransportStatus write_status =
                        transport_.write_stream(request_stream_id,
                                                encode_request_error_message(
                                                    draft_version, 0,
                                                    does_not_exist_request_error_code(draft_version), 0,
                                                    "unsupported namespace prefix"),
                                                true);
                    return write_status.ok ? TransportStatus::failure("peer requested unsupported namespace prefix")
                                           : write_status;
                }
                if (declines_subscribe_tracks_filter(draft_version, subscribe_tracks)) {
                    const TransportStatus decline_status =
                        transport_.write_stream(request_stream_id,
                                                encode_request_error_message(
                                                    draft_version, subscribe_tracks.request_id,
                                                    subscribe_tracks.has_unnegotiated_range_filter
                                                        ? kRequestErrorInvalidFilter
                                                        : kRequestErrorNotSupported,
                                                    0,
                                                    kSubscribeTracksFilterUnsupported),
                                                true);
                    if (!decline_status.ok) {
                        return decline_status;
                    }
                    continue;
                }
                TransportStatus write_status =
                    transport_.write_stream(request_stream_id,
                                            encode_request_ok_message(draft_version, subscribe_tracks.request_id),
                                            false);
                if (!write_status.ok) {
                    return write_status;
                }
                discovery_requests.retain(request_stream_id, 0x51,
                    subscribe_tracks.track_namespace_prefix, subscribe_tracks.forward, std::move(trailing_request_bytes),
                    subscribe_tracks.request_id, subscribe_tracks.forward != 0);
                if (subscribe_tracks.forward == 0) {
                    continue;
                }
                TransportStatus publish_status = publish_tracks(subscribe_tracks.request_id);
                if (!publish_status.ok) {
                    return publish_status;
                }
            }
        }

        std::size_t message_size = 0;
        if (const auto length_status = check_control_message_length(transport_, draft_version, pending_control_bytes_);
            !length_status.ok) return length_status;
        while (next_control_message(pending_control_bytes_, draft_version, message_size)) {
            const std::vector<std::uint8_t> message_bytes(
                pending_control_bytes_.begin(),
                pending_control_bytes_.begin() + static_cast<std::ptrdiff_t>(message_size));
            std::size_t offset = 0;
            std::uint64_t message_type = 0;
            if (!decode_moqint(message_bytes, offset, draft_version, message_type)) {
                return protocol_violation(transport_, "failed to parse control request type");
            }
            trace_control_message(message_bytes, draft_version);
            if (is_draft18_or_later(draft_version) && message_type != 0x10 && message_type != 0x02 &&
                message_type != 0x03 && message_type != 0x06 && message_type != 0x50 &&
                message_type != 0x16 && message_type != 0x1d && message_type != 0x51) {
                return session_violation(transport_, draft_version, kUnexpectedMessageErrorCode, "unknown control message");
            }

            if (is_draft16_unsupported_request(draft_version, message_type)) {
                const TransportStatus rejected = reject_draft16_unsupported_request(
                    transport_, control_stream_id_, message_bytes, peer_request_ids);
                if (!rejected.ok) return rejected;
                pending_control_bytes_.erase(
                    pending_control_bytes_.begin(),
                    pending_control_bytes_.begin() + static_cast<std::ptrdiff_t>(message_size));
                continue;
            }

            if ((is_draft18_or_later(draft_version) &&
                 message_type == 0x02) ||
                (uses_request_streams(draft_version) &&
                 (message_type == 0x03 || message_type == 0x06 ||
                  message_type == 0x50 || message_type == 0x16 ||
                  message_type == 0x1d || message_type == 0x51))) {
                return session_violation(transport_, draft_version, kUnexpectedMessageErrorCode,
                                                  "draft-18 request message received on control stream");
            }
            if (message_type == 0x02 &&
                draft_version == DraftVersion::kDraft16) {
                const TransportStatus request_update_status =
                    process_draft16_control_request_update(
                        transport_,
                        message_bytes,
                        control_stream_id_,
                        peer_request_ids,
                        apply_subscriber_request_update);
                if (!request_update_status.ok) {
                    return request_update_status;
                }
            } else if (message_type == 0x03) {
                SubscribeMessage subscribe;
                if (!decode_subscribe_message(message_bytes, draft_version, subscribe)) {
                    return protocol_violation(transport_, "received invalid SUBSCRIBE");
                }
                if (!namespace_matches(subscribe.track_namespace, track_namespace_)) {
                    return TransportStatus::failure("peer requested unsupported track namespace");
                }
                TransportStatus subscribe_status = accept_subscribe(subscribe, control_stream_id_);
                if (!subscribe_status.ok) {
                    return subscribe_status;
                }
            } else if (message_type == 0x0a) {
                std::uint64_t unsubscribe_request_id = 0;
                if (!decode_unsubscribe_message(message_bytes, draft_version, unsubscribe_request_id)) {
                    return protocol_violation(transport_, "received invalid UNSUBSCRIBE");
                }
                const TransportStatus unsubscribe_status = end_subscription(unsubscribe_request_id);
                if (!unsubscribe_status.ok) {
                    return unsubscribe_status;
                }
            } else if (message_type == 0x11) {
                SubscribeNamespaceMessage subscribe_namespace;
                if (decode_subscribe_namespace_message(message_bytes, draft_version, subscribe_namespace)) {
                    const TransportStatus request_id_status =
                        peer_request_ids.validate(
                            transport_, subscribe_namespace.request_id);
                    if (!request_id_status.ok) {
                        return request_id_status;
                    }
                    if (!namespace_prefix_matches(subscribe_namespace.track_namespace_prefix, track_namespace_, draft_version == DraftVersion::kDraft16)) {
                        return TransportStatus::failure("peer requested unsupported namespace prefix");
                    }
                    TransportStatus write_status =
                        transport_.write_stream(control_stream_id_,
                                                encode_subscribe_namespace_ok_message(
                                                    draft_version, subscribe_namespace.request_id),
                                                false);
                    if (!write_status.ok) {
                        return write_status;
                    }
                }
            }

            pending_control_bytes_.erase(
                pending_control_bytes_.begin(),
                pending_control_bytes_.begin() + static_cast<std::ptrdiff_t>(message_size));
        }
        return TransportStatus::success();
    };

    bool source_eof = false;
    bool control_fin = false;
    // Set when the publish loop ends. From then on, a write that would block
    // no longer serves control messages: a subscription accepted during the
    // final flush would never get its PUBLISH_DONE.
    bool loop_ended = false;
    bool awaiting_source_catalog =
        source.catalog_mode == openmoq::publisher::LiveCatalogMode::kSourceObject;
    std::optional<std::chrono::steady_clock::time_point> object_pacing_start;
    std::optional<std::uint64_t> object_first_media_time_us;
    std::map<std::string, std::uint64_t> last_group_id_by_track;
    std::set<std::string> loc_waiting_for_group;
    bool live_object_catalog_sent = !alias_by_track.contains("catalog");
    std::optional<openmoq::publisher::LiveObject> retained_source_catalog;
    // Every source catalog Object of the latest catalog Group, for a new
    // catalog subscription.
    std::vector<openmoq::publisher::LiveObject> retained_catalog_group;
    // Added to each source catalog Group ID: the Groups this publisher
    // inserted for late catalog subscribers (see send_retained_catalog).
    std::size_t catalog_group_offset = 0;
    // The source's MSF 11.3 closing catalog, held back until the media
    // tracks are done (see the post-loop flush).
    std::optional<openmoq::publisher::LiveObject> closing_catalog;
    const bool has_media_tracks = std::any_of(alias_by_track.begin(), alias_by_track.end(),
                                              [](const auto& entry) { return entry.first != "catalog"; });
    const auto has_media_subscription = [&]() {
        return std::any_of(subscribed_tracks.begin(), subscribed_tracks.end(),
                           [](const std::string& track_name) { return track_name != "catalog"; });
    };
    const auto catalog_subscription_count = [&]() {
        return static_cast<std::size_t>(std::count_if(
            active_subscriptions.begin(),
            active_subscriptions.end(),
            [](const auto& entry) { return entry.second.track_name == "catalog"; }));
    };
    // Runs between two attempts of a write or FIN that would block: the stop
    // check, the stream events and, until the loop ends, the control
    // messages. Fails, ending the retries, on stop or, until the loop ends,
    // on a control stream FIN: the final flush still finishes every stream.
    const auto interrupted = [&]() {
        return stop_requested_.load(std::memory_order_acquire) || (control_fin && !loop_ended);
    };
    const auto serve_while_blocked = [&]() -> TransportStatus {
        TransportStatus control_status = interrupted() ? TransportStatus::success() : dispatch_stream_events();
        if (control_status.ok && !interrupted() && !loop_ended) {
            control_status = append_control_stream_bytes_nonblocking(
                transport_, control_read_stream_id, pending_control_bytes_, &control_fin);
            if (control_status.ok) {
                control_status = process_control_messages();
            }
        }
        if (control_status.ok && interrupted()) {
            return TransportStatus::failure("live publish stopped while a write would block");
        }
        return control_status;
    };
    const auto finish_live_group = [&](SubgroupSenderState& sender,
                                       const DeliveryTimeouts& delivery_timeouts) -> TransportStatus {
        bool first_attempt = true;
        return sender.finish_group(transport_, draft_version, delivery_timeouts, now_function_, [&]() {
            if (first_attempt) {
                first_attempt = false;
                return TransportStatus::success();
            }
            return serve_while_blocked();
        });
    };
    // Applies a track change from the source (see LiveObject::adds_track).
    const auto apply_track_change = [&](const openmoq::publisher::LiveObject& change) -> TransportStatus {
        const std::string& name = change.track_name;
        if (source.catalog_mode != openmoq::publisher::LiveCatalogMode::kSourceObject) {
            return TransportStatus::failure("adding or ending a track requires a source-owned catalog");
        }
        if (name == "catalog") {
            return TransportStatus::failure("the catalog track cannot be added or ended");
        }
        if (change.adds_track.has_value() && change.ends_track) {
            return TransportStatus::failure("a live object cannot add and end a track: " + name);
        }
        if (change.adds_track.has_value()) {
            const auto& track = *change.adds_track;
            if (name.empty() || track.track_name != name) {
                return TransportStatus::failure("added track name does not match its live object: " + name);
            }
            if (track.packaging == openmoq::publisher::LivePackaging::kLoc ||
                track.packaging == openmoq::publisher::LivePackaging::kLocmaf) {
                return TransportStatus::failure("LOC/LOCMAF cannot transform a source-owned catalog");
            }
            if (alias_by_track.contains(name) || ended_tracks.contains(name)) {
                return TransportStatus::failure("live object adds a track name already used: " + name);
            }
            const std::uint64_t alias = next_alias++;
            alias_by_track.emplace(name, alias);
            track_properties_.assign(name, live_track_kind(track));
            if (!uses_request_streams(draft_version)) {
                return preannounce_tracks_ ? preannounce_track(name, alias) : TransportStatus::success();
            }
            // Before the first publish_tracks() the loop over alias_by_track
            // covers this track.
            // A track added later is announced as the others were.
            return published_track_request_ids.empty()
                       ? TransportStatus::success()
                       : publish_one_track(name, alias, published_for_subscribe_tracks,
                                           preannounce_paused && !published_for_subscribe_tracks);
        }

        if (!alias_by_track.contains(name)) {
            return TransportStatus::failure(ended_tracks.contains(name)
                                                ? "live object ends a track already ended: " + name
                                                : "live object ends unknown track: " + name);
        }
        const auto sender_it = sender_by_track.find(name);
        if (sender_it != sender_by_track.end()) {
            const TransportStatus finish_status = finish_live_group(sender_it->second, effective_delivery_timeouts(name));
            if (!finish_status.ok) {
                return finish_status;
            }
        }
        const std::uint64_t stream_count = sender_it != sender_by_track.end() ? sender_it->second.stream_count() : 0;
        for (auto it = active_subscriptions.begin(); it != active_subscriptions.end();) {
            if (it->second.track_name != name) {
                ++it;
                continue;
            }
            const std::uint64_t request_id = it->first;
            const auto stream_it = active_subscription_stream_ids.find(request_id);
            const std::uint64_t response_stream_id =
                uses_request_streams(draft_version) && stream_it != active_subscription_stream_ids.end()
                    ? stream_it->second
                    : control_stream_id_;
            const TransportStatus done_status = transport_.write_stream(
                response_stream_id, encode_publish_done_message(draft_version, request_id, stream_count), false);
            if (!done_status.ok) {
                return done_status;
            }
            active_subscription_stream_ids.erase(request_id);
            joinable_subscriptions.erase(request_id);
            joining_location_by_request.erase(request_id);
            it = active_subscriptions.erase(it);
        }
        const auto published_it = published_track_request_ids.find(name);
        if (published_it != published_track_request_ids.end() &&
            !terminated_publish_request_ids.contains(published_it->second)) {
            const TransportStatus done_status = write_publish_done_for_request(
                transport_, draft_version, control_stream_id_, publish_stream_id_by_request_id_,
                published_it->second, stream_count);
            if (!done_status.ok) {
                return done_status;
            }
            publish_stream_id_by_request_id_.erase(published_it->second);
            terminated_publish_request_ids.insert(published_it->second);
        }
        subscribed_tracks.erase(name);
        alias_by_track.erase(name);
        ended_tracks.insert(name);
        if (fetch_window.enabled()) ended_retained_tracks.insert(name);
        return TransportStatus::success();
    };
    // Sends one source catalog Object on the given sender.
    const auto send_catalog_object = [&](SubgroupSenderState& sender,
                                         const openmoq::publisher::LiveObject& catalog,
                                         bool final_in_subgroup,
                                         bool& object_published) -> TransportStatus {
        const auto alias_it = alias_by_track.find("catalog");
        const openmoq::publisher::CmsfObject object{
            .kind = openmoq::publisher::CmsfObjectKind::kInitialization,
            .track_name = catalog.track_name,
            .group_id = catalog.group_id,
            .subgroup_id = catalog.subgroup_id,
            .object_id = catalog.object_id,
            .media_time_us = catalog.media_time_us,
            .media_duration_us = catalog.media_duration_us,
            .payload = {},
            .owned_payload = catalog.payload,
            .properties = catalog.properties,
        };
        const TransportStatus send_status = sender.serve(
            transport_,
            draft_version,
            alias_it->second,
            next_send_seq(),
            object,
            catalog.subgroup_contains_group_largest,
            final_in_subgroup,
            std::span<const std::uint8_t>(catalog.payload),
            effective_delivery_timeouts("catalog"),
            now_function_,
            &object_published,
            {.subscriber = subscriber_priority_for_track(
                 active_subscriptions, "catalog"),
             .publisher = track_properties_.effective("catalog")},
            serve_while_blocked);
        if (send_status.ok && object_published) {
            record_published_object("catalog",
                                    static_cast<std::uint64_t>(catalog.group_id),
                                    static_cast<std::uint64_t>(catalog.object_id),
                                    catalog.payload.size());
            // The catalog's Largest Object is the largest one sent, as in
            // publish_live(): a subscriber answered before the catalog went
            // out starts at {0, 0} and gets it at its own Location.
            note_largest_live_object(largest_object_by_track, "catalog", catalog.group_id, catalog.object_id);
            std::lock_guard<std::mutex> lock(last_catalog_object_mutex_);
            retain_sent_catalog_locked(openmoq::publisher::CatalogObject{
                .group_id = static_cast<std::uint64_t>(catalog.group_id),
                .object_id = static_cast<std::uint64_t>(catalog.object_id),
                .subgroup_id = catalog.subgroup_id,
                .payload = std::string(catalog.payload.begin(), catalog.payload.end()),
            });
        }
        return send_status;
    };
    // Whether a catalog SUBSCRIBE, or a catalog publication that forwards, is
    // there to be sent a new source catalog.
    const auto catalog_wanted = [&]() {
        const auto publication = published_track_settings.find("catalog");
        return catalog_subscription_count() != 0 ||
               (publication != published_track_settings.end() && publication->second.forward != 0);
    };
    const auto send_retained_catalog = [&]() -> TransportStatus {
        if (!retained_source_catalog.has_value()) {
            return TransportStatus::success();
        }
        const bool new_subscription = catalog_subscription_unserved;
        const bool should_send =
            (auto_forward_ &&
             (!uses_request_streams(draft_version) || subscribed_tracks.contains("catalog")) &&
             (!live_object_catalog_sent || new_subscription)) ||
            (!auto_forward_ && new_subscription);
        if (!should_send) {
            return TransportStatus::success();
        }

        // A subscription accepted while the write below would block is served
        // on the next call.
        catalog_subscription_unserved = false;
        const auto& catalog = *retained_source_catalog;
        auto& catalog_sender = sender_by_track["catalog"];
        if (!live_object_catalog_sent && !catalog_sender.subgroup_closed(catalog.group_id, catalog.subgroup_id)) {
            bool object_published = false;
            const TransportStatus send_status =
                send_catalog_object(catalog_sender, catalog, catalog.final_in_subgroup, object_published);
            if (!send_status.ok) {
                return send_status;
            }
        } else {
            // A subscriber that missed the catalog Group gets it in a new
            // Group, as in publish_live(). Its SUBSCRIBE_OK reported Largest
            // Object, so a Largest Object or Next Object filter excludes the
            // Group's own Locations, and "A publisher MUST NOT send objects
            // from outside the requested range" (draft 18 section 5.1.2,
            // draft 22 section 3.3.1). A relay that caches the Group also
            // forwards a new one. Later source catalog Objects move up with
            // it. The Group is skipped when no catalog subscription's filter
            // includes it (an Absolute Start after it, or an end before it),
            // because the track's streams are shared by every catalog
            // subscription.
            const auto largest_sent = live_largest_object(largest_object_by_track, "catalog");
            const std::size_t group_id =
                std::max(catalog.group_id, largest_sent ? largest_sent->first : std::size_t{0}) + 1;
            openmoq::publisher::CmsfObject probe;
            probe.group_id = group_id;
            const auto publication = published_track_settings.find("catalog");
            const bool resend_wanted =
                std::any_of(active_subscriptions.begin(), active_subscriptions.end(), [&](const auto& entry) {
                    return entry.second.track_name == "catalog" && object_matches_filter(probe, entry.second);
                }) ||
                (publication != published_track_settings.end() && publication->second.forward != 0 &&
                 object_matches_filter(probe, publication->second));
            if (resend_wanted) {
                // The earlier Group gets no more Objects: end its streams.
                const TransportStatus finish_status =
                    finish_live_group(catalog_sender, effective_delivery_timeouts("catalog"));
                if (!finish_status.ok) {
                    return finish_status;
                }
                catalog_group_offset += group_id - catalog.group_id;
                retained_source_catalog->group_id = group_id;
                for (auto& object : retained_catalog_group) {
                    object.group_id = group_id;
                }
                for (std::size_t index = 0; index < retained_catalog_group.size(); ++index) {
                    const auto& object = retained_catalog_group[index];
                    bool object_published = false;
                    const TransportStatus send_status = send_catalog_object(
                        catalog_sender, object, index + 1 == retained_catalog_group.size() && object.final_in_subgroup,
                        object_published);
                    if (!send_status.ok) {
                        return send_status;
                    }
                    if (!object_published) {
                        break;
                    }
                }
            }
        }
        live_object_catalog_sent = true;
        return TransportStatus::success();
    };
    const auto await_subscribe_deadline = std::chrono::steady_clock::now() + subscriber_timeout_;
    // Set once a subscription first forwards a media track (any track for a
    // catalog-only source). Until then the loop waits for it, bounded by
    // subscriber_timeout_, without reading the source; with
    // await_subscriber_indefinitely_ it has no bound and drains the source.
    // From then on the source is always read: Objects without a subscriber
    // are dropped, and the end of the source ends the publish.
    bool media_subscribed_once = false;
    while (!source_eof) {
        status = dispatch_stream_events();
        if (!status.ok) {
            return status;
        }
        if (stop_requested_.load(std::memory_order_acquire)) {
            break;
        }
        status = process_control_messages();
        if (!status.ok) {
            return status;
        }
        if (fetch_window.enabled()) {
            // A FETCH accepted above may already be cancelled: its
            // STOP_SENDING can arrive with it.
            cancel_stopped_media_fetches();
            pump_media_fetches();
            release_ended_tracks();
        }
        counters_->set_active_subscriptions(active_subscriptions.size());
        // As the gates below: without request streams an auto-forwarded
        // publish sends every track once the catalog is out; otherwise a
        // track goes out while it is in subscribed_tracks.
        counters_->set_tracks_forwarding(
            auto_forward_ && !uses_request_streams(draft_version)
                ? (live_object_catalog_sent ? alias_by_track.size() : 0)
                : subscribed_tracks.size());

        std::vector<std::uint8_t> chunk;
        bool read_fin = false;
        const bool requires_forward_permission =
            !auto_forward_ || uses_request_streams(draft_version);
        const bool waiting_for_first_subscription =
            requires_forward_permission && active_subscriptions.empty() && subscribed_tracks.empty();
        const bool waiting_for_media_subscription =
            requires_forward_permission && live_object_catalog_sent && has_media_tracks && !has_media_subscription();
        const bool waiting_for_required_subscription =
            !media_subscribed_once && (waiting_for_first_subscription || waiting_for_media_subscription);
        // An unlimited wait drains the source, so it polls without blocking.
        const auto read_timeout = waiting_for_required_subscription && !await_subscriber_indefinitely_ &&
                                          !uses_request_streams(draft_version)
                                      ? subscriber_timeout_
                                      : std::chrono::milliseconds(0);
        const TransportStatus read_status =
            transport_.read_stream(control_read_stream_id, chunk, read_fin, read_timeout);
        if (read_status.ok) {
            pending_control_bytes_.insert(pending_control_bytes_.end(), chunk.begin(), chunk.end());
            control_fin = read_fin;
        } else if (read_status.message == "timed out waiting for stream data" ||
                   read_status.message == "no queued read for stream") {
            if (waiting_for_required_subscription && !await_subscriber_indefinitely_ &&
                std::chrono::steady_clock::now() >= await_subscribe_deadline) {
                break;
            }
        } else {
            return read_status;
        }

        if (stop_requested_.load(std::memory_order_acquire)) {
            break;
        }

        status = process_control_messages();
        if (!status.ok) {
            return status;
        }
        status = send_retained_catalog();
        if (!status.ok) {
            if (interrupted()) {
                break;
            }
            return status;
        }
        if (control_fin) {
            break;
        }

        media_subscribed_once =
            media_subscribed_once || has_media_subscription() || (!has_media_tracks && !subscribed_tracks.empty());
        if (!media_subscribed_once && !await_subscriber_indefinitely_ && requires_forward_permission &&
            (subscribed_tracks.empty() || (live_object_catalog_sent && has_media_tracks))) {
            // Request-stream drafts poll without blocking; do not spin.
            if (read_timeout == std::chrono::milliseconds(0)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            continue;
        }

        std::optional<openmoq::publisher::LiveObject> next;
        try {
            next = source.next_object();
        } catch (const std::runtime_error& error) {
            // A catalog-build refusal (e.g. a protected track with no pssh
            // anywhere in the init segment, per CMSF 4.1.2) throws from
            // inside next_object() rather than returning nullopt. Return a
            // failure status instead of letting it unwind past this
            // function: the caller (Publisher::publish_live_objects in
            // publisher_api.cpp) only runs its normal teardown -- close(0) +
            // clear_active_session(), which populates stats_.last_error and
            // closes the MOQT session cleanly -- when publish_live_objects()
            // returns rather than throws.
            return TransportStatus::failure(
                std::string("live object source failed: ") + error.what());
        }
        if (!next.has_value()) {
            // A live source with a liveness predicate distinguishes a transient
            // media gap (keep polling, keep servicing control) from real EOF.
            if (source.is_finished && !source.is_finished()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            if (awaiting_source_catalog) {
                return TransportStatus::failure(
                    "source-catalog mode ended before producing its catalog object");
            }
            source_eof = true;
            break;
        }
        if (awaiting_source_catalog) {
            if (next->track_name != "catalog") {
                return TransportStatus::failure(
                    "source-catalog mode requires the first object to be the catalog");
            }
            if (next->payload.empty()) {
                return TransportStatus::failure(
                    "source-catalog mode requires a non-empty catalog object");
            }
            awaiting_source_catalog = false;
        }
        if (next->adds_track.has_value() || next->ends_track) {
            status = apply_track_change(*next);
            if (!status.ok) {
                if (interrupted()) {
                    break;
                }
                return status;
            }
            continue;
        }
        const auto alias_it = alias_by_track.find(next->track_name);
        if (alias_it == alias_by_track.end()) {
            return TransportStatus::failure(ended_tracks.contains(next->track_name)
                                                ? "live object for an ended track: " + next->track_name
                                                : "live object references unknown track: " + next->track_name);
        }
        if (next->track_name == "catalog") {
            // Its Largest Object is noted when it is sent.
            next->group_id += catalog_group_offset;
        } else {
            note_largest_live_object(largest_object_by_track,
                                     next->track_name,
                                     next->group_id,
                                     next->object_id);
        }
        if (next->ends_broadcast) {
            if (next->track_name != "catalog") {
                return TransportStatus::failure(
                    "ends_broadcast is only valid on the catalog track: " + next->track_name);
            }
            closing_catalog = std::move(*next);
            // The closing catalog must be the source's last object; fail on
            // one more rather than drop it silently.
            try {
                next = source.next_object();
            } catch (const std::runtime_error& error) {
                return TransportStatus::failure(
                    std::string("live object source failed: ") + error.what());
            }
            if (next.has_value()) {
                return TransportStatus::failure(
                    "live object after ends_broadcast on track: " + next->track_name);
            }
            source_eof = true;
            break;
        }
        if (next->track_name == "catalog") {
            if (!retained_catalog_group.empty() && retained_catalog_group.front().group_id != next->group_id) {
                retained_catalog_group.clear();
            }
            retained_catalog_group.push_back(*next);
            retained_source_catalog = std::move(*next);
            if (is_draft22_or_later(draft_version)) {
                live_object_catalog_sent = false;
                catalog_subscription_unserved = catalog_wanted();
            }
            status = send_retained_catalog();
            if (!status.ok) {
                if (interrupted()) {
                    break;
                }
                return status;
            }
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }
        // Every media Object the source produces is kept for FETCH, whether
        // or not it goes out live: a relay that lost one, or a subscriber
        // that joins late, fetches it from here.
        if (fetch_window.enabled()) {
            if (next->follows_loss) {
                fetch_window.lost_before(next->track_name, static_cast<std::uint64_t>(next->group_id),
                                         static_cast<std::uint64_t>(next->object_id));
            }
            fetch_window.retain(next->track_name,
                                RetainedObject{
                                    .group_id = static_cast<std::uint64_t>(next->group_id),
                                    .subgroup_id = next->subgroup_id,
                                    .object_id = static_cast<std::uint64_t>(next->object_id),
                                    .publisher_priority = track_properties_.effective(next->track_name),
                                    .properties = next->properties,
                                    .payload = next->payload,
                                },
                                now_function_());
        }
        if (auto_forward_ && !live_object_catalog_sent) {
            if (loc_tracks.contains(next->track_name)) loc_waiting_for_group.insert(next->track_name);
            counters_->record_skipped(next->track_name, SkipReason::kNoSubscription);
            continue;
        }
        if (auto_forward_ && uses_request_streams(draft_version) &&
            !subscribed_tracks.contains(next->track_name)) {
            if (loc_tracks.contains(next->track_name)) loc_waiting_for_group.insert(next->track_name);
            counters_->record_skipped(next->track_name, SkipReason::kNoSubscription);
            continue;
        }
        if (!auto_forward_ && !subscribed_tracks.contains(next->track_name)) {
            if (loc_tracks.contains(next->track_name)) loc_waiting_for_group.insert(next->track_name);
            counters_->record_skipped(next->track_name, SkipReason::kNoSubscription);
            continue;
        }

        if (loc_tracks.contains(next->track_name)) {
            if (next->object_id != 0) {
                const auto delivered = last_group_id_by_track.find(next->track_name);
                if (loc_waiting_for_group.contains(next->track_name) || delivered == last_group_id_by_track.end() || delivered->second != next->group_id) {
                    counters_->record_skipped(next->track_name, SkipReason::kOther);
                    continue;
                }
            }
            if (next->object_id == 0) loc_waiting_for_group.erase(next->track_name);
            if (next->subgroup_id != 0) return TransportStatus::failure("LOC requires subgroup zero");
            bool timestamp = false;
            bool timescale = false;
            bool independent = false;
            bool config_present = false;
            const auto metadata = std::find_if(source.tracks.begin(), source.tracks.end(), [&](const auto& track) {
                return track.track_name == next->track_name;
            });
            const bool video = metadata->media_type == openmoq::publisher::LiveMediaType::kVideo;
            try {
                openmoq::publisher::serialize_object_properties(next->properties);
                for (const auto& property : next->properties) {
                    if (property.id == 0x10) timestamp = true;
                    if (property.id == 0x08) timescale = std::get<std::uint64_t>(property.value) != 0;
                    if (property.id == 0x09) {
                        const auto& bytes = std::get<std::vector<std::uint8_t>>(property.value);
                        if (bytes.empty() || bytes.size() > 4) throw std::invalid_argument("LOC frame marking must contain 1-4 bytes");
                        independent = (bytes[0] & 0x20) != 0;
                    }
                    if (property.id == 0x0d || property.id == 0x0f) {
                        if (property.id != (video ? 0x0d : 0x0f) ||
                            std::get<std::vector<std::uint8_t>>(property.value) != metadata->init_data) {
                            throw std::invalid_argument("LOC object configuration differs from announced track");
                        }
                        config_present = true;
                    }
                    if (property.id == 0x11) {
                        // serialize_object_properties above already rejected a duplicate 0x11,
                        // and the track codec was checked as UTF-8 at declaration.
                        const auto& bytes = std::get<std::vector<std::uint8_t>>(property.value);
                        if (std::string(bytes.begin(), bytes.end()) != metadata->codec) {
                            throw std::invalid_argument("LOC object codec string differs from announced track");
                        }
                    }
                }
            } catch (const std::exception& error) {
                return TransportStatus::failure(error.what());
            }
            if (!timestamp || !timescale) return TransportStatus::failure("LOC objects require Timestamp and nonzero Timescale");
            // Codecs without a description (VP9) announce no init data and carry no config property.
            if (next->object_id == 0 && ((!config_present && !metadata->init_data.empty()) || (video && !independent))) {
                return TransportStatus::failure("LOC group start requires matching configuration and independent video frame marking");
            }
            next->final_in_subgroup = false;
        }

        if (locmaf_tracks.contains(next->track_name)) {
            if (next->subgroup_id != 0) {
                return TransportStatus::failure("LOCMAF requires a single subgroup (zero) per group");
            }
            next->final_in_subgroup = false;
        }

        const openmoq::publisher::CmsfObject object{
            .kind = openmoq::publisher::CmsfObjectKind::kMedia,
            .track_name = next->track_name,
            .group_id = next->group_id,
            .subgroup_id = next->subgroup_id,
            .object_id = next->object_id,
            .media_time_us = next->media_time_us,
            .media_duration_us = next->media_duration_us,
            .payload = {},
            .owned_payload = next->payload,
            .properties = next->properties,
        };
        const auto published_settings_it =
            published_track_settings.find(next->track_name);
        if (!live_object_matches_request_union(
                object,
                draft_version,
                active_subscriptions,
                published_settings_it != published_track_settings.end()
                    ? &published_settings_it->second
                    : nullptr)) {
            if (loc_tracks.contains(next->track_name)) loc_waiting_for_group.insert(next->track_name);
            counters_->record_skipped(next->track_name, SkipReason::kFiltered);
            continue;
        }
        const std::uint64_t send_seq = next_send_seq();
        if (paced_) {
            if (!object_pacing_start.has_value()) {
                object_pacing_start = std::chrono::steady_clock::now();
                object_first_media_time_us = object.media_time_us;
            }
            pace_until(*object_pacing_start, *object_first_media_time_us, object, true);
        }
        auto& sender = sender_by_track[next->track_name];
        const DeliveryTimeouts delivery_timeouts =
            effective_delivery_timeouts(next->track_name);
        const auto group_it = last_group_id_by_track.find(next->track_name);
        if (group_it != last_group_id_by_track.end() &&
            group_it->second != static_cast<std::uint64_t>(next->group_id)) {
            status = finish_live_group(sender, delivery_timeouts);
            if (!status.ok) {
                if (interrupted()) {
                    break;
                }
                return status;
            }
        }
        bool object_published = false;
        status = sender.serve(
            transport_,
            draft_version,
            alias_it->second,
            send_seq,
            object,
            next->subgroup_contains_group_largest,
            next->final_in_subgroup,
            std::span<const std::uint8_t>(next->payload),
            delivery_timeouts,
            now_function_,
            &object_published,
            {.subscriber = subscriber_priority_for_track(
                 active_subscriptions,
                 next->track_name,
                 published_settings_it != published_track_settings.end()
                     ? published_settings_it->second.subscriber_priority
                     : 128),
             .publisher = track_properties_.effective(next->track_name)},
            serve_while_blocked);
        const TransportStatus event_status = dispatch_stream_events();
        if (!status.ok) {
            // A send failure that races with a concurrent close() is a benign
            // stop, not a transport error: break to the flush.
            if (interrupted()) {
                break;
            }
            return status;
        }
        if (!event_status.ok) {
            return event_status;
        }
        if (!object_published) {
            if (loc_tracks.contains(next->track_name)) loc_waiting_for_group.insert(next->track_name);
            counters_->record_skipped(next->track_name, sender.last_skip_reason());
            continue;
        }
        record_published_object(next->track_name,
                                static_cast<std::uint64_t>(next->group_id),
                                static_cast<std::uint64_t>(next->object_id),
                                next->payload.size());
        last_group_id_by_track[next->track_name] = static_cast<std::uint64_t>(next->group_id);

        if (stop_requested_.load(std::memory_order_acquire)) {
            break;
        }
    }

    loop_ended = true;

    // Bound the post-loop graceful flush. When a stop is in progress, a flush
    // write can fail (transport torn down by a concurrent close()) or the total
    // flush can run long; in either case return success rather than surfacing a
    // stop-driven flush failure. The deadline is secondary insurance for a
    // multi-write flush that is merely slow.
    const auto flush_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    const auto flush_budget_exhausted = [&]() {
        return stop_requested_.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() >= flush_deadline;
    };
    const auto stopping = [&]() {
        return stop_requested_.load(std::memory_order_acquire);
    };

    for (auto& [track_name, sender] : sender_by_track) {
        if (flush_budget_exhausted()) {
            return finish_after_media_event_dispatch(
                transport_, live_senders, TransportStatus::success());
        }
        status = finish_live_group(sender, effective_delivery_timeouts(track_name));
        if (!status.ok) {
            return stopping()
                       ? finish_after_media_event_dispatch(
                             transport_, live_senders,
                             TransportStatus::success())
                       : status;
        }
    }
    const auto track_stream_count = [&](const std::string& track_name) {
        return sender_by_track[track_name].stream_count();
    };

    // Sends PUBLISH_DONE on the catalog track or on the media tracks. Returns
    // a status only when the flush must stop there.
    const auto send_publish_dones = [&](bool catalog_track) -> std::optional<TransportStatus> {
        for (const auto& [request_id, subscribe] : active_subscriptions) {
            if ((subscribe.track_name == "catalog") != catalog_track) {
                continue;
            }
            if (flush_budget_exhausted()) {
                return finish_after_media_event_dispatch(
                    transport_, live_senders, TransportStatus::success());
            }
            const auto stream_it = active_subscription_stream_ids.find(request_id);
            const std::uint64_t response_stream_id =
                uses_request_streams(draft_version) && stream_it != active_subscription_stream_ids.end()
                    ? stream_it->second
                    : control_stream_id_;
            status = transport_.write_stream(response_stream_id,
                                             encode_publish_done_message(
                                                 draft_version, request_id, track_stream_count(subscribe.track_name)),
                                             false);
            if (!status.ok) {
                return stopping()
                           ? finish_after_media_event_dispatch(
                                 transport_, live_senders,
                                 TransportStatus::success())
                           : status;
            }
        }
        for (const auto& [track_name, request_id] : published_track_request_ids) {
            if ((track_name == "catalog") != catalog_track) {
                continue;
            }
            if (terminated_publish_request_ids.contains(request_id)) {
                continue;
            }
            if (flush_budget_exhausted()) {
                return finish_after_media_event_dispatch(
                    transport_, live_senders, TransportStatus::success());
            }
            status = write_publish_done_for_request(transport_,
                                                    draft_version,
                                                    control_stream_id_,
                                                    publish_stream_id_by_request_id_,
                                                    request_id,
                                                    track_stream_count(track_name));
            if (!status.ok) {
                return stopping()
                           ? finish_after_media_event_dispatch(
                                 transport_, live_senders,
                                 TransportStatus::success())
                           : status;
            }
            publish_stream_id_by_request_id_.erase(request_id);
        }
        return std::nullopt;
    };

    // MSF 11.3 order: PUBLISH_DONE on the media tracks, then the source's
    // closing catalog, then PUBLISH_DONE on the catalog track. The order is
    // only the send order: PUBLISH_DONE and the objects travel on separate
    // streams, so a receiver must still deliver a track until its PUBLISH_DONE.
    if (const auto stop_status = send_publish_dones(false)) {
        return *stop_status;
    }
    if (closing_catalog.has_value()) {
        if (flush_budget_exhausted()) {
            return finish_after_media_event_dispatch(
                transport_, live_senders, TransportStatus::success());
        }
        // The closing catalog must reach subscribers already served an
        // earlier catalog, so clear the served state on every draft.
        retained_source_catalog = std::move(closing_catalog);
        closing_catalog.reset();
        live_object_catalog_sent = false;
        catalog_subscription_unserved = catalog_wanted();
        status = send_retained_catalog();
        if (status.ok) {
            status = finish_live_group(sender_by_track["catalog"], effective_delivery_timeouts("catalog"));
        }
        if (!status.ok) {
            return stopping()
                       ? finish_after_media_event_dispatch(
                             transport_, live_senders,
                             TransportStatus::success())
                       : status;
        }
    }
    if (const auto stop_status = send_publish_dones(true)) {
        return *stop_status;
    }

    if (flush_budget_exhausted()) {
        return finish_after_media_event_dispatch(
            transport_, live_senders, TransportStatus::success());
    }
    const auto namespace_done_status = write_namespace_done_for_request(transport_,
                                            draft_version,
                                            control_stream_id_,
                                            namespace_stream_id_,
                                            namespace_message);
    if (!namespace_done_status.ok && stopping()) {
        return finish_after_media_event_dispatch(
            transport_, live_senders, TransportStatus::success());
    }
    return finish_after_media_event_dispatch(
        transport_, live_senders, namespace_done_status);
} catch (const cat4moq::AuthorizationError& error) {
    return TransportStatus::failure(error.what());
}

TransportStatus MoqtSession::close(std::uint64_t application_error_code) {
    stop_requested_.store(true, std::memory_order_release);
    if (namespace_stream_open_) {
        transport_.reset_stream(namespace_stream_id_, 0x0);
        namespace_stream_id_ = 0;
        namespace_stream_open_ = false;
    }
    for (const auto& entry : publish_stream_id_by_request_id_) {
        transport_.reset_stream(entry.second, 0x0);
    }
    publish_stream_id_by_request_id_.clear();
    control_stream_open_ = false;
    control_stream_id_ = 0;
    peer_control_stream_open_ = false;
    peer_control_stream_id_ = 0;
    const TransportStatus status = transport_.close(application_error_code);
    if (status.ok) {
        // close() has joined the backend callback loop, so no new STOP_SENDING
        // notification can race this final ownerless drain.
        return acknowledge_ownerless_peer_stopped_media_streams(transport_);
    }
    return status;
}

TransportStatus MoqtSession::end_broadcast(openmoq::publisher::EndBroadcastMode mode,
                                           openmoq::publisher::DraftVersion draft_version) {
    const RelayAnswerScope relay_answer_scope(*counters_);
    TransportStatus status = TransportStatus::success();

    // Publish the final independent catalog (MSF 11.3) via the persistent
    // catalog_publisher_ member: isComplete with empty tracks for kTerminate,
    // or isLive false for kConvertToVod. Per-track media durations are not
    // tracked as persistent per-track state on MoqtSession, so this always
    // passes an empty duration map -- every track is still correctly marked
    // not live, it simply omits trackDuration rather than reporting a
    // fabricated figure.
    //
    // Guarded by catalog_track_alias_known_: only publish_live()'s two
    // overloads ever call catalog_publisher_.publish(), so only they can
    // know catalog_track_alias_ actually names the catalog track (see the
    // member's own comment). A session driven through publish() or
    // publish_live_objects() skips this write entirely rather than risk
    // injecting a catalog payload onto an arbitrary track's alias.
    // Additionally guarded by ended() rather than a try/catch: a second
    // end_broadcast() call should still send media PUBLISH_DONE below
    // instead of bailing out entirely.
    if (catalog_track_alias_known_ && !catalog_publisher_.ended()) {
        const auto catalog_objects = catalog_publisher_.end_broadcast(mode, {});
        const TransportStatus catalog_status =
            send_catalog_objects(draft_version,
                                 catalog_track_alias_,
                                 catalog_objects,
                                 catalog_delivery_timeouts_snapshot());
        if (!catalog_status.ok) {
            status = catalog_status;
        }
    } else if (!catalog_track_alias_known_) {
        std::cerr << "[moqt-session] end_broadcast: skipping final catalog write -- this session "
                     "never populated catalog_publisher_ (not driven through publish_live())\n";
    } else {
        std::cerr << "[moqt-session] end_broadcast: skipping final catalog write -- "
                     "catalog_publisher_ already ended (end_broadcast called before, or a live "
                     "catalog subscription already closed via publish_live()'s own end)\n";
    }

    // publish_stream_id_by_request_id_ is the only per-request state that
    // survives outside the blocking publish_*() loop, so it is also the only
    // set of requests we can honestly report as "ended" here. Snapshot the
    // request IDs before writing so mutating the map mid-loop (if a future
    // change adds that) can't invalidate the iteration.
    std::vector<std::uint64_t> request_ids;
    request_ids.reserve(publish_stream_id_by_request_id_.size());
    for (const auto& entry : publish_stream_id_by_request_id_) {
        request_ids.push_back(entry.first);
    }

    for (const std::uint64_t request_id : request_ids) {
        // stream_count is real per-track state owned by SubgroupSenderState
        // inside the blocking publish loop, not persisted on MoqtSession.
        // Report 0 (not tracked) rather than fabricate a number.
        const TransportStatus done_status = write_publish_done_for_request(
            transport_, draft_version, control_stream_id_, publish_stream_id_by_request_id_, request_id,
            /*stream_count=*/0);
        if (!done_status.ok) {
            status = done_status;
            continue;
        }
        publish_stream_id_by_request_id_.erase(request_id);
    }
    return status;
}

TransportStatus MoqtSession::ensure_control_stream(openmoq::publisher::DraftVersion draft) {
    if (control_stream_open_) {
        return TransportStatus::success();
    }

    const StreamDirection direction = uses_request_streams(draft)
                                          ? StreamDirection::kUnidirectional
                                          : StreamDirection::kBidirectional;
    TransportStatus status = transport_.open_stream(direction, control_stream_id_);
    if (!status.ok) {
        return status;
    }
    if (uses_priority_scheduler(draft)) {
        status = transport_.set_reliable_stream_priority(control_stream_id_, 0);
        if (!status.ok) {
            return status;
        }
    }

    control_stream_open_ = true;
    return TransportStatus::success();
}

TransportStatus MoqtSession::ensure_setup(openmoq::publisher::DraftVersion draft) try {
    const RelayAnswerScope relay_answer_scope(*counters_);
    if (setup_complete_) {
        return TransportStatus::success();
    }

    if (!endpoint_.has_value()) {
        return TransportStatus::failure("session endpoint is not configured");
    }

    TransportStatus status = ensure_control_stream(draft);
    if (!status.ok) {
        return status;
    }

    const std::string authority = relay_authority(endpoint_->host, endpoint_->port);
    const std::uint64_t max_request_id =
        endpoint_->transport == openmoq::publisher::transport::TransportKind::kWebTransport ? 128 : 100;
    const AuthorizationValues setup_auth = setup_authorization(draft);
    const std::vector<std::uint8_t> setup_bytes = encode_setup_message({
        .draft = draft,
        .transport = endpoint_->transport,
        .authority = authority,
        .path = endpoint_->path,
        .max_request_id = max_request_id,
        .authorization_token = setup_auth.token,
        .dpop_proof = setup_auth.proof,
        .implementation = moq_impl_id_
                              ? std::optional<std::string>("openmoq-publisher/" + std::string(openmoq::publisher::version()))
                              : std::nullopt,
    });
    status = write_frame(control_stream_id_, setup_bytes, false);
    if (!status.ok) {
        return status;
    }
    if (trace_enabled()) {
        std::cerr << "[moqt-session] sent "
                  << (uses_request_streams(draft) ? "SETUP" : "CLIENT_SETUP")
                  << " stream=" << control_stream_id_
                  << " draft=" << openmoq::publisher::to_string(draft)
                  << " transport="
                  << (endpoint_->transport == openmoq::publisher::transport::TransportKind::kWebTransport ? "webtransport"
                                                                                                            : "raw")
                  << " bytes=[" << hex_dump(setup_bytes) << "]"
                  << std::endl;
    }

    std::vector<std::uint8_t> response = std::move(pending_control_bytes_);
    pending_control_bytes_.clear();
    std::vector<std::uint8_t> chunk;
    bool fin = false;
    bool saw_setup_response = false;
    std::size_t consumed = 0;

    while (true) {
        std::size_t message_size = 0;
        if (const auto length_status = check_control_message_length(
                transport_, draft, std::span<const std::uint8_t>(response).subspan(consumed));
            !length_status.ok) {
            return length_status;
        }
        if (!next_control_message(std::span<const std::uint8_t>(response).subspan(consumed), draft, message_size)) {
            if (fin) {
                break;
            }
            if (endpoint_->transport == openmoq::publisher::transport::TransportKind::kWebTransport) {
                bool saw_session_bytes = false;
                bool session_fin = false;
                const TransportStatus session_status = try_read_wt_session_stream(transport_, saw_session_bytes, session_fin);
                if (session_status.ok) {
                    if (session_fin) {
                        return TransportStatus::failure("webtransport session control stream closed during setup");
                    }
                    if (saw_session_bytes) {
                        continue;
                    }
                    continue;
                }
            }
            if (uses_request_streams(draft) && !peer_control_stream_open_) {
                status = transport_.accept_stream(StreamDirection::kUnidirectional,
                                                  peer_control_stream_id_,
                                                  std::chrono::seconds(5));
                if (!status.ok) {
                    return status;
                }
                peer_control_stream_open_ = true;
            }
            const std::uint64_t read_stream_id =
                uses_request_streams(draft) ? peer_control_stream_id_ : control_stream_id_;
            chunk.clear();
            status = transport_.read_stream(read_stream_id, chunk, fin, std::chrono::seconds(5));
            if (!status.ok) {
                if (endpoint_->transport == openmoq::publisher::transport::TransportKind::kWebTransport) {
                    bool saw_session_bytes = false;
                    bool session_fin = false;
                    const TransportStatus session_status = try_read_wt_session_stream(transport_, saw_session_bytes, session_fin);
                    if (session_status.ok) {
                        if (session_fin) {
                            return TransportStatus::failure("webtransport session control stream closed during setup");
                        }
                        if (saw_session_bytes) {
                            continue;
                        }
                        continue;
                    }
                }
                if (trace_enabled()) {
                    std::cerr << "[moqt-session] setup read failed stream=" << control_stream_id_
                              << " error=" << status.message << std::endl;
                }
                return status;
            }
            if (trace_enabled()) {
                std::cerr << "[moqt-session] setup read now_ms="
                          << trace_elapsed_ms(std::chrono::steady_clock::now())
                          << " stream=" << control_stream_id_
                          << " bytes=" << chunk.size()
                          << " fin=" << (fin ? 1 : 0)
                          << " buffered=" << response.size() + chunk.size() << std::endl;
            }
            response.insert(response.end(), chunk.begin(), chunk.end());
            continue;
        }

        const std::vector<std::uint8_t> message_bytes(response.begin() + static_cast<std::ptrdiff_t>(consumed),
                                                      response.begin() + static_cast<std::ptrdiff_t>(consumed + message_size));
        std::size_t offset = 0;
        std::uint64_t message_type = 0;
        if (!decode_moqint(message_bytes, offset, draft, message_type)) {
            return protocol_violation(transport_, "failed to parse setup response type");
        }

        if (!saw_setup_response) {
            ServerSetupMessage setup_response;
            if (!decode_setup_response_message(message_bytes, draft, setup_response)) {
                if (trace_enabled()) {
                    std::cerr << "[moqt-session] invalid "
                              << (uses_request_streams(draft) ? "SETUP" : "SERVER_SETUP")
                              << " bytes=[" << hex_dump(message_bytes) << "]"
                              << std::endl;
                }
                return protocol_violation(
                    transport_,
                    uses_request_streams(draft) ? "received invalid SETUP message"
                                                 : "received invalid SERVER_SETUP message");
            }
            if (setup_response.malformed_authorization_token) {
                return close_session(transport_, kKeyValueFormattingErrorCode,
                                     "SETUP contained a malformed AUTHORIZATION_TOKEN");
            }
            if (setup_response.unsupported_server_option_error_code.has_value()) {
                return close_session(transport_,
                                     *setup_response.unsupported_server_option_error_code,
                                     "server SETUP contains a client-only option");
            }
            saw_setup_response = true;
            // Older drafts can carry max_request_id in SERVER_SETUP. Draft-18
            // SETUP has no corresponding peer request credit parameter here.
            if (setup_response.max_request_id != 0) {
                peer_max_request_id_ = setup_response.max_request_id;
            }
        } else if (draft == openmoq::publisher::DraftVersion::kDraft16 && message_type == 0x15) {
            MaxRequestIdMessage max_request_id;
            if (!decode_max_request_id_message(message_bytes, max_request_id)) {
                return protocol_violation(transport_, "received invalid MAX_REQUEST_ID message");
            }
            peer_max_request_id_ = max_request_id.max_request_id;
        } else {
            break;
        }

        consumed += message_size;
        if (saw_setup_response &&
            (draft == openmoq::publisher::DraftVersion::kDraft14 || uses_request_streams(draft) ||
             !auto_forward_ || peer_max_request_id_ != 0)) {
            break;
        }
    }

    if (!saw_setup_response) {
        return TransportStatus::failure(uses_request_streams(draft)
                                            ? "received incomplete SETUP message"
                                            : "received incomplete SERVER_SETUP message");
    }

    pending_control_bytes_.assign(response.begin() + static_cast<std::ptrdiff_t>(consumed), response.end());
    setup_complete_ = true;
    return TransportStatus::success();
} catch (const cat4moq::AuthorizationError& error) {
    return TransportStatus::failure(error.what());
}

TransportStatus MoqtSession::write_frame(std::uint64_t stream_id,
                                         std::span<const std::uint8_t> frame,
                                         bool fin) {
    return transport_.write_stream(stream_id, frame, fin);
}

void MoqtSession::retain_sent_catalog_locked(openmoq::publisher::CatalogObject object) {
    if (last_catalog_object_ && (last_catalog_object_->group_id != object.group_id ||
                                 last_catalog_object_->object_id != object.object_id)) {
        previous_catalog_object_ = std::move(*last_catalog_object_);
    }
    last_catalog_object_ = std::move(object);
}

std::vector<openmoq::publisher::CatalogObject> MoqtSession::retained_catalog_objects() const {
    std::lock_guard<std::mutex> lock(last_catalog_object_mutex_);
    std::vector<openmoq::publisher::CatalogObject> out;
    if (previous_catalog_object_) out.push_back(*previous_catalog_object_);
    if (last_catalog_object_) out.push_back(*last_catalog_object_);
    return out;
}

}  // namespace openmoq::publisher::transport
