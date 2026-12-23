#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "openmoq/publisher/cmsf_packager.h"
#include "openmoq/publisher/cat4moq.h"
#include "openmoq/publisher/fetch_retention.h"
#include "openmoq/publisher/live_object.h"
#include "openmoq/publisher/publisher_priority.h"
#include "openmoq/publisher/media_packaging.h"
#include "openmoq/publisher/locmaf_version.h"
#include "openmoq/publisher/msf_version.h"
#include "openmoq/publisher/moq_draft.h"
#include "openmoq/publisher/msf_catalog.h"
#include "openmoq/publisher/transport/publish_counters.h"
#include "openmoq/publisher/transport/publisher_transport.h"

namespace openmoq::publisher {

namespace transport {
// Defined in transport/libmoq_publisher.h (libmoq builds only). Held here by
// shared_ptr so disconnect() can interrupt an in-flight libmoq publish; the
// member stays null when libmoq is not compiled in.
struct LibmoqLiveHandle;
}  // namespace transport

// Deployment configuration for one DRM system, matched to a system found in
// the media by system_id. These fields are not present in the MP4 -- a
// licence URL is deployment data, not media data.
struct DrmSystemConfig {
    std::string system_id;                      // UUID string, the match key
    std::optional<std::string> la_url;
    std::optional<std::string> la_url_type;
    std::optional<std::string> cert_url;
    std::optional<std::string> cert_url_type;
    std::optional<std::string> robustness;
};

// Upper bound for PublisherConfig::audio_group_frames. A group is the unit a
// subscriber joins at and a relay caches, so it is kept short of the length a
// video GOP usually has.
inline constexpr std::uint32_t kMaxAudioGroupFrames = 1000;

struct PublisherConfig {
    DraftVersion draft_version = DraftVersion::kDraft22;
    std::string track_namespace = "media";
    bool forward = false;
    bool publish_catalog = false;
    // Send a PUBLISH for each track immediately after PUBLISH_NAMESPACE, before any
    // subscriber exists. Relays differ here: some accept tracks that way and never
    // forward a SUBSCRIBE upstream, so a publisher waiting for one would stall,
    // while others resolve the track namespace only once a subscriber appears and
    // are disturbed by an early PUBLISH. Off by default because the path that
    // sends it does not process the PUBLISH_OK it would receive, so the request
    // would be made and its answer ignored.
    bool preannounce_tracks = false;
    // Send the MOQT_IMPLEMENTATION Setup Option ("openmoq-publisher/<version>").
    // The drafts say SHOULD, but the value can fingerprint the endpoint, so it is
    // off by default. CLI: --moq-impl-id.
    bool moq_impl_id = false;
    bool include_sap = false;
    bool include_msf_timeline = false;
    // With include_msf_timeline: one timeline track per media track instead of one shared track.
    bool msf_timeline_per_track = false;
    bool split_cmaf_chunks = true;
    bool live_stream_per_object = false;
    bool paced = false;
    bool loop = false;
    // QUIC stack for the libmoq publish route (see transport::LibmoqBackend).
    transport::LibmoqBackend libmoq_backend = transport::LibmoqBackend::kAuto;
    // QUIC library for the MoqtSession publish path (see transport::QuicStack).
    transport::QuicStack quic_stack = transport::QuicStack::kAuto;
    // This publisher is live, or simulating live, unless explicitly told
    // otherwise. VOD semantics are never inferred from the input.
    bool vod = false;
    // Matched to systems found in the media by system_id. A configured system
    // the media carries no pssh for is IGNORED, not emitted -- a
    // contentProtections entry for an absent system would describe protection
    // that does not exist.
    //
    // Content-protection detection and signalling work on the live publish
    // paths (publish_live()'s stdin ingest and publish_live_objects()'s DASH
    // ingest) wherever a real CMAF initialization segment reaches the
    // publisher: the live catalog builders do call attach_content_protection,
    // from the init segment's sinf/schm/schi/tenc boxes and the moov-level
    // pssh siblings, exactly as the batch path does. That detection is
    // independent of drm_systems -- it happens whether or not this field is
    // populated. `parse_cli_options` (src/cli_options.cpp) refuses only
    // `--drm-config` combined with `--live-source srt`: SRT carries MPEG-TS,
    // and the publisher synthesises a CMAF init segment from parsed
    // elementary streams, so there is no sinf/schm/schi/tenc or pssh box for
    // the publisher ever to detect on that path -- a property of the
    // container, not unfinished work. drm_systems itself supplies only
    // optional deployment fields (laURL/certURL/robustness), never protection
    // detection; on the default build (MoqtSession backend, i.e. without
    // -DOPENMOQ_USE_LIBMOQ_PUBLISHER=ON), no live path applies those
    // deployment fields to the catalog even when detection succeeds and this
    // field is populated -- only the batch/VOD path does (see
    // docs/status.md and docs/protocol-mapping.md for the full picture).
    // This holds on both backends: the libmoq stdin path passes drm_systems
    // through but discards the built catalog, so nothing reaches the wire.
    std::vector<DrmSystemConfig> drm_systems;
    // Section 5: a catalog SHOULD be republished after enough time has passed
    // that it might fall out of a relay cache. Zero disables republication,
    // which is the historical behaviour.
    std::chrono::seconds catalog_republish_interval{0};
    // MoqTransport section 2.5: a publisher that restarts and resumes the same
    // track can avoid reusing Group IDs by starting above every group it used
    // before, for example from the current time (time_based_initial_group_id).
    // publish_live() numbers its live media groups and its catalog groups from
    // this value. Zero, the default, numbers from 0. The constructor and
    // set_config() throw std::runtime_error for a value above kMaxGroupId
    // (moq_draft.h).
    // publish_live_objects() sends the Group IDs its source supplies, and the
    // batch publish() path does not use this field.
    std::uint64_t initial_group_id = 0;
    // MSF section 5.2.12: when set and live stdin input carries two or more
    // video tracks, publish_live() gives each video track this altGroup,
    // declaring them alternate versions of the same content. That needs
    // time-aligned tracks (MSF section 4), which only the caller can know, so
    // it is never inferred. Unset, the default, writes no altGroup. Audio
    // tracks, SRT input, publish_live_objects(), and the batch publish() path
    // do not use this field; the libmoq backend refuses it.
    std::optional<std::uint32_t> video_alt_group;
    // Opt-in publisher priority per kind of track (see publisher_priority.h).
    // Unset, the default, sends no DEFAULT_PUBLISHER_PRIORITY and leaves every
    // track at 128. Requires draft 18 or later; the libmoq backend refuses it.
    std::optional<PublisherPriorities> publisher_priorities;
    // Recent media Objects kept to answer FETCH (see fetch_retention.h). Off
    // by default. Applies to publish_live_objects() on draft 18 only: the
    // constructor and set_config() throw std::runtime_error for another draft
    // or an unusable window, and publish(), publish_live(), and the libmoq
    // backend refuse it.
    FetchRetention fetch_retention;
    // Bounds the wait for the first subscriber, and each read of a request
    // message on a request stream.
    std::chrono::seconds subscriber_timeout = std::chrono::seconds(30);
    // publish_live_objects() on the MoqtSession backend: wait for the first
    // subscriber without a deadline instead of returning once
    // subscriber_timeout has passed. subscriber_timeout still bounds request
    // stream reads. Whatever this is set to, the deadline never applies after
    // the first subscriber: the last subscriber leaving does not end a live
    // publish, which keeps reading its source and ends with it. The libmoq
    // backend refuses this setting, and the publish_live() overloads (stdin,
    // SRT) ignore it.
    bool await_subscriber_indefinitely = false;
    cat4moq::AuthorizationConfig authorization;
    MediaPackaging media_packaging = MediaPackaging::kCmaf;
    // Catalog draft (MSF-01 version "1" or MSF-02 version "draft-02").
    MsfVersion msf_version = MsfVersion::k02;
    // LOC only (media_packaging == kLoc): how many audio frames each audio
    // group holds, 1 to kMaxAudioGroupFrames. Objects of different groups
    // never share a subgroup stream, so one frame per group, the default,
    // opens a stream per frame (about 47 a second for 48 kHz AAC). A larger
    // value opens fewer streams, but a subscriber that joins mid-group waits
    // for the next group. Each frame is written when it arrives; on the live
    // stdin and SRT paths the frame that fills a group also ends its stream,
    // while publish_live_objects() (LL-DASH) ends it when the next group
    // starts, and the batch path only plans objects and emits files. Video
    // groups are not affected: they still start at each independent frame.
    // CMAF and LOCMAF refuse a value other than 1. CLI: --audio-group-frames.
    std::uint32_t audio_group_frames = 1;
    // LOCMAF only (media_packaging == kLocmaf): the LOCMAF packaging version.
    // 0.3 (draft-einarsson-moq-locmaf-01, the default) signals catalog
    // locmafVersion "0.3". 0.4 (draft-einarsson-moq-locmaf-02) signals
    // "packagingMetadata": "version=0.4" instead, which needs the MSF-02
    // catalog, and carries each chunk's mfhd sequence number. A receiver
    // subscribes only to a version it supports. CLI: --locmaf-version.
    LocmafVersion locmaf_version = LocmafVersion::k03;
};

// Milliseconds since the Unix epoch, read from the system clock, for use as
// PublisherConfig::initial_group_id (MoqTransport section 2.5). A restarted
// publisher stays above its previous run's Group IDs only if that run
// published fewer groups than milliseconds passed between its start and the
// restart, and the clock did not step backwards in between.
std::uint64_t time_based_initial_group_id();

struct PreparedPublish {
    std::vector<std::uint8_t> input_bytes;
    PublishPlan plan;
};

struct PublisherStats {
    bool publishing_live = false;
    std::uint64_t bytes_published = 0;
    std::uint64_t objects_published = 0;
    std::uint64_t groups_published = 0;
    bool split_cmaf_chunks = true;
    bool include_sap = false;
    bool include_msf_timeline = false;
    transport::TransportKind transport = transport::TransportKind::kRawQuic;
    std::string host;
    std::uint16_t port = 0;
    std::string path;
    std::string connection_id;
    // True while the relay has accepted the publisher's namespace in the
    // current session (PUBLISH_NAMESPACE_OK, or REQUEST_OK from draft 16; on
    // the libmoq backend, once its media sender is ready). False before the
    // answer, after a rejection, and once the session ends or is replaced.
    bool namespace_accepted = false;
    // The latest reading of the current connection's path (rtt, congestion
    // window, losses), on the raw QUIC transport. Empty with no connection,
    // and on the WebTransport and libmoq backends.
    std::optional<transport::PathQuality> path_quality;
    // Per track, over every session of this Publisher: what went out, when
    // the last Object did, and what was skipped and why. A track appears once
    // an Object of it was sent or skipped. Only publish_live_objects() counts
    // skips. Empty on the libmoq backend.
    std::vector<transport::TrackPublishStats> tracks;
    // The subscriptions the current session serves. This and tracks_forwarding
    // are set only by publish_live_objects(); 0 otherwise.
    std::uint64_t subscriptions_active = 0;
    // The tracks the current session sends Objects of: those with a
    // subscription, and those a relay asked to be forwarded in its PUBLISH_OK
    // without one (so it can exceed 0 while subscriptions_active is 0). 0 with
    // no publish running.
    std::uint64_t tracks_forwarding = 0;
    // The relay's refusals of this Publisher's requests, by request and code,
    // and the GOAWAY messages it sent, over every session.
    std::vector<transport::RelayRejectionStats> requests_rejected;
    std::uint64_t goaway_received = 0;
    std::string last_error;
};

struct LiveSrtCaller {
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

struct LiveIngestConfig {
    bool use_stdin = false;
    std::vector<LiveSrtCaller> srt_callers;
};

// Carries a live publish across retries of the same input. publish_live()
// fills it when a session fails and reads it on the next call, so a retry
// resumes the way a draft-22 GOAWAY migration does: stdin replays the init
// segment and unsent media, and media and catalog Group IDs continue above
// the last ones sent instead of restarting at initial_group_id
// (MoqTransport section 2.5). publish_live() clears it after a successful
// publish. Pass the same object to every attempt on one input.
struct LiveResumeState {
    std::vector<std::uint8_t> bytes;
    std::uint64_t group_floor = 0;
    std::uint64_t catalog_group_floor = 0;
};

class Publisher {
public:
    using TransportFactory = std::function<std::unique_ptr<transport::PublisherTransport>(transport::TransportKind)>;

    explicit Publisher(PublisherConfig config = {}, TransportFactory transport_factory = {});

    const PublisherConfig& config() const;
    void set_config(const PublisherConfig& config);

    PreparedPublish prepare_file(const std::filesystem::path& path) const;
    PreparedPublish prepare_stream(std::istream& input, std::string_view source_name) const;

    std::string render_plan(const PreparedPublish& prepared) const;
    void emit_objects(const PreparedPublish& prepared, const std::filesystem::path& output_dir) const;

    transport::TransportStatus publish(const PreparedPublish& prepared,
                                       const transport::EndpointConfig& endpoint,
                                       const transport::TlsConfig& tls = {},
                                       bool endpoint_alpn_overridden = false) const;
    transport::TransportStatus publish_file(const std::filesystem::path& path,
                                            const transport::EndpointConfig& endpoint,
                                            const transport::TlsConfig& tls = {},
                                            bool endpoint_alpn_overridden = false) const;
    transport::TransportStatus publish_stream(std::istream& input,
                                              std::string_view source_name,
                                              const transport::EndpointConfig& endpoint,
                                              const transport::TlsConfig& tls = {},
                                              bool endpoint_alpn_overridden = false) const;
    transport::TransportStatus publish_live(std::istream& input,
                                            const transport::EndpointConfig& endpoint,
                                            const transport::TlsConfig& tls = {},
                                            bool endpoint_alpn_overridden = false) const;
    transport::TransportStatus publish_live(const LiveIngestConfig& ingest,
                                            std::istream* stdin_input,
                                            const transport::EndpointConfig& endpoint,
                                            const transport::TlsConfig& tls = {},
                                            bool endpoint_alpn_overridden = false,
                                            LiveResumeState* resume = nullptr) const;
    transport::TransportStatus publish_live_objects(const LiveObjectSource& source,
                                                    const transport::EndpointConfig& endpoint,
                                                    const transport::TlsConfig& tls = {},
                                                    bool endpoint_alpn_overridden = false) const;
    transport::TransportStatus disconnect(std::uint64_t application_error_code = 0) const;
    // End the broadcast per MSF section 11.3: publish the final independent
    // catalog (kConvertToVod marks every track not live and adds
    // trackDuration where known; kTerminate marks isComplete true with an
    // empty tracks array), then send PUBLISH_DONE with status 0x2 Track
    // Ended for all requests this session still tracks. Returns a failure
    // status when no session is active. The final catalog write only
    // happens for a session driven through publish_live(): a session driven
    // through the batch publish() plan path or publish_live_objects() never
    // populates MoqtSession's CatalogPublisher, so end_broadcast() skips that
    // write rather than guess which track alias is "catalog".
    transport::TransportStatus end_broadcast(EndBroadcastMode mode) const;
    PublisherStats stats() const;
    [[deprecated("Use stats(); live polling is not supported by the blocking publish API.")]]
    std::string stats_json() const;

private:
    struct ActiveSession;
    struct StatsSnapshot {
        bool active = false;
        bool connected = false;
        bool publishing_live = false;
        std::uint64_t bytes_published = 0;
        std::uint64_t objects_published = 0;
        std::uint64_t groups_published = 0;
        transport::TransportKind transport = transport::TransportKind::kRawQuic;
        std::string host;
        std::uint16_t port = 0;
        std::string path;
        std::string connection_id;
        std::string last_error;
    };

    static TransportFactory default_transport_factory(transport::QuicStack stack = transport::QuicStack::kAuto);
    transport::EndpointConfig resolve_endpoint(const transport::EndpointConfig& endpoint,
                                               bool endpoint_alpn_overridden) const;
    bool set_active_session(std::shared_ptr<ActiveSession> active,
                            const transport::EndpointConfig& endpoint,
                            bool publishing_live) const;
    bool finish_connect(const std::shared_ptr<ActiveSession>& active) const;
    bool stop_requested() const;
    transport::TransportStatus finish_stopped_publish(const std::shared_ptr<ActiveSession>& active,
                                                      bool connected) const;
    void clear_active_session(const std::shared_ptr<ActiveSession>& active,
                              bool connected,
                              const std::string& last_error) const;
    // Whether a publish goes to the libmoq backend: in libmoq builds, with no
    // injected TransportFactory, for a draft libmoq speaks (16, 18 or 22; 21
    // and 23 use the native backend).
    bool routes_to_libmoq() const;

    PublisherConfig config_;
    TransportFactory transport_factory_;
    // True when the caller injected a custom TransportFactory (e.g. a test
    // mock). When false and libmoq is available, publishing on drafts 16, 18
    // and 22 prefers the libmoq service-tier path over the local MoqtSession.
    bool transport_factory_injected_ = false;
    mutable std::mutex state_mutex_;
    mutable std::shared_ptr<ActiveSession> active_session_;
    // Shared handle for an in-progress libmoq-backed publish (cancel flag +
    // the live endpoint). disconnect() calls request_cancel() on it so a running
    // driver stops promptly AND its blocking wait is interrupted (the libmoq
    // paths do not use active_session_). Guarded by state_mutex_.
    mutable std::shared_ptr<transport::LibmoqLiveHandle> libmoq_live_;
    // Set by disconnect() and cleared when a publish call starts, so the
    // running publish stops instead of reconnecting for a GOAWAY migration;
    // stop_error_code_ is the code it closes with. Guarded by state_mutex_.
    mutable bool stop_requested_ = false;
    mutable std::uint64_t stop_error_code_ = 0;
    mutable StatsSnapshot stats_;
    // Shared with every session this Publisher runs (see PublishCounters).
    std::shared_ptr<transport::PublishCounters> counters_ = std::make_shared<transport::PublishCounters>();
};

}  // namespace openmoq::publisher
