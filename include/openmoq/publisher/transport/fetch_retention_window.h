#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "openmoq/publisher/fetch_retention.h"
#include "openmoq/publisher/object_properties.h"

namespace openmoq::publisher::transport {

// A media Object kept to answer FETCH, as it went out on its subgroup stream.
struct RetainedObject {
    std::uint64_t group_id = 0;
    std::uint64_t subgroup_id = 0;
    std::uint64_t object_id = 0;
    std::uint8_t publisher_priority = 128;
    std::vector<ObjectProperty> properties;
    std::vector<std::uint8_t> payload;
};

struct RetainedLocation {
    std::uint64_t group_id = 0;
    std::uint64_t object_id = 0;

    auto operator<=>(const RetainedLocation&) const = default;
};

// The recent media Objects of a publisher session, per track, within the
// window that FetchRetention sets. Whole Groups enter and leave it: a Group
// is served only if the window holds every Object of it that the source
// produced so far, so a FETCH never sees a Group with a hole. A track's kept Groups are
// also contiguous: a Group that cannot be served takes every older Group of
// its track with it, since a FETCH that leaves a Group out tells the
// subscriber that its Objects do not exist (draft 18 section 10.12.3).
//
// - Groups: the Group being published plus the last `groups` complete ones.
// - Bytes: the payloads of all tracks stay within `max_bytes` (payload only;
//   each kept Object also costs about 100 bytes of bookkeeping). A new Object
//   that would exceed it evicts Groups across tracks, oldest first by the
//   time their first Object was kept. An Object larger than `max_bytes` on
//   its own is not kept, and neither is the rest of its Group.
//
// Not thread-safe: the session's publishing loop owns it.
class FetchRetentionWindow {
public:
    using Clock = std::chrono::steady_clock;

    explicit FetchRetentionWindow(FetchRetention config = {});

    bool enabled() const { return config_.enabled(); }

    // Records an Object written to its subgroup stream at `now`. A
    // track's Groups come in increasing Group ID order: an Object of an older
    // Group than the track's current one evicts that Group and the older
    // ones, which were kept without it. A second Object with the same ID is
    // not kept, and neither is a Group whose first Object seen is not Object 0.
    void retain(const std::string& track,
                RetainedObject object,
                Clock::time_point now);
    // Forgets a track, for example once it has ended.
    void drop_track(const std::string& track);
    // The source lost an Object of the track before {group, object}: every
    // Group that can hold it is evicted, and the rest of the Group in
    // progress is not kept.
    void lost_before(const std::string& track, std::uint64_t group, std::uint64_t object);

    // The first Object of the oldest kept Group, and the last Object kept.
    std::optional<RetainedLocation> oldest(const std::string& track) const;
    std::optional<RetainedLocation> largest(const std::string& track) const;
    // The kept Objects from `start` up to, but not including, `end`, in
    // ascending order. An `end` Object ID of 0 includes the whole end Group
    // (draft 18 section 10.12).
    std::vector<RetainedLocation> locations(const std::string& track,
                                            RetainedLocation start,
                                            RetainedLocation end) const;
    // The kept Object at `at`, or nullptr. Valid until the next retain(),
    // lost_before(), or drop_track().
    const RetainedObject* find(const std::string& track, RetainedLocation at) const;

    std::size_t bytes() const { return bytes_; }

private:
    struct Group {
        std::map<std::uint64_t, RetainedObject> objects;
        std::size_t bytes = 0;
        Clock::time_point started{};
    };
    struct Track {
        std::map<std::uint64_t, Group> groups;
        // A Group that lost an Object to the byte bound: the rest of it is
        // not kept either.
        std::optional<std::uint64_t> incomplete_group;
        std::uint64_t current_group = 0;
        bool has_current = false;
    };

    // Evicts the track's Groups up to and including `group`, and keeps no
    // more Objects of `group`.
    void drop_through(Track& track, std::uint64_t group);
    // Makes `group` the track's current Group when it is newer.
    void advance(Track& track, std::uint64_t group);
    void evict_group(Track& track, std::map<std::uint64_t, Group>::iterator group);
    // Evicts the oldest Group across tracks; false when nothing is left.
    bool evict_oldest();

    FetchRetention config_;
    std::map<std::string, Track> tracks_;
    std::size_t bytes_ = 0;
};

// The Objects that answer a media FETCH, in the order to send them (possibly
// none), and the End Location for FETCH_OK.
struct MediaFetchRange {
    std::vector<RetainedLocation> objects;
    RetainedLocation end;
};

// A FETCH that the window cannot answer: REQUEST_ERROR code and reason.
struct MediaFetchRefusal {
    std::uint64_t code = 0;
    std::string reason;
};

// Resolves a FETCH of `track` from `start` to `end` (exclusive, except that
// an End Object of 0 covers the whole End Group; draft 18 section 10.12).
// INVALID_RANGE when nothing is kept, when the range is empty or inverted,
// or when it starts past the largest kept Object or before the oldest one.
// The End is the requested one, unless it extends past the largest kept
// Object, where it is clamped to that Object plus 1 (section 10.12.3).
std::variant<MediaFetchRange, MediaFetchRefusal> resolve_media_fetch(const FetchRetentionWindow& window,
                                                                     const std::string& track,
                                                                     RetainedLocation start,
                                                                     RetainedLocation end,
                                                                     bool descending);

}  // namespace openmoq::publisher::transport
