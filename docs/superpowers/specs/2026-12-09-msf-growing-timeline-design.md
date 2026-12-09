# MSF growing media timeline - design (follow-up to issue #181)

Status: approved by the user. Not implemented.

## 1. Intent

A media timeline track tells a player which MOQT Location holds which media
time, so it can seek behind the live head. Today openmoq-publisher builds the
whole timeline from the finished clip and sends it once, as a single object
(group 0, object 0) after the media, with wallclock 0. A player cannot seek
while the clip is still being published, which is the case a live-style
publish (--paced) exists to exercise. Live ingest (SRT, DASH) publishes no
timeline at all.

This change makes the media timeline grow with the media, in the way MSF
draft-02 section 7.3 describes, for file input with --paced first and then for
live ingest. Per-track timelines (PR #182, --msf-timeline-per-track) are the
base: each timeline track grows independently and lists only its own track.

## 2. Goals

- A player that subscribes to a timeline track at any point during a paced
  publish receives every record for content already published, and later
  records as they appear.
- Records never refer to content that has not been published yet.
- The group and object layout follows MSF 7.3: the first object of every
  timeline group is an independent timeline holding all accessible records so
  far; later objects in that group are incremental and hold only new records.
- One implementation of the grouping policy, used by the file path and by
  both live ingest paths.
- Live publishes carry real wallclock values (MSF 7.1.1, third field). Paced
  file publishes and VOD output write 0, because the real publish time is not
  known when the plan is built (decided by the user).
- Existing behaviour is unchanged when the new behaviour is not selected.

## 3. Non-goals and anti-goals

- No change to VOD output (--vod) or to unpaced file publishes: those keep the
  single whole-clip timeline object.
- No rebasing of timelines across --loop cycles in this change. The existing
  warning stays. (Rebasing needs the records rewritten per cycle, not just
  group offsets; it is a separate follow-up.)
- No media timeline templates (MSF 7.4) and no MSF_COMPRESSION of timeline
  payloads.
- No change to event (SAP) timelines. They stay one object per track for now.
- Anti-goal: a timeline that lists a Location the publisher has not sent, or
  that makes the publisher hold media back to wait for timeline output.

## 4. Constraints

- Timeline objects are plan objects of kind kMetadata today and the session
  paces only kMedia objects (pace_until in moqt_session.cpp). Growing
  timeline objects need a pace time on the plan path.
- The live path publishes LiveObject values (live_object.h) with a group and
  object id per track, supplied by the source. A timeline track is just
  another track there, announced in the catalog (LiveCatalogMode) and added
  with adds_track if the source owns its catalog.
- Timeline payloads are JSON arrays of [mediaTimeMs, [group, object],
  wallclockMs], ordered by media time. mediaTimeMs is the floor in
  milliseconds of the first sample in the referenced Object when
  --msf-version is 02 (rounded start time for 01); the current code in
  build_msf_timeline_payload already does this and must keep doing it.
- The independent object grows with history, so live needs a trim window
  (spec 7: publishers SHOULD trim to the Accessible Window).

## 5. Approaches considered

A. Plan-time timeline groups only. Simple and testable, but live ingest cannot
   know the future, so live would need a second implementation.
B. Session-side observer that builds timeline objects as media is sent. One
   implementation, but the timeline is not in the plan (--dump-plan cannot show
   it) and it touches the send path, FETCH and retained history.
C. A shared pure TimelineBuilder with two feeders. CHOSEN. The policy is
   written and tested once; the file path feeds it every fragment at plan time
   and stamps outputs with pace times; live ingest feeds it as fragments are
   produced and publishes the output as LiveObjects.

## 6. Design

### 6.1 TimelineBuilder (new, src/msf_timeline_builder.cpp and header)

One builder per timeline track, so a per-track timeline and the shared
timeline use the same class (shared: it is fed every track's records).

  add_record(media_time_ms, group_id, object_id, wallclock_ms)
      Records are accepted in publish order. The builder keeps the full record
      list (or the trimmed window, see 6.5).
  take_ready(now_media_time_ms) -> list of TimelineObject
      TimelineObject = { group_id, object_id, payload (JSON), media_time_us }
      where media_time_us is the media time of the newest record the object
      covers (the pace time on the file path).
  finish() -> list of TimelineObject
      Flushes anything pending at end of input.

Grouping policy (all values are my calls, see section 9):
- A new timeline group starts every 10 s of media time. Its object 0 is an
  independent timeline: every record still in the window, in media-time order.
- Within a group, one incremental object is emitted when at least 500 ms of
  media time has passed since the last timeline object and at least one new
  record exists. Incremental objects carry only the records added since the
  previous timeline object in that group. Object ids within a group run 1, 2,
  3 and so on after the independent object 0.
- Audio groups are about 21 ms, so the 500 ms floor is what keeps the object
  count sane; video groups are normally longer and are not delayed by it.
- finish() emits one last incremental object (or an independent object if a new
  group is due) so the final records are never lost.
- Timeline group ids start at 0 and increase by 1; they are independent of the
  media tracks' group ids.

### 6.2 File path (--paced, plan time)

When --msf-timeline (or --msf-timeline-per-track) is set and the publish is
paced, build_publish_plan feeds each fragment's (earliest presentation time,
group, object) to the builder for its timeline track and emits the returned
TimelineObjects as plan objects with kind kMetadata and a new pace time field
(media_time_us already exists on CmsfObject; the session's pacing and
availability code is extended so a metadata object with a set pace time is
paced like media). A timeline object is therefore sent only after the media it
describes. Without --paced, or with --vod, the existing single whole-clip
object is produced exactly as today. build_publish_plan gains the paced flag
through the same trailing-parameter route as msf_timeline_per_track.

--dump-plan shows the timeline groups and objects with their pace times.

### 6.3 Live path (SRT, DASH)

Both ingest classes already know each fragment's track, group id, object id and
media time. With --msf-timeline / --msf-timeline-per-track they:
  - add the timeline track(s) to the generated catalog (build_live_catalog),
    with depends set as in the file path;
  - feed the builder after each media LiveObject is returned to the
    publisher, and queue the builder's output as LiveObjects on the timeline
    track (group and object ids from the builder).
Timeline objects are returned after the media objects they describe. Wallclock
is the time the publisher received the fragment (the ingest already tracks
receive time for latency stats; the builder takes it as given).

The libmoq backend path is included only if its publish_live_objects route
already accepts a track the catalog lists; if not, live timeline is supported
on the MoqtSession backend first and the gap is documented.

### 6.4 Catalog and options

No new catalog fields. Track names, depends and packaging are as in PR #182.
No new CLI flag: growing behaviour is selected by --msf-timeline or
--msf-timeline-per-track together with --paced (file) or by using a live
input (SRT, DASH). --vod and unpaced file publishes keep the whole-clip
timeline. docs (design, quickstart, testing, relay-interop) and the --help
text are updated, and the SAP and loop notes stay accurate.

### 6.5 Trimming

File and VOD: no trimming.
Paced file: no trimming by default (the clip is bounded).
Live: keep a window of 5 minutes of media time by default; records older than
the window are dropped from the independent object of each new group. Exposed
as a PublisherConfig field with a conservative default; no CLI flag in this
change. When the catalog carries an Accessible Window Time track property for
the media tracks, the builder's window follows it instead.

## 7. Testing

- Unit tests for TimelineBuilder: independent-then-incremental layout, the
  10 s group and 500 ms update policy, finish() flush, trimming, per-track vs
  shared feeding, floor-ms media time for MSF 02 and rounded for 01.
- cmaf_segmenter_test / packaging tests: paced two-track plan produces
  timeline groups, records match the media objects, every record's Location
  exists in the plan and appears after the object it names.
- moqt_session_test: a paced plan with timeline objects sends each timeline
  object no earlier than its pace time and after the media it references (mock
  transport, small real-time durations like the existing paced test).
- Live: fake LiveObjectSource-based test that the ingest wrapper emits
  timeline objects after the media and adds the track to the catalog.
- Manual: paced publish of the 90 s clip from #181 against a relay; a player
  seeking at 10 s and 30 s during the publish finds consistent Locations.

## 8. Left to the builder

- Exact class and file names, and how the pace time is carried on plan
  objects, provided --dump-plan shows it and non-timeline plans are unchanged.
- How the SRT and DASH ingest classes share the feeding code.
- Whether the incremental-object floor and group length become config fields
  after the defaults are validated.

## 9. Calls I made (open to change)

- 10 s timeline groups, 500 ms incremental floor, 5 minute live window.
- Growing timelines selected by --paced or live input, with no new flag.
- Real wallclock for live; 0 for paced file and VOD (user decision).
- Loop rebasing is out of scope for this change.
- Live window default and the libmoq fallback described in 6.3 and 6.5.

## 10. Clarifications from the builder check (my calls)

- Ordering against media (6.2): a timeline object's pace time is the media
  time of the newest record it covers, and the session must not send it until
  every media object it references has been admitted for sending (the
  scheduler already tracks admitted objects). A pace-time tie alone is not
  enough because priority scheduling can reorder equal times.
- Live catalog and libmoq (6.3): timeline tracks are announced in the generated
  catalog at start, so no track is added mid-publish. The MoqtSession backend
  is in scope; the libmoq backend is out of scope for this change and its
  gap is documented.
- Live flushing (6.1, 6.3): the feeder calls take_ready after every add_record.
  On a live source that goes quiet, a wall-clock tick every 500 ms also calls
  it so pending records are not held. finish() runs when the source ends or
  drops.
- Clock for the floor (6.1): the 500 ms floor and the 10 s group length are
  measured in media time of the newest record fed to that builder (the maximum
  seen, so a shared builder is not held back by the slower track).
- Out-of-order records (4, 6.1): the builder inserts each record in media-time
  order (stable for equal times), so B-frames and shared feeding stay valid.
  Incremental objects list their records in media-time order too. A record
  that arrives older than an incremental object already sent is corrected by
  the independent object of the next group.
- --loop with --paced (3, 6.2): the growing timeline is not used when --loop
  is set; the whole-clip timeline and the existing warning stay as today.
- Retention and late joiners (7, 2): no new retention or FETCH-range work. A
  late joiner gets the latest group, whose independent object holds the
  records in the window, as MSF 7.3 intends. Records older than the window
  are not reachable through the timeline.
- Live window (6.5): the window trims only the independent object of each new
  group, and may drift up to one group length (10 s) between groups. The
  Accessible Window Time property is not read in this change; the window is
  the configured value.
- MSF versions: both 01 and 02 are supported, with the existing media time
  rule for each.
