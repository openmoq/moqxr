#include "openmoq/publisher/transport/fetch_retention_window.h"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace {

using openmoq::publisher::FetchRetention;
using openmoq::publisher::ObjectProperty;
using openmoq::publisher::transport::FetchRetentionWindow;
using openmoq::publisher::transport::MediaFetchRange;
using openmoq::publisher::transport::MediaFetchRefusal;
using openmoq::publisher::transport::resolve_media_fetch;
using openmoq::publisher::transport::RetainedLocation;
using openmoq::publisher::transport::RetainedObject;
using Clock = FetchRetentionWindow::Clock;
using std::chrono::milliseconds;

bool expect(bool condition, const std::string& message) {
    if (!condition) std::cerr << "FAIL: " << message << "\n";
    return condition;
}

RetainedObject object(std::uint64_t group, std::uint64_t id, std::size_t bytes) {
    RetainedObject retained;
    retained.group_id = group;
    retained.object_id = id;
    retained.payload.assign(bytes, static_cast<std::uint8_t>(id));
    return retained;
}

bool same(const std::optional<RetainedLocation>& at, std::uint64_t group, std::uint64_t id) {
    return at.has_value() && at->group_id == group && at->object_id == id;
}

}  // namespace

int main() {
    bool ok = true;
    const Clock::time_point t0{};

    // Window 0, the default: nothing is kept.
    {
        FetchRetentionWindow window;
        window.retain("video", object(0, 0, 100), t0);
        ok &= expect(!window.enabled() && window.bytes() == 0 && !window.largest("video"),
                     "a disabled window keeps nothing");
    }

    // Groups: the current Group plus the last N complete ones.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 2});
        for (std::uint64_t group = 0; group < 5; ++group) {
            for (std::uint64_t id = 0; id < 3; ++id) window.retain("video", object(group, id, 10), t0);
        }
        ok &= expect(same(window.oldest("video"), 2, 0), "2 Groups: Group 2 is the oldest kept");
        ok &= expect(same(window.largest("video"), 4, 2), "2 Groups: the last Object sent is the largest");
        ok &= expect(window.bytes() == 90, "2 Groups: three Groups of 30 bytes are kept");
        ok &= expect(window.find("video", {1, 2}) == nullptr, "2 Groups: Group 1 is evicted");
    }

    // Byte bound across tracks: the oldest Groups go first, and the total
    // never exceeds max_bytes.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 100, .max_bytes = 1000});
        bool bounded = true;
        for (std::uint64_t group = 0; group < 20; ++group) {
            const auto now = t0 + milliseconds(100 * group);
            for (std::uint64_t id = 0; id < 2; ++id) {
                window.retain("video", object(group, id, 100), now);
                window.retain("audio", object(group, id, 20), now);
                bounded &= window.bytes() <= 1000;
            }
        }
        ok &= expect(bounded, "bytes: the total never exceeds max_bytes");
        ok &= expect(same(window.largest("video"), 19, 1) && same(window.largest("audio"), 19, 1),
                     "bytes: the newest Groups of both tracks are kept");
        ok &= expect(window.find("video", {0, 0}) == nullptr && window.find("audio", {0, 0}) == nullptr,
                     "bytes: the oldest Groups of both tracks are evicted");
        ok &= expect(window.locations("video", {0, 0}, {20, 0}).size() % 2 == 0,
                     "bytes: every kept video Group is whole");
    }

    // The bound evicts the Group being published: the rest of it is not kept,
    // and the next Group is kept again.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 4, .max_bytes = 250});
        window.retain("video", object(0, 0, 100), t0);
        window.retain("video", object(0, 1, 100), t0);
        window.retain("video", object(0, 2, 100), t0);
        window.retain("video", object(0, 3, 10), t0);
        ok &= expect(!window.largest("video") && window.bytes() == 0,
                     "bytes: a Group that lost an Object is not kept at all");
        window.retain("video", object(1, 0, 100), t0);
        ok &= expect(same(window.largest("video"), 1, 0), "bytes: the next Group is kept");
    }

    // An Object of an older Group after the next Group started: the older
    // Group was kept without it, so it goes with every older one, and the
    // current Group stays.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 4});
        window.retain("video", object(0, 0, 10), t0);
        window.retain("video", object(1, 0, 10), t0);
        window.retain("video", object(2, 0, 10), t0);
        window.retain("video", object(1, 0, 10), t0);
        ok &= expect(window.find("video", {0, 0}) != nullptr && window.find("video", {1, 0}) != nullptr,
                     "older Group: an Object the window already holds changes nothing");
        window.retain("video", object(1, 1, 10), t0);
        ok &= expect(window.find("video", {0, 0}) == nullptr && window.find("video", {1, 0}) == nullptr,
                     "older Group: a late Object evicts its Group and the older ones");
        window.retain("video", object(2, 1, 10), t0);
        ok &= expect(same(window.oldest("video"), 2, 0) && same(window.largest("video"), 2, 1),
                     "older Group: the current Group is still kept");
    }

    // An Object larger than max_bytes alone: neither it nor the rest of its
    // Group is kept.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 4, .max_bytes = 50});
        window.retain("video", object(0, 0, 10), t0);
        window.retain("video", object(0, 1, 60), t0);
        window.retain("video", object(0, 2, 10), t0);
        ok &= expect(!window.largest("video") && window.bytes() == 0,
                     "bytes: an oversized Object drops its whole Group");
    }

    // Ranges: End is exclusive, and an End Object of 0 covers the whole Group.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 4});
        for (std::uint64_t group = 0; group < 3; ++group) {
            for (std::uint64_t id = 0; id < 3; ++id) window.retain("video", object(group, id, 10), t0);
        }
        ok &= expect(window.locations("video", {0, 1}, {1, 2}).size() == 4,
                     "range {0,1}..{1,2} holds 0/1, 0/2, 1/0, 1/1");
        ok &= expect(window.locations("video", {1, 0}, {1, 0}).size() == 3,
                     "range {1,0}..{1,0} holds the whole Group 1");
        ok &= expect(window.locations("video", {2, 3}, {3, 0}).empty(), "a range past the largest holds nothing");
        ok &= expect(window.locations("audio", {0, 0}, {3, 0}).empty(), "an unknown track holds nothing");
    }

    // Order, duplicates, and what an Object keeps.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 4});
        RetainedObject first = object(5, 0, 10);
        first.subgroup_id = 7;
        first.publisher_priority = 3;
        first.properties = {ObjectProperty{.id = 2, .value = std::uint64_t{9}}};
        window.retain("video", first, t0);
        window.retain("video", object(5, 0, 99), t0);
        window.retain("video", object(4, 0, 10), t0);
        ok &= expect(window.bytes() == 10, "a duplicate Object and an older Group are not kept");
        const RetainedObject* kept = window.find("video", {5, 0});
        ok &= expect(kept != nullptr && kept->subgroup_id == 7 && kept->publisher_priority == 3 &&
                         kept->properties.size() == 1 && kept->payload.size() == 10,
                     "an Object keeps its subgroup, priority, properties, and payload");
        window.drop_track("video");
        ok &= expect(window.bytes() == 0 && !window.largest("video"), "drop_track frees the track's bytes");
    }

    // A Group whose Object 0 the window never saw cannot be served: it takes
    // the older Groups of its track with it, so that the kept Groups stay
    // contiguous, and the next Group is kept.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 8});
        for (std::uint64_t group = 0; group < 3; ++group) {
            for (std::uint64_t id = 0; id < 2; ++id) window.retain("video", object(group, id, 10), t0);
        }
        window.retain("audio", object(2, 0, 10), t0);
        window.retain("video", object(4, 1, 10), t0);
        window.retain("video", object(4, 2, 10), t0);
        ok &= expect(!window.largest("video") && same(window.largest("audio"), 2, 0),
                     "a Group joined after its Object 0 is not kept, nor are the Groups before it");
        window.retain("video", object(5, 0, 10), t0);
        ok &= expect(same(window.oldest("video"), 5, 0), "the next Group is kept");
    }

    // Byte cap with three tracks at different rates and sizes, seeded: after
    // every Object the total stays under the cap and matches the kept
    // payloads, and each track's kept Groups are consecutive and whole (Object
    // IDs from 0 without a gap).
    {
        constexpr std::size_t kCap = 20000;
        FetchRetentionWindow window(FetchRetention{.groups = 100, .max_bytes = kCap});
        const std::vector<std::string> tracks{"video", "audio", "text"};
        std::vector<std::uint64_t> group(3, 0), next_id(3, 0);
        std::mt19937 rng(190);
        bool bounded = true, accounted = true, contiguous = true;
        std::uint64_t evicting_steps = 0;
        for (int step = 0; step < 4000; ++step) {
            // video: frequent, large; audio: frequent, small; text: rare, small.
            const std::size_t t = rng() % 10 < 5 ? 0 : (rng() % 10 < 8 ? 1 : 2);
            const std::size_t size = t == 0 ? 200 + rng() % 1800 : (t == 1 ? 50 + rng() % 150 : 10 + rng() % 40);
            if (next_id[t] >= (t == 0 ? 8u : 4u)) {
                ++group[t];
                next_id[t] = 0;
            }
            const std::size_t before = window.bytes();
            window.retain(tracks[t], object(group[t], next_id[t]++, size), t0 + milliseconds(step));
            if (window.bytes() < before + size) ++evicting_steps;
            bounded &= window.bytes() <= kCap;
            std::size_t kept = 0;
            for (const std::string& name : tracks) {
                const auto oldest = window.oldest(name);
                const auto largest = window.largest(name);
                if (!oldest || !largest) continue;
                std::optional<RetainedLocation> prior;
                for (const RetainedLocation at :
                     window.locations(name, {oldest->group_id, 0}, {largest->group_id + 1, 0})) {
                    const RetainedObject* kept_object = window.find(name, at);
                    kept += kept_object != nullptr ? kept_object->payload.size() : 0;
                    const bool follows = !prior ? at.object_id == 0
                                                : (at.group_id == prior->group_id
                                                       ? at.object_id == prior->object_id + 1
                                                       : at.group_id == prior->group_id + 1 && at.object_id == 0);
                    contiguous &= follows;
                    prior = at;
                }
            }
            accounted &= kept == window.bytes();
        }
        ok &= expect(evicting_steps > 100, "3 tracks: the cap evicts (" + std::to_string(evicting_steps) + " steps)");
        ok &= expect(bounded, "3 tracks: the total never exceeds the cap");
        ok &= expect(accounted, "3 tracks: the total equals the kept payloads after every Object");
        ok &= expect(contiguous, "3 tracks: each track's kept Groups are consecutive and whole");
    }

    // Integer limits: a max_bytes of SIZE_MAX, a Group count of SIZE_MAX,
    // and IDs past the varint range.
    {
        FetchRetentionWindow unbounded(FetchRetention{.groups = 4, .max_bytes = std::numeric_limits<std::size_t>::max()});
        for (std::uint64_t g = 0; g < 3; ++g) unbounded.retain("video", object(g, 0, 1000), t0);
        ok &= expect(unbounded.bytes() == 3000 && same(unbounded.oldest("video"), 0, 0),
                     "max_bytes SIZE_MAX: nothing is evicted and the total does not wrap");

        FetchRetentionWindow every(FetchRetention{.groups = std::numeric_limits<std::size_t>::max()});
        for (std::uint64_t g = 0; g < 50; ++g) every.retain("video", object(g, 0, 10), t0);
        ok &= expect(same(every.oldest("video"), 0, 0) && every.bytes() == 500,
                     "groups SIZE_MAX: no Group is evicted by count");

        constexpr std::uint64_t kMaxVarint = (std::uint64_t{1} << 62) - 1;
        FetchRetentionWindow ids(FetchRetention{.groups = 4});
        ids.retain("video", object(5, 0, 10), t0);
        ids.retain("video", object(5, kMaxVarint - 1, 10), t0);
        ok &= expect(same(ids.largest("video"), 5, kMaxVarint - 1), "an Object ID of 2^62 - 2 is kept (ID + 1 encodes)");
        ids.retain("video", object(6, 0, 10), t0);
        ids.retain("video", object(6, kMaxVarint, 10), t0);
        ok &= expect(!ids.largest("video"),
                     "an Object ID of 2^62 - 1 drops its Group and the older ones, since ID + 1 cannot be encoded");
        ids.retain("video", object(kMaxVarint - 1, 0, 10), t0);
        ok &= expect(same(ids.largest("video"), kMaxVarint - 1, 0), "a Group ID of 2^62 - 2 is kept");
        ids.retain("video", object(kMaxVarint, 0, 10), t0);
        ids.retain("audio", object(std::numeric_limits<std::uint64_t>::max(), 0, 10), t0);
        ok &= expect(same(ids.largest("video"), kMaxVarint - 1, 0) && !ids.largest("audio"),
                     "a Group ID of 2^62 - 1 or more is not kept");
    }

    // FETCH ranges resolved against the window.
    {
        FetchRetentionWindow window(FetchRetention{.groups = 2});
        for (std::uint64_t group = 0; group < 5; ++group) {
            for (std::uint64_t id = 0; id < 3; ++id) window.retain("video", object(group, id, 10), t0);
        }
        const auto range = [&](RetainedLocation start, RetainedLocation end, bool descending = false) {
            return resolve_media_fetch(window, "video", start, end, descending);
        };
        const auto refused = [&](RetainedLocation start, RetainedLocation end, const std::string& reason) {
            const auto result = range(start, end);
            const auto* refusal = std::get_if<MediaFetchRefusal>(&result);
            return refusal != nullptr && refusal->code == 0x11 && refusal->reason == reason;
        };
        const auto in_window = range({2, 1}, {3, 0});
        const auto* served = std::get_if<MediaFetchRange>(&in_window);
        ok &= expect(served != nullptr && served->objects.size() == 5 && served->objects.front() == RetainedLocation{2, 1} &&
                         served->end == RetainedLocation{3, 0},
                     "in window: {2,1} to the whole Group 3 is five Objects, with the requested End {3,0}");
        const auto gap = range({3, 5}, {3, 9});
        const auto* none = std::get_if<MediaFetchRange>(&gap);
        ok &= expect(none != nullptr && none->objects.empty() && none->end == RetainedLocation{3, 9},
                     "a range in the window without an Object is answered, with no Object and its own End");
        // Draft 18 section 11.4.4: an evicted start gets an End of Unknown
        // Range marker, never a silent omission. Group 1 left whole and
        // complete, so its real last Object {1,2} ends the marker.
        ok &= expect(same(window.last_evicted("video"), 1, 2), "the last Group evicted whole ends at {1,2}");
        const auto partly = range({1, 2}, {3, 0});
        const auto* partial = std::get_if<MediaFetchRange>(&partly);
        ok &= expect(partial != nullptr && partial->unknown_through == RetainedLocation{1, 2} &&
                         partial->objects.size() == 6 && partial->objects.front() == RetainedLocation{2, 0} &&
                         partial->end == RetainedLocation{3, 0},
                     "partly evicted: unknown through {1,2}, then Groups 2 and 3, with the requested End");
        const auto wholly = range({0, 1}, {1, 0});
        const auto* evicted = std::get_if<MediaFetchRange>(&wholly);
        ok &= expect(evicted != nullptr && evicted->unknown_through == RetainedLocation{1, 2} &&
                         evicted->objects.empty() && evicted->end == RetainedLocation{1, 0},
                     "wholly evicted, to the end of Group 1: the marker alone, through {1,2}");
        const auto early = range({0, 0}, {1, 1});
        const auto* early_range = std::get_if<MediaFetchRange>(&early);
        ok &= expect(early_range != nullptr && early_range->unknown_through == RetainedLocation{1, 0} &&
                         early_range->objects.empty() && early_range->end == RetainedLocation{1, 1},
                     "wholly evicted, ending inside Group 1: the marker ends at the last requested Location");
        const auto past_end = range({1, 3}, {3, 0});
        const auto* past_end_range = std::get_if<MediaFetchRange>(&past_end);
        ok &= expect(past_end_range != nullptr && !past_end_range->unknown_through &&
                         past_end_range->objects.size() == 6 && past_end_range->objects.front() == RetainedLocation{2, 0} &&
                         past_end_range->end == RetainedLocation{3, 0},
                     "a start past Group 1's real end {1,2}: no marker, Objects from {2,0}");
        const auto in_window_range = range({2, 0}, {3, 0});
        const auto* kept_only = std::get_if<MediaFetchRange>(&in_window_range);
        ok &= expect(kept_only != nullptr && !kept_only->unknown_through,
                     "a start at the oldest kept Object gets no marker");
        const auto descending_evicted = range({1, 0}, {3, 0}, true);
        const auto* descending_refusal = std::get_if<MediaFetchRefusal>(&descending_evicted);
        ok &= expect(descending_refusal != nullptr && descending_refusal->code == 0x11 &&
                         descending_refusal->reason == "fetch start is outside the retention window",
                     "descending, evicted start: INVALID_RANGE, since the marker could not come first");
        const auto beyond = range({4, 1}, {9, 0});
        const auto* clamped = std::get_if<MediaFetchRange>(&beyond);
        ok &= expect(clamped != nullptr && clamped->objects.size() == 2 && clamped->end == RetainedLocation{4, 3},
                     "beyond Largest: the End is clamped to the largest kept Object plus 1");
        ok &= expect(refused({4, 3}, {9, 0}, "fetch start is past the largest object"),
                     "a start past the largest kept Object is INVALID_RANGE");
        ok &= expect(refused({3, 2}, {3, 1}, "fetch range is empty or inverted"), "an inverted range is INVALID_RANGE");
        const auto descending = range({2, 0}, {4, 0}, true);
        const auto* backwards = std::get_if<MediaFetchRange>(&descending);
        ok &= expect(backwards != nullptr && backwards->objects.size() == 9 &&
                         backwards->objects.front() == RetainedLocation{4, 0} &&
                         backwards->objects[1] == RetainedLocation{4, 1} &&
                         backwards->objects.back() == RetainedLocation{2, 2} && backwards->end == RetainedLocation{4, 3},
                     "descending: Groups go newest first, Objects ascending within each");
        // The marker's end is the largest Object ID when the Group before
        // the oldest kept one did not leave whole: here a loss dropped it.
        FetchRetentionWindow lossy(FetchRetention{.groups = 2});
        for (std::uint64_t group = 0; group < 3; ++group) {
            for (std::uint64_t id = 0; id < 3; ++id) lossy.retain("video", object(group, id, 10), t0);
        }
        lossy.lost_before("video", 2, 1);
        for (std::uint64_t group = 3; group < 5; ++group) {
            for (std::uint64_t id = 0; id < 3; ++id) lossy.retain("video", object(group, id, 10), t0);
        }
        ok &= expect(!lossy.last_evicted("video") && same(lossy.oldest("video"), 3, 0),
                     "a loss clears the last evicted Group");
        const auto after_loss = resolve_media_fetch(lossy, "video", {2, 0}, {4, 0}, false);
        const auto* unknown_end = std::get_if<MediaFetchRange>(&after_loss);
        ok &= expect(unknown_end != nullptr &&
                         unknown_end->unknown_through ==
                             RetainedLocation{2, std::numeric_limits<std::uint64_t>::max()} &&
                         unknown_end->objects.size() == 6 && unknown_end->end == RetainedLocation{4, 3},
                     "unknown end of Group 2: the marker runs to Object 2^64 - 1, then Groups 3 and 4");
        // A late Object of an evicted Group shows that the Group was longer
        // than kept.
        FetchRetentionWindow late(FetchRetention{.groups = 1});
        for (std::uint64_t group = 0; group < 3; ++group) {
            for (std::uint64_t id = 0; id < 3; ++id) late.retain("video", object(group, id, 10), t0);
        }
        ok &= expect(same(late.last_evicted("video"), 0, 2), "Group 0 left whole, ending at {0,2}");
        late.retain("video", object(0, 3, 10), t0);
        ok &= expect(!late.last_evicted("video"), "a late Object of Group 0 clears the last evicted Group");

        FetchRetentionWindow empty(FetchRetention{.groups = 2});
        const auto nothing = resolve_media_fetch(empty, "video", {0, 0}, {1, 0}, false);
        ok &= expect(std::holds_alternative<MediaFetchRefusal>(nothing), "nothing kept: INVALID_RANGE");
    }

    return ok ? 0 : 1;
}
