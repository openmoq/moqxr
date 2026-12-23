#pragma once

#include "openmoq/publisher/object_properties.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace openmoq::publisher {

// Media classification for a LiveTrack. kUnset marks a legacy "bare" track that
// carries only a name + opaque payloads -- such tracks cannot be published via
// the libmoq service tier (which requires real media metadata) and remain
// legacy-only (MoqtSession path).
enum class LiveMediaType {
    kUnset,
    kVideo,
    kAudio,
};

enum class LivePackaging {
    kRaw,
    kCmaf,
    kLocmaf,
    kLoc,
};

// Controls ownership of the catalog track for arbitrary live-object sources.
// Generated mode preserves the normal CMSF/libmoq catalog behavior. Source
// object mode is for formats such as MSFTS whose catalog metadata cannot be
// represented by LiveTrack's media fields and must be emitted by the caller.
enum class LiveCatalogMode {
    kGenerated,
    kSourceObject,
};

struct LiveTrack {
    std::string track_name;

    // Optional media metadata. Required for libmoq-backed publish_live_objects;
    // omitting it (kUnset) keeps a track legacy-only. Defaults preserve
    // source-compatibility of existing `{.track_name = ...}` initializers.
    LiveMediaType media_type = LiveMediaType::kUnset;
    LivePackaging packaging = LivePackaging::kRaw;
    std::string codec;
    std::vector<std::uint8_t> init_data;  // codec/decoder config (CMAF init, SPS/PPS, ASC, ...)
    std::uint64_t bitrate = 0;            // max bitrate (bits/s); 0 => libmoq default

    // Video.
    std::uint32_t width = 0;
    std::uint32_t height = 0;

    // Audio.
    std::uint32_t sample_rate = 0;
    std::uint32_t channel_count = 0;
};

struct LiveObject {
    std::string track_name;
    std::size_t group_id = 0;
    std::uint64_t subgroup_id = 0;
    std::size_t object_id = 0;
    std::uint64_t media_time_us = 0;
    std::uint64_t media_duration_us = 0;
    std::vector<std::uint8_t> payload;
    bool subgroup_contains_group_largest = true;
    bool final_in_subgroup = true;
    std::vector<ObjectProperty> properties{};
    // Marks the source's closing catalog of MSF 11.3 (an independent catalog
    // with "isComplete": true and an empty tracks array). Valid only on the
    // "catalog" track, and it must be the last object the source returns: an
    // object after it makes the publish fail. The source owns the payload;
    // the publisher sends it as given and does not inspect it. The publisher
    // ends every other track first (finishes its groups and sends
    // PUBLISH_DONE Track Ended), then sends this object, then ends the
    // catalog track. This follows MSF 11.3; a receiver must still deliver a
    // track until its PUBLISH_DONE, because the streams can arrive in any order.
    bool ends_broadcast = false;
    // A track change in the middle of a publish, for a source that owns its
    // catalog (LiveCatalogMode::kSourceObject). The Object only carries the
    // change: it has no payload and is not sent.
    //
    // adds_track: the publisher starts publishing this track, named by
    // track_name. Return it before the catalog Object that announces the
    // track: a subscriber can SUBSCRIBE as soon as it has the catalog. A name
    // is used once per publish, an ended track's name included.
    std::optional<LiveTrack> adds_track{};
    // ends_track: the publisher finishes the track named by track_name and
    // sends PUBLISH_DONE (Track Ended) for it. Return it after the catalog
    // Object that removes the track. An Object for the track after this fails
    // the publish.
    bool ends_track = false;
    // Presentation time of the first sample in the Object, when the source knows
    // it. A media timeline entry (MSF-02 section 7.1.1) uses it in place of
    // media_time_us, which is the object's start time.
    std::optional<std::uint64_t> earliest_presentation_time_us{};
    // Set when the source lost an Object of this track since the track's
    // previous Object, so that FETCH never serves that Object's Group as complete.
    bool follows_loss = false;
};

struct LiveObjectSource {
    std::vector<LiveTrack> tracks;
    std::function<std::optional<LiveObject>()> next_object;
    // Optional liveness predicate. When set, a nullopt from next_object() is
    // treated as a transient gap (the publisher keeps polling and servicing
    // control messages) as long as this returns false; it means end-of-stream
    // only once this returns true. When unset, a nullopt means end-of-stream,
    // preserving the behavior of finite sources.
    std::function<bool()> is_finished;
    LiveCatalogMode catalog_mode = LiveCatalogMode::kGenerated;
};

}  // namespace openmoq::publisher
