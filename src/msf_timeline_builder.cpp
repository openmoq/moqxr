#include "openmoq/publisher/msf_timeline_builder.h"

#include <algorithm>
#include <sstream>
#include <utility>

namespace openmoq::publisher {

TimelineBuilder::TimelineBuilder(TimelineOptions options) : options_(options), group_id_(options.first_group_id) {}

void TimelineBuilder::add_record(std::uint64_t media_time_ms,
                                 std::size_t group_id,
                                 std::size_t object_id,
                                 std::uint64_t wallclock_ms,
                                 std::size_t ref,
                                 std::size_t source) {
    const Record record{group_id, object_id, wallclock_ms, ref, source};
    if (!any_record_) {
        any_record_ = true;
        group_start_ms_ = media_time_ms;
        last_emit_ms_ = media_time_ms;
        max_time_ms_ = media_time_ms;
    }
    max_time_ms_ = std::max(max_time_ms_, media_time_ms);
    records_.emplace(media_time_ms, record);
    pending_.emplace(media_time_ms, record);
}

std::vector<TimelineObject> TimelineBuilder::take_ready() {
    return emit(false);
}

std::vector<TimelineObject> TimelineBuilder::finish() {
    return emit(true);
}

std::vector<TimelineObject> TimelineBuilder::emit(bool force) {
    if (pending_.empty()) {
        return {};
    }
    if (!force && max_time_ms_ - last_emit_ms_ < options_.update_floor_ms) {
        return {};
    }
    const bool new_group = next_object_id_ > 0 && max_time_ms_ - group_start_ms_ >= options_.group_length_ms;
    if (new_group) {
        ++group_id_;
        next_object_id_ = 0;
        group_start_ms_ = max_time_ms_;
    }
    const bool independent = next_object_id_ == 0;
    TimelineObject object = build_object(independent);
    pending_.clear();
    last_emit_ms_ = max_time_ms_;
    return {std::move(object)};
}

TimelineObject TimelineBuilder::build_object(bool independent) {
    const std::multimap<std::uint64_t, Record>* source = independent ? &records_ : &pending_;
    std::uint64_t cutoff = 0;
    if (independent && options_.window_ms != 0 && max_time_ms_ > options_.window_ms) {
        cutoff = max_time_ms_ - options_.window_ms;
    }

    TimelineObject object;
    object.group_id = group_id_;
    object.object_id = next_object_id_++;
    std::ostringstream payload;
    payload << '[';
    bool first = true;
    std::uint64_t newest_ms = 0;
    std::map<std::size_t, std::size_t> max_ref_by_source;
    for (auto it = source->lower_bound(cutoff); it != source->end(); ++it) {
        if (!first) {
            payload << ',';
        }
        first = false;
        const Record& record = it->second;
        payload << '[' << it->first << ",[" << record.group_id << ',' << record.object_id << "]," << record.wallclock_ms
                << ']';
        newest_ms = std::max(newest_ms, it->first);
        object.newest_ref = std::max(object.newest_ref, record.ref);
        auto [ref_it, inserted] = max_ref_by_source.try_emplace(record.source, record.ref);
        if (!inserted) {
            ref_it->second = std::max(ref_it->second, record.ref);
        }
    }
    for (const auto& [source, ref] : max_ref_by_source) {
        static_cast<void>(source);
        object.refs.push_back(ref);
    }
    payload << ']';
    object.payload = payload.str();
    object.media_time_us = newest_ms * 1000;

    if (independent && cutoff != 0) {
        records_.erase(records_.begin(), records_.lower_bound(cutoff));
    }
    return object;
}

std::string msf_timeline_track_name() {
    return "timeline";
}

std::string msf_timeline_track_name(std::string_view media_track_name) {
    return "timeline_" + std::string(media_track_name);
}

std::vector<std::string> msf_timeline_track_names(const std::vector<std::string>& media_track_names,
                                                  bool per_track) {
    std::vector<std::string> names;
    if (per_track && media_track_names.size() > 1) {
        for (const auto& name : media_track_names) {
            names.push_back(msf_timeline_track_name(name));
        }
    } else {
        names.push_back(msf_timeline_track_name());
    }
    return names;
}

}  // namespace openmoq::publisher
