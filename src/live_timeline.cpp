#include "openmoq/publisher/live_timeline.h"

#include <algorithm>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>

namespace openmoq::publisher {
namespace {

std::uint64_t media_time_ms(const LiveObject& object, MsfVersion version) {
    if (version == MsfVersion::k02) {
        return object.earliest_presentation_time_us.value_or(object.media_time_us) / 1000;
    }
    return (object.media_time_us + 500) / 1000;
}

LiveTimelineOptions with_defaults(LiveTimelineOptions options) {
    if (!options.wallclock_ms) {
        options.wallclock_ms = []() -> std::uint64_t {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  std::chrono::system_clock::now().time_since_epoch())
                                                  .count());
        };
    }
    if (!options.now) {
        options.now = []() { return std::chrono::steady_clock::now(); };
    }
    return options;
}

}  // namespace

std::vector<TrackDescription> live_timeline_catalog_tracks(const std::vector<std::string>& media_track_names,
                                                           bool per_track, std::uint32_t first_track_id) {
    std::vector<TrackDescription> result;
    if (media_track_names.empty()) {
        return result;
    }
    const bool split = per_track && media_track_names.size() > 1;
    const auto names = msf_timeline_track_names(media_track_names, per_track);
    for (std::size_t index = 0; index < names.size(); ++index) {
        result.push_back(TrackDescription{
            .track_id = first_track_id++,
            .handler_type = "meta",
            .codec = {},
            .sample_entry_type = "mediatimeline",
            .track_name = names[index],
            .packaging = "mediatimeline",
            .event_type = {},
            .mime_type = "application/json",
            .depends = split ? std::vector<std::string>{media_track_names[index]} : media_track_names,
            .protection = std::nullopt,
        });
    }
    return result;
}

LiveTimelineFeeder::LiveTimelineFeeder(const std::vector<std::string>& media_track_names, LiveTimelineOptions options)
    : options_(with_defaults(std::move(options))) {
    for (const auto& name : media_track_names) {
        if (name != "catalog") {
            media_track_names_.push_back(name);
        }
    }
    TimelineOptions builder_options;
    builder_options.window_ms = options_.window_ms;
    builder_options.first_group_id = options_.initial_group_id;
    timeline_track_names_ = msf_timeline_track_names(media_track_names_, options_.per_track);
    for (const auto& name : timeline_track_names_) {
        builders_.try_emplace(name, builder_options);
    }
}

void LiveTimelineFeeder::observe(const LiveObject& object) {
    if (object.adds_track || object.ends_track || object.ends_broadcast ||
        std::find(media_track_names_.begin(), media_track_names_.end(), object.track_name) ==
            media_track_names_.end()) {
        return;
    }
    const std::string& timeline_track = timeline_track_names_.size() > 1
                                            ? *(timeline_track_names_.begin() +
                                                (std::find(media_track_names_.begin(), media_track_names_.end(),
                                                           object.track_name) -
                                                 media_track_names_.begin()))
                                            : timeline_track_names_.front();
    last_observed_[timeline_track] = options_.now();
    builders_.at(timeline_track)
        .add_record(media_time_ms(object, options_.msf_version), object.group_id, object.object_id,
                    options_.wallclock_ms(), 0);
}

std::vector<LiveObject> LiveTimelineFeeder::convert(const std::string& track,
                                                    std::vector<TimelineObject> objects) const {
    std::vector<LiveObject> out;
    for (auto& timeline_object : objects) {
        LiveObject object;
        object.track_name = track;
        object.group_id = timeline_object.group_id;
        object.object_id = timeline_object.object_id;
        object.media_time_us = timeline_object.media_time_us;
        object.payload.assign(timeline_object.payload.begin(), timeline_object.payload.end());
        out.push_back(std::move(object));
    }
    return out;
}

std::vector<LiveObject> LiveTimelineFeeder::take_ready() {
    std::vector<LiveObject> out;
    for (auto& [track, builder] : builders_) {
        for (auto& object : convert(track, builder.take_ready())) {
            out.push_back(std::move(object));
        }
    }
    return out;
}

std::vector<LiveObject> LiveTimelineFeeder::flush() {
    std::vector<LiveObject> out;
    for (auto& [track, builder] : builders_) {
        for (auto& object : convert(track, builder.finish())) {
            out.push_back(std::move(object));
        }
    }
    return out;
}

std::vector<LiveObject> LiveTimelineFeeder::flush_idle() {
    std::vector<LiveObject> out;
    const auto now = options_.now();
    for (auto& [track, builder] : builders_) {
        const auto observed_it = last_observed_.find(track);
        if (observed_it == last_observed_.end() || now - observed_it->second < options_.tick) {
            continue;
        }
        for (auto& object : convert(track, builder.finish())) {
            out.push_back(std::move(object));
        }
    }
    return out;
}

namespace {

struct DecoratorState {
    DecoratorState(LiveObjectSource inner_source, LiveTimelineFeeder timeline_feeder)
        : inner(std::move(inner_source)), feeder(std::move(timeline_feeder)) {}

    std::mutex mutex;
    LiveObjectSource inner;
    LiveTimelineFeeder feeder;
    std::deque<LiveObject> queue;
    // The source's closing catalog (ends_broadcast) has to be the last object, so
    // it waits behind the timeline records flushed before it.
    std::optional<LiveObject> held_end;
    bool flushed_at_end = false;

    void enqueue(std::vector<LiveObject> objects) {
        for (auto& object : objects) {
            queue.push_back(std::move(object));
        }
    }

    // Flushes once when the inner source is finished (or has no is_finished, where a
    // nullopt means the end).
    void flush_at_end_locked() {
        if (!flushed_at_end) {
            flushed_at_end = true;
            enqueue(feeder.flush());
        }
    }

    std::optional<LiveObject> next_queued() {
        if (!queue.empty()) {
            return pop();
        }
        if (held_end) {
            std::optional<LiveObject> end = std::move(held_end);
            held_end.reset();
            return end;
        }
        return std::nullopt;
    }

    std::optional<LiveObject> next() {
        std::lock_guard<std::mutex> lock(mutex);
        if (auto queued = next_queued()) {
            return queued;
        }
        std::optional<LiveObject> object = inner.next_object();
        if (object) {
            if (object->ends_broadcast) {
                flush_at_end_locked();
                held_end = std::move(object);
                return next_queued();
            }
            feeder.observe(*object);
            enqueue(feeder.take_ready());
            enqueue(feeder.flush_idle());
            return object;
        }
        if (!inner.is_finished || inner.is_finished()) {
            flush_at_end_locked();
        } else {
            enqueue(feeder.flush_idle());
        }
        return next_queued();
    }

    bool finished() {
        std::lock_guard<std::mutex> lock(mutex);
        if (!queue.empty() || held_end) {
            return false;
        }
        if (!inner.is_finished()) {
            return false;
        }
        flush_at_end_locked();
        return queue.empty();
    }

    LiveObject pop() {
        LiveObject object = std::move(queue.front());
        queue.pop_front();
        return object;
    }
};

}  // namespace

LiveObjectSource with_msf_timeline(LiveObjectSource inner, const LiveTimelineOptions& options) {
    std::vector<std::string> media_track_names;
    for (const auto& track : inner.tracks) {
        media_track_names.push_back(track.track_name);
    }
    LiveTimelineFeeder feeder(media_track_names, options);

    LiveObjectSource wrapped;
    wrapped.tracks = inner.tracks;
    for (const auto& name : feeder.timeline_track_names()) {
        wrapped.tracks.push_back(LiveTrack{.track_name = name});
    }
    wrapped.catalog_mode = inner.catalog_mode;
    const bool inner_has_finished = static_cast<bool>(inner.is_finished);

    auto state = std::make_shared<DecoratorState>(std::move(inner), std::move(feeder));
    wrapped.next_object = [state]() { return state->next(); };
    if (inner_has_finished) {
        wrapped.is_finished = [state]() { return state->finished(); };
    }
    return wrapped;
}

}  // namespace openmoq::publisher
