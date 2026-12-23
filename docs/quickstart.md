# Quick Start

If you already have a sample MP4 and want to see what the publisher does, these are the most useful first commands.

On Windows, replace `./build/openmoq-publisher` with `build\Release\openmoq-publisher.exe`. For trace-enabled examples, use `set OPENMOQ_PICOQUIC_TRACE=1` in `cmd.exe` or `$env:OPENMOQ_PICOQUIC_TRACE=1` in PowerShell instead of the shell prefix form.

## Inspect a Publish Plan

```bash
./build/openmoq-publisher --input sample.mp4 --dump-plan
```

Inspect the same input with SAP event timeline metadata enabled:

```bash
./build/openmoq-publisher --input sample.mp4 --sap --dump-plan
```

Inspect the same input with an MSF media timeline track enabled:

```bash
./build/openmoq-publisher --input sample.mp4 --msf-timeline --dump-plan
```

Explicitly select the draft-18 profile (the default is draft 22):

```bash
./build/openmoq-publisher --input sample.mp4 --draft 18 --dump-plan
```

## Emit Objects to Disk

```bash
./build/openmoq-publisher --input sample.mp4 --emit-dir out/
```

Emit the same plan with SAP metadata enabled:

```bash
./build/openmoq-publisher --input sample.mp4 --draft 16 --sap --emit-dir out/
```

The output directory should contain:

- `catalog.json`
- one `*_init.mp4` file per media track
- one `*_media.mp4` file per emitted media object
- one `*_probe.mp4` file per emitted media object for direct `ffprobe` use
- `publish-plan.txt`

When `--msf-timeline` is enabled, the output directory also contains `timeline_g0_o0.json` with explicit MSF media timeline records (with `--msf-timeline-per-track` and more than one media track, one `timeline_<track>_g0_o0.json` per media track). When `--sap` is enabled, the output directory also contains one `*_sap_g*_o*.json` file per emitted SAP event timeline object.

## Opt In to LOCMAF

CMAF is the primary, default output format. `--packaging cmaf` selects it
explicitly. To use [LOCMAF-01](draft-einarsson-moq-locmaf-01.txt), packaging
version `0.3`, select `--packaging locmaf`:

```bash
./build/openmoq-publisher --input sample.mp4 --packaging locmaf --emit-dir out-locmaf/
./build/openmoq-publisher --input sample.mp4 --packaging locmaf --dump-plan
```

LOCMAF compresses CMAF container metadata while retaining encoded media samples.
The catalog marks converted tracks with `"packaging":"locmaf"` and
`"locmafVersion":"0.3"`; initialization remains CMAF. Emitted media uses
`<track>_g<group>_o<object>_media.locmafobj`. These files need a LOCMAF decoder;
they are not MP4 files and have no generated `*_probe.mp4` counterpart.
Tracks that remain CMAF retain the usual `.mp4` output names.

`--locmaf-version 0.4` selects [LOCMAF-02](draft-einarsson-moq-locmaf-02.txt),
packaging version `0.4`, in place of the default `0.3`:

```bash
./build/openmoq-publisher --input sample.mp4 --packaging locmaf --locmaf-version 0.4 --emit-dir out-locmaf/
```

The catalog then carries `"packagingMetadata":"version=0.4"` and no
`locmafVersion`, and each object carries its chunk's `mfhd` sequence number.
A receiver subscribes only to a version it supports, so choose the version your
players accept. `0.4` uses a catalog field added in MSF-02 and is refused with
`--msf-version 01`.

Add the same flag to the relay, live stdin, SRT, and DASH commands below.
The input formats stay the same: fragmented MP4 for stdin, MPEG-TS for SRT,
and CMAF/fMP4 for DASH. The default publisher backend performs the conversion;
LOCMAF publishing is not supported by the opt-in libmoq/moq5 backend.

Current constraints:

- Fragmented input must have one `traf` per `moof`; generate it with FFmpeg
  `+separate_moof` using the [input recipes](ffmpeg.md). Multiplexed fragments
  are rejected with a demuxing instruction.
- `--stream-per-object` and `--coalesce-cmaf-chunks` cannot be combined with
  LOCMAF. Published objects use full headers and subgroup zero so late joins
  and dropped queued objects do not require earlier delta objects.
- File preparation checks the whole track before selecting LOCMAF. An
  ineligible track stays CMAF. Live initialization can also select CMAF, but
  a track that becomes ineligible after being advertised as LOCMAF fails;
  its packaging does not silently change.
- Live stdin and DASH limit a retained chunk, including `mdat`, to 16 MiB.

See [protocol mapping](protocol-mapping.md#locmaf-packaging) for encoding and
fallback rules, and [testing](testing.md#locmaf-tests) for playback validation.

## Opt In to LOC

Select the clear-media subset of [LOC-05](draft-ietf-moq-loc-05.txt) with the
native backend on draft 18 or later (18, 21, 22, or 23):

```bash
./build/openmoq-publisher --input sample.mp4 --packaging loc --draft 18 --dump-plan
./build/openmoq-publisher --input sample.mp4 --packaging loc --draft 18 --emit-dir out-loc/
```

Each object contains one encoded frame. The catalog uses `"packaging":"loc"`;
video groups start at IDR frames, and each audio frame starts its own group.
Presentation timestamps retain their source timescale, including B-frame
reordering; transmission follows decode order. Every object repeats codec
configuration so a retained group can initialize its decoder.

Each group is sent on its own stream, so one audio frame per group opens a
stream for every frame: about 47 a second for 48 kHz AAC and 50 for 20 ms
Opus. `--audio-group-frames <N>` (1 to 1000, default 1) puts N audio frames in
each group instead, with object IDs 0 to N-1:

```bash
# About 100 ms of AAC (5 x 1024 samples at 48 kHz) per audio group.
./build/openmoq-publisher --input - --packaging loc --audio-group-frames 5 \
  --endpoint moqt://relay.example.com:443/moq
```

Each frame is still written as soon as it is read, and a group's stream ends
with the frame that fills it, so grouping adds no delay on the live stdin and
SRT paths. On the LL-DASH path a full group's stream instead ends when the next
group starts. A subscriber that joins mid-group starts at the next group, so
larger groups trade fewer streams for a longer audio join wait (up to N
frames). Video groups are unchanged. The option applies to LOC only; CMAF and
LOCMAF audio already shares the video groups, and `--packaging cmaf` or
`locmaf` refuses a value other than 1.

Supported clear codecs, each with the Codec String taken from the catalog and
a decoder configuration carried as Video Config or Audio Config:

| Codec | Sample entry | Codec String | Config property |
| --- | --- | --- | --- |
| H.264 | `avc1` | `avc1.` | `avcC` record |
| HEVC | `hvc1`, `hev1` | `hvc1.`, `hev1.` | `hvcC` record |
| AV1 | `av01` | `av01.` | `av1C` record |
| VP9 | `vp09` | `vp09.` | none (WebCodecs defines no description) |
| AAC-LC | `mp4a` | `mp4a.40.` | AudioSpecificConfig |
| Opus | `Opus`, `opus` | `opus` | OpusHead |

Frame marking and group starts come from the video bitstream, not the container
sync flag. Unsupported codecs, encrypted
input, non-identity edit lists, mixed initial progressive samples plus fragments,
negative presentation timestamps, in-band configuration changes, layered or
multi-picture samples fail
explicitly. `--stream-per-object`, `--coalesce-cmaf-chunks`, drafts earlier than 18 (such as
`--draft 16`), and the libmoq backend are incompatible with this LOC profile.

The same flags select LOC for live stdin, SRT, and DASH ingest. Live MP4/DASH
must start with an initialization segment whose sample tables are empty. SRT
preserves its original 90 kHz PTS/DTS, including A/V offsets; matching repeated
SPS/PPS are stripped from its converted samples, while changed parameters fail.
SRT carries H.264, HEVC and AAC-LC only (MPEG-TS has no standard mapping for
AV1, VP9 or Opus, so those streams are not published); it requires one AVC or
HEVC access unit per PES and one AAC raw data block per ADTS frame. AAC
configuration changes and detected multi-picture samples fail.
Video uses one-sample lookahead to determine decode duration. At shutdown, the
last sample reuses the last measured decode interval for scheduling; a lone
sample with no measured interval fails. Missing or regressing PES clocks fail
instead of rebasing the source timeline.

Inspection output contains raw `*_media.loc` samples, `*_config.bin` codec
extradata, and `*_properties.json` sidecars. Sidecars include the encoded property
block and scheduling metadata; these inspection files are not a standalone LOC
container and cannot be fed directly to ffprobe.

The reference Playa branch currently implements older LOC-01 property IDs.
LOCMAF support in a player or relay does not imply LOC-05 playback support. See
[LOC tests](testing.md#loc-05-tests) for the independent decoder check.

## Use Standard Input

Stream input over stdin instead of reading it from a file path:

```bash
cat sample.mp4 | ./build/openmoq-publisher --input - --dump-plan
```

Inspect an ffmpeg-produced fragmented stream without writing an intermediate file:

```bash
ffmpeg -i input.mp4 \
  -map 0:v -map 0:a \
  -c:v copy \
  -c:a copy \
  -movflags +frag_keyframe+empty_moov+default_base_moof+separate_moof \
  -f mp4 - | ./build/openmoq-publisher --input - --draft 16 --dump-plan
```

## Publish to a Relay

For file input, the default `--forward 0` mode announces the namespace and
waits for the relay to send `SUBSCRIBE` requests for catalog and media tracks:

```bash
OPENMOQ_PICOQUIC_TRACE=1 ./build/openmoq-publisher \
  --input sample.mp4 \
  --endpoint moqt://relay.example.com:443/moq \
  --namespace interop \
  --forward 0 \
  --timeout 10 \
  --paced
```

The catalog is generated and available for subscription without
`--publish-catalog`. Add that option only when you want a proactive catalog
`PUBLISH` and the relay accepts it. `--forward 1` proactively publishes both
catalog and media tracks, subject to the relay's forwarding permission.

If a relay accepts the namespace but rejects `PUBLISH` as unsupported, keep
`--forward 0` and omit `--publish-catalog`; the subscriber must request the
catalog and media tracks before `--timeout` expires. The publisher does not
automatically switch modes after a rejection. See the [mode table and rejection
troubleshooting](relay-interop.md#choose-a-file-publishing-mode).

## Identify the Publisher in SETUP

Every draft says an endpoint SHOULD send a MOQT_IMPLEMENTATION Setup Option so a
relay operator can tell which implementation and version they are talking to
(draft 23 section 9.1.5). The publisher leaves it out by default, because the
value can fingerprint an endpoint. Add `--moq-impl-id` to send
`openmoq-publisher/<version>` in SETUP:

```bash
./build/openmoq-publisher \
  --input sample.mp4 \
  --endpoint moqt://relay.example.com:443/moq \
  --namespace interop \
  --moq-impl-id
```

It works with every `--draft`, on native QUIC and WebTransport. The API
equivalent is `PublisherConfig::moq_impl_id`.

## Other Publishing Options

- `--preannounce-tracks` sends a `PUBLISH` for each track immediately after
  `PUBLISH_NAMESPACE`, before any subscriber exists. It is off by default
  because some relays are disturbed by an early `PUBLISH`, while others only
  accept tracks that way and never forward a `SUBSCRIBE`. The libmoq backend
  ignores it without `--forward 1`, with a warning, because it cannot send a
  paused `PUBLISH`. The native backend, on drafts 18 and
  later with `--forward 0`, sends the `PUBLISH` paused (`FORWARD` 0, or
  `PAUSED` 1 on draft 23) and sends each track once the relay resumes it with
  `REQUEST_UPDATE`. `--forward 1` already publishes tracks proactively.
- `--vod` marks the catalog as VOD (`isLive` false, no `generatedAt`). This
  publisher is live, or simulating live, unless told otherwise; VOD is never
  inferred from the input.
- `--catalog-republish-interval <seconds>` republishes the catalog at that
  interval so it does not fall out of a relay cache. The default 0 disables
  republication.
- `--fetch-retention-groups <N>` keeps the last N complete Groups of each
  media track, so that the publisher can answer FETCH for them, for example
  from a relay that missed an Object. LL-DASH ingest (`--live-source dash`) on
  `--draft 18` only. Without it, every media FETCH is declined with
  `NOT_SUPPORTED`.
- `--version` (or `-V`) prints the version and commit and exits; `--help` (or
  `-h`) prints the usage.

## Endpoint Failover and Retries

Repeat `--endpoint` to provide relay targets in preference order. `--retry N`
allows `N` retries of the current endpoint after its initial attempt, with a
one-second pause before each retry. The default is `--retry 0`, so each endpoint
is attempted once before the publisher advances or exits. A live session that
ends on a closed connection is retried too, including one the publisher closed
with PROTOCOL_VIOLATION after a request it could not decode; for stdin and SRT
input the retry continues above the Group IDs already sent.

```bash
OPENMOQ_PICOQUIC_TRACE=1 ./build/openmoq-publisher \
  --input sample.mp4 \
  --endpoint moqt://primary.example.com:443/moq \
  --endpoint moqt://backup.example.com:443/moq \
  --retry 2 \
  --namespace interop \
  --forward 0 \
  --timeout 10 \
  --paced
```

In this example the publisher makes at most three attempts per endpoint. A
retryable connection or transport failure consumes the current endpoint's retry
budget. A relay rejection that cannot improve by reconnecting, such as rejecting
the namespace or track, advances immediately to the next endpoint. Invalid input,
other fatal local failures, and cancellation stop the sequence. Exhausting the
last endpoint returns the final failure.

`--url` still describes one endpoint and remains mutually exclusive with
`--endpoint`; it can be combined with `--retry` for same-endpoint retries. Global
connection options such as `--transport`, `--alpn`, `--sni`, `--ca`, and
`--insecure` apply to every configured endpoint. Consequently, use endpoints
that share those settings. Every endpoint used with WebTransport must include an
explicit path.

`--quic-idle-timeout <ms>` sets the QUIC idle timeout, from 1000 to 600000
milliseconds. picoquic also uses it as the handshake timeout and derives the
keepalive from it (half the value), so a lower value notices a vanished relay
sooner but fails slow handshakes. Without it picoquic's 30 s default and a 5 s
raw QUIC keepalive apply.

`--cc-algo <name>` chooses the QUIC congestion controller: `newreno`, `cubic`,
`dcubic`, `fast`, `bbr`, `bbr1`, `prague` or `c4`. Without it the connection uses
picoquic's library default, `newreno`. The libmoq backend does not support it.

`--cert` and `--key` are accepted and stored in the TLS configuration, but the CLI
does not use them yet: there is no client-certificate authentication. Server
verification uses `--ca`, `--insecure`, and `--sni` as described in
[relay-interop.md](relay-interop.md).

An `--endpoint` scheme does not choose the transport. `https://host:port/path`
only supplies the path, so pass `--transport webtransport` to publish over
WebTransport; without it the publisher connects over raw QUIC. `--url` is
different, since its URL carries the connection type.

File input is materialized before publication and can be reused for every
attempt. DASH live ingest keeps a bounded replay window, republishes the retained
catalog, and resumes from the newest retained video group boundary when a new
session starts. Stdin and SRT start a fresh publish attempt against the current
source; an upstream live producer must remain available and provide the
initialization/keyframe data needed by the replacement session.

The CLI reports `endpoint_attempt`, `endpoint_retry`, `endpoint_failover`, and
`endpoints_exhausted` records on standard error. `--print-msf-urls` prints one
catalog URL for each configured endpoint in the same order.

Transport-oriented CLI flags:

```bash
./build/openmoq-publisher \
  --input sample.mp4 \
  --endpoint localhost:4433 \
  --namespace media \
  --forward 0 \
  --timeout 3 \
  --paced \
  --insecure
```

The same CLI accepts stdin for transport publishing:

```bash
cat sample.mp4 | ./build/openmoq-publisher \
  --input - \
  --endpoint localhost:4433 \
  --namespace media \
  --forward 0 \
  --timeout 3 \
  --paced \
  --insecure
```

### Restarting a live publisher

A live publisher numbers its Group IDs from 0. When it restarts and publishes the same namespace and track names again, the new groups reuse Group IDs from the previous run, so two different objects share one Location. MoqTransport section 2.5 suggests choosing an initial Group ID larger than every group used before, for example from the current time:

```bash
ffmpeg ... -f mp4 pipe:1 | ./build/openmoq-publisher \
  --input - \
  --endpoint localhost:4433 \
  --namespace media \
  --forward 1 \
  --initial-group-id time
```

`time` is read once at startup as milliseconds since the Unix epoch. This keeps the new Group IDs above the previous run's if that run published fewer groups than the milliseconds that passed between its start and the restart, and the system clock did not step backwards. `--initial-group-id N` sets an explicit start (at most 2^62-1). The option works with `--input -`, `--live-source srt`, and `--live-source dash`, numbers both media and catalog groups, and is rejected for file input. It is not supported by the libmoq publishing backend, which numbers Group IDs itself.

## SRT Live Ingest

The SRT ingest path receives MPEG-TS from one or more configured SRT sources, discovers the selected MPEG-TS program, converts the elementary streams to CMAF objects, and publishes them to the relay. Each entry can use SRT `caller` mode to connect to an existing listener, or `listener` mode to bind the configured host and port and accept one incoming source.

Create `/tmp/srt_callers.json`:

```json
{
  "srt_callers": [
    {
      "id": "cam1",
      "srt": {
        "mode": "caller",
        "host": "127.0.0.1",
        "port": 9000,
        "latency_ms": 120
      },
      "mpegts": {
        "auto_detect_program": true,
        "program_number": null,
        "video_pid": null,
        "audio_pid": null
      },
      "cmaf": {
        "fragment_on_keyframe": true,
        "empty_moov": true,
        "default_base_moof": true,
        "separate_moof_per_track": true,
        "target_fragment_duration_ms": 1000
      }
    }
  ]
}
```

In the first terminal, start an FFmpeg listener that sends MPEG-TS when the SRT caller connects:

```bash
ffmpeg -hide_banner -stream_loop -1 -re \
  -i input.mp4 \
  -map 0:v:0 -map 0:a:0 \
  -c:v libx264 -preset veryfast -r 30 -g 60 -keyint_min 60 -sc_threshold 0 -bf 0 \
  -c:a aac -b:a 160k -ar 48000 -ac 2 \
  -f mpegts "srt://0.0.0.0:9000?mode=listener&pkt_size=1316"
```

In the second terminal, start the publisher:

```bash
./build/openmoq-publisher \
  --live-source srt \
  --srt-config /tmp/srt_callers.json \
  --endpoint 127.0.0.1:4443 \
  --transport raw \
  --namespace live \
  --draft 16 \
  --timeout 120 \
  --forward 0
```

The `mpegts` object can either auto-detect the first program or pin `program_number`, `video_pid`, and `audio_pid`. The `cmaf` object controls keyframe fragmentation and generated CMAF layout. For listener mode, set `srt.mode` to `listener` and use a bind address such as `0.0.0.0`; the listener accepts one connection for that entry. Use `--forward 1` for an immediate relay smoke test, or keep `--forward 0` to wait for subscriber interest. SRT ingest requires a build in which libsrt was detected; see [build.md](build.md) and [srt-ingest-technical-note.md](srt-ingest-technical-note.md).

## CTE LL-DASH Live Ingest

Start an HTTP/1.1 CMAF ingest endpoint and publish the resulting live objects to a MoQ relay:

```bash
./build/openmoq-publisher \
  --live-source dash \
  --dash-listen 0.0.0.0:8080 \
  --dash-path /ingest \
  --endpoint https://127.0.0.1:4433/moq \
  --transport webtransport \
  --namespace live \
  --draft 18 \
  --publish-catalog \
  --forward 1 \
  --insecure
```

Each concurrent path below `--dash-path` is accepted independently:

```bash
curl -X PUT \
  -H 'Transfer-Encoding: chunked' \
  -H 'Content-Type: video/iso.segment' \
  --data-binary @live-video.cmaf \
  http://127.0.0.1:8080/ingest/video
```

The server accepts `PUT` or `POST` requests with HTTP/1.1 chunked transfer encoding or a `Content-Length` body, so fixed-length pushes such as livesim2's init segments work without chunking. Every representation path under the prefix keeps its own MP4 parser state, so independent representations can send init segments and media fragments on separate request paths. A final path segment with a file extension is grouped by its directory, so `/ingest/video/init.cmfv` and `/ingest/video/1.cmfv` share the `/ingest/video` representation. Track names in the MoQ catalog are prefixed with the final path component; for example, `/ingest/video0` becomes track names such as `video0_vide_1`.

FFmpeg DASH output can push directly to the ingest endpoint:

```bash
ffmpeg -re \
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

For FFmpeg DASH input, the ingest adapter expands `tfhd` sample defaults into
the outgoing `trun` entries before publishing CMAF objects. Video keyframes
start shared media groups, and audio objects join the active video group;
media received before the first video keyframe is discarded. This keeps the
representations independently addressable while preserving aligned render
groups for downstream playback.

Useful DASH ingest flags:

- `--dash-listen <host:port>` chooses the local HTTP listener address
- `--dash-path <prefix>` limits accepted request paths to that prefix
- `--dash-queue-depth <count>` controls how many pending live objects are retained when publishers run ahead of subscribers
- `--forward 1` forwards media objects immediately after publishing to the relay; if the relay answers `PUBLISH_OK` with forward=0, the publisher waits for the relay to switch the track on (see [Relay interop](relay-interop.md))
- `--forward 0` waits for subscriber interest before media is sent

When `--forward 0` is used, `connection_id=` confirms that the transport connection and MOQT setup completed. It is printed before namespace acceptance and does not indicate subscriber interest. The publisher completes the draft-specific namespace and track signaling, then withholds media until the relay forwards a subscription for a catalog or media track. Draft 16 carries that interest on the control stream; draft 18 uses a bidirectional request stream, which may deliver the request in multiple reads. The publisher reassembles a draft-18 request and sends `SUBSCRIBE_OK` on the same request stream.

`--timeout` bounds the initial wait for subscriber interest. Reaching the timeout with no subscription is an idle, successful exit rather than a transport failure. Use `--forward 1` for a smoke test that should send objects without waiting for a subscriber. Set `OPENMOQ_PICOQUIC_TRACE=1` when diagnosing whether the relay accepted the namespace and delivered the subscriber request.

The DASH ingest listener is currently supported on Unix-like platforms. Windows builds compile the CLI but report DASH ingest server startup as unsupported. The listener and live stdin reader use bounded polling so shutdown does not hang on idle input; see [macos-accept-shutdown-quirk.txt](macos-accept-shutdown-quirk.txt) for the macOS listener details.

On SIGTERM or SIGINT the publisher closes its connection with NO_ERROR, so the relay releases the session at once instead of waiting out its idle timeout, and exits with status 143 (SIGTERM) or 130 (SIGINT). It does not end the broadcast, so a supervisor restart can carry on publishing the same tracks. If the close takes longer than 2 seconds, or a second signal arrives, the publisher exits without waiting.

## CAT4MoQ authorization

The main CLI accepts an externally issued CWT credential for setup and all
publishing requests, including catalog and initialization tracks:

```bash
./build/openmoq-publisher --input sample.mp4 \
  --endpoint relay.example:4433 --namespace live/demo \
  --auth-profile moqx-compat --auth-token-file /tmp/publish-token.cwt
```

Choose a profile that matches the issuer and relay:

| Profile | Token type | Use |
| --- | --- | --- |
| `c4m-01` (default) | 1 | Published C4M-01 credentials and claims; Red5's `cose` profile; JWT DPoP proofs |
| `c4m-02` | 1 | C4M draft 02 credentials (moqx `moqx-issuer`); COSE DPoP proofs |
| `moqx-compat` | 16 | Current moqx/Catapult credentials; also Red5's `moqx` profile |
| `red5-cose-compat` | 16 by default | Red5 COSE credentials for relays pinned to `auth.cat.token.type=16` |

`--auth-token-type <uint>` overrides the type only with an explicit compatibility
profile. Selecting a profile preserves the signed bytes; it does not translate
claims or retry with a weaker profile after rejection. Current compatibility
profiles do not establish C4M-01 compliance.

Files contain raw CWT bytes, `base64:<standard padded base64>`, or
`hex:<hexadecimal bytes>`. Prefixes are required for text encodings. Outer
whitespace after the prefix is accepted; raw bytes are preserved. Files are
limited to 65,536 bytes and decoded credentials to 16,384 bytes. Empty,
malformed, oversized, or unreadable files fail before connecting.

Use `--auth-setup-token-file` and `--auth-action-token-file` for distinct grants;
either can be supplied independently. These flags conflict with
`--auth-token-file`. An MSF `--url` containing `&c4m=<base64>` applies its
decoded credential to both roles and conflicts with all credential file flags.
Standard padded base64 and the base64url extension (padded or unpadded) are
accepted; mixed alphabets are rejected.
Duplicate authorization flags are errors. `--print-msf-urls` omits the `c4m`
credential. `--auth-dpop-key-file <pem>` (P-256 private key) signs a DPoP proof
for a `cnf`-bound credential on every SETUP and request, sent as a second
AUTHORIZATION TOKEN parameter of type `--auth-dpop-token-type` (default 17); it
requires a credential to bind to. With `--auth-profile c4m-02` the proof is the draft 02 COSE_Sign1 form (`ath` is the SHA-256 of the credential sent); otherwise it is the draft 01 JWT. See `examples/auth/README.md` for the proof
format and how to obtain the thumbprint the issuer needs. Every explicitly configured failover endpoint receives the same
configured credentials, so all endpoints must be intended credential recipients.

Authorization applies to file, stdin, SRT, and DASH publishing on the native
MoqtSession backend. The libmoq backend carries credentials on drafts 16 and 18
when moq5 provides `MOQ_SERVICE_AUTH_API_VERSION >= 1`; older dependencies and
libmoq draft 22 reject configured authorization before connecting. Drafts 21
and 23 use the native backend even in libmoq builds. See the
[CAT4MoQ design](cat4moq-design.md#backend-and-interoperability-boundaries)
for backend and validation limits.

### Auth example

Build the CAT4MOQ auth example when testing a relay that requires MoQ authorization tokens:

```bash
cmake -S . -B build -DOPENMOQ_BUILD_EXAMPLES=ON -DOPENMOQ_USE_LIBMOQ_PUBLISHER=OFF
cmake --build build --target openmoq-publisher-auth-example
```

Run it with a token file:

```bash
CAT4MOQ_TOKEN_FILE=/tmp/publish-token.cwt \
CAT4MOQ_ENDPOINT='https://127.0.0.1:4433/moq-relay' CAT4MOQ_INSECURE=1 \
./examples/auth/run-cat4moq-auth-example.sh
```

Or run it with moqx as the Catapult/CAT4MOQ issuer command:

```bash
CATAPULT_CAT4MOQ_COMMAND='../moqx/build/default/moqx-issuer --config /tmp/moqx-auth.yaml --auth-service live --auth-key-id cat-dev --auth-actions client_setup,publish_namespace,publish --auth-namespace {namespace} --auth-track {track}' \
CAT4MOQ_ENDPOINT='https://127.0.0.1:4433/moq-relay' CAT4MOQ_INSECURE=1 \
./examples/auth/run-cat4moq-auth-example.sh
```

See [examples/auth/README.md](../examples/auth/README.md) for the moqx auth
config, token generation, relay connection, and focused-test workflow.

## Output Notes

- default output includes the `catalog` object plus media objects
- `--msf-timeline` additionally creates a `timeline` media timeline track and metadata object
- With `--paced` (and not `--vod` or `--loop`) a timeline track grows with the media: timeline groups of about 10 s, an independent object first and incremental objects after it, each sent after the media it describes
- `--msf-timeline` also works with `--live-source dash`, stdin and SRT live input
- `--msf-timeline-per-track` (implies `--msf-timeline`) creates one `timeline_<track>` media timeline track per media track instead, each depending on and listing the Locations of that track only; use it when a player seeks by applying a timeline entry to the track it depends on
- `--msf-version 01|02` selects the catalog draft: `02` (default) writes a `draft-ietf-moq-msf-02` catalog
  (`"version":"draft-02"`) and `01` the earlier `"version":"1"` form; see
  [protocol-mapping](protocol-mapping.md#msf-catalog) for the differences. The libmoq publishing backend
  follows it with a moq5 whose sender has `catalog_revision`; with an older moq5 it writes MSF-01 and logs
  once that `--msf-version` does not apply
- `--sap` additionally creates `*_sap` metadata tracks and objects
- default packaging emits lower-latency split MOQT objects per group when chunk/sample boundaries are available
- `--coalesce-cmaf-chunks` restores one media object per group for CMAF; it is rejected with LOCMAF
- draft-16 defaults to ALPN `moqt-16`
- draft-18 defaults to ALPN `moqt-18`
- drafts 21, 22, and 23 default to ALPN `moqt-21`, `moqt-22`, and `moqt-23`
- drafts 14, 17, and 19 are retained as local text or implementation-history references but are not selectable in the main CLI
- `--alpn` overrides the draft default when targeting a specific relay
