# MSF growing media timeline - implementation plan

For agentic workers: use superpowers:subagent-driven-development (recommended)
or superpowers:executing-plans. Steps are checkboxes ([ ]).

Goal: media timeline tracks grow with the media during a paced file publish
and during live ingest, using the MSF draft-02 section 7.3 layout.

Architecture: one pure TimelineBuilder (records in, timeline objects out). The
file path feeds it at plan time and the session paces and gates the resulting
plan objects. Live ingest feeds it as media objects are produced and returns
timeline objects as LiveObjects.

Tech stack: C++20, CMake (build/ is Unix Makefiles; never run bare cmake, see
memory build-dir-generator), the repo's own expect()-style test executables.

Spec: docs/superpowers/specs/2026-12-09-msf-growing-timeline-design.md (approved). Section numbers below
refer to it.

Branch: base on the PR #182 branch (fix/msf-timeline-per-track-181) if it is
not merged yet, otherwise on main. This plan reuses PerTrack naming and the
build_publish_plan trailing-parameter route from that PR.

## Global constraints (verbatim from the spec)
- Timeline group length 10 s of media time; incremental floor 500 ms of media
  time; live window 5 minutes. Group ids start at 0 and increase by 1.
- Object 0 of every timeline group is independent (all records in the window);
  objects 1, 2, ... are incremental (new records only).
- Record format [mediaTimeMs, [groupId, objectId], wallclockMs], ordered by
  media time. mediaTimeMs = floor ms of earliest presentation time for MSF 02,
  rounded start time for MSF 01 (same rule as build_msf_timeline_payload).
- Wallclock: real for live; 0 for paced file and VOD.
- Growing timeline is not used with --vod, without --paced, or with --loop
  (those keep the whole-clip single object and the existing loop warning).
- No new CLI flag. libmoq backend out of scope. No FETCH or retention work.
- Commit messages: no emoji, no Claude author tag.

## Review focus (each is pinned by a test in the task named)
1. A timeline object must never be sent before the media it references is
   admitted, even when priority scheduling reorders equal times (Task 3).
2. Records fed out of media-time order (B-frames, shared timeline over audio
   and video) still produce an ordered payload (Task 1).
3. The last records before end of input or a dropped source are flushed
   (Tasks 1, 6).
4. A quiet live source still gets its pending records out via the 500 ms
   wall-clock tick (Task 6).
5. A single-media-track file, --vod, unpaced and --loop publishes are
   byte-for-byte unchanged (Task 2).

## File structure
- Create include/openmoq/publisher/msf_timeline_builder.h and
  src/msf_timeline_builder.cpp: TimelineBuilder and track-name helpers.
- Create tests/msf_timeline_builder_test.cpp.
- Create include/openmoq/publisher/live_timeline.h and src/live_timeline.cpp:
  LiveTimelineFeeder and with_msf_timeline().
- Create tests/live_timeline_test.cpp.
- Modify include/openmoq/publisher/cmsf_packager.h, src/cmsf_packager.cpp,
  src/publisher_api.cpp, src/loc_packager.cpp, src/locmaf_packager.cpp (plan
  building), src/transport/moqt_session.cpp (pacing and gating),
  src/live_dash_ingest.cpp and its header (catalog), src/main.cpp (wiring),
  CMakeLists.txt, and the four docs files.

## Part 1: file input with --paced

### Task 1: TimelineBuilder

Files: Create the two builder files and tests/msf_timeline_builder_test.cpp;
modify CMakeLists.txt (add the .cpp to openmoq_publisher_lib and a
openmoq-publisher-timeline-builder-tests executable registered with add_test).

Interfaces, produces (namespace openmoq::publisher):
  struct TimelineOptions {
      std::uint64_t group_length_ms = 10000;
      std::uint64_t update_floor_ms = 500;
      std::uint64_t window_ms = 0;        // 0 = keep everything
      MsfVersion msf_version = MsfVersion::k02;  // payload rule is the caller's
  };
  struct TimelineObject {
      std::size_t group_id; std::size_t object_id;
      std::string payload;                // JSON array text
      std::uint64_t media_time_us;        // media time of newest covered record
      std::size_t newest_ref;             // max ref among covered records
  };
  class TimelineBuilder {
   public:
      explicit TimelineBuilder(TimelineOptions options);
      void add_record(std::uint64_t media_time_ms, std::size_t group_id,
                      std::size_t object_id, std::uint64_t wallclock_ms,
                      std::size_t ref);   // ref: caller's opaque index (plan index)
      std::vector<TimelineObject> take_ready();
      std::vector<TimelineObject> finish();
  };
  std::string msf_timeline_track_name();                          // "timeline"
  std::string msf_timeline_track_name(std::string_view media);    // "timeline_<media>"

- [ ] Step 1: write tests (names and assertions)
  - independent_then_incremental: feed records at 0,100,...,1900 ms for group
    (0,0..); after the 500 ms floor take_ready returns object (0,0) independent
    holding every record so far, and the next call returns (0,1) with only new
    records.
  - new_group_every_10s: a record at 10000 ms makes the next object (1,0) with
    all window records; object ids in group 1 restart at 0.
  - out_of_order_sorted: add 200, 100, 150 ms; payload is ordered 100,150,200.
  - finish_flushes: records pending below the floor are emitted by finish().
  - window_trims_independent_only: window_ms=5000, group 1 independent object
    omits records older than newest-5000 ms, an incremental object does not.
  - newest_ref_and_media_time: media_time_us == newest covered record * 1000.
  - names: msf_timeline_track_name("vide_1") == "timeline_vide_1".
- [ ] Step 2: run the new test target; expect compile failure/FAIL.
- [ ] Step 3: implement the builder. Keep records in a std::multimap keyed by
  media time (stable for equal keys); "now" for the floor and group length is
  the maximum media time added. Payload text format matches
  build_msf_timeline_payload ("[[t,[g,o],w],...]", no spaces).
- [ ] Step 4: run: ./build/openmoq-publisher-timeline-builder-tests (exit 0).
- [ ] Step 5: commit.

### Task 2: Plan-time growing timelines

Files: Modify cmsf_packager.h/.cpp, publisher_api.cpp (two call sites),
loc_packager.cpp, locmaf_packager.cpp; tests in tests/cmaf_segmenter_test.cpp.

Interfaces:
- Consumes: TimelineBuilder, msf_timeline_track_name (Task 1).
- Produces: CmsfObject gains
      bool pace_with_media = false;          // metadata object paced by media_time_us
      std::size_t after_object_index = SIZE_MAX;  // plan index that must be admitted first
  build_publish_plan(..., MsfVersion, bool msf_timeline_per_track = false,
                     bool msf_timeline_growing = false). The caller computes
  growing = config.paced && !config.loop && !config.vod.

- [ ] Step 1: tests in cmaf_segmenter_test.cpp:
  - growing_timeline_plan_two_tracks: with per_track=true and growing=true,
    objects named timeline_vide_1 / timeline_soun_2 appear with group 0
    object 0 independent, later objects have pace_with_media true,
    wallclock fields are 0, and every Location in every timeline object names
    an existing media object of that track whose plan index is <=
    after_object_index.
  - growing_off_unchanged: growing=false output is identical to current
    (single object, group 0 object 0, pace_with_media false).
  - single_track_keeps_timeline_name: one media track, growing=true yields a
    track named "timeline" that grows.
- [ ] Step 2: run, expect FAIL.
- [ ] Step 3: in build_publish_plan, when include_msf_timeline && growing,
  build one TimelineBuilder per timeline track (shared: one; per-track: one per
  media track), call add_record for each fragment in plan order with the
  media-time rule used by build_msf_timeline_payload, wallclock 0, ref = the
  fragment's index in plan.objects; after each fragment call take_ready; at the
  end call finish(); append returned objects as kMetadata CmsfObjects with
  media_time_us, pace_with_media=true, after_object_index=newest_ref, group
  and object ids from the builder. The existing whole-clip path stays for
  growing=false. Catalog track descriptions are unchanged from PR #182.
- [ ] Step 4: pass the new flag from publisher_api.cpp prepare paths and the
  loc/locmaf packagers using the expression above.
- [ ] Step 5: run cmaf_segmenter, packaging and loc tests; --dump-plan on
  tmp-relay-test.mp4 with --paced --msf-timeline-per-track shows the timeline
  groups with time_us values.
- [ ] Step 6: commit.

### Task 3: Pacing and gating in the session

Files: Modify src/transport/moqt_session.cpp; tests in tests/moqt_session_test.cpp.

Interfaces: Consumes CmsfObject::pace_with_media and after_object_index.

- [ ] Step 1: tests (existing MockTransport pattern, paced, short real times):
  - timeline_waits_for_media: plan with media objects at 0/100/200 ms and a
    timeline object (pace time 200 ms) whose after_object_index is the last
    media object; the timeline object's write comes after the last media write.
  - timeline_gated_despite_priority: timeline track subscriber priority 0 and
    media priority 128 with equal pace time; timeline write still follows the
    media write it references (Review focus 1).
  - unpaced_plan_unchanged: paced=false sends timeline objects immediately as
    today.
- [ ] Step 2: run, expect FAIL.
- [ ] Step 3: add static bool is_paced_object(const CmsfObject&) (kind==kMedia
  || pace_with_media). Use it in pace_until, in GenerationAvailability
  (first_media_time_us_, object_offsets_) and in the not-due check added for
  #181. In the same place that defers not-due candidates, also defer a
  candidate whose after_object_index is set and not in
  active.admitted_object_indices (set aside like not-due, repushed with the
  others). For a timeline candidate, CandidatePriority.media_time_us uses the
  object's media time instead of 0 so it competes by deadline like media.
- [ ] Step 4: run ./build/openmoq-publisher-transport-tests (about 3 minutes);
  all pass.
- [ ] Step 5: commit.

### Task 4: Part 1 docs and end-to-end check

Files: docs/design.md, quickstart.md, testing.md, relay-interop.md,
cli help text if it mentions timeline behaviour.

- [ ] Step 1: document growing timeline selection (paced file, not vod/loop),
  the group/object layout, wallclock 0 for paced file, and the --loop and
  unpaced fallbacks.
- [ ] Step 2: full ctest: 100 percent pass.
- [ ] Step 3: manual: paced publish of the 90 s clip from issue #181 against a
  relay with --msf-timeline-per-track; a subscriber to timeline_vide_1 at
  roughly 20 s receives records up to about 20 s, not the whole clip.
- [ ] Step 4: commit; this is a stopping point (Part 1 is shippable).

## Part 2: live ingest

### Task 5: LiveTimelineFeeder and source decorator

Files: Create live_timeline.h/.cpp and tests/live_timeline_test.cpp;
CMakeLists.txt.

Interfaces:
- Consumes: TimelineBuilder.
- Produces:
      struct LiveTimelineOptions {
          bool per_track = false;
          std::uint64_t window_ms = 300000;
          MsfVersion msf_version = MsfVersion::k02;
          std::function<std::uint64_t()> wallclock_ms;   // default system clock
          std::function<std::chrono::steady_clock::time_point()> now;  // default steady
          std::chrono::milliseconds tick{500};
      };
      LiveObjectSource with_msf_timeline(LiveObjectSource inner,
                                         const LiveTimelineOptions& options);

  The returned source's tracks are inner.tracks plus a LiveTrack per timeline
  track (names from msf_timeline_track_name; media metadata left unset).
  Timeline LiveObjects are returned after the media LiveObject they describe.
  is_finished and catalog_mode are forwarded; end of inner stream calls
  finish() on every builder and drains before reporting end.

- [ ] Step 1: tests with a fake inner source and an injected clock:
  - media_then_timeline_order: after each media object the timeline object that
    includes its record is returned later, never earlier (Review focus 1).
  - quiet_source_tick: no media for 500 ms of injected time; next_object()
    returns pending timeline records (Review focus 4).
  - end_flushes: inner returns nullopt and finished; pending records emerge
    before the decorated source ends (Review focus 3).
  - per_track_split: two media tracks give two timeline tracks with separate
    group sequences.
  - wallclock_real: records carry options.wallclock_ms at the time they were
    fed.
  - ignores_non_media: catalog, adds_track and ends_track objects pass through
    untouched.
- [ ] Step 2: run, expect FAIL.
- [ ] Step 3: implement. Skip objects with track "catalog" or a timeline track
  name; feed media objects using the same media-time rule as the file path.
- [ ] Step 4: run live_timeline tests; pass.
- [ ] Step 5: commit.

### Task 6: DASH ingest wiring

Files: Modify live_dash_ingest.h/.cpp (LiveDashIngestConfig and
LiveDashIngestSession catalog), src/main.cpp, src/publisher_api.cpp (libmoq
guard); tests in tests/live_dash_ingest_test.cpp.

Interfaces: LiveDashIngestConfig gains bool msf_timeline = false; bool
msf_timeline_per_track = false. The session adds the timeline TrackDescriptions
(packaging "mediatimeline", depends = media track names or the single media
track) to the catalog it builds in build_catalog_locked and to
snapshot_tracks_locked so the catalog and the decorated source agree.

- [ ] Step 1: tests: DASH session with timeline enabled lists timeline tracks
  in its catalog object; disabled output is unchanged.
- [ ] Step 2: run, expect FAIL.
- [ ] Step 3: implement; in main.cpp wrap dash_server.source() with
  with_msf_timeline when options.include_msf_timeline; publish_live_objects
  returns TransportStatus::failure("--msf-timeline is not supported by the
  libmoq publishing backend") when the source carries a timeline track and the
  libmoq route is selected.
- [ ] Step 4: ctest live-dash and packaging tests pass; a local DASH ingest
  smoke publish shows timeline objects after media.
- [ ] Step 5: commit.

### Task 7: stdin and SRT ingest

Files: Modify src/transport/moqt_session.cpp (publish_live paths),
src/live_srt_ingest.cpp, include/openmoq/publisher/live_srt_ingest.h as needed;
tests in tests/moqt_session_test.cpp or tests/live_srt_*_test.cpp.

- [ ] Step 1: locate and record the hook: in MoqtSession::publish_live (stdin)
  and the SRT queue adapter (LiveSrtQueueAdapter in live_media_queue.h) find the
  one place each media object is handed to the sender, and write the
  function name and line into this plan step as the hook point.
- [ ] Step 2: tests: a stdin/SRT live publish with timeline enabled adds the
  timeline track(s) to the catalog and sends timeline objects after the media
  they reference; quiet-input tick and end-of-input flush behave as in Task 5.
- [ ] Step 3: reuse LiveTimelineFeeder (extract the feeder from the decorator
  in Task 5 if it is not already a separate class) at the hook; no second
  grouping implementation.
- [ ] Step 4: run live-srt and transport tests; pass.
- [ ] Step 5: commit.

### Task 8: Part 2 docs and final verification

- [ ] Step 1: document live timeline (DASH, SRT, stdin), the wall-clock
  wallclock and the 5 minute window.
- [ ] Step 2: full ctest; 100 percent pass.
- [ ] Step 3: commit; push; open the follow-up PR referencing issue #181.

## Self-review notes
- Spec coverage: layout (Tasks 1, 2), pacing and gating (3), wallclock and
  fallbacks (2, 4), live catalog and quiet/end flush (5, 6, 7), libmoq out of
  scope (6), docs (4, 8). Loop rebasing and retention are non-goals.
- Task 7 depends on finding a hook that this plan could not name without
  reading the live loop in detail; its first step records it.
