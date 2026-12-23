#include "openmoq/publisher/transport/fetch_retention_window.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace {

// IDs above 2^62 - 2 are not kept: below every supported draft's integer
// limit, so End + 1 always encodes.
constexpr std::uint64_t kMaxRetainedId = (std::uint64_t{1} << 62) - 2;

}  // namespace

namespace openmoq::publisher::transport {

FetchRetentionWindow::FetchRetentionWindow(FetchRetention config) : config_(config) {}

void FetchRetentionWindow::advance(Track& track, std::uint64_t group_id) {
    if (track.has_current && group_id <= track.current_group) return;
    // The track moves to a new Group: the one before it is complete.
    track.current_group = group_id;
    track.has_current = true;
    track.incomplete_group.reset();
    // Keep `groups` complete Groups besides the new one.
    while (track.groups.size() > config_.groups) {
        evict_group(track, track.groups.begin());
    }
}

void FetchRetentionWindow::retain(const std::string& track_name,
                                  RetainedObject object,
                                  Clock::time_point now) {
    if (!enabled()) return;
    Track& track = tracks_[track_name];
    if (track.has_current && object.group_id < track.current_group) {
        // An Object of an older Group that the window does not hold: that
        // Group was kept without it, so it goes, with every older one. The
        // marker of the current Group stays.
        if (find(track_name, RetainedLocation{object.group_id, object.object_id}) != nullptr) return;
        while (!track.groups.empty() && track.groups.begin()->first <= object.group_id) {
            evict_group(track, track.groups.begin());
        }
        // The late Object shows that an evicted Group was longer than kept.
        track.last_evicted.reset();
        return;
    }
    if (track.incomplete_group == object.group_id) return;
    if (object.group_id > kMaxRetainedId) return;
    advance(track, object.group_id);
    if (object.object_id > kMaxRetainedId) {
        drop_through(track, object.group_id);
        return;
    }

    if (find(track_name, RetainedLocation{object.group_id, object.object_id}) != nullptr) return;
    // A Group whose first kept Object is not Object 0 was joined in the
    // middle: the Objects before it were never kept.
    if (!track.groups.contains(object.group_id) && object.object_id != 0) {
        drop_through(track, object.group_id);
        return;
    }
    const std::size_t size = object.payload.size();
    if (size > config_.max_bytes) {
        drop_through(track, object.group_id);
        return;
    }
    // bytes_ never exceeds max_bytes, so the difference cannot wrap.
    while (size > config_.max_bytes - bytes_) {
        if (!evict_oldest()) break;
    }
    // The bound may have evicted the Object's own Group, which then has a hole.
    if (track.incomplete_group == object.group_id) return;
    auto group = track.groups.find(object.group_id);
    if (group == track.groups.end()) {
        Group started;
        started.started = now;
        group = track.groups.emplace(object.group_id, std::move(started)).first;
    }
    group->second.objects.emplace(object.object_id, std::move(object));
    group->second.bytes += size;
    bytes_ += size;
}

void FetchRetentionWindow::drop_through(Track& track, std::uint64_t group_id) {
    while (!track.groups.empty() && track.groups.begin()->first <= group_id) {
        evict_group(track, track.groups.begin());
    }
    track.incomplete_group = group_id;
    // A hole: the evicted Groups' last kept Objects are not their real ends.
    track.last_evicted.reset();
}

void FetchRetentionWindow::lost_before(const std::string& track_name, std::uint64_t group, std::uint64_t object) {
    if (!enabled()) return;
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return;
    // Before Object 0 of a Group, the lost Object belongs to an earlier one.
    drop_through(track->second, object == 0 && group > 0 ? group - 1 : group);
}

void FetchRetentionWindow::drop_track(const std::string& track_name) {
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return;
    for (const auto& [id, group] : track->second.groups) bytes_ -= group.bytes;
    tracks_.erase(track);
}

void FetchRetentionWindow::evict_group(Track& track, std::map<std::uint64_t, Group>::iterator group) {
    bytes_ -= group->second.bytes;
    // An evicted Group that is still being published loses its next Objects
    // too, so that it is never served with a hole.
    if (track.has_current && group->first == track.current_group) track.incomplete_group = group->first;
    if (track.has_current && group->first < track.current_group && !group->second.objects.empty() &&
        (!track.last_evicted || track.last_evicted->group_id < group->first)) {
        track.last_evicted = RetainedLocation{group->first, group->second.objects.rbegin()->first};
    }
    track.groups.erase(group);
}

bool FetchRetentionWindow::evict_oldest() {
    Track* oldest_track = nullptr;
    std::map<std::uint64_t, Group>::iterator oldest_group;
    for (auto& [name, track] : tracks_) {
        if (track.groups.empty()) continue;
        const auto candidate = track.groups.begin();
        if (oldest_track == nullptr || candidate->second.started < oldest_group->second.started) {
            oldest_track = &track;
            oldest_group = candidate;
        }
    }
    if (oldest_track == nullptr) return false;
    evict_group(*oldest_track, oldest_group);
    return true;
}

std::optional<RetainedLocation> FetchRetentionWindow::oldest(const std::string& track_name) const {
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return std::nullopt;
    for (const auto& [group_id, group] : track->second.groups) {
        if (!group.objects.empty()) return RetainedLocation{group_id, group.objects.begin()->first};
    }
    return std::nullopt;
}

std::optional<RetainedLocation> FetchRetentionWindow::largest(const std::string& track_name) const {
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return std::nullopt;
    for (auto group = track->second.groups.rbegin(); group != track->second.groups.rend(); ++group) {
        if (!group->second.objects.empty()) {
            return RetainedLocation{group->first, group->second.objects.rbegin()->first};
        }
    }
    return std::nullopt;
}

std::optional<RetainedLocation> FetchRetentionWindow::last_evicted(const std::string& track_name) const {
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return std::nullopt;
    return track->second.last_evicted;
}

std::vector<RetainedLocation> FetchRetentionWindow::locations(const std::string& track_name,
                                                              RetainedLocation start,
                                                              RetainedLocation end) const {
    std::vector<RetainedLocation> selected;
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return selected;
    for (const auto& [group_id, group] : track->second.groups) {
        if (group_id < start.group_id) continue;
        if (group_id > end.group_id) break;
        for (const auto& [object_id, object] : group.objects) {
            const RetainedLocation at{group_id, object_id};
            if (at < start) continue;
            if (end.object_id != 0 && !(at < end)) break;
            selected.push_back(at);
        }
    }
    return selected;
}

const RetainedObject* FetchRetentionWindow::find(const std::string& track_name, RetainedLocation at) const {
    const auto track = tracks_.find(track_name);
    if (track == tracks_.end()) return nullptr;
    const auto group = track->second.groups.find(at.group_id);
    if (group == track->second.groups.end()) return nullptr;
    const auto object = group->second.objects.find(at.object_id);
    return object == group->second.objects.end() ? nullptr : &object->second;
}

std::variant<MediaFetchRange, MediaFetchRefusal> resolve_media_fetch(const FetchRetentionWindow& window,
                                                                     const std::string& track,
                                                                     RetainedLocation start,
                                                                     RetainedLocation end,
                                                                     bool descending) {
    constexpr std::uint64_t kInvalidRange = 0x11;
    const auto largest = window.largest(track);
    const auto oldest = window.oldest(track);
    if (!largest || !oldest) return MediaFetchRefusal{kInvalidRange, "no objects retained for the track"};
    const bool inverted = end.object_id == 0 ? start.group_id > end.group_id : !(start < end);
    if (inverted) return MediaFetchRefusal{kInvalidRange, "fetch range is empty or inverted"};
    if (*largest < start) return MediaFetchRefusal{kInvalidRange, "fetch start is past the largest object"};
    MediaFetchRange range;
    if (start < *oldest) {
        // Draft 18 section 11.4.4: the evicted part is unknown, not
        // non-existent, so it is marked as such and never left out silently.
        // The marker must be the first item, which a descending response
        // cannot give.
        if (descending) return MediaFetchRefusal{kInvalidRange, "fetch start is outside the retention window"};
        // Up to the end of the Group before the oldest kept one: its real
        // last Object when the window saw it leave whole, else the largest
        // Object ID, so that no Object of that Group reads as non-existent.
        constexpr std::uint64_t kLastObjectId = std::numeric_limits<std::uint64_t>::max();
        const auto evicted = window.last_evicted(track);
        RetainedLocation boundary{oldest->group_id, oldest->object_id - 1};
        if (oldest->object_id == 0) {
            boundary = RetainedLocation{oldest->group_id - 1,
                                        evicted && evicted->group_id == oldest->group_id - 1 ? evicted->object_id
                                                                                             : kLastObjectId};
        }
        // Or up to the last requested Location, when the whole range was evicted.
        const RetainedLocation last_requested =
            end.object_id == 0 ? RetainedLocation{end.group_id, kLastObjectId}
                               : RetainedLocation{end.group_id, end.object_id - 1};
        // A start past the real end of that Group asks only for Objects that
        // do not exist before the oldest kept one: no marker then.
        if (!(boundary < start)) range.unknown_through = std::min(boundary, last_requested);
        start = *oldest;
    }

    const RetainedLocation past_largest{largest->group_id, largest->object_id + 1};
    const bool beyond = end.object_id == 0 ? end.group_id >= largest->group_id : past_largest < end;
    if (beyond) end = past_largest;
    // Draft 18 section 10.12.3: FETCH_OK carries the requested End unless the
    // range extends beyond published data. A range without an Object is
    // answered with an empty response.
    range.objects = window.locations(track, start, end);
    range.end = end;
    if (descending) {
        // Groups in descending order; Objects stay ascending within a Group.
        std::stable_sort(range.objects.begin(), range.objects.end(),
                         [](const RetainedLocation& a, const RetainedLocation& b) { return a.group_id > b.group_id; });
    }
    return range;
}

}  // namespace openmoq::publisher::transport
