#include "openmoq/publisher/msf_timeline_builder.h"

#include <iostream>
#include <string>
#include <vector>

using openmoq::publisher::TimelineBuilder;
using openmoq::publisher::TimelineObject;
using openmoq::publisher::TimelineOptions;

namespace {

bool expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

void append(std::vector<TimelineObject>& all, std::vector<TimelineObject> more) {
    for (auto& object : more) {
        all.push_back(std::move(object));
    }
}

// Adds one record per step; the group id is the index so payloads are unambiguous.
std::vector<TimelineObject> feed(TimelineBuilder& builder,
                                 std::uint64_t first_ms,
                                 std::uint64_t last_ms,
                                 std::uint64_t step_ms) {
    std::vector<TimelineObject> out;
    std::size_t index = static_cast<std::size_t>(first_ms / step_ms);
    for (std::uint64_t t = first_ms; t <= last_ms; t += step_ms, ++index) {
        builder.add_record(t, index, 0, 0, index);
        append(out, builder.take_ready());
    }
    return out;
}

}  // namespace

int main() {
    bool ok = true;

    {
        TimelineBuilder builder{TimelineOptions{}};
        const auto objects = feed(builder, 0, 1000, 100);
        ok &= expect(objects.size() == 2, "expected an independent and an incremental object over 1000 ms");
        if (objects.size() == 2) {
            ok &= expect(objects[0].group_id == 0 && objects[0].object_id == 0,
                         "expected the first object to be group 0 object 0");
            ok &= expect(objects[0].payload ==
                             "[[0,[0,0],0],[100,[1,0],0],[200,[2,0],0],[300,[3,0],0],[400,[4,0],0],[500,[5,0],0]]",
                         "expected the independent object to hold every record so far, got " + objects[0].payload);
            ok &= expect(objects[1].group_id == 0 && objects[1].object_id == 1,
                         "expected the second object to be group 0 object 1");
            ok &= expect(objects[1].payload ==
                             "[[600,[6,0],0],[700,[7,0],0],[800,[8,0],0],[900,[9,0],0],[1000,[10,0],0]]",
                         "expected the incremental object to hold only new records, got " + objects[1].payload);
        }
    }

    {
        TimelineBuilder builder{TimelineOptions{}};
        auto objects = feed(builder, 0, 500, 500);
        builder.add_record(10000, 20, 0, 0, 20);
        append(objects, builder.take_ready());
        const TimelineObject& last = objects.back();
        ok &= expect(last.group_id == 1 && last.object_id == 0,
                     "expected a record 10 s on to start group 1 at object 0");
        ok &= expect(last.payload == "[[0,[0,0],0],[500,[1,0],0],[10000,[20,0],0]]",
                     "expected the new group's independent object to hold all records, got " + last.payload);
    }

    {
        TimelineBuilder builder{TimelineOptions{}};
        builder.add_record(200, 2, 0, 0, 2);
        builder.add_record(100, 1, 0, 0, 1);
        builder.add_record(150, 3, 0, 0, 3);
        const auto objects = builder.finish();
        ok &= expect(objects.size() == 1, "expected finish to emit the pending records");
        if (objects.size() == 1) {
            ok &= expect(objects[0].payload == "[[100,[1,0],0],[150,[3,0],0],[200,[2,0],0]]",
                         "expected records in media-time order, got " + objects[0].payload);
        }
    }

    {
        TimelineBuilder builder{TimelineOptions{}};
        builder.add_record(0, 0, 0, 0, 0);
        builder.add_record(100, 1, 0, 0, 1);
        ok &= expect(builder.take_ready().empty(), "expected nothing ready below the 500 ms floor");
        const auto flushed = builder.finish();
        ok &= expect(flushed.size() == 1 && flushed[0].object_id == 0,
                     "expected finish to flush records below the floor");
        ok &= expect(builder.finish().empty(), "expected a second finish to have nothing left");
    }

    {
        TimelineOptions options;
        options.window_ms = 5000;
        TimelineBuilder builder{options};
        const auto objects = feed(builder, 0, 12000, 500);
        const TimelineObject* group_one = nullptr;
        const TimelineObject* group_one_update = nullptr;
        for (const auto& object : objects) {
            if (object.group_id == 1 && object.object_id == 0) {
                group_one = &object;
            }
            if (object.group_id == 1 && object.object_id == 1 && group_one_update == nullptr) {
                group_one_update = &object;
            }
        }
        ok &= expect(group_one != nullptr && group_one->payload.rfind("[[5000,[10,0],0]", 0) == 0,
                     "expected the independent object to start at the window edge (5000 ms)");
        ok &= expect(group_one_update != nullptr && group_one_update->payload == "[[10500,[21,0],0]]",
                     "expected the incremental object not to be trimmed or repeated");
    }

    {
        TimelineBuilder builder{TimelineOptions{}};
        builder.add_record(1000, 2, 0, 0, 7);
        builder.add_record(1500, 3, 0, 0, 9);
        builder.add_record(1200, 4, 0, 0, 8);
        const auto objects = builder.finish();
        ok &= expect(objects.size() == 1 && objects[0].newest_ref == 9,
                     "expected newest_ref to be the largest ref among covered records");
        ok &= expect(objects.size() == 1 && objects[0].media_time_us == 1500000,
                     "expected media_time_us to be the newest covered record in microseconds");
    }

    {
        TimelineOptions options;
        options.first_group_id = 7;
        TimelineBuilder builder{options};
        builder.add_record(0, 0, 0, 0, 0);
        const auto objects = builder.finish();
        ok &= expect(objects.size() == 1 && objects[0].group_id == 7 && objects[0].object_id == 0,
                     "expected the first timeline group to use first_group_id");
    }

    {
        TimelineBuilder builder{TimelineOptions{}};
        builder.add_record(0, 0, 0, 0, /*ref=*/5, /*source=*/0);
        builder.add_record(0, 0, 0, 0, /*ref=*/9, /*source=*/1);
        builder.add_record(100, 1, 0, 0, /*ref=*/6, /*source=*/0);
        const auto objects = builder.finish();
        ok &= expect(objects.size() == 1 && objects[0].refs == std::vector<std::size_t>({6, 9}),
                     "expected the largest ref of each source among the covered records");
    }

    ok &= expect(openmoq::publisher::msf_timeline_track_name() == "timeline",
                 "expected the shared timeline track name");
    ok &= expect(openmoq::publisher::msf_timeline_track_name("vide_1") == "timeline_vide_1",
                 "expected the per-track timeline track name");

    return ok ? 0 : 1;
}
