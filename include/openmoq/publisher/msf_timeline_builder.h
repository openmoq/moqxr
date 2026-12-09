#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace openmoq::publisher {

// Grouping policy for a growing MSF media timeline (draft-ietf-moq-msf-02,
// section 7.3). All durations are media time.
struct TimelineOptions {
    std::uint64_t group_length_ms = 10000;  // a new timeline group starts this often
    std::uint64_t update_floor_ms = 500;    // minimum media time between timeline objects
    std::uint64_t window_ms = 0;            // 0 keeps every record in independent objects
    std::size_t first_group_id = 0;         // Group ID of the first timeline group
};

struct TimelineObject {
    std::size_t group_id = 0;
    std::size_t object_id = 0;     // 0 is the independent object of the group
    std::string payload;           // JSON array of [mediaTimeMs,[group,object],wallclockMs]
    std::uint64_t media_time_us = 0;  // media time of the newest record the object covers
    std::size_t newest_ref = 0;       // largest caller ref among the covered records
    // The largest ref of each source (ascending source id) among the covered
    // records: what a sender must have sent before this object may go out.
    std::vector<std::size_t> refs;
};

// Turns published-media records into timeline objects. The first object of each
// timeline group is independent (every record in the window); later objects in
// the group hold only the records added since the previous object. The caller
// supplies media times already rounded or floored for its MSF version.
class TimelineBuilder {
public:
    explicit TimelineBuilder(TimelineOptions options);

    // ref is an opaque caller index (for the file path, the plan object index);
    // source identifies the track a record came from, for TimelineObject::refs.
    void add_record(std::uint64_t media_time_ms,
                    std::size_t group_id,
                    std::size_t object_id,
                    std::uint64_t wallclock_ms,
                    std::size_t ref,
                    std::size_t source = 0);

    // Returns at most one object, when the update floor has passed.
    std::vector<TimelineObject> take_ready();

    // Returns the pending records as one object regardless of the floor.
    std::vector<TimelineObject> finish();

private:
    struct Record {
        std::size_t group_id = 0;
        std::size_t object_id = 0;
        std::uint64_t wallclock_ms = 0;
        std::size_t ref = 0;
        std::size_t source = 0;
    };

    std::vector<TimelineObject> emit(bool force);
    TimelineObject build_object(bool independent);

    TimelineOptions options_;
    std::multimap<std::uint64_t, Record> records_;
    std::multimap<std::uint64_t, Record> pending_;
    std::uint64_t max_time_ms_ = 0;
    std::uint64_t group_start_ms_ = 0;
    std::uint64_t last_emit_ms_ = 0;
    std::size_t group_id_ = 0;
    std::size_t next_object_id_ = 0;
    bool any_record_ = false;
};

std::string msf_timeline_track_name();
std::string msf_timeline_track_name(std::string_view media_track_name);

// The timeline track names for a set of media tracks: one per media track when
// per_track is set and there is more than one media track, otherwise one shared
// "timeline" track. Used by the catalog and by the live feeder so they agree.
std::vector<std::string> msf_timeline_track_names(const std::vector<std::string>& media_track_names,
                                                  bool per_track);

}  // namespace openmoq::publisher
