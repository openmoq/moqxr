#pragma once

#include "openmoq/publisher/cmsf_packager.h"
#include "openmoq/publisher/cat4moq.h"
#include "openmoq/publisher/fetch_retention.h"
#include "openmoq/publisher/live_object.h"
#include "openmoq/publisher/media_packaging.h"
#include "openmoq/publisher/msf_catalog.h"
#include "openmoq/publisher/publisher_priority.h"
#include "openmoq/publisher/track_properties.h"
#include "openmoq/publisher/transport/moqt_control_messages.h"
#include "openmoq/publisher/transport/publisher_transport.h"
#include "openmoq/publisher/transport/publish_counters.h"

#include <atomic>
#include <functional>
#include <iosfwd>
#include <limits>
#include <optional>
#include <utility>
#include <chrono>
#include <span>
#include <string>
#include <string_view>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace openmoq::publisher::transport {

// The AUTHORIZATION TOKEN parameter values one message carries: the CAT
// credential selected for its resource and, for a cnf-bound credential, the
// DPoP proof minted for that same message.
struct AuthorizationValues {
    std::optional<std::vector<std::uint8_t>> token;
    std::optional<std::vector<std::uint8_t>> proof;
};

using NowFunction = std::function<std::chrono::steady_clock::time_point()>;

struct LiveSrtCallerOptions {
    std::string id;
    std::string endpoint;
    bool fragment_on_keyframe = true;
    bool empty_moov = true;
    bool default_base_moof = true;
    bool separate_moof_per_track = true;
    std::uint32_t target_fragment_duration_ms = 1000;
    std::uint32_t latency_ms = 120;
    bool auto_detect_program = true;
    std::optional<std::uint32_t> program_number;
    std::optional<std::uint32_t> video_pid;
    std::optional<std::uint32_t> audio_pid;
    // Retain the caller-named API for compatibility; listener receives on endpoint.
    std::string mode = "caller";
};

struct LiveIngestOptions {
    bool use_stdin = false;
    std::vector<std::uint8_t> resume_bytes;
    std::uint64_t resume_group_floor = 0;
    // Like resume_group_floor, set by a draft-22 migration or a retry: the
    // first catalog Group ID the new session may use
    // (live_resume_catalog_group_floor()).
    std::uint64_t resume_catalog_group_floor = 0;
    std::vector<LiveSrtCallerOptions> srt_callers;
};

class MoqtSession {
public:
    struct PublishStats {
        std::uint64_t bytes_published = 0;
        std::uint64_t objects_published = 0;
        std::uint64_t groups_published = 0;
    };

    explicit MoqtSession(PublisherTransport& transport,
                         std::string track_namespace,
                         bool auto_forward,
                         bool publish_catalog,
                         bool paced,
                         std::chrono::seconds subscriber_timeout,
                         openmoq::publisher::cat4moq::AuthorizationConfig authorization = {},
                         NowFunction now_function = std::chrono::steady_clock::now);

    explicit MoqtSession(PublisherTransport& transport,
                         std::string track_namespace = "media",
                         bool auto_forward = false,
                         bool publish_catalog = false,
                         bool paced = false,
                         bool loop = false,
                         std::chrono::seconds subscriber_timeout = std::chrono::seconds(30),
                         openmoq::publisher::cat4moq::AuthorizationConfig authorization = {},
                         NowFunction now_function = std::chrono::steady_clock::now);

    TransportStatus connect(const EndpointConfig& endpoint, const TlsConfig& tls);
    TransportStatus publish(const openmoq::publisher::PublishPlan& plan);
    TransportStatus publish_live(std::istream& input,
                                 openmoq::publisher::DraftVersion draft_version,
                                 bool split_cmaf_chunks,
                                 bool stream_per_object = false,
                                 std::span<const std::uint8_t> resume_bytes = {},
                                 std::uint64_t resume_group_floor = 0,
                                 std::uint64_t resume_catalog_group_floor = 0);
    TransportStatus publish_live(const LiveIngestOptions& ingest,
                                 std::istream* stdin_input,
                                 openmoq::publisher::DraftVersion draft_version,
                                 bool split_cmaf_chunks,
                                 bool stream_per_object = false);
    TransportStatus publish_live_objects(const openmoq::publisher::LiveObjectSource& source,
                                         openmoq::publisher::DraftVersion draft_version);
    TransportStatus close(std::uint64_t application_error_code = 0);

    // MSF section 11.3. Publishes the final independent catalog via the
    // persistent catalog_publisher_ member -- isComplete with empty tracks
    // for kTerminate, or isLive false (with per-track trackDuration when
    // known) for kConvertToVod -- on a fresh subgroup stream for the catalog
    // track, then sends PUBLISH_DONE (status 0x2 Track Ended, already
    // hardcoded by encode_publish_done_message) for every request ID this
    // session still has bookkeeping for (publish_stream_id_by_request_id_) --
    // the only per-request state that survives outside the blocking
    // publish_*() loop. `draft_version` is threaded in explicitly because
    // MoqtSession does not persist the draft used by the in-progress publish
    // call; it is only ever a parameter to publish()/publish_live(), never a
    // member, so there is nothing to read it back from here.
    //
    // Per-track media durations are not tracked as persistent per-track
    // state on MoqtSession (see catalog_publisher_'s own comment), so
    // kConvertToVod is always called with an empty duration map: every track
    // is still correctly marked not live, it simply omits trackDuration
    // rather than reporting a fabricated figure.
    //
    // Per-track stream_count (the real count belongs to the per-track
    // SubgroupSenderState that lives inside the blocking publish loop, not
    // on MoqtSession) is not available here either, so every media
    // PUBLISH_DONE reports stream_count 0 rather than a fabricated number.
    TransportStatus end_broadcast(openmoq::publisher::EndBroadcastMode mode,
                                  openmoq::publisher::DraftVersion draft_version);
    // Safe to read from another thread while a publish runs.
    PublishStats publish_stats() const;
    // The per-track, skip, subscription and relay-answer counters this
    // session adds to. A Publisher shares one set across the sessions it
    // runs; a session made on its own has its own set. Set it before a
    // publish starts.
    void set_publish_counters(std::shared_ptr<PublishCounters> counters) {
        if (counters) {
            counters_ = std::move(counters);
        }
    }
    const std::shared_ptr<PublishCounters>& publish_counters() const { return counters_; }
    // True once the relay has answered this session's PUBLISH_NAMESPACE with
    // PUBLISH_NAMESPACE_OK (REQUEST_OK from draft 16). Safe to read from
    // another thread. A new session starts false.
    bool namespace_accepted() const { return namespace_accepted_.load(); }
    const std::vector<std::uint8_t>& live_resume_bytes() const { return live_resume_bytes_; }
    std::optional<std::uint64_t> live_resume_group_floor() const {
        auto floor = live_resume_group_floor_;
        for (const auto& [track, largest] : largest_sent_by_track_) {
            if (track == "catalog") continue;
            if (largest.first >= openmoq::publisher::kMaxGroupId) return std::nullopt;
            if (largest.first >= floor) floor = largest.first + 1;
        }
        return floor;
    }
    // The catalog's counterpart of live_resume_group_floor(): the next catalog
    // Group ID, so a migrated session does not reuse a catalog Location the
    // previous session sent with different content (generatedAt changes).
    std::optional<std::uint64_t> live_resume_catalog_group_floor() const {
        const auto floor = catalog_publisher_.next_group_id();
        if (floor > openmoq::publisher::kMaxGroupId) return std::nullopt;
        return floor;
    }

    // MSF section 5.3: when non-zero, publish_live() periodically re-emits an
    // independent catalog (via CatalogPublisher::force_independent) even when
    // its content has not changed, bounding how many deltas a joining
    // subscriber must replay. Zero (the default) disables this and preserves
    // today's one-shot catalog delivery exactly.
    void set_catalog_republish_interval(std::chrono::seconds interval) {
        catalog_republish_interval_ = interval;
    }

    // See PublisherConfig::fetch_retention. publish_live_objects() keeps the
    // media Objects it sends within this window and answers draft 18 FETCH
    // for them; the other publish paths ignore it.
    void set_fetch_retention(openmoq::publisher::FetchRetention retention) { fetch_retention_ = retention; }

    // See PublisherConfig::moq_impl_id.
    void set_moq_impl_id(bool enabled) {
        moq_impl_id_ = enabled;
    }

    // See PublisherConfig::preannounce_tracks.
    void set_preannounce_tracks(bool enabled) {
        preannounce_tracks_ = enabled;
    }

    // See PublisherConfig::await_subscriber_indefinitely.
    void set_await_subscriber_indefinitely(bool enabled) {
        await_subscriber_indefinitely_ = enabled;
    }

    void set_media_packaging(MediaPackaging packaging) { media_packaging_ = packaging; }
    void set_msf_version(MsfVersion version) { msf_version_ = version; }
    // See PublisherConfig::audio_group_frames. Live stdin and SRT LOC only.
    void set_audio_group_frames(std::uint32_t frames) { audio_group_frames_ = frames; }
    // See PublisherConfig::locmaf_version. Live stdin and SRT LOCMAF.
    void set_locmaf_version(LocmafVersion version) { locmaf_version_ = version; }

    // See PublisherConfig::initial_group_id. publish_live() numbers live media
    // and catalog groups from at least this value on every draft; on draft 22
    // a larger migration floor still wins. Above kMaxGroupId it fails.
    void set_initial_group_id(std::uint64_t group_id) { initial_group_id_ = group_id; }

    // Publishes growing media timeline tracks (MSF section 7.3) next to the live
    // media: one shared timeline track, or one per media track with per_track.
    // Live stdin and SRT input only.
    void set_msf_timeline(bool enabled, bool per_track) {
        msf_timeline_ = enabled;
        msf_timeline_per_track_ = per_track;
    }

    // See PublisherConfig::video_alt_group. Live stdin only: SRT callers are
    // independent sources, not alternates of one another.
    void set_video_alt_group(std::optional<std::uint32_t> alt_group) { video_alt_group_ = alt_group; }

    // See PublisherConfig::publisher_priorities. nullopt (the default) sends
    // no DEFAULT_PUBLISHER_PRIORITY and schedules every track at 128.
    void set_publisher_priorities(std::optional<openmoq::publisher::PublisherPriorities> priorities) {
        track_properties_.set_publisher_priorities(priorities);
    }

private:
    MediaPackaging media_packaging_ = MediaPackaging::kCmaf;
    MsfVersion msf_version_ = MsfVersion::k02;
    std::uint32_t audio_group_frames_ = 1;
    LocmafVersion locmaf_version_ = LocmafVersion::k03;
    openmoq::publisher::TrackProperties track_properties_;
    // Under MSF-02, records each LOC track's decoder configuration as its
    // VIDEO_CONFIG or AUDIO_CONFIG Track Property (MSF-02 section 12.2),
    // replacing the previous publish's. MSF-01 carries it in the catalog only.
    // The configuration is each track's TrackInitialization::codec_payload.
    void record_loc_decoder_configs(const std::vector<openmoq::publisher::TrackDescription>& tracks,
                                    const std::vector<openmoq::publisher::TrackInitialization>& initializations);
    void reset_publish_stats();
    TransportStatus apply_live_group_floors(std::uint64_t resume_group_floor,
                                            std::uint64_t resume_catalog_group_floor);
    void record_published_object(const std::string& track_name,
                                 std::uint64_t group_id,
                                 std::uint64_t object_id,
                                 std::size_t payload_bytes);
    std::optional<std::pair<std::size_t, std::size_t>> largest_sent_object(const std::string& track_name) const;
    AuthorizationValues setup_authorization(DraftVersion draft) const;
    AuthorizationValues action_authorization(
        DraftVersion draft, cat4moq::Action action, std::optional<std::string> track_name = std::nullopt) const;

    TransportStatus ensure_setup(openmoq::publisher::DraftVersion draft);
    TransportStatus ensure_control_stream(openmoq::publisher::DraftVersion draft);
    TransportStatus write_frame(std::uint64_t stream_id, std::span<const std::uint8_t> frame, bool fin);

    // Write each CatalogObject onto its own fresh subgroup stream for
    // track_alias (a new group always means a new stream, so there is never
    // a previously-open stream to reuse here). Shared by the live catalog
    // send/republish path and by end_broadcast's final catalog write.
    TransportStatus send_catalog_objects(openmoq::publisher::DraftVersion draft_version,
                                         std::uint64_t track_alias,
                                         const std::vector<openmoq::publisher::CatalogObject>& objects,
                                         DeliveryTimeouts delivery_timeouts = {},
                                         std::size_t* streams_opened = nullptr);
    void remember_catalog_delivery_timeouts(DeliveryTimeouts delivery_timeouts);
    DeliveryTimeouts catalog_delivery_timeouts_snapshot() const;
    // Draft-22 §3.4: serves a catalog SUBSCRIBE's fill from the last catalog
    // object sent, on a fill fetch stream that ends with FIN. served is false
    // when no fill is owed: not draft 22, no FILL_PARAMETERS, Forward 0, no
    // catalog sent yet, or a fill range without the current catalog group.
    TransportStatus serve_catalog_fill(openmoq::publisher::DraftVersion draft_version,
                                       const SubscribeMessage& subscribe,
                                       bool& served);

    PublisherTransport& transport_;
    std::string track_namespace_;
    bool auto_forward_ = false;
    bool publish_catalog_ = false;
    bool preannounce_tracks_ = false;
    bool moq_impl_id_ = false;
    bool await_subscriber_indefinitely_ = false;
    bool paced_ = false;
    bool loop_ = false;
    std::chrono::seconds subscriber_timeout_ = std::chrono::seconds(30);
    openmoq::publisher::cat4moq::AuthorizationConfig authorization_;
    NowFunction now_function_ = std::chrono::steady_clock::now;
    std::optional<EndpointConfig> endpoint_;
    std::uint64_t control_stream_id_ = 0;
    std::uint64_t peer_control_stream_id_ = 0;
    std::uint64_t peer_max_request_id_ = 0;
    std::vector<std::uint8_t> pending_control_bytes_;
    bool control_stream_open_ = false;
    bool peer_control_stream_open_ = false;
    bool setup_complete_ = false;
    std::uint64_t namespace_stream_id_ = 0;
    bool namespace_stream_open_ = false;
    std::atomic<bool> namespace_accepted_{false};
    std::map<std::uint64_t, std::uint64_t> publish_stream_id_by_request_id_;
    // Written by the publish thread, read by publish_stats() from any thread.
    struct AtomicPublishStats {
        std::atomic<std::uint64_t> bytes_published{0};
        std::atomic<std::uint64_t> objects_published{0};
        std::atomic<std::uint64_t> groups_published{0};
    };
    AtomicPublishStats publish_stats_{};
    std::shared_ptr<PublishCounters> counters_ = std::make_shared<PublishCounters>();
    std::vector<std::uint8_t> live_resume_bytes_;
    std::uint64_t live_resume_group_floor_ = 0;
    std::uint64_t initial_group_id_ = 0;
    std::optional<std::uint32_t> video_alt_group_;
    bool msf_timeline_ = false;
    bool msf_timeline_per_track_ = false;
    std::unordered_map<std::string, std::uint64_t> last_group_by_track_;
    std::unordered_map<std::string, std::pair<std::size_t, std::size_t>> largest_sent_by_track_;
    std::atomic<bool> stop_requested_{false};

    // Persistent catalog lifecycle state (MSF section 5 and 11.3). This is
    // the plumbing the "Catalog is a one-shot track" comments elsewhere in
    // moqt_session.cpp used to say MoqtSession lacked: it now survives across
    // the SUBSCRIBE handling closures inside publish_live() and is still here
    // when end_broadcast() is called, whether from the same call or (as
    // Publisher::end_broadcast does) from a different thread after it.
    //
    // catalog_track_alias_ is only meaningful once catalog_track_alias_known_
    // is true, which the two publish_live() overloads set right after they
    // compute the real alias. Only they run catalog_publisher_.publish() at
    // all, so a session driven through publish() (the batch/plan path) or
    // publish_live_objects() never sets this flag; end_broadcast() must
    // check it before writing a "final catalog" object, because alias 0 is
    // only guaranteed to mean "catalog" inside publish_live()'s own alias
    // map -- build_published_tracks() (used by the batch path) assigns
    // alias 0 to whichever track happens to appear first in the plan, which
    // need not be catalog. Without this guard, end_broadcast() on such a
    // session would inject a catalog JSON payload onto some other track's
    // alias.
    openmoq::publisher::CatalogPublisher catalog_publisher_;
    std::chrono::seconds catalog_republish_interval_{0};
    openmoq::publisher::FetchRetention fetch_retention_{};
    std::chrono::steady_clock::time_point last_catalog_published_at_{};
    std::uint64_t catalog_track_alias_ = 0;
    bool catalog_track_alias_known_ = false;
    mutable std::mutex catalog_delivery_timeouts_mutex_;
    DeliveryTimeouts catalog_delivery_timeouts_;
    // The catalog object most recently sent. Catalogs are only ever sent
    // independent (object 0 of a new group), so it is the whole current
    // catalog group, which a joining subscriber's fill asks for.
    mutable std::mutex last_catalog_object_mutex_;
    std::optional<openmoq::publisher::CatalogObject> last_catalog_object_;
    // The catalog object sent before last_catalog_object_, kept fetchable:
    // a SUBSCRIBE_OK can report it as the Largest Object just before a newer
    // catalog goes out in a new Group, and a subscriber then fetches it.
    std::optional<openmoq::publisher::CatalogObject> previous_catalog_object_;
    // Under last_catalog_object_mutex_: records a sent catalog object, moving
    // the one it replaces (at another Location) to previous_catalog_object_.
    void retain_sent_catalog_locked(openmoq::publisher::CatalogObject object);
    // The retained catalog objects, oldest first (at most two).
    std::vector<openmoq::publisher::CatalogObject> retained_catalog_objects() const;
};

}  // namespace openmoq::publisher::transport
