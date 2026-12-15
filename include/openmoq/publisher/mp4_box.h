#pragma once

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "openmoq/publisher/locmaf_version.h"

namespace openmoq::publisher {

struct ByteSpan {
    std::size_t offset = 0;
    std::size_t size = 0;
};

struct Mp4Box {
    std::string type;
    ByteSpan span;
    ByteSpan payload;
    std::vector<Mp4Box> children;
};

// Offsets from the start of a sample entry box (including its 8-byte header)
// to its first child box, per ISO/IEC 14496-12.
//
// A sample entry payload begins with the 8-byte SampleEntry base
// (reserved[6] + data_reference_index). VisualSampleEntry adds 70 bytes on top
// of that base, for a 78-byte payload; AudioSampleEntry adds 20, for 28. The
// visual figure is why width and height are read at payload offsets 24 and 26.
//
// These are named once because the visual value was previously written as
// `8 + 70` at five separate call sites -- omitting the SampleEntry base -- so
// every child lookup landed 8 bytes early, inside compressorname's padding.
inline constexpr std::size_t kVisualSampleEntryChildOffset = 8 + 78;
inline constexpr std::size_t kAudioSampleEntryChildOffset = 8 + 28;

// Common Encryption parameters for one track, from sinf/schm/schi/tenc.
struct CencTrackProtection {
    std::string original_format;   // frma, e.g. "avc1" -- the pre-encryption codec
    std::string scheme;            // schm, "cenc" or "cbcs" (CMSF 4.1.1.3)
    std::string default_kid;       // tenc default_KID as a UUID string
    std::uint8_t per_sample_iv_size = 0;
    bool is_protected = false;
};

// One DRM system's initialisation data, from a pssh box.
struct CencSystem {
    std::string system_id;         // UUID string
    std::string pssh_base64;       // the whole pssh box, Base64
};

// Fragment defaults from the matching moov.mvex.trex, before tfhd/trun overrides.
struct TrackFragmentDefaults {
    std::uint32_t sample_duration = 0;
    std::uint32_t sample_size = 0;
    std::uint32_t sample_flags = 0;
};

struct TrackDescription {
    std::uint32_t track_id = 0;
    std::string handler_type;
    std::string codec;
    std::string sample_entry_type;
    std::string track_name;
    std::string packaging = "cmaf";
    // Meaningful only when packaging is "locmaf".
    LocmafVersion locmaf_version = LocmafVersion::k03;
    std::string event_type;
    std::string mime_type;
    std::vector<std::string> depends;
    std::uint32_t timescale = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channel_count = 0;
    std::uint32_t sample_rate = 0;
    double frame_rate = 0.0;
    std::uint64_t max_bitrate = 0;   // bits per second, 0 when unknown
    std::uint64_t avg_bitrate = 0;   // bits per second, 0 when unknown
    std::uint64_t duration_ms = 0;   // track duration, 0 when unknown
    std::string language{};          // ISO-639-2/T, empty when unknown or "und"
    // Present when the sample entry is encv or enca and its sinf parsed.
    std::optional<CencTrackProtection> protection;
    std::vector<std::uint8_t> codec_private;  // avcC, hvcC, av1C, or esds box bytes (including box header)
    std::optional<TrackFragmentDefaults> fragment_defaults = std::nullopt;
};

struct ParsedMp4 {
    std::vector<std::uint8_t> bytes;
    std::vector<Mp4Box> top_level_boxes;
    std::vector<TrackDescription> tracks;
};

ParsedMp4 parse_mp4_file(const std::string& path);
ParsedMp4 parse_mp4_stream(std::istream& input, std::string_view source_name);
std::vector<Mp4Box> parse_mp4_boxes(std::span<const std::uint8_t> bytes);
std::vector<TrackDescription> extract_tracks(const std::vector<Mp4Box>& top_level_boxes,
                                             std::span<const std::uint8_t> bytes);

// Frame rates for fragmented video tracks (MSF 5.2.20). A fragmented track's
// sample durations live in its movie fragments (ISO/IEC 14496-12 8.8): the trun
// per-sample durations, else the tfhd default, else the trex default. Its moov
// stts is empty. Durations are collected per track ID across fragments, and
// the rate uses the most common one, because a stream's first sample can be
// irregular (FFmpeg's first video sample is often longer than the rest).
using FragmentSampleDurations = std::map<std::uint32_t, std::vector<std::uint32_t>>;
// Samples per track an estimate collects before it is settled.
inline constexpr std::size_t kFrameRateSampleCount = 8;
// Adds the sample durations of each video track that needs a frame rate, from
// the top-level moof boxes in `boxes`, up to kFrameRateSampleCount per track.
void collect_fragment_sample_durations(const std::vector<TrackDescription>& tracks,
                                       const std::vector<Mp4Box>& boxes,
                                       std::span<const std::uint8_t> bytes,
                                       FragmentSampleDurations& durations);
// True once every video track that needs a frame rate has a settled estimate:
// a duration seen twice, or kFrameRateSampleCount durations. A lone first
// sample is not settled, however long.
bool frame_rates_settled(const std::vector<TrackDescription>& tracks,
                            const FragmentSampleDurations& durations);
// Sets frame_rate on each video track that has none from its most common
// collected duration, else from its trex default. extract_tracks() already
// does this for the boxes it is given; a live reader that sees fragments later
// collects them and calls this itself.
void apply_fragment_frame_rates(std::vector<TrackDescription>& tracks,
                                const FragmentSampleDurations& durations);
// True for a video track whose frame rate is still unknown.
bool needs_fragment_frame_rate(const TrackDescription& track);

const Mp4Box* find_first_box(const std::vector<Mp4Box>& boxes, std::string_view type);
std::vector<const Mp4Box*> find_boxes(const std::vector<Mp4Box>& boxes, std::string_view type);
const Mp4Box* find_child_box(const Mp4Box& box, std::string_view type);
std::span<const std::uint8_t> slice_bytes(std::span<const std::uint8_t> bytes, const ByteSpan& span);

// RFC 6381 codec string for an HEVC sample entry, such as "hvc1.1.6.L93.90",
// from its HEVCDecoderConfigurationRecord: the hvcC payload, without the box
// header (ISO/IEC 14496-15 Annex E.3). The compatibility flags are written
// bit-reversed in hex without leading zeroes, and the constraint bytes up to
// the last non-zero one. A record shorter than 13 bytes gives the sample entry
// type alone.
std::string hevc_codec_string_from_record(std::string_view sample_entry_type,
                                          std::span<const std::uint8_t> record);

// Incremental MP4 box reader for streaming input (e.g. piped ffmpeg).
// Buffers raw bytes and yields complete top-level boxes one at a time.
struct StreamingBoxResult {
    std::string type;
    std::vector<std::uint8_t> bytes;
};

class StreamingMp4Reader {
public:
    // Append raw data to internal buffer.
    void append(const std::uint8_t* data, std::size_t len);

    // Read up to chunk_size bytes from input and append.
    // Returns number of bytes read; 0 means EOF.
    std::size_t read_from(std::istream& input, std::size_t chunk_size = 16384);

    // Try to extract the next complete top-level box from the buffer.
    // Returns std::nullopt if not enough data is available yet.
    std::optional<StreamingBoxResult> next_box();
    std::span<const std::uint8_t> pending_bytes() const {
        return std::span<const std::uint8_t>(buffer_).subspan(consumed_);
    }

private:
    std::vector<std::uint8_t> buffer_;
    std::size_t consumed_ = 0;

    void compact();
};

}  // namespace openmoq::publisher
