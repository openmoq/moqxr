#pragma once

#include <filesystem>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "openmoq/publisher/cat4moq.h"
#include "openmoq/publisher/drm_config.h"
#include "openmoq/publisher/fetch_retention.h"
#include "openmoq/publisher/media_packaging.h"
#include "openmoq/publisher/locmaf_version.h"
#include "openmoq/publisher/msf_version.h"
#include "openmoq/publisher/moq_draft.h"
#include "openmoq/publisher/publisher_priority.h"
#include "openmoq/publisher/transport/publisher_transport.h"

namespace openmoq::publisher {

enum class InputSourceKind {
    kFile,
    kStdin,
};

struct InputSource {
    InputSourceKind kind = InputSourceKind::kFile;
    std::filesystem::path path;
};

enum class LiveSourceKind {
    kAuto,
    kStdin,
    kSrt,
    kDash,
};

struct CliOptions {
    InputSource input_source;
    LiveSourceKind live_source = LiveSourceKind::kAuto;
    std::optional<std::filesystem::path> srt_config_path;
    std::optional<std::string> dash_listen;
    std::string dash_listen_host = "127.0.0.1";
    std::uint16_t dash_listen_port = 8080;
    std::string dash_path_prefix = "/ingest";
    std::size_t dash_queue_depth = 128;
    std::optional<std::filesystem::path> emit_dir;
    // Ordered connection targets. Repeating --endpoint appends failover
    // targets; endpoint remains the primary alias for source compatibility.
    std::vector<transport::EndpointConfig> endpoints;
    std::optional<transport::EndpointConfig> endpoint;
    std::size_t retry_count = 0;
    transport::TransportKind transport = transport::TransportKind::kRawQuic;
    transport::TlsConfig tls;
    DraftVersion draft_version = DraftVersion::kDraft22;
    std::string track_namespace = "media";
    // Retained for source compatibility; decoded into authorization before
    // parse_cli_options returns. Never include this value in diagnostics.
    std::optional<std::string> msf_c4m_token;
    cat4moq::AuthorizationConfig authorization;
    bool endpoint_alpn_overridden = false;
    // True when the operator chose a transport explicitly, either via
    // --transport or via a --url connection requirement (e.g. &connection=wt).
    // False means `transport` merely holds its kRawQuic default. Consulted by
    // --print-msf-urls: a URL should only assert a connection requirement the
    // operator actually chose, never an unstated default.
    bool transport_explicit = false;
    // --webtransport-allow-missing-reset-stream-at; copied into every
    // endpoint (EndpointConfig::webtransport_allow_missing_reset_stream_at).
    bool webtransport_allow_missing_reset_stream_at = false;
    // --quic-idle-timeout, in ms; copied into every endpoint
    // (EndpointConfig::idle_timeout_ms). 0 keeps the picoquic default.
    std::uint32_t quic_idle_timeout_ms = 0;
    // --cc-algo; copied into every endpoint (EndpointConfig::congestion_control).
    // Empty keeps the picoquic default.
    std::string congestion_control;
    bool forward = false;
    bool publish_catalog = false;
    bool include_sap = false;
    bool include_msf_timeline = false;
    bool msf_timeline_per_track = false;
    bool split_cmaf_chunks = true;
    bool stream_per_object = false;
    bool paced = false;
    bool loop = false;
    transport::LibmoqBackend libmoq_backend = transport::LibmoqBackend::kAuto;
    transport::QuicStack quic_stack = transport::QuicStack::kAuto;
    // See PublisherConfig::preannounce_tracks.
    bool preannounce_tracks = false;
    // See PublisherConfig::moq_impl_id.
    bool moq_impl_id = false;
    bool dump_plan = false;
    bool print_msf_urls = false;
    // --version: parse_cli_options returns as soon as it is seen, skipping
    // input/endpoint validation, so "openmoq-publisher --version" works alone.
    bool show_version = false;
    std::chrono::seconds subscriber_timeout = std::chrono::seconds(30);
    // This publisher is live, or simulating live, unless explicitly told
    // otherwise (PublisherConfig::vod's own rule). --vod is the only way to
    // opt into VOD from the moqxr binary.
    bool vod = false;
    // Section 5: a catalog SHOULD be republished after enough time has
    // passed that it might fall out of a relay cache. Zero (the default)
    // disables republication.
    std::chrono::seconds catalog_republish_interval{0};
    // --initial-group-id <N|time>; see PublisherConfig::initial_group_id.
    // "time" is resolved once, during parsing, to milliseconds since the Unix
    // epoch. Live input only.
    std::uint64_t initial_group_id = 0;
    // --video-alt-group <N>; see PublisherConfig::video_alt_group. Live stdin
    // only.
    std::optional<std::uint32_t> video_alt_group;
    // --audio-group-frames <N>; see PublisherConfig::audio_group_frames.
    // --packaging loc only.
    std::uint32_t audio_group_frames = 1;
    // --publisher-priority audio=N,video=N,catalog=N,other=N; see
    // PublisherConfig::publisher_priorities.
    std::optional<PublisherPriorities> publisher_priorities;
    // --fetch-retention-groups <N>; see
    // PublisherConfig::fetch_retention. DASH ingest only.
    FetchRetention fetch_retention;
    // Parsed eagerly by parse_cli_options so a malformed --drm-config file is
    // reported before publishing begins, rather than publishing with partial
    // DRM configuration.
    std::vector<DrmSystemConfig> drm_systems;
    MediaPackaging media_packaging = MediaPackaging::kCmaf;
    // Catalog draft: --msf-version 01|02. MSF-02 is the default.
    MsfVersion msf_version = MsfVersion::k02;
    // --locmaf-version 0.3|0.4; see PublisherConfig::locmaf_version.
    // --packaging locmaf only.
    LocmafVersion locmaf_version = LocmafVersion::k03;
};

CliOptions parse_cli_options(int argc, char** argv);
std::string build_usage(const char* argv0);
// "openmoq-publisher <version_full> (commit <hash>)", the --version output.
std::string build_version_banner();

}  // namespace openmoq::publisher
