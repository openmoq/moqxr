#include "openmoq/publisher/live_dash_ingest.h"
#include "openmoq/publisher/live_timeline.h"
#include "openmoq/publisher/msf_timeline_builder.h"
#include "loc_packager.h"

#include "openmoq/publisher/cmsf_packager.h"
#include "openmoq/publisher/mp4_box.h"
#include "openmoq/publisher/msf_catalog.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <iostream>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace openmoq::publisher {
namespace {

#if !defined(_WIN32)
std::string system_error_message(std::string_view context, int error_number) {
    return std::string(context) + ": " + std::system_category().message(error_number);
}
#endif

std::string path_slug(std::string_view path) {
    const std::size_t slash = path.find_last_of('/');
    std::string slug = std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
    if (slug.empty()) {
        slug = "dash";
    }
    for (char& ch : slug) {
        const bool alpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
        const bool digit = ch >= '0' && ch <= '9';
        if (!alpha && !digit) {
            ch = '_';
        }
    }
    return slug;
}

// Segments of one representation must share a session path so media can find
// its init. FFmpeg can be told to reuse one name per representation, but
// livesim2 (and the DASH-IF ingest examples) PUT "<rep>/init.cmfv" followed by
// "<rep>/<n>.cmfv", so a final segment carrying a file extension is dropped and
// the enclosing directory becomes the representation path. Names without an
// extension, and the "Streams(rep.cmfv)" form, are used verbatim.
std::string representation_path(std::string_view path) {
    const std::size_t slash = path.find_last_of('/');
    if (slash == std::string_view::npos || slash == 0) {
        return std::string(path);
    }
    const std::string_view file_name = path.substr(slash + 1);
    if (file_name.find('.') == std::string_view::npos || file_name.find('(') != std::string_view::npos) {
        return std::string(path);
    }
    return std::string(path.substr(0, slash));
}

bool starts_with(std::string_view value, std::string_view prefix) {
    return value.substr(0, prefix.size()) == prefix;
}

bool path_matches_prefix(std::string_view path, std::string_view prefix) {
    if (!starts_with(path, prefix)) {
        return false;
    }
    return path.size() == prefix.size() || prefix.ends_with('/') || path[prefix.size()] == '/';
}

std::string trim(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                              value.back() == '\r' || value.back() == '\n')) {
        value.remove_suffix(1);
    }
    return std::string(value);
}

std::string lower_ascii(std::string value) {
    for (char& ch : value) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return value;
}

bool send_all(int fd, std::string_view bytes) {
#if !defined(_WIN32)
    while (!bytes.empty()) {
        int flags = 0;
#if defined(MSG_NOSIGNAL)
        flags = MSG_NOSIGNAL;
#endif
        const ssize_t sent = ::send(fd, bytes.data(), bytes.size(), flags);
        if (sent <= 0) {
            return false;
        }
        bytes.remove_prefix(static_cast<std::size_t>(sent));
    }
    return true;
#else
    static_cast<void>(fd);
    static_cast<void>(bytes);
    return false;
#endif
}

void close_fd(int fd) {
#if !defined(_WIN32)
    if (fd >= 0) {
        static_cast<void>(::close(fd));
    }
#else
    static_cast<void>(fd);
#endif
}

struct ParsedRequest {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers;
};

// Strict Content-Length parse: decimal digits only (RFC 9110 section 8.6),
// refusing signs, whitespace inside, and values that overflow.
std::optional<std::uint64_t> parse_content_length(std::string_view text) {
    text = trim(text);
    if (text.empty() || text.size() > 19) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::uint64_t>(ch - '0');
    }
    return value;
}

std::optional<ParsedRequest> parse_request_headers(std::string_view text) {
    const std::size_t line_end = text.find("\r\n");
    if (line_end == std::string_view::npos) {
        return std::nullopt;
    }
    std::istringstream request_line(std::string(text.substr(0, line_end)));
    ParsedRequest request;
    std::string version;
    request_line >> request.method >> request.path >> version;
    if (request.method.empty() || request.path.empty() || version.rfind("HTTP/", 0) != 0) {
        return std::nullopt;
    }

    std::size_t cursor = line_end + 2;
    while (cursor < text.size()) {
        const std::size_t next = text.find("\r\n", cursor);
        if (next == std::string_view::npos || next == cursor) {
            break;
        }
        const std::string_view line = text.substr(cursor, next - cursor);
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            return std::nullopt;
        }
        request.headers.emplace(lower_ascii(trim(line.substr(0, colon))), trim(line.substr(colon + 1)));
        cursor = next + 2;
    }
    return request;
}

}  // namespace

ChunkedBodyDecoder::ChunkedBodyDecoder(std::size_t max_chunk_size)
    : max_chunk_size_(max_chunk_size) {}

void ChunkedBodyDecoder::append(std::span<const std::uint8_t> bytes) {
    if (state_ == State::kFailed || state_ == State::kComplete) {
        return;
    }
    input_.insert(input_.end(), bytes.begin(), bytes.end());
    parse_available();
}

std::vector<std::uint8_t> ChunkedBodyDecoder::take_decoded() {
    std::vector<std::uint8_t> out;
    out.swap(decoded_);
    return out;
}

bool ChunkedBodyDecoder::complete() const {
    return state_ == State::kComplete;
}

bool ChunkedBodyDecoder::failed() const {
    return state_ == State::kFailed;
}

const std::string& ChunkedBodyDecoder::error() const {
    return error_;
}

void ChunkedBodyDecoder::fail(std::string message) {
    state_ = State::kFailed;
    error_ = std::move(message);
}

void ChunkedBodyDecoder::parse_available() {
    while (state_ != State::kFailed && state_ != State::kComplete) {
        if (state_ == State::kSizeLine || state_ == State::kTrailerLine) {
            constexpr std::array<std::uint8_t, 2> kCrLf{'\r', '\n'};
            auto crlf = std::search(input_.begin(), input_.end(), kCrLf.begin(), kCrLf.end());
            if (crlf == input_.end()) {
                if (input_.size() > 8192) {
                    fail("chunk header line too long");
                }
                return;
            }
            const std::string line(input_.begin(), crlf);
            input_.erase(input_.begin(), crlf + 2);
            if (state_ == State::kTrailerLine) {
                if (line.empty()) {
                    state_ = State::kComplete;
                }
                continue;
            }

            const std::size_t extension = line.find(';');
            const std::string size_text = line.substr(0, extension);
            if (size_text.empty()) {
                fail("empty chunk size");
                return;
            }
            std::size_t value = 0;
            for (const char ch : size_text) {
                int digit = -1;
                if (ch >= '0' && ch <= '9') {
                    digit = ch - '0';
                } else if (ch >= 'a' && ch <= 'f') {
                    digit = 10 + ch - 'a';
                } else if (ch >= 'A' && ch <= 'F') {
                    digit = 10 + ch - 'A';
                } else {
                    fail("invalid chunk size");
                    return;
                }
                if (value > (std::numeric_limits<std::size_t>::max() - static_cast<std::size_t>(digit)) / 16U) {
                    fail("chunk size overflow");
                    return;
                }
                value = value * 16U + static_cast<std::size_t>(digit);
            }
            if (value > max_chunk_size_) {
                fail("chunk exceeds maximum size");
                return;
            }
            current_chunk_size_ = value;
            state_ = value == 0 ? State::kTrailerLine : State::kData;
            continue;
        }

        if (state_ == State::kData) {
            if (input_.size() < current_chunk_size_) {
                return;
            }
            decoded_.insert(decoded_.end(), input_.begin(),
                            input_.begin() + static_cast<std::ptrdiff_t>(current_chunk_size_));
            input_.erase(input_.begin(), input_.begin() + static_cast<std::ptrdiff_t>(current_chunk_size_));
            state_ = State::kDataCrLf;
            continue;
        }

        if (state_ == State::kDataCrLf) {
            if (input_.size() < 2) {
                return;
            }
            if (input_[0] != '\r' || input_[1] != '\n') {
                fail("missing chunk data terminator");
                return;
            }
            input_.erase(input_.begin(), input_.begin() + 2);
            state_ = State::kSizeLine;
        }
    }
}

LiveDashIngestSession::LiveDashIngestSession(std::size_t queue_depth,
                                             MediaPackaging packaging,
                                             std::uint64_t initial_group_id,
                                             MsfVersion msf_version,
                                             std::uint32_t audio_group_frames,
                                             LocmafVersion locmaf_version)
    : media_packaging_(packaging), msf_version_(msf_version), audio_group_frames_(audio_group_frames),
      locmaf_version_(locmaf_version), queue_depth_(queue_depth == 0 ? 1 : queue_depth) {
    if (initial_group_id > kMaxGroupId || initial_group_id > std::numeric_limits<std::size_t>::max()) {
        throw std::invalid_argument("DASH ingest initial Group ID exceeds 2^62-1");
    }
    if (locmaf_version != LocmafVersion::k03) {
        if (packaging != MediaPackaging::kLocmaf) {
            throw std::invalid_argument("DASH ingest locmaf_version applies to LOCMAF packaging only");
        }
        if (msf_version != MsfVersion::k02) {
            throw std::invalid_argument(
                "DASH ingest LOCMAF 0.4 signals its version in packagingMetadata, which requires MSF-02");
        }
    }
    initial_group_id_ = initial_group_id;
    catalog_group_id_ = initial_group_id_;
    shared_media_group_id_ = initial_group_id_;
}

void LiveDashIngestSession::enable_msf_timeline(bool per_track) {
    std::lock_guard<std::mutex> lock(mutex_);
    msf_timeline_ = true;
    msf_timeline_per_track_ = per_track;
}

void LiveDashIngestSession::ingest(std::string path, std::span<const std::uint8_t> bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!encoding_error_.empty()) return;
    auto it = paths_.find(path);
    if (it == paths_.end()) {
        if (tracks_frozen_) {
            return;
        }
        it = paths_.emplace(path, PathState{}).first;
    }
    PathState& path_state = it->second;
    path_state.reader.append(bytes.data(), bytes.size());
    while (std::optional<StreamingBoxResult> box = path_state.reader.next_box()) {
        process_box_locked(path_state, path, *box);
        if (!encoding_error_.empty()) break;
    }
    cv_.notify_all();
}

void LiveDashIngestSession::close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
    }
    cv_.notify_all();
}

bool LiveDashIngestSession::wait_for_tracks(std::chrono::milliseconds first_track_timeout,
                                            std::chrono::milliseconds settle_timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (tracks_.empty()) {
        if (!cv_.wait_for(lock, first_track_timeout, [&]() { return !tracks_.empty() || closed_; })) {
            return false;
        }
    }
    if (tracks_.empty()) {
        return false;
    }
    std::size_t observed_count = tracks_.size();
    while (!closed_) {
        const bool changed = cv_.wait_for(lock, settle_timeout, [&]() {
            return closed_ || tracks_.size() != observed_count;
        });
        if (!changed || closed_) {
            break;
        }
        observed_count = tracks_.size();
    }
    return !tracks_.empty();
}

LiveObjectSource LiveDashIngestSession::source() {
    std::lock_guard<std::mutex> lock(mutex_);
    // Freeze the announced track set: the publisher builds a fixed alias table
    // from this snapshot, so any path that appears afterwards must be dropped
    // rather than enqueued against an unknown track.
    tracks_frozen_ = true;
    return LiveObjectSource{
        .tracks = snapshot_tracks_locked(),
        .next_object = [this]() {
            return next_object_blocking();
        },
        .is_finished = [this]() {
            return finished();
        },
    };
}

bool LiveDashIngestSession::finished() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return closed_;
}

std::optional<LiveObject> LiveDashIngestSession::try_next_object() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!encoding_error_.empty()) throw std::runtime_error(encoding_error_);
    if (catalog_dirty_ && !tracks_.empty()) {
        // Clear the flag only after a successful build: build_catalog_locked
        // can throw (a protected track with no pssh anywhere in the init
        // segment), and clearing it beforehand would leave the session never
        // re-attempting the catalog build once a caller starts catching that
        // exception.
        LiveObject catalog = build_catalog_locked();
        catalog_dirty_ = false;
        return catalog;
    }
    if (queue_.empty()) {
        return std::nullopt;
    }
    LiveObject object = std::move(queue_.front());
    queue_.pop_front();
    return object;
}

std::optional<LiveObject> LiveDashIngestSession::next_object_blocking() {
    // Bounded wait so the publisher periodically regains control to service
    // subscribe/control messages during media gaps instead of parking here.
    // A gap returns nullopt with closed_ == false, which the publisher treats
    // as "keep polling" via the source's is_finished predicate; only close()
    // ends the stream.
    constexpr auto kPollInterval = std::chrono::milliseconds(200);
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, kPollInterval,
                 [&]() { return closed_ || !encoding_error_.empty() || catalog_dirty_ || !queue_.empty(); });
    if (!encoding_error_.empty()) throw std::runtime_error(encoding_error_);
    if (catalog_dirty_ && !tracks_.empty()) {
        // See try_next_object(): clear only after a successful build.
        LiveObject catalog = build_catalog_locked();
        catalog_dirty_ = false;
        return catalog;
    }
    if (queue_.empty()) {
        return std::nullopt;
    }
    LiveObject object = std::move(queue_.front());
    queue_.pop_front();
    return object;
}

void LiveDashIngestSession::process_box_locked(PathState& path_state,
                                               std::string_view path,
                                               const StreamingBoxResult& box) {
    if (box.type == "ftyp" || box.type == "moov") {
        if (media_packaging_ == MediaPackaging::kLoc && path_state.initialized) {
            encoding_error_ = "LOC DASH does not support initialization changes";
            closed_ = true;
            return;
        }
        path_state.init_bytes.insert(path_state.init_bytes.end(), box.bytes.begin(), box.bytes.end());
        if (box.type == "moov" && !path_state.initialized) {
            // The announced track set is frozen once publishing starts; a path
            // whose init segment arrives afterwards cannot be added, so ignore
            // it rather than emit media the publisher would reject.
            if (tracks_frozen_) {
                std::cerr << "[dash-ingest] ignoring late path '" << path
                          << "': track set already published" << std::endl;
                return;
            }
            path_state.tracks = extract_tracks(parse_mp4_boxes(path_state.init_bytes), path_state.init_bytes);
            if (media_packaging_ == MediaPackaging::kLoc) {
                try {
                    validate_loc_init(ParsedMp4{path_state.init_bytes, parse_mp4_boxes(path_state.init_bytes), path_state.tracks}, true);
                } catch (const std::exception& error) {
                    encoding_error_ = std::string("LOC DASH initialization failed: ") + error.what();
                    closed_ = true;
                    return;
                }
            }
            const std::string prefix = path_slug(path);
            // pssh boxes are siblings of trak under moov, so they live in the
            // full init segment kept in path_state.init_bytes. Parse them here,
            // once per path, while that full init is still in hand -- this
            // runs once per path rather than once per catalog build, and
            // avoids a base64 decode round-trip through the per-track init
            // segment build_catalog_locked embeds per track.
            const bool path_has_protection =
                std::any_of(path_state.tracks.begin(), path_state.tracks.end(),
                            [](const TrackDescription& track) { return track.protection.has_value(); });
            const std::vector<CencSystem> path_pssh_systems =
                path_has_protection ? collect_pssh_systems(path_state.init_bytes)
                                    : std::vector<CencSystem>{};
            std::vector<TrackInitialization> locmaf_initializations;
            if (media_packaging_ == MediaPackaging::kLocmaf) {
                try {
                    locmaf_initializations = build_live_catalog(
                        path_state.tracks, path_state.init_bytes, true, msf_version_).track_initializations;
                } catch (const std::exception& error) {
                    encoding_error_ = std::string("LOCMAF DASH catalog failed: ") + error.what();
                    closed_ = true;
                    return;
                }
            }
            for (std::size_t index = 0; index < path_state.tracks.size(); ++index) {
                TrackDescription& track = path_state.tracks[index];
                track.track_name = prefix + "_" + track.track_name;
                std::string init_data;
                try {
                    init_data = track_init_data_base64(path_state.init_bytes, track, index);
                } catch (const std::exception& error) {
                    std::cerr << "[dash-ingest] track '" << track.track_name
                              << "' has no usable init segment: " << error.what() << std::endl;
                }
                track.packaging = "cmaf";
                if (media_packaging_ == MediaPackaging::kLocmaf && index < locmaf_initializations.size()) {
                    try {
                        // The encoder and the catalog entry both read the track's version.
                        track.locmaf_version = locmaf_version_;
                        locmaf_encoders_.emplace(track.track_name,
                            std::make_unique<LocmafEncoder>(locmaf_initializations[index].init_segment,
                                                            track.locmaf_version));
                        track.packaging = "locmaf";
                    } catch (const LocmafIneligible& error) {
                        std::cerr << "[dash-ingest] LOCMAF init ineligible for " << track.track_name
                                  << ": " << error.what() << std::endl;
                    } catch (const std::exception& error) {
                        encoding_error_ = std::string("LOCMAF DASH initialization failed: ") + error.what();
                        closed_ = true;
                        return;
                    }
                }
                if (media_packaging_ == MediaPackaging::kLoc) {
                    try {
                        loc_encoders_.emplace(track.track_name, std::make_shared<LocTrackEncoder>(track, audio_group_frames_));
                        track.packaging = "loc";
                        init_data = track_init_data_base64(path_state.init_bytes, track, index);
                    } catch (const std::exception& error) {
                        encoding_error_ = std::string("LOC DASH initialization failed: ") + error.what();
                        closed_ = true;
                        return;
                    }
                }
                tracks_.push_back(RegisteredTrack{.description = track,
                                                  .init_data_base64 = std::move(init_data),
                                                  .pssh_systems = path_pssh_systems});
            }
            path_state.initialized = true;
            catalog_dirty_ = true;
        }
        return;
    }
    if (!path_state.initialized) {
        return;
    }
    if (media_packaging_ == MediaPackaging::kLocmaf) {
        if (box.bytes.size() > 16 * 1024 * 1024 - path_state.pending_chunk.size()) {
            encoding_error_ = "LOCMAF DASH chunk exceeds 16 MiB";
            closed_ = true;
            return;
        }
        if (box.type != "mdat") {
            path_state.pending_chunk.insert(path_state.pending_chunk.end(), box.bytes.begin(), box.bytes.end());
        }
    }
    if (media_packaging_ == MediaPackaging::kLoc && box.bytes.size() > 16 * 1024 * 1024) {
        encoding_error_ = "LOC DASH input box exceeds 16 MiB";
        closed_ = true;
        return;
    }
    if (box.type == "moof") {
        path_state.pending_moof = box.bytes;
        return;
    }
    if (box.type != "mdat" || path_state.pending_moof.empty()) {
        return;
    }

    if (media_packaging_ == MediaPackaging::kLoc) {
        try {
            const auto samples = read_fragment_samples(path_state.pending_moof, box.bytes, path_state.tracks);
            for (const auto& sample : samples) {
                if (!track_published_locked(sample.track_name)) continue;
                auto fragments = loc_encoders_.at(sample.track_name)->encode(std::span(&sample, 1));
                for (auto& fragment : fragments) {
                    // The encoder numbers its groups from 0.
                    if (fragment.group_id > kMaxGroupId - initial_group_id_) {
                        throw std::runtime_error("exhausted group IDs");
                    }
                    enqueue_locked(LiveObject{
                        .track_name = fragment.track_name,
                        .group_id = fragment.group_id + initial_group_id_,
                        .object_id = fragment.object_id,
                        .media_time_us = fragment.start_time_us,
                        .media_duration_us = fragment.duration_us,
                        .payload = std::move(fragment.payload.owned_bytes),
                        .final_in_subgroup = false,
                        .properties = std::move(fragment.properties),
                        .earliest_presentation_time_us = fragment.earliest_presentation_time_us,
                    });
                }
            }
        } catch (const std::exception& error) {
            encoding_error_ = std::string("LOC DASH sample encoding failed: ") + error.what();
            closed_ = true;
            queue_.clear();
        }
        path_state.pending_moof.clear();
        return;
    }

    MediaFragment fragment;
    try {
        if (media_packaging_ == MediaPackaging::kLocmaf) {
            const auto boxes = parse_mp4_boxes(path_state.pending_moof);
            if (boxes.size() != 1 || std::count_if(
                    boxes.front().children.begin(), boxes.front().children.end(),
                    [](const auto& child) { return child.type == "traf"; }) != 1) {
                throw std::runtime_error(
                    "LOCMAF requires one traf per moof; demux or use separate_moof");
            }
        }
        fragment = build_live_fragment(path_state.pending_moof, box.bytes, path_state.tracks, 0);
    } catch (const std::exception& error) {
        if (media_packaging_ == MediaPackaging::kLocmaf) {
            encoding_error_ = std::string("LOCMAF DASH fragment parse failed: ") + error.what();
            closed_ = true;
            return;
        }
        // A malformed fragment (e.g. a moof referencing an unknown track) must
        // not take down the ingest thread; drop it and keep serving the path.
        std::cerr << "[dash-ingest] dropping fragment on path '" << path
                  << "': " << error.what() << std::endl;
        path_state.pending_moof.clear();
        return;
    }
    path_state.pending_moof.clear();
    auto original_chunk = std::move(path_state.pending_chunk);
    path_state.pending_chunk.clear();
    if (!track_published_locked(fragment.track_name)) {
        return;
    }
    const auto track_it = std::find_if(path_state.tracks.begin(), path_state.tracks.end(),
                                       [&](const TrackDescription& track) {
                                           return track.track_name == fragment.track_name;
                                       });
    const bool is_video = track_it != path_state.tracks.end() && track_it->handler_type == "vide";
    const bool has_video = std::any_of(tracks_.begin(), tracks_.end(),
                                       [](const RegisteredTrack& track) {
                                           return track.description.handler_type == "vide";
                                       });
    if (has_video) {
        if (is_video && fragment.is_video_keyframe) {
            if (!shared_media_group_started_) {
                shared_media_group_started_ = true;
                shared_group_start_time_us_ = fragment.start_time_us;
            } else if (fragment.start_time_us > shared_group_start_time_us_) {
                if (shared_media_group_id_ >= kMaxGroupId) {
                    encoding_error_ = "DASH input exhausted group IDs";
                    closed_ = true;
                    queue_.clear();
                    return;
                }
                ++shared_media_group_id_;
                shared_group_start_time_us_ = fragment.start_time_us;
                shared_object_id_by_track_.clear();
                video_tracks_started_in_group_.clear();
            } else if (fragment.start_time_us < shared_group_start_time_us_) {
                return;
            }
            video_tracks_started_in_group_.insert(fragment.track_name);
        }
        if (!shared_media_group_started_ ||
            (is_video && !video_tracks_started_in_group_.contains(fragment.track_name))) {
            return;
        }
        fragment.group_id = shared_media_group_id_;
        fragment.object_id = shared_object_id_by_track_[fragment.track_name]++;
    } else {
        auto& next_group =
            path_state.next_group_by_track.try_emplace(fragment.track_name, initial_group_id_).first->second;
        if (next_group > kMaxGroupId) {
            encoding_error_ = "DASH input exhausted group IDs";
            closed_ = true;
            queue_.clear();
            return;
        }
        fragment.group_id = next_group++;
        fragment.object_id = 0;
    }
    const auto encoder = locmaf_encoders_.find(fragment.track_name);
    if (encoder != locmaf_encoders_.end()) {
        original_chunk.insert(original_chunk.end(), box.bytes.begin(), box.bytes.end());
        try {
            fragment.payload.owned_bytes = encoder->second->encode(
                original_chunk, fragment.group_id, fragment.object_id, true);
        } catch (const std::exception& error) {
            encoding_error_ = "LOCMAF DASH encoding failed for " + fragment.track_name + ": " + error.what();
            closed_ = true;
            queue_.clear();
            return;
        }
    }
    enqueue_locked(LiveObject{
        .track_name = fragment.track_name,
        .group_id = fragment.group_id,
        .subgroup_id = 0,
        .object_id = fragment.object_id,
        .media_time_us = fragment.start_time_us,
        .media_duration_us = fragment.duration_us,
        .payload = std::move(fragment.payload.owned_bytes),
        .final_in_subgroup = false,
        .earliest_presentation_time_us = fragment.earliest_presentation_time_us,
    });
}

bool LiveDashIngestSession::track_published_locked(std::string_view track_name) const {
    for (const auto& track : tracks_) {
        if (track.description.track_name == track_name) {
            return true;
        }
    }
    return false;
}

void LiveDashIngestSession::enqueue_locked(LiveObject object) {
    if (media_packaging_ != MediaPackaging::kLoc) {
        while (queue_.size() >= queue_depth_) {
            const std::string lost = queue_.front().track_name;
            queue_.pop_front();
            mark_loss_locked(lost);
        }
        if (loss_pending_.erase(object.track_name) != 0) object.follows_loss = true;
        queue_.push_back(std::move(object));
        return;
    }
    const auto dropped = loc_dropped_group_.find(object.track_name);
    if (dropped != loc_dropped_group_.end() && object.group_id <= dropped->second) return;
    if (object.payload.size() > 16 * 1024 * 1024) {
        encoding_error_ = "LOC DASH sample exceeds 16 MiB";
        closed_ = true;
        return;
    }
    if (loss_pending_.erase(object.track_name) != 0) object.follows_loss = true;
    queue_.push_back(std::move(object));
    auto byte_count = [&]() {
        std::size_t size = 0;
        for (const auto& queued : queue_) size += queued.payload.size();
        return size;
    };
    while (queue_.size() > queue_depth_ || byte_count() > 16 * 1024 * 1024) {
        const auto name = queue_.front().track_name;
        const auto group = queue_.front().group_id;
        loc_dropped_group_[name] = group;
        std::erase_if(queue_, [&](const LiveObject& queued) {
            return queued.track_name == name && queued.group_id == group;
        });
        mark_loss_locked(name);
    }
}

// The track's next Object tells the publisher that an Object was lost here.
void LiveDashIngestSession::mark_loss_locked(const std::string& track_name) {
    for (auto& queued : queue_) {
        if (queued.track_name == track_name) {
            queued.follows_loss = true;
            return;
        }
    }
    loss_pending_.insert(track_name);
}

std::vector<LiveTrack> LiveDashIngestSession::snapshot_tracks_locked() const {
    std::vector<LiveTrack> out;
    if (!tracks_.empty()) {
        out.push_back(LiveTrack{.track_name = "catalog"});
    }
    for (const auto& track : tracks_) {
        const auto& description = track.description;
        LiveTrack live_track{.track_name = description.track_name,
            .media_type = description.handler_type == "vide" ? LiveMediaType::kVideo : LiveMediaType::kAudio,
            .packaging = description.packaging == "loc" ? LivePackaging::kLoc :
                         description.packaging == "locmaf" ? LivePackaging::kLocmaf : LivePackaging::kCmaf,
            .codec = description.codec};
        if (description.packaging == "loc") live_track.init_data = loc_codec_config(description);
        out.push_back(std::move(live_track));
    }
    return out;
}

LiveObject LiveDashIngestSession::build_catalog_locked() {
    MsfCatalog msf_catalog;
    msf_catalog.version = std::string(msf_version_string(msf_version_));
    msf_catalog.generated_at_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    const std::size_t video_track_count = std::count_if(
        tracks_.begin(), tracks_.end(), [](const RegisteredTrack& registered) {
            return registered.description.handler_type == "vide";
        });

    for (const auto& registered : tracks_) {
        const TrackDescription& track = registered.description;
        MsfTrack msf_track = make_msf_track(track, /*is_live=*/true, std::nullopt, 0, msf_version_);
        if (video_track_count > 1 && track.handler_type == "vide") {
            msf_track.alt_group = 1;
        }

        if (!registered.init_data_base64.empty()) {
            if (track.packaging == "loc") {
                attach_loc_init_data(msf_catalog, msf_track, track.track_name, registered.init_data_base64,
                                     track.handler_type == "vide");
            } else {
                attach_init_data(msf_catalog, msf_track, track.track_name, registered.init_data_base64);
            }
        }

        // Same shared enforcement the batch and live paths use; see
        // attach_protection_for_track in msf_catalog.cpp. The returned scheme
        // is deliberately ignored here: this session has no access to the
        // publisher's DrmSystemConfig list, so there are no deployment fields
        // to apply. That is a documented limitation, not an oversight.
        (void)attach_protection_for_track(msf_catalog, msf_track, track, registered.pssh_systems);

        msf_catalog.tracks.push_back(std::move(msf_track));
    }

    if (msf_timeline_ && !tracks_.empty()) {
        std::vector<std::string> media_track_names;
        for (const auto& registered : tracks_) {
            media_track_names.push_back(registered.description.track_name);
        }
        for (const auto& timeline : live_timeline_catalog_tracks(
                 media_track_names, msf_timeline_per_track_, static_cast<std::uint32_t>(tracks_.size()) + 1)) {
            msf_catalog.tracks.push_back(make_msf_track(timeline, /*is_live=*/true, std::nullopt, 0, msf_version_));
        }
    }

    const std::string payload = serialize_catalog(msf_catalog);
    // A fresh group per emission keeps re-published catalogs (a new track set)
    // from colliding with the object IDs of an already-delivered catalog.
    return LiveObject{
        .track_name = "catalog",
        .group_id = catalog_group_id_++,
        .subgroup_id = 0,
        .object_id = 0,
        .media_time_us = 0,
        .media_duration_us = 0,
        .payload = std::vector<std::uint8_t>(payload.begin(), payload.end()),
    };
}

struct LiveDashIngestServer::Impl {
    explicit Impl(LiveDashIngestConfig server_config)
        : config(std::move(server_config)),
          session(config.queue_depth, config.media_packaging, config.initial_group_id, config.msf_version,
                  config.audio_group_frames, config.locmaf_version) {
        if (config.msf_timeline) {
            session.enable_msf_timeline(config.msf_timeline_per_track);
        }
    }

    LiveDashIngestConfig config;
    LiveDashIngestSession session;
    std::thread accept_thread;
    struct WorkerThread {
        std::thread thread;
        std::shared_ptr<std::atomic_bool> done;
    };
    std::vector<WorkerThread> worker_threads;
    std::set<int> active_client_fds;
    mutable std::mutex mutex;
    bool stop_requested = false;
    int listen_fd = -1;
    std::uint16_t bound_port = 0;

    void accept_loop();
    void reap_finished_workers_locked();
    void shutdown_active_clients_locked();
    bool stop_requested_now() const;
    void handle_client(int client_fd);
};

LiveDashIngestServer::LiveDashIngestServer(LiveDashIngestConfig config)
    : impl_(std::make_shared<Impl>(std::move(config))) {}

LiveDashIngestServer::~LiveDashIngestServer() {
    stop();
}

transport::TransportStatus LiveDashIngestServer::start() {
#if defined(_WIN32)
    return transport::TransportStatus::failure("DASH ingest server is not supported on Windows yet");
#else
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (impl_->listen_fd < 0) {
        const int socket_errno = errno;
        return transport::TransportStatus::failure(
            system_error_message("failed to create DASH ingest socket", socket_errno));
    }

    int reuse = 1;
    static_cast<void>(setsockopt(impl_->listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(impl_->config.port);
    if (::inet_pton(AF_INET, impl_->config.host.c_str(), &address.sin_addr) != 1) {
        close_fd(impl_->listen_fd);
        impl_->listen_fd = -1;
        return transport::TransportStatus::failure("invalid DASH ingest listen host");
    }
    if (::bind(impl_->listen_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        const int bind_errno = errno;
        close_fd(impl_->listen_fd);
        impl_->listen_fd = -1;
        return transport::TransportStatus::failure(
            system_error_message("failed to bind DASH ingest socket", bind_errno));
    }
    if (::listen(impl_->listen_fd, 16) != 0) {
        const int listen_errno = errno;
        close_fd(impl_->listen_fd);
        impl_->listen_fd = -1;
        return transport::TransportStatus::failure(
            system_error_message("failed to listen on DASH ingest socket", listen_errno));
    }
    // Non-blocking so accept() cannot park if a ready connection is aborted
    // between the accept loop's poll() wakeup and the accept() call.
    const int listen_flags = ::fcntl(impl_->listen_fd, F_GETFL, 0);
    if (listen_flags >= 0) {
        static_cast<void>(::fcntl(impl_->listen_fd, F_SETFL, listen_flags | O_NONBLOCK));
    }
    sockaddr_in bound{};
    socklen_t bound_len = sizeof(bound);
    if (::getsockname(impl_->listen_fd, reinterpret_cast<sockaddr*>(&bound), &bound_len) == 0) {
        impl_->bound_port = ntohs(bound.sin_port);
    }
    impl_->accept_thread = std::thread([impl = impl_]() {
        impl->accept_loop();
    });
    return transport::TransportStatus::success();
#endif
}

void LiveDashIngestServer::stop() {
    int listen_fd_to_close = -1;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->stop_requested) {
            return;
        }
        impl_->stop_requested = true;
#if !defined(_WIN32)
        if (impl_->listen_fd >= 0) {
            static_cast<void>(::shutdown(impl_->listen_fd, SHUT_RDWR));
        }
        impl_->shutdown_active_clients_locked();
#endif
        // Keep listen_fd valid (shutdown, not closed) until the accept thread
        // has exited. Closing it now would let another thread reuse the number
        // while accept_loop is still calling ::accept() on it.
        listen_fd_to_close = impl_->listen_fd;
    }
    impl_->session.close();
    if (impl_->accept_thread.joinable()) {
        impl_->accept_thread.join();
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->listen_fd = -1;
    }
    close_fd(listen_fd_to_close);
    std::vector<LiveDashIngestServer::Impl::WorkerThread> workers;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        workers.swap(impl_->worker_threads);
    }
    for (auto& worker : workers) {
        if (worker.thread.joinable()) {
            worker.thread.join();
        }
    }
}

std::uint16_t LiveDashIngestServer::bound_port() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->bound_port;
}

bool LiveDashIngestServer::wait_for_tracks(std::chrono::milliseconds first_track_timeout,
                                           std::chrono::milliseconds settle_timeout) {
    return impl_->session.wait_for_tracks(first_track_timeout, settle_timeout);
}

LiveObjectSource LiveDashIngestServer::source() {
    return impl_->session.source();
}

void LiveDashIngestServer::Impl::accept_loop() {
#if !defined(_WIN32)
    // shutdown() on a listening socket does not wake a blocked accept() on
    // macOS/BSD (it fails with ENOTCONN), so never park in accept(): poll with
    // a bounded timeout and re-check stop_requested, mirroring the 100ms
    // receive cadence used by the client workers.
    constexpr int kAcceptPollTimeoutMsec = 100;
    while (true) {
        if (stop_requested_now()) {
            break;
        }
        pollfd poll_fd{};
        poll_fd.fd = listen_fd;
        poll_fd.events = POLLIN;
        const int ready = ::poll(&poll_fd, 1, kAcceptPollTimeoutMsec);
        if (ready <= 0) {
            continue;
        }
        int client_fd = ::accept(listen_fd, nullptr, nullptr);
        if (client_fd < 0) {
            std::lock_guard<std::mutex> lock(mutex);
            if (stop_requested) {
                break;
            }
            continue;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (stop_requested) {
            close_fd(client_fd);
            break;
        }
        reap_finished_workers_locked();
        active_client_fds.insert(client_fd);
        auto done = std::make_shared<std::atomic_bool>(false);
        worker_threads.push_back(WorkerThread{
            .thread = std::thread([this, client_fd, done]() {
                // Last-resort guard so no exception can escape the thread and
                // abort the process; handle_client already reports and closes
                // on its own error paths.
                try {
                    handle_client(client_fd);
                } catch (const std::exception& error) {
                    std::cerr << "[dash-ingest] client handler error: " << error.what() << std::endl;
                } catch (...) {
                    std::cerr << "[dash-ingest] client handler error: unknown exception" << std::endl;
                }
                done->store(true, std::memory_order_release);
            }),
            .done = done,
        });
    }
#endif
}

void LiveDashIngestServer::Impl::reap_finished_workers_locked() {
    auto worker = worker_threads.begin();
    while (worker != worker_threads.end()) {
        if (!worker->done->load(std::memory_order_acquire)) {
            ++worker;
            continue;
        }
        if (worker->thread.joinable()) {
            worker->thread.join();
        }
        worker = worker_threads.erase(worker);
    }
}

void LiveDashIngestServer::Impl::shutdown_active_clients_locked() {
#if !defined(_WIN32)
    for (const int client_fd : active_client_fds) {
        if (client_fd >= 0) {
            static_cast<void>(::shutdown(client_fd, SHUT_RDWR));
        }
    }
#endif
}

bool LiveDashIngestServer::Impl::stop_requested_now() const {
    std::lock_guard<std::mutex> lock(mutex);
    return stop_requested;
}

void LiveDashIngestServer::Impl::handle_client(int client_fd) {
#if defined(_WIN32)
    close_fd(client_fd);
#else
    auto close_client = [&]() {
        // Deregister before closing: otherwise the accept loop could reuse this
        // fd number for a new client and this erase would drop that client's
        // registration, so stop() would never shut it down.
        {
            std::lock_guard<std::mutex> lock(mutex);
            active_client_fds.erase(client_fd);
        }
        close_fd(client_fd);
    };
    struct ReceiveResult {
        ssize_t count;
        bool stopped;
    };
    const auto recv_or_stop = [&](std::span<std::uint8_t> destination) -> ReceiveResult {
        while (true) {
            const ssize_t count = ::recv(client_fd, destination.data(), destination.size(), 0);
            if (count >= 0) {
                return ReceiveResult{.count = count, .stopped = false};
            }
            const int recv_errno = errno;
            if (recv_errno == EINTR) {
                continue;
            }
            if (recv_errno == EAGAIN || recv_errno == EWOULDBLOCK) {
                if (!stop_requested_now()) {
                    continue;
                }
                return ReceiveResult{.count = 0, .stopped = true};
            }
            return ReceiveResult{.count = -1, .stopped = false};
        }
    };
    auto finish = [&](std::string_view status) {
        const std::string response = std::string("HTTP/1.1 ") + std::string(status) +
                                     "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        static_cast<void>(send_all(client_fd, response));
        close_client();
    };

    // BSD-derived systems hand accepted sockets the listener's O_NONBLOCK;
    // clear it so the SO_RCVTIMEO cadence below governs the receive loop
    // instead of a hot EAGAIN spin.
    const int client_flags = ::fcntl(client_fd, F_GETFL, 0);
    if (client_flags >= 0 && (client_flags & O_NONBLOCK) != 0) {
        static_cast<void>(::fcntl(client_fd, F_SETFL, client_flags & ~O_NONBLOCK));
    }

    constexpr suseconds_t kReceiveTimeoutUsec = 100 * 1000;
    timeval receive_timeout{};
    receive_timeout.tv_sec = 0;
    receive_timeout.tv_usec = kReceiveTimeoutUsec;
    static_cast<void>(::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &receive_timeout,
                                   sizeof(receive_timeout)));

    std::vector<std::uint8_t> received;
    std::array<std::uint8_t, 4096> buffer{};
    std::size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
        const ReceiveResult received_chunk = recv_or_stop(buffer);
        if (received_chunk.count <= 0) {
            if (received_chunk.stopped) {
                close_client();
            } else {
                finish("400 Bad Request");
            }
            return;
        }
        received.insert(received.end(), buffer.begin(), buffer.begin() + received_chunk.count);
        const std::string view(received.begin(), received.end());
        header_end = view.find("\r\n\r\n");
        if (received.size() > 64 * 1024) {
            finish("400 Bad Request");
            return;
        }
    }

    const std::string header_text(received.begin(), received.begin() + static_cast<std::ptrdiff_t>(header_end + 4));
    std::optional<ParsedRequest> parsed = parse_request_headers(header_text);
    if (!parsed.has_value()) {
        finish("400 Bad Request");
        return;
    }
    if (parsed->method != "PUT" && parsed->method != "POST") {
        finish("405 Method Not Allowed");
        return;
    }
    if (!path_matches_prefix(parsed->path, config.path_prefix)) {
        finish("404 Not Found");
        return;
    }
    // Body framing (RFC 9112 section 6.3): chunked wins when both headers are
    // present; otherwise a fixed Content-Length body is accepted, which is how
    // livesim2 pushes init segments and, without a chunk duration, media too.
    const auto transfer_encoding = parsed->headers.find("transfer-encoding");
    const bool chunked = transfer_encoding != parsed->headers.end() &&
                         lower_ascii(transfer_encoding->second).find("chunked") != std::string::npos;
    std::uint64_t remaining_body = 0;
    if (!chunked) {
        const auto content_length = parsed->headers.find("content-length");
        if (content_length == parsed->headers.end()) {
            finish("411 Length Required");
            return;
        }
        const std::optional<std::uint64_t> declared = parse_content_length(content_length->second);
        if (!declared.has_value()) {
            finish("400 Bad Request");
            return;
        }
        if (*declared > config.max_body_size) {
            finish("413 Content Too Large");
            return;
        }
        remaining_body = *declared;
    }

    // Clients such as curl wait for an interim response (or a timeout) before
    // sending the body when they announce Expect: 100-continue.
    const auto expect_header = parsed->headers.find("expect");
    if (expect_header != parsed->headers.end() &&
        lower_ascii(expect_header->second) == "100-continue" && header_end + 4 == received.size()) {
        if (!send_all(client_fd, "HTTP/1.1 100 Continue\r\n\r\n")) {
            close_client();
            return;
        }
    }

    const std::string ingest_path = representation_path(parsed->path);
    // Never let a parse error from client-controlled bytes escape the worker
    // thread: an uncaught exception here would call std::terminate and take
    // down the whole publisher.
    auto ingest_bytes = [&](std::span<const std::uint8_t> bytes) -> bool {
        try {
            session.ingest(ingest_path, bytes);
        } catch (const std::exception& error) {
            std::cerr << "[dash-ingest] ingest error on '" << parsed->path
                      << "': " << error.what() << std::endl;
            return false;
        }
        return true;
    };

    ChunkedBodyDecoder decoder(config.max_chunk_size);
    auto feed_body = [&](std::span<const std::uint8_t> bytes) -> bool {
        if (chunked) {
            decoder.append(bytes);
            const std::vector<std::uint8_t> decoded = decoder.take_decoded();
            if (!decoded.empty() && !ingest_bytes(decoded)) {
                return false;
            }
            return !decoder.failed();
        }
        // Bytes past the declared length would belong to a pipelined request;
        // this listener answers one request per connection, so drop them.
        const std::size_t take =
            static_cast<std::size_t>(std::min<std::uint64_t>(remaining_body, bytes.size()));
        if (take > 0 && !ingest_bytes(bytes.first(take))) {
            return false;
        }
        remaining_body -= take;
        return true;
    };
    auto body_complete = [&]() -> bool {
        return chunked ? decoder.complete() : remaining_body == 0;
    };

    if (header_end + 4 < received.size()) {
        if (!feed_body(std::span<const std::uint8_t>(received.data() + header_end + 4,
                                                     received.size() - header_end - 4))) {
            finish("400 Bad Request");
            return;
        }
    }
    while (!body_complete()) {
        const ReceiveResult received_chunk = recv_or_stop(buffer);
        if (received_chunk.count <= 0) {
            if (received_chunk.stopped) {
                close_client();
            } else {
                finish("400 Bad Request");
            }
            return;
        }
        if (!feed_body(
                std::span<const std::uint8_t>(buffer.data(), static_cast<std::size_t>(received_chunk.count)))) {
            finish("400 Bad Request");
            return;
        }
    }
    finish("204 No Content");
#endif
}

}  // namespace openmoq::publisher
