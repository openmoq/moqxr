#include "openmoq/publisher/publisher_api.h"
#include "locmaf_packager.h"
#include "loc_packager.h"
#include "loop_timestamps.h"

#include "openmoq/publisher/cmaf_segmenter.h"
#include "openmoq/publisher/mp4_box.h"
#include "openmoq/publisher/transport/moqt_session.h"
#include "openmoq/publisher/transport/picoquic_client.h"
#ifdef OPENMOQ_HAS_QUICST
#include "openmoq/publisher/transport/quicst_client.h"
#endif
#include "openmoq/publisher/transport/webtransport_client.h"
#ifdef OPENMOQ_HAS_LIBMOQ
#include "openmoq/publisher/transport/libmoq_publisher.h"
#endif

#include <algorithm>
#include <atomic>
#include <charconv>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <sstream>
#include <set>
#include <utility>

namespace openmoq::publisher {

namespace {

void validate_packaging(const PublisherConfig& config) {
    if (config.audio_group_frames == 0 || config.audio_group_frames > kMaxAudioGroupFrames) {
        throw std::runtime_error("audio_group_frames must be between 1 and " + std::to_string(kMaxAudioGroupFrames));
    }
    if (config.audio_group_frames != 1 && config.media_packaging != MediaPackaging::kLoc) {
        throw std::runtime_error("audio_group_frames applies to LOC packaging only; CMAF and LOCMAF audio follows the video groups");
    }
    if (config.publisher_priorities && !is_draft18_or_later(config.draft_version)) {
        throw std::runtime_error("publisher priorities require draft 18 or later");
    }
    if (const std::string error = fetch_retention_error(config.fetch_retention); !error.empty()) {
        throw std::runtime_error(error);
    }
    if (config.fetch_retention.enabled() && config.draft_version != DraftVersion::kDraft18) {
        throw std::runtime_error("fetch retention requires draft 18");
    }
    if (config.media_packaging == MediaPackaging::kLoc) {
        if (!is_draft18_or_later(config.draft_version)) throw std::runtime_error("LOC-05 requires draft 18 or later");
        if (!config.split_cmaf_chunks || config.live_stream_per_object) throw std::runtime_error("LOC requires one sample per object and a stream per GOP");
    }
    if (config.locmaf_version != LocmafVersion::k03) {
        if (config.media_packaging != MediaPackaging::kLocmaf) {
            throw std::runtime_error("locmaf_version applies to LOCMAF packaging only");
        }
        if (config.msf_version != MsfVersion::k02) {
            throw std::runtime_error("LOCMAF 0.4 signals its version in packagingMetadata, which requires MSF-02");
        }
    }
    if (config.media_packaging == MediaPackaging::kLocmaf &&
        (!config.split_cmaf_chunks || config.live_stream_per_object)) {
        throw std::runtime_error("LOCMAF requires one chunk per object and one subgroup per group");
    }
}

std::string webtransport_protocol_offer(DraftVersion version) {
    switch (version) {
        case DraftVersion::kDraft14:
            return "";
        case DraftVersion::kDraft16:
            return "\"moqt-16\"";
        case DraftVersion::kDraft17:
            return "\"moqt-17\"";
        case DraftVersion::kDraft18:
            return "\"moqt-18\"";
        case DraftVersion::kDraft21:
            return "\"moqt-21\"";
        case DraftVersion::kDraft22:
            return "\"moqt-22\"";
        case DraftVersion::kDraft23:
            return "\"moqt-23\"";
    }

    return "";
}

std::string json_escape(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (const char c : input) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    return out;
}

struct BatchPublishStats {
    std::uint64_t bytes_published = 0;
    std::uint64_t objects_published = 0;
    std::uint64_t groups_published = 0;
};

BatchPublishStats summarize_batch_publish_stats(const PublishPlan& plan) {
    BatchPublishStats snapshot;
    std::set<std::pair<std::string, std::uint64_t>> groups;
    for (const auto& object : plan.objects) {
        const std::size_t payload_size = !object.owned_payload.empty() ? object.owned_payload.size()
                                                                        : object.payload.size;
        snapshot.bytes_published += static_cast<std::uint64_t>(payload_size);
        snapshot.objects_published += 1;
        groups.emplace(object.track_name, static_cast<std::uint64_t>(object.group_id));
    }
    snapshot.groups_published = static_cast<std::uint64_t>(groups.size());
    return snapshot;
}

// A failed connect is retryable, unless the transport found a configuration
// error that a retry of this endpoint cannot fix.
transport::FailureKind connect_failure_kind(const transport::TransportStatus& status) {
    return status.failure_kind == transport::FailureKind::kEndpointPermanent ? transport::FailureKind::kEndpointPermanent
                                                                            : transport::FailureKind::kRetryable;
}

transport::FailureKind publish_failure_kind(
    const transport::TransportStatus& status,
    const transport::PublisherTransport& publisher_transport) {
    if (status.failure_kind != transport::FailureKind::kFatal) {
        return status.failure_kind;
    }
    const transport::ConnectionState state = publisher_transport.state();
    if (state == transport::ConnectionState::kClosed ||
        state == transport::ConnectionState::kFailed) {
        return transport::FailureKind::kRetryable;
    }
    return transport::FailureKind::kFatal;
}

constexpr std::size_t kMaxGoawayMigrations = 8;

transport::EndpointConfig migration_endpoint(const transport::EndpointConfig& current, std::string_view uri,
                                             DraftVersion draft) {
    if (uri.empty())
        return current;
    const std::string_view scheme = uri.starts_with("moqt://") ? "moqt://" : "https://";
    if ((!uri.starts_with("moqt://") && !uri.starts_with("https://")) || uri.find('#') != std::string_view::npos ||
        uri.find_first_of("\r\n\t ") != std::string_view::npos) {
        throw std::runtime_error("unsupported migration URI scheme or syntax");
    }
    uri.remove_prefix(scheme.size());
    const auto path_start = uri.find_first_of("/?");
    const auto authority = uri.substr(0, path_start);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        throw std::runtime_error("invalid migration URI authority");
    }
    std::string_view host, port_text;
    if (authority.front() == '[') {
        const auto end = authority.find(']');
        if (end == std::string_view::npos || end == 1)
            throw std::runtime_error("invalid migration URI IPv6 host");
        host = authority.substr(1, end - 1);
        const auto rest = authority.substr(end + 1);
        if (!rest.empty()) {
            if (rest.front() != ':' || rest.size() == 1)
                throw std::runtime_error("invalid migration URI port");
            port_text = rest.substr(1);
        }
    } else {
        const auto colon = authority.find(':');
        host = authority.substr(0, colon);
        if (host.empty() || host.find_first_of("[]") != std::string_view::npos)
            throw std::runtime_error("invalid migration URI host");
        if (colon != std::string_view::npos) {
            port_text = authority.substr(colon + 1);
            if (port_text.empty())
                throw std::runtime_error("invalid migration URI port");
        }
    }
    unsigned port = 443;
    if (!port_text.empty()) {
        const auto [end, error] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
        if (error != std::errc{} || end != port_text.data() + port_text.size() || port == 0 || port > 65535) {
            throw std::runtime_error("invalid migration URI port");
        }
    }
    auto endpoint = current;
    endpoint.transport =
        scheme == "moqt://" ? transport::TransportKind::kRawQuic : transport::TransportKind::kWebTransport;
    if (endpoint.transport != current.transport) {
        endpoint.alpn =
            endpoint.transport == transport::TransportKind::kRawQuic ? default_alpn(draft) : "h3";
        endpoint.application_protocol = endpoint.transport == transport::TransportKind::kRawQuic
                                            ? default_alpn(draft)
                                            : webtransport_protocol_offer(draft);
    }
    endpoint.host = std::string(host);
    endpoint.port = static_cast<std::uint16_t>(port);
    endpoint.sni = endpoint.host;
    endpoint.path = path_start == std::string_view::npos ? "/" : std::string(uri.substr(path_start));
    if (endpoint.path.front() == '?')
        endpoint.path.insert(endpoint.path.begin(), '/');
    endpoint.path_explicit = true;
    return endpoint;
}

transport::TransportStatus prepare_migration(const transport::TransportStatus& status, std::size_t migrations,
                                             DraftVersion draft, transport::EndpointConfig& endpoint) {
    if (migrations == kMaxGoawayMigrations) {
        return transport::TransportStatus::failure("GOAWAY migration limit exceeded");
    }
    try {
        endpoint = migration_endpoint(endpoint, *status.migration_uri, draft);
        return transport::TransportStatus::success();
    } catch (const std::runtime_error& error) {
        return transport::TransportStatus::failure(error.what());
    }
}

// Only MoqtSession::publish_live_objects keeps media Objects for FETCH.
constexpr const char* kFetchRetentionLiveObjectsOnly = "fetch retention applies to publish_live_objects only";

#ifdef OPENMOQ_ENABLE_LIBMOQ_PUBLISHER
// libmoq publishes drafts 16, 18 and 22; other drafts use MoqtSession.
bool libmoq_publishes_draft(DraftVersion draft) {
    return draft == DraftVersion::kDraft16 || draft == DraftVersion::kDraft18 ||
           draft == DraftVersion::kDraft22;
}

// libmoq's media sender numbers Group IDs itself and offers no setting for the
// first one, so the libmoq routes refuse a non-zero initial_group_id rather
// than publish from 0 while the caller expects otherwise.
constexpr const char* kLibmoqInitialGroupIdUnsupported =
    "initial_group_id is not supported by the libmoq publishing backend";
// libmoq builds that backend's catalog itself, so a video_alt_group would not
// reach the published catalog.
constexpr const char* kLibmoqVideoAltGroupUnsupported =
    "video_alt_group is not supported by the libmoq publishing backend";
// libmoq sends its own PUBLISH and SUBSCRIBE_OK and schedules its own streams.
constexpr const char* kLibmoqPublisherPrioritiesUnsupported =
    "publisher priorities are not supported by the libmoq publishing backend";
// libmoq runs its own session, which never sees this window.
constexpr const char* kLibmoqFetchRetentionUnsupported =
    "fetch retention is not supported by the libmoq publishing backend";

// libmoq builds that backend's catalog itself. A moq5 whose sender takes
// catalog_revision is given msf_version; an older one always writes MSF-01
// (version "1"). MSF-02 is the default, so refusing it there like the settings
// above would refuse every libmoq publish: say so once per process instead.
void warn_libmoq_msf_version(MsfVersion version) {
    static std::atomic<bool> warned{false};
    if (!transport::kLibmoqSelectsMsfRevision && version != MsfVersion::k01 && !warned.exchange(true)) {
        std::clog << "libmoq: the libmoq publishing backend writes an MSF-01 catalog (version \"1\"); "
                     "--msf-version 02, the default, does not apply to it\n";
    }
}
#endif

void validate_initial_group_id(const PublisherConfig& config) {
    if (config.initial_group_id > kMaxGroupId) {
        throw std::runtime_error("initial Group ID exceeds 2^62-1");
    }
}

}  // namespace

std::uint64_t time_based_initial_group_id() {
    const auto since_epoch = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch());
    return since_epoch.count() > 0 ? static_cast<std::uint64_t>(since_epoch.count()) : 0;
}

namespace {
struct PriorTotals {
    std::uint64_t bytes = 0;
    std::uint64_t objects = 0;
    std::uint64_t groups = 0;
};
}  // namespace


struct Publisher::ActiveSession {
    std::unique_ptr<transport::PublisherTransport> transport;
    std::unique_ptr<transport::MoqtSession> session;
    // True while connect() runs on the publish thread. Guarded by the
    // publisher's state_mutex_.
    bool connecting = true;
    // What earlier sessions of the same publish (draft-22 migrations) already
    // sent. Guarded by the publisher's state_mutex_.
    PriorTotals prior;

    // Closes the session once. disconnect() can run on another thread while a
    // publish closes the same session on its failure path, and the transport
    // frees its QUIC context in close(): a second caller waits for the first
    // close and gets its status.
    transport::TransportStatus close(std::uint64_t application_error_code) {
        std::call_once(close_once_, [&] { close_status_ = session->close(application_error_code); });
        return close_status_;
    }

private:
    std::once_flag close_once_;
    transport::TransportStatus close_status_ = transport::TransportStatus::success();
};

// Copies what a session sent, with the totals of the sessions before it, into
// a stats snapshot. stats() reads the live session only while it is the active
// one, so the ends of a publish (a stop, a failure, a migration) call this
// before they drop it; the success paths overwrite the result with the final
// totals.
template <typename Snapshot, typename Active>
void keep_session_totals(Snapshot& snapshot, const Active& active) {
    if (!active.session) {
        return;
    }
    const auto session_stats = active.session->publish_stats();
    snapshot.bytes_published = active.prior.bytes + session_stats.bytes_published;
    snapshot.objects_published = active.prior.objects + session_stats.objects_published;
    snapshot.groups_published = active.prior.groups + session_stats.groups_published;
}

Publisher::Publisher(PublisherConfig config, TransportFactory transport_factory)
    : config_(std::move(config)),
      transport_factory_(std::move(transport_factory)) {
    validate_packaging(config_);
    validate_initial_group_id(config_);
    cat4moq::validate_authorization(config_.authorization, config_.draft_version);
    transport_factory_injected_ = static_cast<bool>(transport_factory_);
    if (!transport_factory_) {
#ifndef OPENMOQ_HAS_QUICST
        if (config_.quic_stack == transport::QuicStack::kQuicst) {
            throw std::runtime_error("quicst support is not enabled in this build (OPENMOQ_ENABLE_QUICST)");
        }
#endif
        transport_factory_ = default_transport_factory(config_.quic_stack);
    }
}

const PublisherConfig& Publisher::config() const {
    return config_;
}

void Publisher::set_config(const PublisherConfig& config) {
    validate_packaging(config);
    validate_initial_group_id(config);
    cat4moq::validate_authorization(config.authorization, config.draft_version);
    config_ = config;
}

PreparedPublish Publisher::prepare_file(const std::filesystem::path& path) const {
    // A looped publish replays the plan, so its audio must not outlast the video period (see trim_plan_for_loop).
    const auto finish = [this](PreparedPublish prepared) {
        if (config_.loop) trim_plan_for_loop(prepared.plan);
        return prepared;
    };
    const ParsedMp4 parsed_mp4 = parse_mp4_file(path.string());
    if (config_.media_packaging == MediaPackaging::kLoc) {
        return finish({parsed_mp4.bytes, prepare_loc_plan(parsed_mp4, config_)});
    }
    if (config_.media_packaging == MediaPackaging::kLocmaf) {
        return finish({parsed_mp4.bytes, prepare_locmaf_plan(parsed_mp4, config_)});
    }
    const SegmentedMp4 segmented_mp4 = segment_for_cmaf(parsed_mp4, config_.split_cmaf_chunks ? CmafObjectMode::kSplit
                                                                                               : CmafObjectMode::kCoalesced);
    return finish(PreparedPublish{
        .input_bytes = parsed_mp4.bytes,
        .plan = build_publish_plan(segmented_mp4,
                                   config_.draft_version,
                                   config_.include_sap,
                                   config_.include_msf_timeline,
                                   config_.vod,
                                   config_.drm_systems,
                                   config_.msf_version,
                                   config_.msf_timeline_per_track,
                                   config_.paced && !config_.loop && !config_.vod),
    });
}

PreparedPublish Publisher::prepare_stream(std::istream& input, std::string_view source_name) const {
    // A looped publish replays the plan, so its audio must not outlast the video period (see trim_plan_for_loop).
    const auto finish = [this](PreparedPublish prepared) {
        if (config_.loop) trim_plan_for_loop(prepared.plan);
        return prepared;
    };
    const ParsedMp4 parsed_mp4 = parse_mp4_stream(input, source_name);
    if (config_.media_packaging == MediaPackaging::kLoc) {
        return finish({parsed_mp4.bytes, prepare_loc_plan(parsed_mp4, config_)});
    }
    if (config_.media_packaging == MediaPackaging::kLocmaf) {
        return finish({parsed_mp4.bytes, prepare_locmaf_plan(parsed_mp4, config_)});
    }
    const SegmentedMp4 segmented_mp4 = segment_for_cmaf(parsed_mp4, config_.split_cmaf_chunks ? CmafObjectMode::kSplit
                                                                                               : CmafObjectMode::kCoalesced);
    return finish(PreparedPublish{
        .input_bytes = parsed_mp4.bytes,
        .plan = build_publish_plan(segmented_mp4,
                                   config_.draft_version,
                                   config_.include_sap,
                                   config_.include_msf_timeline,
                                   config_.vod,
                                   config_.drm_systems,
                                   config_.msf_version,
                                   config_.msf_timeline_per_track,
                                   config_.paced && !config_.loop && !config_.vod),
    });
}

std::string Publisher::render_plan(const PreparedPublish& prepared) const {
    return render_publish_plan(prepared.plan);
}

void Publisher::emit_objects(const PreparedPublish& prepared, const std::filesystem::path& output_dir) const {
    emit_plan_objects(prepared.plan, prepared.input_bytes, output_dir);
}

transport::TransportStatus Publisher::publish(const PreparedPublish& prepared,
                                              const transport::EndpointConfig& endpoint,
                                              const transport::TlsConfig& tls,
                                              bool endpoint_alpn_overridden) const {
    if (config_.fetch_retention.enabled()) {
        return transport::TransportStatus::failure(kFetchRetentionLiveObjectsOnly);
    }
#ifdef OPENMOQ_ENABLE_LIBMOQ_PUBLISHER
    // Batch publishing on drafts 16 and 18 prefers the libmoq service tier
    // unless a custom TransportFactory was injected (tests still exercise the
    // local path). The live paths (stdin, SRT, LiveObjectSource) route to
    // libmoq in their own methods below; the MoqtSession transport serves
    // injected-factory callers, drafts libmoq does not speak, and builds
    // without libmoq.
    if (routes_to_libmoq()) {
        if (config_.publisher_priorities) {
            return transport::TransportStatus::failure(kLibmoqPublisherPrioritiesUnsupported);
        }
        warn_libmoq_msf_version(config_.msf_version);
        if (config_.media_packaging == MediaPackaging::kLoc || config_.media_packaging == MediaPackaging::kLocmaf ||
            std::any_of(prepared.plan.tracks.begin(), prepared.plan.tracks.end(),
                        [](const auto& track) { return track.packaging == "loc" || track.packaging == "locmaf"; })) {
            return transport::TransportStatus::failure("LOC/LOCMAF is not supported by the libmoq publishing backend");
        }
        // libmoq runs its own WebTransport client, which this opt-out cannot reach.
        if (endpoint.webtransport_allow_missing_reset_stream_at) {
            return transport::TransportStatus::failure(
                "--webtransport-allow-missing-reset-stream-at is not supported by the libmoq publishing backend");
        }
        if (endpoint.idle_timeout_ms != 0) {
            return transport::TransportStatus::failure(
                "--quic-idle-timeout is not supported by the libmoq publishing backend");
        }
        if (!endpoint.congestion_control.empty()) {
            return transport::TransportStatus::failure(
                "--cc-algo is not supported by the libmoq publishing backend");
        }
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            stop_requested_ = false;
        }
        const transport::EndpointConfig resolved_endpoint =
            resolve_endpoint(endpoint, endpoint_alpn_overridden);
        const PublishPlan materialized =
            materialize_publish_plan(prepared.plan, prepared.input_bytes);
        auto live = std::make_shared<transport::LibmoqLiveHandle>();
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            libmoq_live_ = live;
            // A disconnect() that ran while the endpoint was resolved or the
            // plan materialized found no handle to cancel; honour it here.
            if (stop_requested_) {
                live->cancel.store(true);
            }
        }
        transport::LibmoqPublishStats libmoq_stats;
        const transport::TransportStatus status = transport::publish_plan_via_libmoq(
            materialized, config_, resolved_endpoint, tls, libmoq_stats, live.get());
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (libmoq_live_ == live) {
                libmoq_live_.reset();
            }
        }
        if (!status.ok) {
            std::lock_guard<std::mutex> lock(state_mutex_);
            stats_.active = false;
            stats_.connected = false;
            stats_.publishing_live = false;
            stats_.last_error = status.message;
            return status;
        }
        std::lock_guard<std::mutex> lock(state_mutex_);
        stats_.active = false;
        stats_.connected = true;
        stats_.publishing_live = false;
        stats_.transport = resolved_endpoint.transport;
        stats_.host = resolved_endpoint.host;
        stats_.port = resolved_endpoint.port;
        stats_.path = resolved_endpoint.path;
        stats_.bytes_published = libmoq_stats.bytes_published;
        stats_.objects_published = libmoq_stats.objects_published;
        stats_.groups_published = libmoq_stats.groups_published;
        stats_.last_error.clear();
        return status;
    }
#endif
    if (!transport_factory_) {
        return transport::TransportStatus::failure("publisher transport factory is not configured");
    }
    auto resolved_endpoint = resolve_endpoint(endpoint, endpoint_alpn_overridden);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stop_requested_ = false;
    }
    for (std::size_t migrations = 0; ; ++migrations) {
        auto active = std::make_shared<ActiveSession>();
        active->transport = transport_factory_(resolved_endpoint.transport);
        if (!active->transport) {
            return transport::TransportStatus::failure("failed to create requested transport");
        }

        active->session = std::make_unique<transport::MoqtSession>(
            *active->transport,
            config_.track_namespace,
            config_.forward,
            config_.publish_catalog,
            config_.paced,
            config_.loop,
            config_.subscriber_timeout,
            config_.authorization);
        active->session->set_publish_counters(counters_);
        active->session->set_catalog_republish_interval(config_.catalog_republish_interval);
        active->session->set_preannounce_tracks(config_.preannounce_tracks);
        active->session->set_moq_impl_id(config_.moq_impl_id);
        active->session->set_await_subscriber_indefinitely(config_.await_subscriber_indefinitely);
        active->session->set_media_packaging(config_.media_packaging);
        active->session->set_msf_version(config_.msf_version);
        active->session->set_publisher_priorities(config_.publisher_priorities);

        if (!set_active_session(active, resolved_endpoint, false)) {
            return transport::TransportStatus::success();
        }
        transport::TransportStatus status = active->session->connect(resolved_endpoint, tls);
        if (!finish_connect(active)) {
            return finish_stopped_publish(active, status.ok);
        }
        if (!status.ok) {
            const std::string error = "transport connect failed: " + status.message;
            clear_active_session(active, false, error);
            return transport::TransportStatus::failure(error, connect_failure_kind(status));
        }

        const PublishPlan materialized = materialize_publish_plan(prepared.plan, prepared.input_bytes);
        status = active->session->publish(materialized);
        if (!status.ok && stop_requested()) {
            return finish_stopped_publish(active, true);
        }
        if (!status.ok && status.migration_uri && is_draft22_or_later(config_.draft_version)) {
            static_cast<void>(active->close(0));
            clear_active_session(active, false, {});
            const auto migration_status =
                prepare_migration(status, migrations, config_.draft_version, resolved_endpoint);
            if (!migration_status.ok) {
                clear_active_session(active, false, migration_status.message);
                return migration_status;
            }
            continue;
        }
        if (!status.ok) {
            const std::string error = "transport publish failed: " + status.message;
            const transport::FailureKind failure_kind =
                publish_failure_kind(status, *active->transport);
            static_cast<void>(active->close(0));
            clear_active_session(active, true, error);
            status.message = error;
            status.failure_kind = failure_kind;
            return status;
        }
        {
            const auto batch_stats = summarize_batch_publish_stats(materialized);
            std::lock_guard<std::mutex> lock(state_mutex_);
            stats_.bytes_published = batch_stats.bytes_published;
            stats_.objects_published = batch_stats.objects_published;
            stats_.groups_published = batch_stats.groups_published;
        }

        return transport::TransportStatus::success();
    }
}

transport::TransportStatus Publisher::publish_file(const std::filesystem::path& path,
                                                   const transport::EndpointConfig& endpoint,
                                                   const transport::TlsConfig& tls,
                                                   bool endpoint_alpn_overridden) const {
    const PreparedPublish prepared = prepare_file(path);
    return publish(prepared, endpoint, tls, endpoint_alpn_overridden);
}

transport::TransportStatus Publisher::publish_stream(std::istream& input,
                                                     std::string_view source_name,
                                                     const transport::EndpointConfig& endpoint,
                                                     const transport::TlsConfig& tls,
                                                     bool endpoint_alpn_overridden) const {
    const PreparedPublish prepared = prepare_stream(input, source_name);
    return publish(prepared, endpoint, tls, endpoint_alpn_overridden);
}

transport::TransportStatus Publisher::publish_live(std::istream& input,
                                                   const transport::EndpointConfig& endpoint,
                                                   const transport::TlsConfig& tls,
                                                   bool endpoint_alpn_overridden) const {
    LiveIngestConfig ingest;
    ingest.use_stdin = true;
    return publish_live(ingest, &input, endpoint, tls, endpoint_alpn_overridden);
}

transport::TransportStatus Publisher::publish_live(const LiveIngestConfig& ingest,
                                                   std::istream* stdin_input,
                                                   const transport::EndpointConfig& endpoint,
                                                   const transport::TlsConfig& tls,
                                                   bool endpoint_alpn_overridden,
                                                   LiveResumeState* resume) const {
    if (config_.fetch_retention.enabled()) {
        return transport::TransportStatus::failure(kFetchRetentionLiveObjectsOnly);
    }
#ifdef OPENMOQ_ENABLE_LIBMOQ_PUBLISHER
    if (routes_to_libmoq() && (ingest.use_stdin || !ingest.srt_callers.empty()) && config_.publisher_priorities) {
        return transport::TransportStatus::failure(kLibmoqPublisherPrioritiesUnsupported);
    }
    if (routes_to_libmoq() && (config_.media_packaging == MediaPackaging::kLoc || config_.media_packaging == MediaPackaging::kLocmaf)) {
        return transport::TransportStatus::failure("LOC/LOCMAF is not supported by the libmoq publishing backend");
    }
    if (routes_to_libmoq() && ingest.use_stdin && ingest.srt_callers.empty() &&
        endpoint.webtransport_allow_missing_reset_stream_at) {
        return transport::TransportStatus::failure(
            "--webtransport-allow-missing-reset-stream-at is not supported by the libmoq publishing backend");
    }
    // Live stdin and SRT publishing prefer the libmoq service tier unless a
    // custom TransportFactory was injected. (publish_live_objects routes to
    // libmoq in its own method.)
    if (routes_to_libmoq() && ingest.use_stdin && ingest.srt_callers.empty()) {
        if (config_.initial_group_id != 0) {
            return transport::TransportStatus::failure(kLibmoqInitialGroupIdUnsupported);
        }
        if (config_.video_alt_group) {
            return transport::TransportStatus::failure(kLibmoqVideoAltGroupUnsupported);
        }
        warn_libmoq_msf_version(config_.msf_version);
        if (stdin_input == nullptr) {
            return transport::TransportStatus::failure("live stdin publish requires an input stream");
        }
        const transport::EndpointConfig resolved_endpoint =
            resolve_endpoint(endpoint, endpoint_alpn_overridden);
        auto live = std::make_shared<transport::LibmoqLiveHandle>();
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            libmoq_live_ = live;
        }
        transport::LibmoqPublishStats libmoq_stats;
        const transport::TransportStatus status = transport::publish_live_stdin_via_libmoq(
            *stdin_input, config_, resolved_endpoint, tls, libmoq_stats, live.get());
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (libmoq_live_ == live) {
            libmoq_live_.reset();
        }
        stats_.active = false;
        stats_.connected = status.ok;
        stats_.publishing_live = false;
        stats_.transport = resolved_endpoint.transport;
        stats_.host = resolved_endpoint.host;
        stats_.port = resolved_endpoint.port;
        stats_.path = resolved_endpoint.path;
        stats_.bytes_published = libmoq_stats.bytes_published;
        stats_.objects_published = libmoq_stats.objects_published;
        stats_.groups_published = libmoq_stats.groups_published;
        stats_.last_error = status.ok ? std::string() : status.message;
        return status;
    }
    // SRT-only live publishing also prefers the libmoq service tier. Mixed
    // stdin+SRT does not match either branch and falls through to the old path
    // below, which rejects it (consistent with existing validation).
    if (routes_to_libmoq() && !ingest.use_stdin && !ingest.srt_callers.empty()) {
        if (config_.initial_group_id != 0) {
            return transport::TransportStatus::failure(kLibmoqInitialGroupIdUnsupported);
        }
        warn_libmoq_msf_version(config_.msf_version);
        std::vector<LiveSrtCallerRuntimeConfig> runtime_callers;
        runtime_callers.reserve(ingest.srt_callers.size());
        for (const auto& caller : ingest.srt_callers) {
            LiveSrtCallerRuntimeConfig rc;
            rc.id = caller.id;
            rc.endpoint = caller.endpoint;
            rc.mode = caller.mode;
            rc.fragment_on_keyframe = caller.fragment_on_keyframe;
            rc.empty_moov = caller.empty_moov;
            rc.default_base_moof = caller.default_base_moof;
            rc.separate_moof_per_track = caller.separate_moof_per_track;
            rc.target_fragment_duration_ms = caller.target_fragment_duration_ms;
            rc.latency_ms = caller.latency_ms;
            rc.auto_detect_program = caller.auto_detect_program;
            rc.program_number = caller.program_number.value_or(0);
            rc.has_program_number = caller.program_number.has_value();
            rc.video_pid = caller.video_pid.value_or(0);
            rc.has_video_pid = caller.video_pid.has_value();
            rc.audio_pid = caller.audio_pid.value_or(0);
            rc.has_audio_pid = caller.audio_pid.has_value();
            runtime_callers.push_back(std::move(rc));
        }
        const transport::EndpointConfig resolved_endpoint =
            resolve_endpoint(endpoint, endpoint_alpn_overridden);
        auto live = std::make_shared<transport::LibmoqLiveHandle>();
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            libmoq_live_ = live;
        }
        transport::LibmoqPublishStats libmoq_stats;
        const transport::TransportStatus status = transport::publish_live_srt_via_libmoq(
            std::move(runtime_callers), config_, resolved_endpoint, tls, libmoq_stats, live.get());
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (libmoq_live_ == live) {
            libmoq_live_.reset();
        }
        stats_.active = false;
        stats_.connected = status.ok;
        stats_.publishing_live = false;
        stats_.transport = resolved_endpoint.transport;
        stats_.host = resolved_endpoint.host;
        stats_.port = resolved_endpoint.port;
        stats_.path = resolved_endpoint.path;
        stats_.bytes_published = libmoq_stats.bytes_published;
        stats_.objects_published = libmoq_stats.objects_published;
        stats_.groups_published = libmoq_stats.groups_published;
        stats_.last_error = status.ok ? std::string() : status.message;
        return status;
    }
#endif
    if (!transport_factory_) {
        return transport::TransportStatus::failure("publisher transport factory is not configured");
    }
    auto resolved_endpoint = resolve_endpoint(endpoint, endpoint_alpn_overridden);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stop_requested_ = false;
    }
    std::uint64_t prior_bytes = 0, prior_objects = 0, prior_groups = 0;
    std::vector<std::uint8_t> resume_bytes = resume ? resume->bytes : std::vector<std::uint8_t>{};
    std::uint64_t resume_group_floor = resume ? resume->group_floor : 0;
    std::uint64_t resume_catalog_group_floor = resume ? resume->catalog_group_floor : 0;
    for (std::size_t migrations = 0; ; ++migrations) {
        auto active = std::make_shared<ActiveSession>();
        active->prior = {prior_bytes, prior_objects, prior_groups};
        active->transport = transport_factory_(resolved_endpoint.transport);
        if (!active->transport) {
            return transport::TransportStatus::failure("failed to create requested transport");
        }

        active->session = std::make_unique<transport::MoqtSession>(
            *active->transport,
            config_.track_namespace,
            config_.forward,
            config_.publish_catalog,
            config_.paced,
            config_.loop,
            config_.subscriber_timeout,
            config_.authorization);
        active->session->set_publish_counters(counters_);
        active->session->set_catalog_republish_interval(config_.catalog_republish_interval);
        active->session->set_preannounce_tracks(config_.preannounce_tracks);
        active->session->set_moq_impl_id(config_.moq_impl_id);
        active->session->set_await_subscriber_indefinitely(config_.await_subscriber_indefinitely);
        active->session->set_media_packaging(config_.media_packaging);
        active->session->set_msf_version(config_.msf_version);
        active->session->set_audio_group_frames(config_.audio_group_frames);
        active->session->set_locmaf_version(config_.locmaf_version);
        active->session->set_publisher_priorities(config_.publisher_priorities);
        active->session->set_initial_group_id(config_.initial_group_id);
        active->session->set_video_alt_group(config_.video_alt_group);
        active->session->set_msf_timeline(config_.include_msf_timeline, config_.msf_timeline_per_track);

        if (!set_active_session(active, resolved_endpoint, true)) {
            return transport::TransportStatus::success();
        }
        transport::TransportStatus status = active->session->connect(resolved_endpoint, tls);
        if (!finish_connect(active)) {
            return finish_stopped_publish(active, status.ok);
        }
        if (!status.ok) {
            const std::string error = "transport connect failed: " + status.message;
            clear_active_session(active, false, error);
            return transport::TransportStatus::failure(error, connect_failure_kind(status));
        }

        transport::LiveIngestOptions session_ingest;
        session_ingest.use_stdin = ingest.use_stdin;
        session_ingest.resume_bytes = resume_bytes;
        session_ingest.resume_group_floor = resume_group_floor;
        session_ingest.resume_catalog_group_floor = resume_catalog_group_floor;
        session_ingest.srt_callers.reserve(ingest.srt_callers.size());
        for (const auto& caller : ingest.srt_callers) {
            transport::LiveSrtCallerOptions session_caller;
            session_caller.id = caller.id;
            session_caller.endpoint = caller.endpoint;
            session_caller.mode = caller.mode;
            session_caller.fragment_on_keyframe = caller.fragment_on_keyframe;
            session_caller.empty_moov = caller.empty_moov;
            session_caller.default_base_moof = caller.default_base_moof;
            session_caller.separate_moof_per_track = caller.separate_moof_per_track;
            session_caller.target_fragment_duration_ms = caller.target_fragment_duration_ms;
            session_caller.latency_ms = caller.latency_ms;
            session_caller.auto_detect_program = caller.auto_detect_program;
            session_caller.program_number = caller.program_number;
            session_caller.video_pid = caller.video_pid;
            session_caller.audio_pid = caller.audio_pid;
            session_ingest.srt_callers.push_back(std::move(session_caller));
        }

        status = active->session->publish_live(session_ingest,
                                               stdin_input,
                                               config_.draft_version,
                                               config_.split_cmaf_chunks,
                                               config_.live_stream_per_object);
        if (!status.ok && stop_requested()) {
            return finish_stopped_publish(active, true);
        }
        if (!status.ok && status.migration_uri && is_draft22_or_later(config_.draft_version)) {
            const auto snapshot = active->session->publish_stats();
            prior_bytes += snapshot.bytes_published;
            prior_objects += snapshot.objects_published;
            prior_groups += snapshot.groups_published;
            resume_bytes = active->session->live_resume_bytes();
            const auto next_group_floor = active->session->live_resume_group_floor();
            if (!next_group_floor) {
                static_cast<void>(active->close(0));
                const auto exhausted = transport::TransportStatus::failure("live migration exhausted group IDs");
                clear_active_session(active, false, exhausted.message);
                return exhausted;
            }
            resume_group_floor = *next_group_floor;
            const auto next_catalog_group_floor = active->session->live_resume_catalog_group_floor();
            if (!next_catalog_group_floor) {
                static_cast<void>(active->close(0));
                const auto exhausted = transport::TransportStatus::failure("live migration exhausted catalog group IDs");
                clear_active_session(active, false, exhausted.message);
                return exhausted;
            }
            resume_catalog_group_floor = *next_catalog_group_floor;
            // The migrated session may fail before it reads its input, and a
            // retry then starts from *resume, which must not be the state from
            // before this migration.
            if (resume != nullptr) {
                resume->bytes = resume_bytes;
                resume->group_floor = resume_group_floor;
                resume->catalog_group_floor = resume_catalog_group_floor;
            }

            static_cast<void>(active->close(0));
            clear_active_session(active, false, {});
            const auto migration_status =
                prepare_migration(status, migrations, config_.draft_version, resolved_endpoint);
            if (!migration_status.ok) {
                clear_active_session(active, false, migration_status.message);
                return migration_status;
            }
            continue;
        }
        if (!status.ok) {
            const std::string error = "transport live publish failed: " + status.message;
            transport::FailureKind failure_kind =
                publish_failure_kind(status, *active->transport);
            // Endpoint failover continues from this state too, so a permanent
            // failure of this endpoint saves it like a retryable one.
            if (resume != nullptr && (failure_kind == transport::FailureKind::kRetryable ||
                                      failure_kind == transport::FailureKind::kEndpointPermanent)) {
                // A session that failed before reading its input leaves no
                // bytes of its own, so keep the ones it was given.
                if (!active->session->live_resume_bytes().empty()) {
                    resume->bytes = active->session->live_resume_bytes();
                }
                const auto group_floor = active->session->live_resume_group_floor();
                const auto catalog_group_floor = active->session->live_resume_catalog_group_floor();
                if (group_floor && catalog_group_floor) {
                    resume->group_floor = std::max(resume->group_floor, *group_floor);
                    resume->catalog_group_floor = std::max(resume->catalog_group_floor, *catalog_group_floor);
                } else {
                    // No Group ID is left to resume above, so a retry could
                    // only reuse one.
                    failure_kind = transport::FailureKind::kFatal;
                }
            }
            static_cast<void>(active->close(0));
            clear_active_session(active, true, error);
            status.message = error;
            status.failure_kind = failure_kind;
            return status;
        }
        {
            const auto live_stats = active->session->publish_stats();
            std::lock_guard<std::mutex> lock(state_mutex_);
            stats_.bytes_published = prior_bytes + live_stats.bytes_published;
            stats_.objects_published = prior_objects + live_stats.objects_published;
            stats_.groups_published = prior_groups + live_stats.groups_published;
        }
        if (resume != nullptr) {
            *resume = {};
        }

        return transport::TransportStatus::success();
    }
}

transport::TransportStatus Publisher::publish_live_objects(const LiveObjectSource& source,
                                                           const transport::EndpointConfig& endpoint,
                                                           const transport::TlsConfig& tls,
                                                           bool endpoint_alpn_overridden) const {
    const bool source_supplies_catalog =
        source.catalog_mode == LiveCatalogMode::kSourceObject;
    if (source_supplies_catalog) {
        const std::size_t catalog_track_count =
            static_cast<std::size_t>(std::count_if(
                source.tracks.begin(), source.tracks.end(),
                [](const LiveTrack& track) { return track.track_name == "catalog"; }));
        const bool has_media_track =
            std::any_of(source.tracks.begin(), source.tracks.end(),
                        [](const LiveTrack& track) { return track.track_name != "catalog"; });
        if (catalog_track_count != 1 || !has_media_track) {
            return transport::TransportStatus::failure(
                "source-catalog mode requires exactly one catalog track and at least one media track");
        }
    }
#ifdef OPENMOQ_ENABLE_LIBMOQ_PUBLISHER
    // publish_live_objects prefers the libmoq service tier unless a custom
    // TransportFactory was injected (legacy MoqtSession tests). libmoq requires
    // real media metadata per track; a bare/legacy LiveTrack fails with a clear
    // message rather than being faked as a generic media track.
    if (routes_to_libmoq() && !source_supplies_catalog) {
        if (config_.initial_group_id != 0) {
            return transport::TransportStatus::failure(kLibmoqInitialGroupIdUnsupported);
        }
        if (config_.fetch_retention.enabled()) {
            return transport::TransportStatus::failure(kLibmoqFetchRetentionUnsupported);
        }
        if (config_.publisher_priorities) {
            return transport::TransportStatus::failure(kLibmoqPublisherPrioritiesUnsupported);
        }
        if (config_.media_packaging == MediaPackaging::kLoc || config_.media_packaging == MediaPackaging::kLocmaf ||
            std::any_of(source.tracks.begin(), source.tracks.end(),
                        [](const auto& track) { return track.packaging == LivePackaging::kLoc || track.packaging == LivePackaging::kLocmaf; })) {
            return transport::TransportStatus::failure("LOC/LOCMAF is not supported by the libmoq publishing backend");
        }
        if (endpoint.webtransport_allow_missing_reset_stream_at) {
            return transport::TransportStatus::failure(
                "--webtransport-allow-missing-reset-stream-at is not supported by the libmoq publishing backend");
        }
        if (config_.await_subscriber_indefinitely) {
            return transport::TransportStatus::failure(
                "await_subscriber_indefinitely is not supported by the libmoq publishing backend");
        }
        warn_libmoq_msf_version(config_.msf_version);
        for (const auto& track : source.tracks) {
            if (!transport::live_track_has_media_metadata(track)) {
                return transport::TransportStatus::failure(
                    "libmoq-backed publish_live_objects requires media metadata on LiveTrack '" +
                    track.track_name +
                    "' (set media_type, codec, and -- for audio -- sample_rate/channel_count); "
                    "bare object tracks are legacy-only: inject a TransportFactory to use the "
                    "MoqtSession path");
            }
        }
        const transport::EndpointConfig resolved_endpoint =
            resolve_endpoint(endpoint, endpoint_alpn_overridden);
        auto live = std::make_shared<transport::LibmoqLiveHandle>();
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            libmoq_live_ = live;
        }
        transport::LibmoqPublishStats libmoq_stats;
        const transport::TransportStatus status = transport::publish_live_objects_via_libmoq(
            source, config_, resolved_endpoint, tls, libmoq_stats, live.get());
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (libmoq_live_ == live) {
            libmoq_live_.reset();
        }
        stats_.active = false;
        stats_.connected = status.ok;
        stats_.publishing_live = false;
        stats_.transport = resolved_endpoint.transport;
        stats_.host = resolved_endpoint.host;
        stats_.port = resolved_endpoint.port;
        stats_.path = resolved_endpoint.path;
        stats_.bytes_published = libmoq_stats.bytes_published;
        stats_.objects_published = libmoq_stats.objects_published;
        stats_.groups_published = libmoq_stats.groups_published;
        stats_.last_error = status.ok ? std::string() : status.message;
        return status;
    }
#endif
    if (!transport_factory_) {
        return transport::TransportStatus::failure("publisher transport factory is not configured");
    }
    auto resolved_endpoint = resolve_endpoint(endpoint, endpoint_alpn_overridden);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stop_requested_ = false;
    }
    std::uint64_t prior_bytes = 0, prior_objects = 0, prior_groups = 0;
    // Caller catalogs are opaque: replay an independent object plus its deltas,
    // preserving their IDs rather than treating the latest delta as a full catalog.
    constexpr std::size_t kMaxCatalogReplayObjects = 64;
    constexpr std::size_t kMaxCatalogReplayBytes = 16 * 1024 * 1024;
    std::vector<LiveObject> catalog_chain;
    std::size_t catalog_bytes = 0;
    bool catalog_seen = false;
    bool catalog_chain_complete = false;
    std::optional<std::size_t> replay_catalog_index;
    auto resumable_source = source;
    if (source_supplies_catalog && source.next_object && is_draft22_or_later(config_.draft_version)) {
        resumable_source.next_object = [&]() -> std::optional<LiveObject> {
            if (replay_catalog_index && *replay_catalog_index < catalog_chain.size()) {
                return catalog_chain[(*replay_catalog_index)++];
            }
            replay_catalog_index.reset();
            auto object = source.next_object();
            if (object && object->track_name == "catalog") {
                catalog_seen = true;
                if (object->object_id == 0) {
                    catalog_chain.clear();
                    catalog_bytes = 0;
                    catalog_chain_complete = true;
                } else if (catalog_chain.empty() || object->group_id != catalog_chain.back().group_id) {
                    catalog_chain_complete = false;
                }
                if (catalog_chain_complete && catalog_chain.size() < kMaxCatalogReplayObjects &&
                    object->payload.size() <= kMaxCatalogReplayBytes - catalog_bytes) {
                    catalog_chain.push_back(*object);
                    catalog_bytes += object->payload.size();
                } else {
                    catalog_chain_complete = false;
                    catalog_chain.clear();
                    catalog_bytes = 0;
                }
            }
            return object;
        };
    }
    for (std::size_t migrations = 0; ; ++migrations) {
        auto active = std::make_shared<ActiveSession>();
        active->prior = {prior_bytes, prior_objects, prior_groups};
        active->transport = transport_factory_(resolved_endpoint.transport);
        if (!active->transport) {
            return transport::TransportStatus::failure("failed to create requested transport");
        }

        active->session = std::make_unique<transport::MoqtSession>(
            *active->transport,
            config_.track_namespace,
            config_.forward,
            config_.publish_catalog,
            config_.paced,
            config_.loop,
            config_.subscriber_timeout,
            config_.authorization);
        active->session->set_publish_counters(counters_);
        active->session->set_catalog_republish_interval(config_.catalog_republish_interval);
        active->session->set_fetch_retention(config_.fetch_retention);
        active->session->set_preannounce_tracks(config_.preannounce_tracks);
        active->session->set_moq_impl_id(config_.moq_impl_id);
        active->session->set_await_subscriber_indefinitely(config_.await_subscriber_indefinitely);
        active->session->set_media_packaging(config_.media_packaging);
        active->session->set_msf_version(config_.msf_version);
        active->session->set_publisher_priorities(config_.publisher_priorities);

        if (!set_active_session(active, resolved_endpoint, true)) {
            return transport::TransportStatus::success();
        }
        transport::TransportStatus status = active->session->connect(resolved_endpoint, tls);
        if (!finish_connect(active)) {
            return finish_stopped_publish(active, status.ok);
        }
        if (!status.ok) {
            const std::string error = "transport connect failed: " + status.message;
            clear_active_session(active, false, error);
            return transport::TransportStatus::failure(error, connect_failure_kind(status));
        }

        status = active->session->publish_live_objects(
            source_supplies_catalog && is_draft22_or_later(config_.draft_version) ? resumable_source : source,
            config_.draft_version);
        if (!status.ok && stop_requested()) {
            return finish_stopped_publish(active, true);
        }
        if (!status.ok && status.migration_uri && is_draft22_or_later(config_.draft_version)) {
            const auto snapshot = active->session->publish_stats();
            prior_bytes += snapshot.bytes_published;
            prior_objects += snapshot.objects_published;
            prior_groups += snapshot.groups_published;
            static_cast<void>(active->close(0));
            clear_active_session(active, false, {});
            const auto migration_status =
                prepare_migration(status, migrations, config_.draft_version, resolved_endpoint);
            if (!migration_status.ok) {
                clear_active_session(active, false, migration_status.message);
                return migration_status;
            }
            if (source_supplies_catalog && catalog_seen && !catalog_chain_complete) {
                const auto failure = transport::TransportStatus::failure(
                    "source catalog migration requires a fresh independent catalog (replay limit exceeded or missing base)");
                clear_active_session(active, false, failure.message);
                return failure;
            }
            if (source_supplies_catalog && !catalog_chain.empty()) replay_catalog_index = 0;
            continue;
        }
        if (!status.ok) {
            const std::string error = "transport live object publish failed: " + status.message;
            const transport::FailureKind failure_kind =
                publish_failure_kind(status, *active->transport);
            static_cast<void>(active->close(0));
            clear_active_session(active, true, error);
            status.message = error;
            status.failure_kind = failure_kind;
            return status;
        }
        {
            const auto live_stats = active->session->publish_stats();
            std::lock_guard<std::mutex> lock(state_mutex_);
            stats_.bytes_published = prior_bytes + live_stats.bytes_published;
            stats_.objects_published = prior_objects + live_stats.objects_published;
            stats_.groups_published = prior_groups + live_stats.groups_published;
        }

        return transport::TransportStatus::success();
    }
}

transport::TransportStatus Publisher::disconnect(std::uint64_t application_error_code) const {
    std::shared_ptr<ActiveSession> active;
    std::shared_ptr<transport::LibmoqLiveHandle> live;
    bool connecting = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stop_requested_ = true;
        stop_error_code_ = application_error_code;
        active = active_session_;
        live = libmoq_live_;
        connecting = active && active->connecting;
    }
    // A libmoq-backed live publish does not use active_session_; request_cancel()
    // sets its cancel flag AND interrupts the live endpoint so a blocking wait
    // returns immediately (not just at the next poll).
#ifdef OPENMOQ_HAS_LIBMOQ
    if (live) {
        live->request_cancel();
    }
#endif
    // connect() is still running on the publish thread, and closing the
    // transport under it would free the QUIC context it is using. The publish
    // sees stop_requested_ when connect() returns and closes the session.
    if (connecting) {
        return transport::TransportStatus::success();
    }
    if (!active || !active->session) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stats_.active = false;
        stats_.connected = false;
        stats_.publishing_live = false;
        return transport::TransportStatus::success();
    }
    const auto status = active->close(application_error_code);
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (active_session_ == active) {
        if (active_session_->transport) {
            stats_.connection_id = active_session_->transport->connection_id();
        }
        keep_session_totals(stats_, *active_session_);
        active_session_.reset();
    }
    stats_.active = false;
    stats_.connected = false;
    stats_.publishing_live = false;
    if (!status.ok) {
        stats_.last_error = "disconnect failed: " + status.message;
    }
    return status;
}

transport::TransportStatus Publisher::end_broadcast(EndBroadcastMode mode) const {
    std::shared_ptr<ActiveSession> active;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        active = active_session_;
    }
    if (!active || !active->session) {
        return transport::TransportStatus::failure("end_broadcast requires an active session");
    }
    // Held without the lock: end_broadcast blocks on the wire, and holding
    // state_mutex_ across a write would deadlock a concurrent stats() call,
    // which is why disconnect() releases it before calling close().
    //
    // config_.draft_version is threaded through explicitly because
    // MoqtSession does not persist the draft used by its in-progress publish
    // call (it is only ever a parameter to publish()/publish_live()); there
    // is nothing for end_broadcast to read it back from otherwise.
    return active->session->end_broadcast(mode, config_.draft_version);
}

PublisherStats Publisher::stats() const {
    StatsSnapshot snapshot;
    bool split_cmaf_chunks = true;
    bool include_sap = false;
    bool include_msf_timeline = false;
    std::shared_ptr<ActiveSession> active;
    std::shared_ptr<transport::LibmoqLiveHandle> libmoq_live;
    // Read before the totals: a session adds to its totals first, so the
    // per-track counts of one reading never exceed them.
    auto tracks = counters_->tracks();
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        snapshot = stats_;
        split_cmaf_chunks = config_.split_cmaf_chunks;
        include_sap = config_.include_sap;
        include_msf_timeline = config_.include_msf_timeline;
        active = active_session_;
        libmoq_live = libmoq_live_;
    }
    if (active && active->session) {
        const auto live_stats = active->session->publish_stats();
        snapshot.bytes_published = active->prior.bytes + live_stats.bytes_published;
        snapshot.objects_published = active->prior.objects + live_stats.objects_published;
        snapshot.groups_published = active->prior.groups + live_stats.groups_published;
    }
    std::optional<transport::PathQuality> path_quality;
    if (active && active->transport) {
        snapshot.connection_id = active->transport->connection_id();
        path_quality = active->transport->path_quality();
    }
    bool namespace_accepted = active && active->session && active->session->namespace_accepted();
#ifdef OPENMOQ_HAS_LIBMOQ
    if (libmoq_live) {
        namespace_accepted = libmoq_live->namespace_accepted.load();
    }
#endif

    return PublisherStats{
        .publishing_live = snapshot.publishing_live,
        .bytes_published = snapshot.bytes_published,
        .objects_published = snapshot.objects_published,
        .groups_published = snapshot.groups_published,
        .split_cmaf_chunks = split_cmaf_chunks,
        .include_sap = include_sap,
        .include_msf_timeline = include_msf_timeline,
        .transport = snapshot.transport,
        .host = snapshot.host,
        .port = snapshot.port,
        .path = snapshot.path,
        .connection_id = snapshot.connection_id,
        .namespace_accepted = namespace_accepted,
        .path_quality = path_quality,
        .tracks = std::move(tracks),
        .subscriptions_active = active && active->session ? counters_->active_subscriptions() : 0,
        .tracks_forwarding = active && active->session ? counters_->tracks_forwarding() : 0,
        .requests_rejected = counters_->rejections(),
        .goaway_received = counters_->goaway_received(),
        .last_error = snapshot.last_error,
    };
}

std::string Publisher::stats_json() const {
    StatsSnapshot snapshot;
    bool split_cmaf_chunks = true;
    bool include_sap = false;
    bool include_msf_timeline = false;
    bool namespace_accepted = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        snapshot = stats_;
        split_cmaf_chunks = config_.split_cmaf_chunks;
        include_sap = config_.include_sap;
        include_msf_timeline = config_.include_msf_timeline;
        if (active_session_ && active_session_->session) {
            namespace_accepted = active_session_->session->namespace_accepted();
        }
#ifdef OPENMOQ_HAS_LIBMOQ
        if (libmoq_live_) {
            namespace_accepted = libmoq_live_->namespace_accepted.load();
        }
#endif
        if (active_session_ && active_session_->transport) {
            snapshot.connection_id = active_session_->transport->connection_id();
            snapshot.connected = active_session_->transport->state() == transport::ConnectionState::kConnected;
            snapshot.active = true;
        }
    }

    std::ostringstream os;
    os << "{"
       << "\"active\":" << (snapshot.active ? "true" : "false") << ","
       << "\"connected\":" << (snapshot.connected ? "true" : "false") << ","
       << "\"publishingLive\":" << (snapshot.publishing_live ? "true" : "false") << ","
       << "\"bytesPublished\":" << snapshot.bytes_published << ","
       << "\"objectsPublished\":" << snapshot.objects_published << ","
       << "\"groupsPublished\":" << snapshot.groups_published << ","
       << "\"splitCmafChunks\":" << (split_cmaf_chunks ? "true" : "false") << ","
       << "\"includeSap\":" << (include_sap ? "true" : "false") << ","
       << "\"includeMsfTimeline\":" << (include_msf_timeline ? "true" : "false") << ","
       << "\"transport\":\""
       << (snapshot.transport == transport::TransportKind::kWebTransport ? "webtransport" : "raw_quic") << "\","
       << "\"host\":\"" << json_escape(snapshot.host) << "\","
       << "\"port\":" << snapshot.port << ","
       << "\"path\":\"" << json_escape(snapshot.path) << "\","
       << "\"connectionId\":\"" << json_escape(snapshot.connection_id) << "\","
       << "\"namespaceAccepted\":" << (namespace_accepted ? "true" : "false") << ","
       << "\"lastError\":\"" << json_escape(snapshot.last_error) << "\""
       << "}";
    return os.str();
}

bool Publisher::routes_to_libmoq() const {
#ifdef OPENMOQ_ENABLE_LIBMOQ_PUBLISHER
    return !transport_factory_injected_ && config_.quic_stack != transport::QuicStack::kQuicst &&
           libmoq_publishes_draft(config_.draft_version);
#else
    return false;
#endif
}

Publisher::TransportFactory Publisher::default_transport_factory(transport::QuicStack stack) {
#ifdef OPENMOQ_HAS_QUICST
#ifdef OPENMOQ_HAS_PICOQUIC
    const bool use_quicst = stack == transport::QuicStack::kQuicst;
#else
    const bool use_quicst = stack != transport::QuicStack::kPicoquic;
#endif
    if (use_quicst) {
        return [](transport::TransportKind) -> std::unique_ptr<transport::PublisherTransport> {
            return std::make_unique<transport::QuicstClient>();
        };
    }
#else
    static_cast<void>(stack);
#endif
    return [](transport::TransportKind kind) -> std::unique_ptr<transport::PublisherTransport> {
        switch (kind) {
            case transport::TransportKind::kRawQuic:
                return std::make_unique<transport::PicoquicClient>();
            case transport::TransportKind::kWebTransport:
                return std::make_unique<transport::WebTransportClient>();
        }
        return nullptr;
    };
}

transport::EndpointConfig Publisher::resolve_endpoint(const transport::EndpointConfig& endpoint,
                                                      bool endpoint_alpn_overridden) const {
    transport::EndpointConfig resolved = endpoint;
    resolved.application_protocol = resolved.transport == transport::TransportKind::kWebTransport
                                        ? webtransport_protocol_offer(config_.draft_version)
                                        : default_alpn(config_.draft_version);

    if (!endpoint_alpn_overridden && resolved.transport == transport::TransportKind::kRawQuic &&
        config_.draft_version != DraftVersion::kDraft14) {
        resolved.alpn = default_alpn(config_.draft_version);
    } else if (!endpoint_alpn_overridden && resolved.transport == transport::TransportKind::kWebTransport) {
        resolved.alpn = "h3";
    }

    return resolved;
}

bool Publisher::set_active_session(std::shared_ptr<ActiveSession> active,
                                   const transport::EndpointConfig& endpoint,
                                   bool publishing_live) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (stop_requested_) {
        return false;
    }
    active_session_ = std::move(active);
    stats_.active = true;
    stats_.connected = false;
    stats_.publishing_live = publishing_live;
    stats_.bytes_published = 0;
    stats_.objects_published = 0;
    stats_.groups_published = 0;
    stats_.transport = endpoint.transport;
    stats_.host = endpoint.host;
    stats_.port = endpoint.port;
    stats_.path = endpoint.path;
    stats_.connection_id.clear();
    stats_.last_error.clear();
    return true;
}

bool Publisher::finish_connect(const std::shared_ptr<ActiveSession>& active) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    active->connecting = false;
    return !stop_requested_;
}

bool Publisher::stop_requested() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return stop_requested_;
}

// Ends a publish that disconnect() stopped: close the session (a no-op if
// disconnect() already closed it) and report success, as a stopped publish
// is not a failure to retry or migrate.
transport::TransportStatus Publisher::finish_stopped_publish(const std::shared_ptr<ActiveSession>& active,
                                                             bool connected) const {
    std::uint64_t application_error_code = 0;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        application_error_code = stop_error_code_;
    }
    if (connected) {
        static_cast<void>(active->close(application_error_code));
    }
    clear_active_session(active, false, {});
    return transport::TransportStatus::success();
}

void Publisher::clear_active_session(const std::shared_ptr<ActiveSession>& active,
                                     bool connected,
                                     const std::string& last_error) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (active_session_ == active) {
        if (active_session_ && active_session_->transport) {
            stats_.connection_id = active_session_->transport->connection_id();
        }
        keep_session_totals(stats_, *active_session_);
        active_session_.reset();
    }
    stats_.active = false;
    stats_.connected = connected;
    stats_.publishing_live = false;
    stats_.last_error = last_error;
}

}  // namespace openmoq::publisher
