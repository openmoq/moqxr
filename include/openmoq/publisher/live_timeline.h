#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "openmoq/publisher/live_object.h"
#include "openmoq/publisher/mp4_box.h"
#include "openmoq/publisher/msf_timeline_builder.h"
#include "openmoq/publisher/msf_version.h"

namespace openmoq::publisher {

struct LiveTimelineOptions {
    bool per_track = false;                   // one timeline track per media track
    std::uint64_t window_ms = 300000;         // live trim window for independent objects
    MsfVersion msf_version = MsfVersion::k02;
    // First Group ID of the timeline tracks (MoQT 2.5: a restarted publisher
    // numbers its groups above the ones it used before).
    std::size_t initial_group_id = 0;
    std::function<std::uint64_t()> wallclock_ms;                        // default: system clock
    std::function<std::chrono::steady_clock::time_point()> now;         // default: steady clock
    std::chrono::milliseconds tick{500};      // wall-clock gap after which pending records are released
};

// Builds timeline LiveObjects from the media LiveObjects a live source produces.
class LiveTimelineFeeder {
public:
    LiveTimelineFeeder(const std::vector<std::string>& media_track_names, LiveTimelineOptions options);

    // The timeline track names, in the order they are announced.
    const std::vector<std::string>& timeline_track_names() const { return timeline_track_names_; }

    // Records a media object. Catalog, track-change and unknown-track objects are ignored.
    void observe(const LiveObject& object);

    std::vector<LiveObject> take_ready();
    // Releases every pending record regardless of the update floor.
    std::vector<LiveObject> flush();
    // Releases the pending records of each timeline track that has seen no media
    // for options.tick, so a track that stopped does not hold its records back.
    std::vector<LiveObject> flush_idle();

private:
    std::vector<LiveObject> convert(const std::string& track, std::vector<TimelineObject> objects) const;

    LiveTimelineOptions options_;
    std::vector<std::string> media_track_names_;
    std::vector<std::string> timeline_track_names_;
    std::map<std::string, TimelineBuilder> builders_;
    std::map<std::string, std::chrono::steady_clock::time_point> last_observed_;
};

// The catalog entries (packaging "mediatimeline") for the timeline tracks of
// the given media tracks, in the order LiveTimelineFeeder announces them. Each
// depends on the media track it lists; a shared timeline depends on all of them.
std::vector<TrackDescription> live_timeline_catalog_tracks(const std::vector<std::string>& media_track_names,
                                                           bool per_track, std::uint32_t first_track_id);

// Wraps a live source so it also publishes growing media timeline tracks. The
// returned source lists the inner tracks plus the timeline tracks, returns each
// timeline object after the media it lists, releases pending records after a
// quiet wall-clock gap, and flushes them when the inner source ends.
LiveObjectSource with_msf_timeline(LiveObjectSource inner, const LiveTimelineOptions& options);

}  // namespace openmoq::publisher
