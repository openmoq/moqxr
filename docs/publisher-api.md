# Publisher API Guide

This guide shows how to embed `moqxr` in an application using the C++ API in `openmoq/publisher/publisher_api.h`.

## 1. Include the API

```cpp
#include "openmoq/publisher/publisher_api.h"
```

Key types:

- `openmoq::publisher::PublisherConfig`
- `openmoq::publisher::Publisher`
- `openmoq::publisher::PreparedPublish`
- `openmoq::publisher::cat4moq::AuthorizationConfig`

## 2. Link the Library

The local build and release archives provide the public headers under `include/openmoq/publisher` and a static publisher library:

- Linux/macOS: `libopenmoq_publisher.a`
- Windows: `openmoq_publisher.lib`

If your project includes this repository with CMake, link the `openmoq_publisher_lib` target so CMake carries the include path, C++20 requirement, and transport dependencies:

```cmake
add_subdirectory(path/to/moqxr)
target_link_libraries(your_app PRIVATE openmoq_publisher_lib)
```

If you link the raw archive from a release package, add the package `include/` directory to your include path and link the same transport dependencies used to build the archive. Builds with picoquic transport support require picoquic, picotls, OpenSSL, and platform socket libraries in addition to the publisher archive.

## 3. Configure the Publisher

Create a `PublisherConfig` once and pass it to `Publisher`.

```cpp
#include "openmoq/publisher/publisher_api.h"

openmoq::publisher::PublisherConfig config;
config.draft_version = openmoq::publisher::DraftVersion::kDraft22;
config.track_namespace = "media";
config.forward = false;
config.publish_catalog = false;
config.include_sap = false;
config.include_msf_timeline = false;
config.split_cmaf_chunks = true;
config.paced = false;
config.loop = false;
config.subscriber_timeout = std::chrono::seconds(30);
config.await_subscriber_indefinitely = false;

openmoq::publisher::Publisher publisher(config);
```

`DraftVersion::kDraft22` is the default. The CLI accepts drafts 16, 18, 21, 22,
and 23; the enum also keeps `kDraft14` and `kDraft17` for the API and the
MSFTS example.

Other `PublisherConfig` fields, all off or empty by default:

- `preannounce_tracks`: send a `PUBLISH` for each track right after
  `PUBLISH_NAMESPACE`, before any subscriber exists (CLI: `--preannounce-tracks`).
- `moq_impl_id`: send the `MOQT_IMPLEMENTATION` Setup Option
  (`openmoq-publisher/<version>`) (CLI: `--moq-impl-id`).
- `vod`: mark the catalog as VOD rather than live (CLI: `--vod`). VOD is never
  inferred from the input.
- `catalog_republish_interval`: republish the catalog this often so it does not
  fall out of a relay cache; zero disables it (CLI: `--catalog-republish-interval`).
- `fetch_retention`: keep recent media Objects to answer FETCH, as a number of
  complete Groups (`groups`), with `max_bytes` (default 64 MiB) as the bound
  across the session's media tracks. Off by default. Applies to
  `publish_live_objects()` on draft 18 only; the other publish paths and the
  libmoq backend refuse it (CLI: `--fetch-retention-groups`).
- `drm_systems`: a list of `DrmSystemConfig` entries that supply deployment
  fields (`la_url`, `cert_url`, `robustness`) for DRM systems found in the media
  (CLI: `--drm-config`).
- `video_alt_group`: give every video track of live stdin input this `altGroup`
  (CLI: `--video-alt-group`).
- `publisher_priorities`: a `PublisherPriorities` value (`audio`, `video`,
  `catalog`, `other`, each 0-255, default 128) sent as each track's
  `DEFAULT_PUBLISHER_PRIORITY` on draft 18 and later; unset sends nothing
  (CLI: `--publisher-priority`). See the README section "Track priorities".
- `libmoq_backend`: QUIC stack for the libmoq publish route (`kAuto`, `kPicoquic`,
  `kMvfst`, `kMsquic`) (CLI: `--libmoq-backend`).

### Optional LOC packaging

```cpp
config.media_packaging = openmoq::publisher::MediaPackaging::kLoc;
config.draft_version = openmoq::publisher::DraftVersion::kDraft18;
```

The native backend extracts one clear sample (H.264, HEVC, AV1, VP9, AAC-LC or
Opus) per object and supplies LOC-05 properties. For already encoded objects, declare `LivePackaging::kLoc`,
provide codec extradata in `LiveTrack::init_data`, and fill
`LiveObject::properties` with typed `ObjectProperty` entries. Even IDs hold
`uint64_t`; odd IDs hold byte vectors. Supply Timestamp (16) and nonzero
Timescale (8), and keep subgroup zero. Codec String (17) is optional; when
supplied it must match `LiveTrack::codec`. Callers own sample/config correctness
and GOP boundaries; begin each video group with an independent frame at object
zero. The generated catalog carries codec configuration. Source-owned catalogs
and libmoq LOC publishing are rejected. See [constraints](quickstart.md#opt-in-to-loc).

### Optional LOCMAF packaging

`PublisherConfig::media_packaging` defaults to `MediaPackaging::kCmaf`.
Choose LOCMAF before constructing the publisher or calling `set_config()`:

```cpp
using namespace openmoq::publisher;
PublisherConfig config;
config.media_packaging = MediaPackaging::kLocmaf;
Publisher publisher(config);
```

This converts prepared file/stream input and incremental stdin/SRT input on
the default backend. Keep `split_cmaf_chunks = true` and
`live_stream_per_object = false`; incompatible configurations are rejected.
Batch preparation may retain an ineligible track as CMAF, so inspect the
prepared plan's track packaging rather than assuming every track converted.
See [LOCMAF constraints](quickstart.md#opt-in-to-locmaf).

`PublisherConfig::locmaf_version` selects the LOCMAF packaging version:
`LocmafVersion::k03` (the default) or `LocmafVersion::k04`, which requires
`msf_version = MsfVersion::k02`. For DASH ingest set
`LiveDashIngestConfig::locmaf_version` as well; the CLI sets both from
`--locmaf-version`.

For CTE DASH ingest, also set
`LiveDashIngestConfig::media_packaging = MediaPackaging::kLocmaf` on the ingest
server, or pass `MediaPackaging::kLocmaf` as the second constructor argument
to `LiveDashIngestSession`. That producer performs the conversion before
handing objects to `publish_live_objects()`. The CLI configures both sides
when `--packaging locmaf` is selected.

## 4. Optional CAT4MOQ Authorization

Applications configure externally issued credentials at the public API layer.
The native publisher carries them on setup, namespace, and track publication
requests. The managed libmoq backend carries credentials with moq5's
`MOQ_SERVICE_AUTH_API_VERSION >= 1`, using owned endpoint and sender sources.
Older dependencies reject configured authorization before connecting. See the
[CAT4MoQ design](cat4moq-design.md#backend-and-interoperability-boundaries)
for supported backends and validation limits.

New applications should use structured credentials with an explicit profile:

```cpp
using namespace openmoq::publisher;
PublisherConfig config;
config.authorization.setup_credential = cat4moq::Credential{
    .cwt = setup_cwt,
    .profile = cat4moq::Profile::kMoqxCompat,
};
config.authorization.action_credential = cat4moq::Credential{
    .cwt = publish_cwt,
    .profile = cat4moq::Profile::kMoqxCompat,
};
```

`kC4m01` is the API default and sends token type 1. `kC4m02` also sends type 1 and
selects draft-ietf-moq-c4m-02 behavior for DPoP (below). `kMoqxCompat` sends
type 16 for current moqx and Red5's `moqx` profile. `kRed5CoseCompat` sends
Red5 `cose` credentials as type 16, for Red5 relays pinned to
`auth.cat.token.type=16`. A compatibility credential may override `token_type`
to match an explicitly configured receiver. Profile selection does not
transcode or re-sign CWTs. moqx's scope format differs from C4M-01, and
selecting `kC4m01` does not upgrade a receiver. Red5's `cose` profile follows
C4M-01 (token type 1, claim labels 327/328), and `kC4m01` works against it on
Red5's default configuration, including DPoP proofs, over raw QUIC and
WebTransport (verified September 23, 2026 against red5-moq-relay `52ae16e`).
See the [design](cat4moq-design.md).

For per-resource credentials, set `authorization.credential_provider` to a
callable accepting `const cat4moq::Resource&` and returning a `Credential`.
The resource contains the action, the wire namespace components and an
optional track name. The provider selects credentials for emitted namespace
and PUBLISH requests; it is not a local media access-control filter.
Subscribe-driven responses have no publisher credential field, so the relay
must already hold the applicable grant from setup or namespace publication.
The provider handles actions only; setup uses the static
setup credential. It must cover catalog and initialization tracks as well as
media. Throwing rejects the operation with a sanitized authorization error;
there is no fallback to a static credential or anonymous publishing. Callbacks
must return promptly and manage any shared state safely.

For CAT tokens bound to a key through `cnf.jkt`, set
`authorization.dpop_signer = cat4moq::DpopSigner::from_pem(pem)` with the
P-256 private key. The session then sends a DPoP proof
(draft-ietf-moq-c4m-01 section 3) as a second AUTHORIZATION TOKEN parameter
next to the credential on SETUP and on every request it authorizes. Each proof
is a fresh ES256 JWT naming the action, namespace and track. Proofs use token
type 17 by default (`DpopSigner::token_type`). `from_pem` throws
`cat4moq::AuthorizationError` for anything other than a P-256 key. The CLI
equivalents are `--auth-dpop-key-file` and `--auth-dpop-token-type`.

Both backends sign each proof when the message it accompanies is sent: the
native session per message, and the libmoq backend when libmoq selects
credentials for the connection's SETUP, for PUBLISH_NAMESPACE and for each
PUBLISH (catalog included). A proof is never reused across requests or
connections. The libmoq backend needs moq5's `MOQ_SERVICE_AUTH_API_VERSION >= 1`
for any CAT4MoQ authorization; against older moq5 it refuses configured
credentials before connecting.

When the credential's profile is `kC4m02`, the proof is instead the draft-02
section 4.2 form: a tagged COSE_Sign1 (ES256, `typ` `dpop-proof+cwt`, the public
COSE_Key in `kccs`) whose claims are `iat`, `cti`, `actx` (type `moqt`, action,
namespace fields, track name) and `ath`, the SHA-256 of the CWT sent beside it.
Bind the token with `cnf` `ckt`; `DpopSigner::cose_thumbprint_hex()` gives the
value. The `actx` and `ath` labels (-65539, -65540) and proof token type 17 are
the provisional values moqx uses, since the draft assigns none. SETUP is action
1 and `Action::kSubscribeTracks` is action 9. Resolve a credential and its proof
together with `cat4moq::resolve_authorization_and_proof` so a provider that mints
a token per call cannot leave `ath` bound to a different token. Proofs built
from preencoded tokens (no profile) stay in the JWT form.

Legacy preencoded wrappers remain available for existing applications:

```cpp
#include "openmoq/publisher/cat4moq.h"
#include "openmoq/publisher/publisher_api.h"

std::vector<std::uint8_t> setup_cwt = read_setup_token();
std::vector<std::uint8_t> publish_cwt = read_publish_token();

openmoq::publisher::PublisherConfig config;
config.authorization.setup_token =
    openmoq::publisher::cat4moq::wrap_cat_token(setup_cwt);
config.authorization.action_token =
    openmoq::publisher::cat4moq::wrap_cat_token(publish_cwt);
```

`setup_token` is carried on the session setup message. `action_token` is carried on publisher action requests such as namespace publish and track publish. Leave either field empty when that part of the relay policy does not require a token.

Helper wrappers:

- `wrap_cat_token(...)`: retains the historical type-16 compatibility wrapper;
  it does not select C4M-01.
- `wrap_out_of_band_token(...)`: wraps raw private token bytes with the out-of-band token type.
- `AuthorizationToken`: stores the encoded authorization-token value sent on the wire.
- `AuthorizationConfig`: groups setup-level and action-level tokens for `PublisherConfig`.

The runnable example in [examples/auth](../examples/auth/README.md) shows file-based tokens, Catapult command integration, and a deterministic `publish_live_objects(...)` flow against a moqx relay.

## 5. Prepare Media Once (Batch Mode)

For file or buffered stream workflows, prepare media first:

```cpp
auto prepared = publisher.prepare_file("sample.mp4");
```

or:

```cpp
std::ifstream input("sample.mp4", std::ios::binary);
auto prepared = publisher.prepare_stream(input, "sample.mp4");
```

`PreparedPublish` contains:

- `input_bytes`: original MP4 bytes
- `plan`: publish plan generated from those bytes

This is useful for larger apps that want to:

- inspect/approve plan output before publish
- store plan state
- publish the same prepared asset to multiple endpoints

## 6. Optional: Inspect or Emit the Plan

Render the plan for logging/debug:

```cpp
std::string plan_text = publisher.render_plan(prepared);
```

Emit generated catalog and media objects to disk:

```cpp
publisher.emit_objects(prepared, "out");
```

## 7. Configure Endpoint and TLS

Build `EndpointConfig` and optional `TlsConfig`.

### Raw QUIC example

```cpp
openmoq::publisher::transport::EndpointConfig endpoint;
endpoint.transport = openmoq::publisher::transport::TransportKind::kRawQuic;
endpoint.host = "relay.example.com";
endpoint.port = 4433;
```

### WebTransport example

```cpp
openmoq::publisher::transport::EndpointConfig endpoint;
endpoint.transport = openmoq::publisher::transport::TransportKind::kWebTransport;
endpoint.host = "relay.example.com";
endpoint.port = 443;
endpoint.path = "/moq";
endpoint.path_explicit = true;
```

Set `endpoint.webtransport_allow_missing_reset_stream_at = true` to send the
WebTransport CONNECT even when the server omits the `reset_stream_at` transport
parameter (CLI: `--webtransport-allow-missing-reset-stream-at`; see
[WebTransport compliance](webtransport-compliance.md)).

Optional TLS controls:

```cpp
openmoq::publisher::transport::TlsConfig tls;
tls.insecure_skip_verify = false;
// tls.ca_path = "...";
// tls.certificate_path = "...";
// tls.private_key_path = "...";
```

## 8. Publish Prepared Content

Use prepared content plus endpoint:

```cpp
const auto status = publisher.publish(prepared, endpoint, tls);
if (!status.ok) {
    // status.message includes context such as:
    // "transport connect failed: ..."
    // "transport publish failed: ..."
} else {
    const auto disconnect_status = publisher.disconnect(0);
    if (!disconnect_status.ok) {
        // handle disconnect_status.message
    }
}
```

Convenience helpers:

- `publish_file(path, endpoint, tls)`
- `publish_stream(input, source_name, endpoint, tls)`

To end a live broadcast cleanly, call `end_broadcast(EndBroadcastMode::kConvertToVod)`
(final catalog marks every track not live and adds `trackDuration` where known) or
`end_broadcast(EndBroadcastMode::kTerminate)` (final catalog sets `isComplete` true
with an empty `tracks` array), then `PUBLISH_DONE` with status `Track Ended` is sent
for the requests the session still tracks (MSF section 11.3). It returns a failure
status when no session is active, and writes the final catalog only for a session
driven through `publish_live()`.

## 9. Live Input Publish (Incremental stdin/stream)

The default live path expects fragmented MP4, which matches ffmpeg/CMAF
pipelines:

```cpp
const auto status = publisher.publish_live(std::cin, endpoint, tls);
if (!status.ok) {
    // handle status.message
} else {
    const auto disconnect_status = publisher.disconnect(0);
    if (!disconnect_status.ok) {
        // handle disconnect_status.message
    }
}
```

`publish_live(...)` uses incremental parsing and live publish flow instead of buffering to EOF.

A live publisher numbers its Group IDs from 0, so a restarted process that
publishes the same tracks again reuses Group IDs from its previous run.
MoqTransport section 2.5 suggests starting a resumed track above every group
used before, for example from the current time. Set
`PublisherConfig::initial_group_id` to do that:

```cpp
config.initial_group_id = openmoq::publisher::time_based_initial_group_id();
```

`time_based_initial_group_id()` returns milliseconds since the Unix epoch. It
keeps the new Group IDs above the previous run's if that run published fewer
groups than the milliseconds that passed between its start and the restart,
and the system clock did not step backwards. `publish_live(...)` numbers the
live media groups and the catalog groups from this value on every draft; on
drafts 22 and 23 a GOAWAY migration still resumes above the groups the previous
session sent. To retry a failed live publish the same way, pass one
`LiveResumeState` to every `publish_live(ingest, stdin_input, endpoint, tls,
endpoint_alpn_overridden, &resume)` attempt on the same input: a retryable
failure records the unsent stdin bytes and the next media and catalog Group
IDs in it, the next attempt resumes from them, and a successful publish clears
it. The CLI does this for `--retry` and endpoint failover. The default is 0. A value above `kMaxGroupId` (2^62-1) makes the
`Publisher` constructor and `set_config` throw. `publish_live_objects(...)`
sends the Group IDs its source supplies (`LiveDashIngestConfig::initial_group_id`
sets them for the DASH ingest), and the libmoq backend refuses a non-zero value
because it numbers Group IDs itself.

## 10. Arbitrary Live Object Publish

Applications that already produce MoQ objects directly can bypass fragmented MP4
ingest with `publish_live_objects(...)`.

When the opt-in libmoq backend is selected, each `LiveTrack` must declare real
media metadata so the libmoq media sender can author the catalog and package
objects. Required: `media_type` and `codec`; video tracks add
`width`/`height`, audio tracks add `sample_rate`/`channel_count`. `packaging`
selects RAW vs CMAF object framing. `bitrate` is optional (a media-type default is
used when omitted).

`init_data` (codec/decoder configuration) is **optional** — supply it only when
the codec or container needs out-of-band decoder config: a CMAF init segment, or
codecs whose parameter sets are not carried in-band (H.264/HEVC SPS/PPS/VPS, AAC
AudioSpecificConfig, ...). A RAW track whose codec carries its parameters in-band
may omit it.

```cpp
std::vector<openmoq::publisher::LiveObject> objects = {
    {
        .track_name = "video",
        .group_id = 0,
        .object_id = 0,
        .media_time_us = 0,
        .payload = encoded_access_unit,
    },
};
std::size_t next = 0;

openmoq::publisher::LiveObjectSource source;
source.tracks = {
    openmoq::publisher::LiveTrack{
        .track_name = "video",
        .media_type = openmoq::publisher::LiveMediaType::kVideo,
        .packaging = openmoq::publisher::LivePackaging::kRaw,  // or kCmaf
        .codec = "av01",
        .init_data = decoder_config,   // SPS/PPS, AV1 config, CMAF init segment, ...
        .bitrate = 1500000,
        .width = 1280,
        .height = 720,
    },
};
source.next_object = [&]() -> std::optional<openmoq::publisher::LiveObject> {
    if (next >= objects.size()) {
        return std::nullopt;
    }
    return objects[next++];
};

const auto status = publisher.publish_live_objects(source, endpoint, tls);
```

Each `LiveObject` supplies the target track, group/object IDs, media timing, and
the payload bytes to send. `object_id == 0` starts a group (and is treated as a
sync point); `final_in_subgroup && subgroup_contains_group_largest` closes the
group.

With `fetch_retention` on, a source that had to drop an Object sets
`follows_loss` on the track's next one. The Groups that may lack the lost Object
and the older ones then leave the window, so FETCH never presents a Group with a
hole as complete. The LL-DASH ingest sets it itself. When a source ends a track
(`ends_track`), new FETCHes for it are declined, a FETCH already in progress is
completed, and then the track's retained Objects are freed.

### Already encoded LOCMAF objects

`publish_live_objects()` forwards caller-provided payloads; setting the global
packaging option does not convert arbitrary CMAF or RAW payloads. Declare an
already encoded track as `LivePackaging::kLocmaf`, supply valid LOCMAF objects
and matching catalog/initialization data through the source, and use subgroup
zero. The native session keeps the subgroup open across objects, overriding
`final_in_subgroup` for LOCMAF tracks. Callers own header state and recovery;
full headers on every object match the built-in producers' behavior. Callers
also signal the LOCMAF version in their catalog: `locmafVersion` for `0.3`,
`packagingMetadata` `version=0.4` for `0.4`.

LOCMAF sources reject `LiveCatalogMode::kSourceObject` and RAW media track
declarations. The libmoq backend rejects LOCMAF as well. Use file/stream
preparation, incremental `publish_live()`, or DASH ingest when the library
should perform the conversion and catalog construction.

### Caller-supplied catalogs

Set `LiveCatalogMode::kSourceObject` when the source must provide a catalog
whose format cannot be generated from `LiveTrack` media metadata:

```cpp
openmoq::publisher::LiveObjectSource source;
source.tracks = {
    openmoq::publisher::LiveTrack{.track_name = "catalog"},
    openmoq::publisher::LiveTrack{.track_name = "transport"},
};
source.next_object = next_catalog_then_media_object;
source.catalog_mode =
    openmoq::publisher::LiveCatalogMode::kSourceObject;
```

This mode requires exactly one track named `catalog`, at least one non-catalog
track, and a non-empty catalog as the first returned object. The Publisher uses
the `MoqtSession` object path for such a source even when the libmoq backend is
selected, because libmoq currently authors catalogs only for its RAW and CMAF
media packaging. The MSFTS example under `examples/msfts-publisher` uses this
mode for `"m2ts"` packaging and supplies packet-size, program/PID, PSI interval,
random-access, timestamp-mode, and Base64 PAT/PMT `initData` fields from its
local text draft.

**Demand gating (lazy relays).** When the libmoq backend is selected, the publish
path waits for at least one downstream media subscriber before producing media —
a lazy relay forwards a SUBSCRIBE only when a player subscribes. Until then
nothing is written (batch/objects/stdin do not consume their source; live SRT
drops fragments to stay bounded). If no subscriber appears within
`PublisherConfig::subscriber_timeout`, the call fails with
`timed out waiting for media subscriber` instead of hanging.

**Subscriber wait (`MoqtSession` backend).** By default, `publish_live_objects`
waits for its first media subscriber without reading its source. The wait ends after
`PublisherConfig::subscriber_timeout`, and the call returns success, unless
`PublisherConfig::await_subscriber_indefinitely` is set. With that setting, only
`disconnect()` or the end of the session ends the wait, and the publisher reads
the source meanwhile: it drops media Objects and keeps the latest catalog for
the first subscriber, so the source is never held back. The libmoq backend
refuses the setting, and the `publish_live` overloads (stdin, SRT) ignore it. The
publisher does not pace the Objects it drops, so a paced file source can reach
its end before the first subscriber arrives. `subscriber_timeout` also
bounds each request-stream read, so an unlimited wait no longer needs a huge
timeout. The deadline applies only before the first subscriber: when the last
subscriber leaves (UNSUBSCRIBE on draft 16, a cancelled request stream on
draft 18), the publisher ends that subscription, resets its open subgroup
streams with CANCELLED, keeps reading and dropping source Objects, answers a
later SUBSCRIBE, and returns when the source ends.

If the peer stops a stream (STOP_SENDING) or the publisher has reset it, the transport drops any write still queued for that stream instead of retrying it, so control responses on other streams are not held back behind it. The peer sees the stream terminated either way.

Calling `disconnect()` from another thread stops a running publish promptly
(batch, `publish_live_objects`, or live stdin/SRT); the driver loop breaks, the
connection is closed, and the call returns success. A stopped publish is not
retried and does not follow a GOAWAY migration. Real stdin is polled on POSIX,
so an idle input does not delay the stop; any other `std::istream` is observed
once its current blocking read returns.

> **Legacy note:** bare `LiveTrack{.track_name = ...}` entries with no media
> metadata (a generic "events"-style object track) are rejected on the normal
> libmoq-generated-catalog path. Inject a custom `TransportFactory` for generic
> legacy object tracks, or use `LiveCatalogMode::kSourceObject` only when the
> source genuinely supplies the required catalog object.

The fragmented MP4 `publish_live(...)` API remains the default live publishing
path for media ingest.

## 11. ALPN Override Behavior

By default, the API applies transport-appropriate ALPN:

- Raw QUIC + draft-14: `moq-00`
- Raw QUIC + draft-16: `moqt-16`
- Raw QUIC + draft-17: `moqt-17`
- Raw QUIC + draft-18: `moqt-18`
- Raw QUIC + draft-21: `moqt-21`
- Raw QUIC + draft-22: `moqt-22`
- Raw QUIC + draft-23: `moqt-23`
- WebTransport: `h3`

For WebTransport, the API sends the MoQ application protocol offer separately
from QUIC ALPN through `WT-Available-Protocols`: draft-16 offers `"moqt-16"`,
draft-17 offers `"moqt-17"`, draft-18 offers `"moqt-18"`, drafts 21, 22, and
23 offer `"moqt-21"`, `"moqt-22"`, and `"moqt-23"`, and draft-14 keeps
the legacy no-subprotocol behavior.  The quotes are part of the HTTP
Structured Fields syntax; Raw QUIC ALPN remains the unquoted token.

If your application already set endpoint ALPN and wants to keep it:

```cpp
const bool endpoint_alpn_overridden = true;
auto status = publisher.publish(prepared, endpoint, tls, endpoint_alpn_overridden);
```

The same override flag exists on:

- `publish_file(...)`
- `publish_stream(...)`
- `publish_live(...)`
- `publish_live_objects(...)`

## 12. Error Handling Pattern

All API publish calls return `TransportStatus`:

- `status.ok == true`: success
- `status.ok == false`: failure, inspect `status.message`
- `status.failure_kind` classifies a failure as `kRetryable`, `kEndpointPermanent`, `kFatal`, or `kCancelled`; a GOAWAY migration also sets `status.migration_uri` and `status.migration_timeout_ms`

Recommended pattern:

```cpp
auto status = publisher.publish_file("sample.mp4", endpoint, tls);
if (!status.ok) {
    // log status.message
    // map to app-level retry/backoff policy
} else {
    auto disconnect_status = publisher.disconnect(0);
    if (!disconnect_status.ok) {
        // log disconnect_status.message
    }
}
```

## 13. Integration Pattern for Larger Applications

For service-style integration:

1. Construct one `Publisher` per runtime configuration profile.
2. On ingest, call `prepare_file(...)` or `prepare_stream(...)`.
3. Store or inspect `PreparedPublish` metadata as needed.
4. Publish to one or more endpoints with `publish(...)`.
5. For continuous fragmented MP4 input, run `publish_live(...)` in a worker thread.
6. For direct object producers, provide a `LiveObjectSource` and call `publish_live_objects(...)`.
7. Use `TransportStatus` messages for metrics and retry decisions.

## 14. Publish Summary (`stats`)

The publisher API is blocking: `publish(...)`, `publish_file(...)`,
`publish_stream(...)`, and `publish_live(...)` run the session on the calling
thread. Because there is no built-in polling loop, stats are exposed as a
structured summary of the current or most recent publish operation rather than
as a live telemetry stream.

`stats()` is safe to call from a separate thread while a `publish*` call is
blocked; the counters update as objects are served. This is the supported
way for a GUI front-end to drive a "stats pane" — poll on a timer (e.g. once
per second) on the UI thread while the publish runs on a worker. The counters
are updated for every publish mode (`publish`, `publish_file`,
`publish_stream`, `publish_live`); earlier revisions only updated them for
`publish_live`, which made `stats()` appear to be unimplemented for batch
publishing.

```cpp
const auto stats = publisher.stats();
std::cout << "bytes=" << stats.bytes_published
          << " objects=" << stats.objects_published
          << " groups=" << stats.groups_published << "\n";
```

Fields of `PublisherStats`:

- `publishing_live`: whether the active session is in live-publish mode
- `bytes_published`: total payload bytes published in the current/last session
- `objects_published`: total objects published in the current/last session
- `groups_published`: total (track, group) units published in the current/last session
- `split_cmaf_chunks`: current packaging mode (`true` = split chunks, `false` = coalesced chunks)
- `include_sap`: whether SAP track/object packaging is enabled
- `include_msf_timeline`: whether MSF media timeline track/object packaging is enabled
- `transport`: `TransportKind::kRawQuic` or `TransportKind::kWebTransport`
- `host`, `port`, `path`: endpoint context for the current/last session
- `connection_id`: last known transport connection ID
- `namespace_accepted`: whether the relay has accepted the namespace in the current session. It turns true when the relay answers `PUBLISH_NAMESPACE` with `PUBLISH_NAMESPACE_OK` (`REQUEST_OK` from draft 16) and false again when the session ends or a new one starts (a draft-22 migration or a retry), so it follows the live session. A rejection leaves it false and sets `last_error`. On the libmoq backend it turns true when the media sender is ready. On drafts 14 and 16 `publish_live()` continues if the answer is late, and a late answer there is not recorded, so the flag stays false. Poll it with `stats()` from another thread
- `path_quality`: the latest reading of the current connection's path, taken by the packet loop after each send (`picoquic_get_default_path_quality`): `rtt_us` and `rtt_min_us` (smoothed and smallest round-trip time, in microseconds), `cwin_bytes` (congestion window), `bytes_in_flight` (sent and not yet acknowledged), `pacing_rate_bytes_per_second`, and the packet counts `sent_packets`, `lost_packets`, `timer_losses` (losses found when a timer expired), and `spurious_losses` (packets declared lost and acknowledged later). The counts start at 0 with each connection. Until the first acknowledgement, `rtt_us` is picoquic's initial estimate, not a measurement. Empty with no connection, and on the WebTransport and libmoq backends. `stats_json()` does not include it
- `tracks`: one `TrackPublishStats` per track this publisher has served, over every session of the `Publisher` (they do not start again with a migration or retry): `track_name`, `objects_published`, `bytes_published`, `groups_published`, `last_group_id`, `last_published_at` (wall-clock time of the last Object accepted by the send queue, empty before the first), and `objects_skipped`, indexed by `SkipReason`: Objects of the track that were offered and not sent because no subscription covered them (`kNoSubscription`), the subscription's range or filter left them out (`kFiltered`), their delivery timeout passed (`kDeliveryTimeout`), their subgroup stream was already closed (`kSubgroupClosed`) or the subscriber stopped it (`kPeerStopSending`), or another reason (`kOther`). Skips are counted only by `publish_live_objects()`; with `publish()` and `publish_live()`, `objects_skipped` stays 0. `skip_reason_name()` gives the metric label for a reason
- `subscriptions_active`: the subscriptions the live session currently serves. Only `publish_live_objects()` sets it; it is 0 with `publish()` and `publish_live()`, and with no session
- `tracks_forwarding`: the tracks whose Objects the live session currently sends: those with a subscription, and those a relay asked to be forwarded in its `PUBLISH_OK` (or a later update) without any `SUBSCRIBE`, so it can be above 0 while `subscriptions_active` is 0. Only `publish_live_objects()` sets it; it is 0 with `publish()` and `publish_live()`, and with no session
- `requests_rejected`: one `RelayRejectionStats` per (`request`, `code`) the relay refused, over every session: `request` is `publish_namespace`, `publish`, `subscribe`, `subscribe_namespace`, `subscribe_tracks` or `other`; `code` is the moqx name of the MoQT error code, as `request_error_code_name()` gives it (`0x10` DOES_NOT_EXIST is `track_not_exist`, `0x6` GOING_AWAY is `going_away`; a code moqx does not list is `cancelled`)
- `goaway_received`: GOAWAY messages the relay sent, over every session
- `last_error`: last publisher-level error, if any

`stats_json()` remains available for existing integrations, but it is deprecated because a JSON polling API implies runtime telemetry support that the blocking publisher API does not provide. It returns the same values as one JSON object with camelCase keys (`bytesPublished`, `connectionId`, `namespaceAccepted`, and so on), `transport` as `"raw_quic"` or `"webtransport"`, and two extra fields, `active` and `connected`, that describe the session. Use `stats()` in new code.

## 15. Complete Example

```cpp
#include "openmoq/publisher/publisher_api.h"
#include <chrono>
#include <iostream>

int main() {
    using namespace openmoq::publisher;
    using namespace openmoq::publisher::transport;

    PublisherConfig config;
    config.draft_version = DraftVersion::kDraft22;
    config.track_namespace = "media";
    config.split_cmaf_chunks = true;
    config.subscriber_timeout = std::chrono::seconds(30);

    Publisher publisher(config);

    EndpointConfig endpoint;
    endpoint.transport = TransportKind::kWebTransport;
    endpoint.host = "relay.example.com";
    endpoint.port = 443;
    endpoint.path = "/moq";
    endpoint.path_explicit = true;

    TlsConfig tls;
    tls.insecure_skip_verify = false;

    const auto status = publisher.publish_file("sample.mp4", endpoint, tls);
    if (!status.ok) {
        std::cerr << "publish failed: " << status.message << "\n";
        return 1;
    }

    const auto disconnect_status = publisher.disconnect(0);
    if (!disconnect_status.ok) {
        std::cerr << "disconnect failed: " << disconnect_status.message << "\n";
        return 1;
    }

    std::cout << "publish complete\n";
    return 0;
}
```

## 16. Live Publish with Audio/Video Encoders on Other Threads

`publish_live(...)` consumes one MP4 byte stream.  
For multi-track live publishing, the common pattern is:

1. Run video and audio encoders on separate threads.
2. Mux their encoded samples into fragmented MP4 (`ftyp/moov` then `moof/mdat` pairs) on a muxer thread.
3. Push muxed bytes into a thread-safe pipe.
4. Pass the pipe's read side to `publish_live(...)`.

Example sketch:

```cpp
#include "openmoq/publisher/publisher_api.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <optional>
#include <streambuf>
#include <thread>
#include <vector>

// Minimal thread-safe byte pipe exposed as std::istream.
class BytePipeBuf : public std::streambuf {
public:
    BytePipeBuf() { setg(buffer_, buffer_, buffer_); }

    void push_bytes(const std::uint8_t* data, std::size_t size) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.insert(queue_.end(), data, data + size);
        }
        cv_.notify_one();
    }

    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        cv_.notify_one();
    }

protected:
    int_type underflow() override {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return closed_ || !queue_.empty(); });

        if (queue_.empty()) {
            return traits_type::eof();
        }

        const std::size_t n = std::min(queue_.size(), sizeof(buffer_));
        for (std::size_t i = 0; i < n; ++i) {
            buffer_[i] = queue_.front();
            queue_.pop_front();
        }
        setg(buffer_, buffer_, buffer_ + static_cast<std::ptrdiff_t>(n));
        return traits_type::to_int_type(*gptr());
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::uint8_t> queue_;
    bool closed_ = false;
    char buffer_[4096]{};
};

class BytePipeIStream : public std::istream {
public:
    BytePipeIStream() : std::istream(&buf_) {}
    BytePipeBuf& pipe() { return buf_; }

private:
    BytePipeBuf buf_;
};

int main() {
    using namespace openmoq::publisher;
    using namespace openmoq::publisher::transport;

    PublisherConfig config;
    config.draft_version = DraftVersion::kDraft22;
    config.track_namespace = "media";
    config.split_cmaf_chunks = true;
    config.paced = true;

    Publisher publisher(config);

    EndpointConfig endpoint;
    endpoint.transport = TransportKind::kWebTransport;
    endpoint.host = "relay.example.com";
    endpoint.port = 443;
    endpoint.path = "/moq";
    endpoint.path_explicit = true;

    TlsConfig tls;
    tls.insecure_skip_verify = false;

    BytePipeIStream live_input;
    std::atomic<bool> running{true};

    // Replace this with your real fMP4 muxer output callback.
    auto write_muxed_fragment = [&](const std::vector<std::uint8_t>& fragment_bytes) {
        live_input.pipe().push_bytes(fragment_bytes.data(), fragment_bytes.size());
    };

    std::thread video_encoder([&] {
        while (running.load()) {
            // 1) Encode next video frame (H264/H265/AV1 etc.)
            // 2) Send encoded sample to muxer
            // muxer.add_video_sample(...);
            // muxer callback eventually calls write_muxed_fragment(...)
        }
    });

    std::thread audio_encoder([&] {
        while (running.load()) {
            // 1) Encode next audio frame (AAC/Opus etc.)
            // 2) Send encoded sample to muxer
            // muxer.add_audio_sample(...);
            // muxer callback eventually calls write_muxed_fragment(...)
        }
    });

    // Optional: dedicated muxer thread if your muxer is not internally threaded.
    std::thread muxer_thread([&] {
        // Emit the init segment first, then fragmented MP4 moof/mdat pairs.
        // For the current live path, prefer track-separated fragments, such as
        // ffmpeg output generated with +separate_moof, so each moof/mdat pair
        // maps cleanly to one media track.
        // Each emitted chunk calls write_muxed_fragment(fragment_bytes).
    });

    const TransportStatus status = publisher.publish_live(live_input, endpoint, tls);
    if (!status.ok) {
        std::cerr << "live publish failed: " << status.message << "\n";
    } else {
        const TransportStatus disconnect_status = publisher.disconnect(0);
        if (!disconnect_status.ok) {
            std::cerr << "disconnect failed: " << disconnect_status.message << "\n";
        }
    }

    running.store(false);
    live_input.pipe().close();

    if (video_encoder.joinable()) {
        video_encoder.join();
    }
    if (audio_encoder.joinable()) {
        audio_encoder.join();
    }
    if (muxer_thread.joinable()) {
        muxer_thread.join();
    }

    return status.ok ? 0 : 1;
}
```

### Notes for production integrations

1. Keep `publish_live(...)` on its own worker thread so your ingest pipeline can continue independently.
2. Ensure your muxer emits valid fragmented MP4 ordering:
`ftyp` + `moov` first, then `moof`/`mdat` pairs.
3. Apply backpressure in your queue/pipe to avoid unbounded memory growth if network publish slows.
4. Timestamp audio/video from a common timeline before muxing to preserve A/V sync.
5. After publish completion, call `disconnect(0)` for explicit graceful teardown.
6. Then stop encoders, flush muxer, close the pipe, and join threads.
