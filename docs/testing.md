# Testing

## Packaging and Session Tests

For routine development, run the packaging, CLI, and transport tests from the default build directory:

```bash
cmake -S . -B build -DOPENMOQ_RUN_PICOQUIC_SMOKE_TESTS=OFF
cmake --build build
ctest --test-dir build --output-on-failure
```

This covers:

- fragmented MP4 packaging
- progressive MP4 remux into CMAF-style objects
- CLI option parsing and validation
- ordered endpoint parsing, retry-count validation, retry/failover sequencing, failure classification, cancellation, and bounded live-object replay
- MOQT setup and control-message encoding/decoding for drafts 14, 16, 17, 18, 21, 22, and 23
- binary namespace announcement plus subscribe-serving or forward-publish control/object sequencing
- draft-18 fragmented request-stream reads and same-stream `SUBSCRIBE_OK` responses
- draft-16 LL-DASH await-subscribe behavior with catalog plus multiple FFmpeg-style representation paths
- multitrack subscribe serving in publish-plan/media-time order rather than draining one track at a time
- paced send scheduling against fragment media timestamps
- caller-supplied catalog declaration, ordering, and backend-routing validation
- MSFTS 188-byte TS and 192-byte M2TS detection, program filtering, rewritten
  PAT/PMT `initData`, catalog fields, whole-packet object payloads, and invalid
  partial-packet rejection
- QUIC varint boundary coverage
- draft-22 control framing, fragmented vi64 padding streams, unsupported TRACK_STATUS,
  token aliases, range-filter rejection, discovery notifications, prefix updates,
  overlap checks, retained request updates, and GOAWAY validation
- draft-22 migration across native QUIC and WebTransport, preserving credentials,
  TLS configuration, stdin parser state, and caller-supplied catalog chains
- draft-23 vi64 control framing and the 65535-byte limit, MAX_CONTROL_MESSAGE_SIZE,
  PAUSED, count-prefixed FILL_PARAMETERS, NAMESPACE Parameters, REQUEST_ERROR Error
  Details, SUBSCRIBE_TRACKS_ID, overlapping namespace subscriptions, the GOAWAY
  sender rule, session termination codes, and GOAWAY migration

The draft-22 migration loop creates a fresh session and allows at most eight
consecutive GOAWAY migrations. Caller-supplied catalogs retain the latest
independent object and its same-group deltas, up to 64 objects or 16 MiB;
migration fails explicitly if a complete catalog chain cannot be replayed.
Live input can resume at the next independent media group. This publisher does
not retain FETCH history.

With SRT enabled, the discovery tests use FFmpeg and a real localhost SRT sender
to check namespace notification, track discovery, updates, overlap, range filters,
and unknown token aliases. FFmpeg must be available to exercise those cases.
The WebTransport close tests check malformed and unknown datagrams against a
real localhost peer, including delivery of the protocol-error close.

Publish-plan numbering notes:

- file-based publish plans allocate `group_id` per track, so interleaved audio and video fragments can both use `0, 1, 2, ...`
- live DASH uses each video keyframe to start a shared media group; audio joins that active group and each track maintains its own `object_id` sequence within it
- by default, `object_id` advances within a group when CMAF content is split into multiple MOQT objects for lower latency
- `--coalesce-cmaf-chunks` forces `object_id = 0` for the current one-object-per-group fallback
- MSF media timeline tracks are disabled by default; add `--msf-timeline` when you want a `timeline` metadata track and object
- SAP event timeline tracks are disabled by default; add `--sap` when you want catalog and metadata objects for `*_sap` tracks

To run the same build and tests in a separate directory, use the secondary
build tree below. It still builds the CLI; `OPENMOQ_RUN_PICOQUIC_SMOKE_TESTS`
controls the optional network smoke tests, not the CLI target.

```bash
cmake -S . -B build-nosmoke -DOPENMOQ_RUN_PICOQUIC_SMOKE_TESTS=OFF
cmake --build build-nosmoke
ctest --test-dir build-nosmoke --output-on-failure
```

## LOC-05 Tests

```bash
ctest --test-dir build --output-on-failure
bun scripts/test-loc05.mjs build/openmoq-publisher
```

The independent script requires Bun, FFmpeg (libx264, libx265, libopus, libsvtav1,
libvpx-vp9) and ffprobe. It runs one case per codec pairing: H.264/AAC, HEVC/AAC,
H.264/Opus, AV1/AAC, and video-only VP9. Each case verifies exact sample bytes and
presentation timestamps, that the Video/Audio Config property equals the extradata
ffprobe reports (OpusHead for Opus, none for VP9), that the Codec String matches
the catalog, decodes draft-18 vi64 property blocks independently, reconstructs MP4
for decoder input, and compares decoded frame hashes. It validates 952 samples
across the five cases. VP9 is reconstructed from its source init segment because
CMAF packaging does not support VP9. Source DTS/durations are checked against inspection metadata before
reconstruction; LOC itself does not carry a standalone DTS/duration property.

CTest also covers the per-codec profiles (`openmoq-publisher-loc-codec-profile-tests`:
decoder configuration validation, bitstream keyframe detection, multi-picture and
layered rejection, explicit object API gates) with generated HEVC, Opus, AV1 and VP9
fixtures (`tests/fixtures/generated.txt` records the FFmpeg commands), late-join
recovery per video codec, and rejection of encrypted or unsupported entries.
CTest covers sample extraction and malformed input, LOC catalogs and grouping,
property framing, session propagation, and live queue recovery. SRT tests check
original PES timing, malformed clocks, AAC configuration changes, and decode
lookahead without changing synthesized CMAF bytes. The libmoq
translation suite checks explicit rejection of unsupported LOC publishing.
Existing CMAF/LOCMAF fixture outputs were compared byte-for-byte (excluding only
catalog generation time), and the offline LOCMAF Playa check still covers 232
samples. These offline checks do not establish relay forwarding, cached FETCH,
or browser LOC-05 playback.

## MSF-02 Tests

```bash
ctest --test-dir build --output-on-failure
bun scripts/test-msf02.mjs build/openmoq-publisher
```

The independent script runs the publisher with `--sap --msf-timeline` over the repository
fixtures (H.264, HEVC, AV1, VP9, Opus; CMAF, LOCMAF and LOC where supported) for both
`--msf-version 02` and `--msf-version 01`, and checks the catalogs and timeline payloads against
the draft text without using the publisher's code: version string, root fields, Table 6, namespace
rule, name uniqueness, `depends` resolution and the render-group rule, `initRef` and `initDataList`
types and `0x0D`/`0x0F` data, VP9 without `initRef`, and the timeline record shapes and key case.
The CTest targets cover the version profile, the validator, `update` deltas and the
`CatalogPublisher` choices, `cat`/`c4m`, and byte-identical `--msf-version 01` output. These are
offline checks; they do not establish relay interoperability.

## LOCMAF Tests

The regular suite includes LOCMAF encoding, catalog signaling, CLI validation,
batch fallback and emission, progressive initialization, live stdin/DASH,
and subgroup behavior. Run the focused coverage with:

```bash
cmake --build build
ctest --test-dir build --output-on-failure \
  -R 'openmoq-publisher-(locmaf|locmaf-publisher|msf-catalog|cli|packaging|live-dash|transport)-tests'
```

`tests/fixtures/locmaf/` contains 38 objects across 14 Eyevinn golden-vector
cases for LOCMAF `0.3`, mirrored from moq-playa. `tests/fixtures/locmaf-0.4/`
contains 68 objects across 20 cases for LOCMAF `0.4`, copied from the Eyevinn
locmaf release v0.3.0, including sequence-number and edit-list cases. Each
manifest records the upstream revision, license, and file hashes. `tests/fixtures/generated.txt` records the FFmpeg
commands for the small publisher fixtures. The optional libmoq translation
test verifies that unsupported LOCMAF publishing is rejected.

For an independent decoder and playback check, use a moq-playa checkout with
LOCMAF support (reference: [moq-playa PR #15](https://github.com/openmoq/moq-playa/pull/15)):

```bash
bun scripts/test-locmaf-playa.mjs build/openmoq-publisher ../moq-playa
# Retain generated media and reconstructed output for inspection:
bun scripts/test-locmaf-playa.mjs build/openmoq-publisher ../moq-playa --keep
```

This requires Bun, FFmpeg with libx264/AAC, and ffprobe. It creates H.264 with
B-frames plus AAC, emits both default CMAF and LOCMAF, reconstructs LOCMAF with
Playa's decoder, and compares sample bytes, packet hashes/timing/durations/
flags, and decoded frame hashes. Failed runs retain their temporary artifacts.
CMAF and LOCMAF use different chunking here; emitted byte totals are not a
controlled measurement of header compression alone.

On September 18, 2026, the implementation passed all 25 tests in the local
picoquic-enabled suite, the focused libmoq translation test, and the Playa
check (6 objects, 232 samples) against Playa revision
`2d5820664a9186f0a77ec48111e44ed12bdefe05`. These are local results. Delivery
through red5-moq-relay to Playa remains unverified: sandbox restrictions
blocked the test relay socket and the elevated launch was aborted. The
script above validates offline reconstruction, not network delivery or
browser playback.

## Libmoq Backend Tests

To fetch current `openmoq/moq5` `main`, compile the libmoq translation test, and
test the production libmoq route, enable the migration gate in a separate build
tree:

```bash
cmake -S . -B build-libmoq \
  -DOPENMOQ_USE_LIBMOQ_PUBLISHER=ON \
  -DOPENMOQ_RUN_PICOQUIC_SMOKE_TESTS=OFF
cmake --build build-libmoq
ctest --test-dir build-libmoq --output-on-failure
```

For offline or local-change testing, add
`-DOPENMOQ_LIBMOQ_SOURCE_DIR=/path/to/moq5`; CMake never modifies that override.
The build compiles only the dependency closure needed by moqxr; standalone
moq5 examples remain outside the default build. The additional
`openmoq-publisher-libmoq-translation-tests` coverage verifies
track/object translation, readiness and demand waits, bounded backpressure
retries, cancellation, and live-object metadata validation. CMake also detects
the 24-hour managed dependency refresh policy through
`openmoq-dependency-refresh-policy-tests`.

The backend-independent failover policy has focused coverage in
`openmoq-publisher-endpoint-failover-tests`. Run the policy and CLI tests with:

```bash
cmake --build build --target \
  openmoq-publisher-cli-tests \
  openmoq-publisher-endpoint-failover-tests
ctest --test-dir build --output-on-failure \
  -R 'openmoq-publisher-(cli|endpoint-failover)-tests'
```

## MSFTS Example Tests

Build and run the focused MSFTS Publisher API coverage with (the example and its
tests are built only when `OPENMOQ_BUILD_EXAMPLES=ON`, which defaults to `OFF`):

```bash
cmake -S . -B build -DOPENMOQ_BUILD_EXAMPLES=ON
cmake --build build --target \
  openmoq-publisher-msfts-example \
  openmoq-publisher-msfts-tests
ctest --test-dir build -R openmoq-publisher-msfts-tests --output-on-failure
./build/examples/msfts-publisher/openmoq-publisher-msfts-example --help
```

The tests use synthetic transport streams for both supported source-packet
sizes and do not require a relay. A live relay run is a separate
interoperability check and should use a real subscriber before claiming media
delivery.

## Picoquic Loopback Smoke Test

When you want to exercise the live QUIC path locally, enable the smoke test target:

```bash
cmake -S . -B build -DOPENMOQ_RUN_PICOQUIC_SMOKE_TESTS=ON
cmake --build build --target openmoq-publisher-picoquic-smoke-tests
./build/openmoq-publisher-picoquic-smoke-tests
```

For transport debugging, run it with tracing enabled:

```bash
OPENMOQ_PICOQUIC_TRACE=1 ./build/openmoq-publisher-picoquic-smoke-tests
```

The smoke test requires an environment that permits real UDP sockets. Keep it disabled for routine packaging or session work, and run the smoke binary directly when validating transport changes.

## CLI Dry-Run Testing

Input source notes:

- `--input <path>` reads an MP4 from a regular file
- `--input -` reads the MP4 byte stream from standard input
- fragmented and progressive MP4 inputs are both supported through either source type
- MSF media timeline tracks are disabled by default; add `--msf-timeline` to include the `timeline` metadata track and object in the publish plan
- SAP event timeline tracks are disabled by default; add `--sap` to include `*_sap` metadata tracks and objects in the publish plan

Use `--dump-plan` to inspect the generated publish plan without touching the network:

```bash
./build/openmoq-publisher --input sample.mp4 --dump-plan
```

Include SAP event timeline output explicitly:

```bash
./build/openmoq-publisher --input sample.mp4 --sap --dump-plan
```

Include MSF media timeline output explicitly:

```bash
./build/openmoq-publisher --input sample.mp4 --msf-timeline --dump-plan
```

Publish one media timeline track per media track (`timeline_<track>`, each depending on that track only) instead of one shared `timeline` track:

```bash
./build/openmoq-publisher --input sample.mp4 --msf-timeline-per-track --dump-plan
```

Add `--paced` to see growing timelines in the plan: each timeline track becomes several timeline groups and objects, each listed with the media time it is paced to. Without `--paced` (or with `--vod` or `--loop`) the plan holds one whole-clip timeline object per track.

Use stdin when the source is already being produced by another command:

```bash
cat sample.mp4 | ./build/openmoq-publisher --input - --dump-plan
```

## CTE DASH Ingest Dry-Run Testing

`--dump-plan` also works with `--live-source dash`, replacing the otherwise required `--endpoint`. The publisher starts the chunked-transfer ingest listener, waits for tracks, and prints the live plan (track names followed by one line per live object) instead of publishing to a relay:

```bash
./build/openmoq-publisher \
  --live-source dash \
  --dash-listen 127.0.0.1:8099 \
  --dash-path /ingest \
  --draft 18 \
  --publish-catalog \
  --dump-plan
```

Push CMAF segments over HTTP/1.1, chunked or with a `Content-Length` (curl, livesim2, or the FFmpeg DASH recipe in `docs/quickstart.md`), at `http://127.0.0.1:8099/ingest/...`. Like a live publish, the dry run keeps draining objects until it is interrupted; wrap it in `timeout` for scripted checks.

### Live Red5 Relay Smoke Test

Use the Red5 WebTransport endpoint at `/moq` for a bounded draft-18 relay
smoke test. On GNU/Linux, start the publisher in one terminal:

```bash
OPENMOQ_PICOQUIC_TRACE=1 \
timeout --signal=INT --kill-after=5s 45s \
./build/openmoq-publisher \
  --live-source dash \
  --dash-listen 127.0.0.1:8080 \
  --dash-path /ingest \
  --endpoint https://moq-relay.red5.net:4433/moq \
  --transport webtransport \
  --namespace live/dasher \
  --draft 18 \
  --publish-catalog \
  --forward 1 \
  --insecure
```

Then send simulated DASH input from a second terminal:

```bash
timeout --signal=INT --kill-after=5s 22s \
ffmpeg -hide_banner -re \
  -f lavfi -i "testsrc2=size=1280x720:rate=25" \
  -f lavfi -i "anullsrc=r=48000:cl=stereo" \
  -filter_complex "[0:v]split=2[v1][v2];[v1]scale=1280:720[v720];[v2]scale=640:360[v360]" \
  -map "[v720]" -c:v:0 libx264 -b:v:0 1500k -g 50 -keyint_min 50 -sc_threshold 0 \
  -map "[v360]" -c:v:1 libx264 -b:v:1 500k -g 50 -keyint_min 50 -sc_threshold 0 \
  -map 1:a -c:a aac -b:a 128k \
  -f dash -seg_duration 2 -use_template 1 -use_timeline 0 \
  -init_seg_name 'video$RepresentationID$' \
  -media_seg_name 'video$RepresentationID$' \
  -adaptation_sets "id=0,streams=v id=1,streams=a" \
  -multiple_requests 1 -streaming 1 -remove_at_exit 0 \
  -window_size 20 -extra_window_size 20 \
  http://127.0.0.1:8080/ingest/
```

The `timeout` exit status is expected because it bounds otherwise-live
processes. A passing run has all of these signals:

- `dash_ingest_bound_port=8080` and `connection_id=` confirm local ingest and
  WebTransport/MOQT setup
- the trace shows `PUBLISH_NAMESPACE_OK` and `PUBLISH_OK` acceptance before
  media objects are sent
- the relay sends a live `SUBSCRIBE` for `catalog`
- FFmpeg opens `/ingest/video0`, `/ingest/video1`, and `/ingest/video2`
- the publisher opens subgroup streams and sends objects for both video tracks
  and the audio track without a transport or protocol error
- both commands exit after their bounds and no publisher or FFmpeg process is
  left running

Do not treat `connection_id=` alone as a passing result. On macOS, where the
GNU `timeout` command is not installed by default, run the same commands
without the wrappers and stop FFmpeg and the publisher with Control-C after the
trace has shown media objects for all three tracks.

Run the focused DASH ingest and subscriber-interest regressions with:

```bash
cmake --build build --target openmoq-publisher-live-dash-tests openmoq-publisher-transport-tests
./build/openmoq-publisher-live-dash-tests
./build/openmoq-publisher-transport-tests
```

The DASH test covers separate init and media requests, shared audio/video
keyframe groups, and normalization of FFmpeg `tfhd` sample defaults into
explicit `trun` sample fields. The transport test verifies that draft-16 keeps
objects from the same group on one subgroup stream, closes that stream at a
group transition, waits for `SUBSCRIBE`, and preserves the catalog while
waiting for media interest.
