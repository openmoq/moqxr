#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace openmoq::publisher::transport {

// Why an Object that the source handed to the session did not go out.
// The set is closed, so that a monitoring label built from it stays bounded.
enum class SkipReason : std::uint8_t {
    kNoSubscription = 0,  // no subscriber, or the track is not forwarded yet
    kFiltered,            // outside every subscription's filter
    kDeliveryTimeout,     // the delivery timeout passed before it could be written
    kSubgroupClosed,      // its subgroup was already finished or reset
    kPeerStopSending,     // the peer stopped the subgroup's stream (STOP_SENDING)
    kOther,               // any other cause, such as a Group that cannot start here
};

inline constexpr std::size_t kSkipReasonCount = 6;

// The label of a reason, as metrics show it.
constexpr std::string_view skip_reason_name(SkipReason reason) {
    switch (reason) {
    case SkipReason::kNoSubscription: return "no_subscription";
    case SkipReason::kFiltered: return "filtered";
    case SkipReason::kDeliveryTimeout: return "delivery_timeout";
    case SkipReason::kSubgroupClosed: return "subgroup_closed";
    case SkipReason::kPeerStopSending: return "peer_stop_sending";
    case SkipReason::kOther: return "other";
    }
    return "other";
}

// The MoQT request error codes as the moqx relay labels them in its metrics
// (moqx stats/StatsRegistry.h, with moxygen's RequestErrorCode values), so
// that the two can be read side by side. A code moqx does not list, such as
// MALFORMED_AUTH_TOKEN (0x4) or EXPIRED_AUTH_TOKEN (0x5), maps to
// "cancelled", as in moqx.
constexpr std::string_view request_error_code_name(std::uint64_t code) {
    switch (code) {
    case 0x0: return "internal_error";
    case 0x1: return "unauthorized";
    case 0x2: return "timeout";
    case 0x3: return "not_supported";
    case 0x6: return "going_away";
    case 0x10: return "track_not_exist";  // DOES_NOT_EXIST
    case 0x11: return "invalid_range";
    default: return "cancelled";
    }
}

// What a session sent of one track, and what it skipped.
struct TrackPublishStats {
    std::string track_name;
    std::uint64_t objects_published = 0;
    std::uint64_t bytes_published = 0;   // Object payload bytes, without headers
    std::uint64_t groups_published = 0;  // Groups of which an Object went out
    std::uint64_t last_group_id = 0;
    // When the last Object was accepted by the transport. Empty before the first.
    std::optional<std::chrono::system_clock::time_point> last_published_at;
    // Indexed by SkipReason.
    std::array<std::uint64_t, kSkipReasonCount> objects_skipped{};
};

// A request that the relay refused, by request and error code.
struct RelayRejectionStats {
    std::string request;          // "publish_namespace", "publish", "subscribe_namespace", ...
    std::string code;             // request_error_code_name()
    std::uint64_t count = 0;
};

// The counters that one Publisher keeps across the sessions it runs, so that
// a reconnection or a migration within it does not start them again. Shared
// between the publish thread, which writes them, and any thread that reads
// stats(). Thread-safe.
class PublishCounters {
public:
    PublishCounters() = default;
    PublishCounters(const PublishCounters&) = delete;
    PublishCounters& operator=(const PublishCounters&) = delete;

    void record_published(const std::string& track_name, std::uint64_t group_id, std::size_t payload_bytes,
                          std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) {
        std::lock_guard<std::mutex> lock(mutex_);
        Track& track = tracks_[track_name];
        track.stats.objects_published += 1;
        track.stats.bytes_published += static_cast<std::uint64_t>(payload_bytes);
        if (!track.any_group || track.stats.last_group_id != group_id) {
            track.stats.groups_published += 1;
            track.any_group = true;
            track.stats.last_group_id = group_id;
        }
        track.stats.last_published_at = now;
    }

    void record_skipped(const std::string& track_name, SkipReason reason) {
        std::lock_guard<std::mutex> lock(mutex_);
        tracks_[track_name].stats.objects_skipped[static_cast<std::size_t>(reason)] += 1;
    }

    void record_rejection(std::string_view request, std::uint64_t code) {
        std::lock_guard<std::mutex> lock(mutex_);
        rejections_[{std::string(request), std::string(request_error_code_name(code))}] += 1;
    }

    void record_goaway() { goaway_received_.fetch_add(1, std::memory_order_relaxed); }

    // The subscriptions the session serves now, set by the publish loop.
    void set_active_subscriptions(std::uint64_t count) {
        active_subscriptions_.store(count, std::memory_order_relaxed);
    }
    // The tracks whose Objects the session sends now, set by the publish
    // loop: those with a subscription, and those the relay asked to be
    // forwarded in its PUBLISH_OK without one.
    void set_tracks_forwarding(std::uint64_t count) {
        tracks_forwarding_.store(count, std::memory_order_relaxed);
    }

    std::vector<TrackPublishStats> tracks() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<TrackPublishStats> out;
        out.reserve(tracks_.size());
        for (const auto& [name, track] : tracks_) {
            out.push_back(track.stats);
            out.back().track_name = name;
        }
        return out;
    }

    std::vector<RelayRejectionStats> rejections() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<RelayRejectionStats> out;
        for (const auto& [key, count] : rejections_) {
            out.push_back({key.first, key.second, count});
        }
        return out;
    }

    std::uint64_t goaway_received() const { return goaway_received_.load(std::memory_order_relaxed); }
    std::uint64_t active_subscriptions() const { return active_subscriptions_.load(std::memory_order_relaxed); }
    std::uint64_t tracks_forwarding() const { return tracks_forwarding_.load(std::memory_order_relaxed); }

private:
    struct Track {
        TrackPublishStats stats;
        bool any_group = false;
    };
    mutable std::mutex mutex_;
    std::map<std::string, Track> tracks_;
    std::map<std::pair<std::string, std::string>, std::uint64_t> rejections_;
    std::atomic<std::uint64_t> goaway_received_{0};
    std::atomic<std::uint64_t> active_subscriptions_{0};
    std::atomic<std::uint64_t> tracks_forwarding_{0};
};

}  // namespace openmoq::publisher::transport
