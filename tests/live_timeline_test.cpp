#include "openmoq/publisher/live_object.h"
#include "openmoq/publisher/live_timeline.h"

#include <chrono>
#include <deque>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace openmoq::publisher;

namespace {

bool expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

LiveObject media(const std::string& track, std::size_t group, std::size_t object, std::uint64_t time_ms) {
    LiveObject o;
    o.track_name = track;
    o.group_id = group;
    o.object_id = object;
    o.media_time_us = time_ms * 1000;
    o.payload = {1, 2, 3};
    return o;
}

struct FakeInner {
    std::deque<std::optional<LiveObject>> script;  // nullopt = a gap
    bool finished = false;
};

LiveObjectSource make_inner(const std::shared_ptr<FakeInner>& fake, std::vector<std::string> track_names) {
    LiveObjectSource source;
    for (auto& name : track_names) {
        source.tracks.push_back(LiveTrack{.track_name = name});
    }
    source.next_object = [fake]() -> std::optional<LiveObject> {
        if (fake->script.empty()) {
            return std::nullopt;
        }
        auto next = std::move(fake->script.front());
        fake->script.pop_front();
        return next;
    };
    source.is_finished = [fake]() { return fake->finished && fake->script.empty(); };
    return source;
}

struct Clock {
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
};

LiveTimelineOptions make_options(const std::shared_ptr<Clock>& clock, bool per_track = false) {
    LiveTimelineOptions options;
    options.per_track = per_track;
    options.wallclock_ms = []() -> std::uint64_t { return 1234; };
    options.now = [clock]() { return clock->now; };
    return options;
}

std::string text(const LiveObject& object) {
    return std::string(object.payload.begin(), object.payload.end());
}

}  // namespace

int main() {
    bool ok = true;

    {
        auto fake = std::make_shared<FakeInner>();
        for (std::uint64_t t : {0, 300, 600, 900, 1200}) {
            fake->script.push_back(media("video", t / 300, 0, t));
        }
        fake->finished = true;
        auto clock = std::make_shared<Clock>();
        LiveObjectSource source = with_msf_timeline(make_inner(fake, {"catalog", "video"}), make_options(clock));
        ok &= expect(source.tracks.size() == 3 && source.tracks.back().track_name == "timeline",
                     "expected the shared timeline track appended after the inner tracks");

        std::set<std::string> returned_media;
        std::vector<LiveObject> timeline;
        bool order_ok = true;
        while (auto object = source.next_object()) {
            if (object->track_name == "timeline") {
                timeline.push_back(*object);
                // Every Location the timeline object lists must already have been returned.
                const std::string body = text(*object);
                for (std::size_t g = 0; g <= 4; ++g) {
                    if (body.find("[" + std::to_string(g) + ",0]") != std::string::npos &&
                        returned_media.count("video/" + std::to_string(g)) == 0) {
                        order_ok = false;
                    }
                }
            } else {
                returned_media.insert(object->track_name + "/" + std::to_string(object->group_id));
            }
        }
        ok &= expect(order_ok, "expected timeline objects only after the media they list");
        ok &= expect(!timeline.empty() && timeline.front().group_id == 0 && timeline.front().object_id == 0,
                     "expected the first timeline object to be group 0 object 0");
        ok &= expect(source.is_finished && source.is_finished(), "expected the decorated source to finish");
    }

    {
        auto fake = std::make_shared<FakeInner>();
        fake->script.push_back(media("video", 0, 0, 0));
        fake->script.push_back(media("video", 1, 0, 300));
        auto clock = std::make_shared<Clock>();
        LiveObjectSource source = with_msf_timeline(make_inner(fake, {"video"}), make_options(clock));
        ok &= expect(source.next_object().has_value() && source.next_object().has_value(),
                     "expected both media objects first");
        ok &= expect(!source.next_object().has_value(), "expected nothing yet in a short gap");
        clock->now += std::chrono::milliseconds(600);
        const auto flushed = source.next_object();
        ok &= expect(flushed.has_value() && flushed->track_name == "timeline" &&
                         text(*flushed) == "[[0,[0,0],1234],[300,[1,0],1234]]",
                     "expected the wall-clock tick to release pending records with real wallclock");
    }

    {
        auto fake = std::make_shared<FakeInner>();
        fake->script.push_back(media("video", 0, 0, 0));
        auto clock = std::make_shared<Clock>();
        LiveObjectSource source = with_msf_timeline(make_inner(fake, {"video"}), make_options(clock));
        ok &= expect(source.next_object().has_value(), "expected the media object");
        fake->finished = true;
        const auto last = source.next_object();
        ok &= expect(last.has_value() && last->track_name == "timeline",
                     "expected end of input to flush the pending timeline records");
        ok &= expect(!source.next_object().has_value() && source.is_finished(), "expected the source to end after the flush");
    }

    {
        auto fake = std::make_shared<FakeInner>();
        fake->script.push_back(media("video", 0, 0, 0));
        fake->script.push_back(media("audio", 0, 0, 0));
        fake->finished = true;
        auto clock = std::make_shared<Clock>();
        LiveObjectSource source =
            with_msf_timeline(make_inner(fake, {"video", "audio"}), make_options(clock, /*per_track=*/true));
        ok &= expect(source.tracks.size() == 4 && source.tracks[2].track_name == "timeline_video" &&
                         source.tracks[3].track_name == "timeline_audio",
                     "expected one timeline track per media track");
        std::set<std::string> timeline_tracks;
        while (auto object = source.next_object()) {
            if (object->track_name.rfind("timeline_", 0) == 0) {
                timeline_tracks.insert(object->track_name);
                ok &= expect(text(*object).find("audio") == std::string::npos, "expected plain records in the payload");
            }
        }
        ok &= expect(timeline_tracks.size() == 2, "expected both per-track timelines to be flushed at the end");
    }

    {
        auto fake = std::make_shared<FakeInner>();
        LiveObject catalog = media("catalog", 0, 0, 0);
        LiveObject added;
        added.track_name = "extra";
        added.adds_track = LiveTrack{.track_name = "extra"};
        fake->script.push_back(catalog);
        fake->script.push_back(added);
        fake->finished = true;
        auto clock = std::make_shared<Clock>();
        LiveObjectSource source = with_msf_timeline(make_inner(fake, {"catalog", "video"}), make_options(clock));
        std::size_t passed = 0;
        std::size_t timeline_objects = 0;
        while (auto object = source.next_object()) {
            if (object->track_name == "timeline") {
                ++timeline_objects;
            } else {
                ++passed;
            }
        }
        ok &= expect(passed == 2, "expected catalog and track-change objects to pass through");
        ok &= expect(timeline_objects == 0, "expected no timeline records from catalog or track-change objects");
    }

    {
        auto fake = std::make_shared<FakeInner>();
        fake->script.push_back(media("video", 5, 0, 0));
        fake->finished = true;
        auto clock = std::make_shared<Clock>();
        LiveTimelineOptions options = make_options(clock);
        options.initial_group_id = 40;
        LiveObjectSource source = with_msf_timeline(make_inner(fake, {"video"}), options);
        std::optional<LiveObject> timeline;
        while (auto object = source.next_object()) {
            if (object->track_name == "timeline") {
                timeline = *object;
            }
        }
        ok &= expect(timeline.has_value() && timeline->group_id == 40,
                     "expected the timeline track to start at the configured initial Group ID");
    }

    {
        // M1: the inner source finishing between two calls must not drop the pending records.
        auto fake = std::make_shared<FakeInner>();
        fake->script.push_back(media("video", 0, 0, 0));
        auto clock = std::make_shared<Clock>();
        LiveObjectSource source = with_msf_timeline(make_inner(fake, {"video"}), make_options(clock));
        ok &= expect(source.next_object().has_value(), "expected the media object");
        fake->finished = true;
        ok &= expect(!source.is_finished(), "expected pending timeline records to keep the source open");
        const auto last = source.next_object();
        ok &= expect(last.has_value() && last->track_name == "timeline", "expected the pending records to be flushed");
        ok &= expect(!source.next_object().has_value() && source.is_finished(), "expected the source to end after the flush");
    }

    {
        // M2: a track that stops is flushed on its own idle time while another track keeps producing.
        auto fake = std::make_shared<FakeInner>();
        fake->script.push_back(media("audio", 0, 0, 0));
        fake->script.push_back(media("video", 0, 0, 0));
        auto clock = std::make_shared<Clock>();
        LiveObjectSource source =
            with_msf_timeline(make_inner(fake, {"video", "audio"}), make_options(clock, /*per_track=*/true));
        ok &= expect(source.next_object().has_value() && source.next_object().has_value(), "expected both media objects");
        clock->now += std::chrono::milliseconds(600);
        fake->script.push_back(media("video", 1, 0, 300));
        std::set<std::string> timeline_tracks;
        for (int i = 0; i < 6; ++i) {
            const auto object = source.next_object();
            if (object && object->track_name.rfind("timeline_", 0) == 0) {
                timeline_tracks.insert(object->track_name);
            }
        }
        ok &= expect(timeline_tracks.count("timeline_audio") == 1,
                     "expected the stopped audio track's pending records to be released on its own idle time");
        ok &= expect(timeline_tracks.count("timeline_video") == 0,
                     "expected the producing video track to keep waiting for its update floor");
    }

    {
        // M3: MSF 02 media time is the floor of the earliest presentation time when the source supplies it.
        auto fake = std::make_shared<FakeInner>();
        LiveObject object = media("video", 0, 0, 1700);
        object.earliest_presentation_time_us = 1500000;
        fake->script.push_back(object);
        fake->finished = true;
        auto clock = std::make_shared<Clock>();
        LiveObjectSource source = with_msf_timeline(make_inner(fake, {"video"}), make_options(clock));
        std::string timeline_text;
        while (auto next = source.next_object()) {
            if (next->track_name == "timeline") {
                timeline_text = text(*next);
            }
        }
        ok &= expect(timeline_text == "[[1500,[0,0],1234]]",
                     "expected the earliest presentation time to set the MSF 02 record time, got " + timeline_text);
    }

    {
        // M5: the closing catalog must stay the last object, so timeline records are flushed before it.
        auto fake = std::make_shared<FakeInner>();
        fake->script.push_back(media("video", 0, 0, 0));
        LiveObject closing = media("catalog", 5, 0, 0);
        closing.ends_broadcast = true;
        fake->script.push_back(closing);
        fake->finished = true;
        auto clock = std::make_shared<Clock>();
        LiveObjectSource source = with_msf_timeline(make_inner(fake, {"catalog", "video"}), make_options(clock));
        std::vector<std::string> order;
        while (auto next = source.next_object()) {
            order.push_back(next->track_name);
        }
        ok &= expect(order == std::vector<std::string>({"video", "timeline", "catalog"}),
                     "expected the timeline flush before the closing catalog, which must be last");
    }

    return ok ? 0 : 1;
}
