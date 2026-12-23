#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "openmoq/publisher/cmaf_segmenter.h"
#include "openmoq/publisher/live_object.h"
#include "openmoq/publisher/media_packaging.h"
#include "openmoq/publisher/msf_version.h"
#include "openmoq/publisher/locmaf_encoder.h"
#include "openmoq/publisher/mp4_box.h"
#include "openmoq/publisher/transport/publisher_transport.h"

namespace openmoq::publisher {

class LocTrackEncoder;

class ChunkedBodyDecoder {
public:
    explicit ChunkedBodyDecoder(std::size_t max_chunk_size = 1024 * 1024);

    void append(std::span<const std::uint8_t> bytes);
    std::vector<std::uint8_t> take_decoded();
    bool complete() const;
    bool failed() const;
    const std::string& error() const;

private:
    enum class State {
        kSizeLine,
        kData,
        kDataCrLf,
        kTrailerLine,
        kComplete,
        kFailed,
    };

    void parse_available();
    void fail(std::string message);

    std::size_t max_chunk_size_ = 0;
    State state_ = State::kSizeLine;
    std::vector<std::uint8_t> input_;
    std::vector<std::uint8_t> decoded_;
    std::size_t current_chunk_size_ = 0;
    std::string error_;
};

struct LiveDashIngestConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 8080;
    std::string path_prefix = "/ingest";
    std::size_t queue_depth = 128;
    std::size_t max_chunk_size = 1024 * 1024;
    // Upper bound on a fixed-length (Content-Length) request body; larger
    // declared lengths are refused with 413 before any body bytes are read.
    std::size_t max_body_size = 256 * 1024 * 1024;
    MediaPackaging media_packaging = MediaPackaging::kCmaf;
    MsfVersion msf_version = MsfVersion::k02;
    // List MSF media timeline track(s) in the catalog. The timeline objects are
    // produced by wrapping source() with with_msf_timeline().
    bool msf_timeline = false;
    bool msf_timeline_per_track = false;
    // MoqTransport section 2.5: the first Group ID of every track this ingest
    // numbers (media and catalog), so a restarted publisher can start above
    // the groups it used before. See PublisherConfig::initial_group_id.
    std::uint64_t initial_group_id = 0;
    // See PublisherConfig::audio_group_frames (LOC only). On this path a
    // group's last object does not end its stream; the stream ends when the
    // next group starts, as it does for every other publish_live_objects()
    // source.
    std::uint32_t audio_group_frames = 1;
    // See PublisherConfig::locmaf_version (LOCMAF only).
    LocmafVersion locmaf_version = LocmafVersion::k03;
};

class LiveDashIngestSession {
public:
    // Throws std::invalid_argument when initial_group_id exceeds kMaxGroupId.
    explicit LiveDashIngestSession(std::size_t queue_depth = 128,
                                   MediaPackaging packaging = MediaPackaging::kCmaf,
                                   std::uint64_t initial_group_id = 0,
                                   MsfVersion msf_version = MsfVersion::k02,
                                   std::uint32_t audio_group_frames = 1,
                                   LocmafVersion locmaf_version = LocmafVersion::k03);

    void ingest(std::string path, std::span<const std::uint8_t> bytes);
    void close();

    // Lists media timeline track(s) in the catalog; call before source().
    void enable_msf_timeline(bool per_track);

    bool wait_for_tracks(std::chrono::milliseconds first_track_timeout,
                         std::chrono::milliseconds settle_timeout);
    LiveObjectSource source();
    std::optional<LiveObject> try_next_object();

    bool finished() const;

private:
    struct PathState {
        StreamingMp4Reader reader;
        std::vector<std::uint8_t> init_bytes;
        std::vector<TrackDescription> tracks;
        std::vector<std::uint8_t> pending_moof;
        std::vector<std::uint8_t> pending_chunk;
        std::map<std::string, std::size_t> next_group_by_track;
        bool initialized = false;
    };

    // A track announced to subscribers, paired with the base64 CMAF init
    // segment carried in the catalog so subscribers can initialize decoders.
    struct RegisteredTrack {
        TrackDescription description;
        std::string init_data_base64;
        // Parsed once per path at registration, while the full init segment is
        // still in hand -- this runs once per path rather than once per
        // catalog build, and avoids a base64 decode round-trip through
        // init_data_base64 above (a per-track init segment; it does carry any
        // moov-level pssh siblings too, since build_track_specific_init_segment
        // copies them verbatim, but re-deriving from it on every catalog build
        // would be redundant work).
        std::vector<CencSystem> pssh_systems;
    };

    std::optional<LiveObject> next_object_blocking();
    void process_box_locked(PathState& path_state,
                            std::string_view path,
                            const StreamingBoxResult& box);
    void enqueue_locked(LiveObject object);
    void mark_loss_locked(const std::string& track_name);
    bool track_published_locked(std::string_view track_name) const;
    std::vector<LiveTrack> snapshot_tracks_locked() const;
    LiveObject build_catalog_locked();

    MediaPackaging media_packaging_ = MediaPackaging::kCmaf;
    MsfVersion msf_version_ = MsfVersion::k02;
    std::uint32_t audio_group_frames_ = 1;
    LocmafVersion locmaf_version_ = LocmafVersion::k03;
    std::uint64_t initial_group_id_ = 0;
    std::map<std::string, std::unique_ptr<LocmafEncoder>> locmaf_encoders_;
    std::map<std::string, std::shared_ptr<LocTrackEncoder>> loc_encoders_;
    std::map<std::string, std::size_t> loc_dropped_group_;
    // Tracks that lost an Object with none of their Objects left in the queue.
    std::set<std::string> loss_pending_;
    std::string encoding_error_;
    std::size_t queue_depth_ = 0;
    std::map<std::string, PathState> paths_;
    std::vector<RegisteredTrack> tracks_;
    std::deque<LiveObject> queue_;
    // Once source() hands the track snapshot to the publisher, the announced
    // track set is frozen: paths that appear later cannot be added (the
    // publisher's alias table is fixed), so their media is dropped rather than
    // aborting the whole session on an unknown track.
    bool tracks_frozen_ = false;
    std::size_t catalog_group_id_ = 0;
    std::size_t shared_media_group_id_ = 0;
    std::uint64_t shared_group_start_time_us_ = 0;
    std::map<std::string, std::size_t> shared_object_id_by_track_;
    std::set<std::string> video_tracks_started_in_group_;
    bool shared_media_group_started_ = false;
    bool catalog_dirty_ = false;
    bool msf_timeline_ = false;
    bool msf_timeline_per_track_ = false;
    bool closed_ = false;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
};

class LiveDashIngestServer {
public:
    explicit LiveDashIngestServer(LiveDashIngestConfig config);
    ~LiveDashIngestServer();

    transport::TransportStatus start();
    void stop();
    std::uint16_t bound_port() const;
    bool wait_for_tracks(std::chrono::milliseconds first_track_timeout,
                         std::chrono::milliseconds settle_timeout);
    LiveObjectSource source();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace openmoq::publisher
