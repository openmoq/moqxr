# Protocol Mapping Notes

This document records the draft-14 and draft-16 mappings and the LOC mapping. The default publisher profile is `draft-ietf-moq-transport-22`; see [status.md](status.md) for the supported drafts and [draft23-implementation-plan.md](draft23-implementation-plan.md) for draft 23.

## Draft-14 primary assumptions

- Namespace subscription responses are modeled as the dedicated `SUBSCRIBE_NAMESPACE_OK` and `SUBSCRIBE_NAMESPACE_ERROR` flow.
- Namespace overlap handling is documented against `NAMESPACE_PREFIX_OVERLAP`.
- Publisher-side namespace acceptance is modeled with draft-14 style `PUBLISH_NAMESPACE_OK` and `PUBLISH_NAMESPACE_ERROR`.
- Draft-14 control messages use a `u16` outer `Length` field, including `PUBLISH`, `PUBLISH_OK`, and `PUBLISH_ERROR`; only inner fields explicitly marked `(i)` remain QUIC varints.

## Draft-16 secondary assumptions

- Some request/response handling moved to the generic `REQUEST_OK` and `REQUEST_ERROR` flow.
- `SUBSCRIBE_NAMESPACE` uses a `u16` outer `Length` field and carries `Subscribe Options` before its message parameters. `Subscribe Options` affects whether namespace advertisements, publish advertisements, or both are requested.
- Message parameters in `SUBSCRIBE`, `PUBLISH_OK`, and related draft-16 messages are delta-encoded key-value pairs. Even parameter types carry a varint value directly; odd parameter types carry a varint length followed by bytes.
- `PUBLISH_OK` applies the draft-16 defaults when parameters are omitted: `FORWARD=1`, `SUBSCRIBER_PRIORITY=128`, no explicit `GROUP_ORDER`, and no subscription filter.
- Namespace overlap handling is expressed through the generic request error path rather than the older dedicated response message family.

## Live object subscriptions (`publish_live_objects`, drafts 16 and 18)

- The subscriber ends a subscription with `UNSUBSCRIBE` (draft 16) or with `STOP_SENDING` or `RESET_STREAM` on the `SUBSCRIBE` request stream (draft 18). The publisher drops the subscription state and resets the track's open subgroup streams with `CANCELLED` once no subscription forwards the track (section 5.1.1 of both drafts).
- `Next Group Start` and `Largest Object` are resolved once, at `SUBSCRIBE`, against the largest Location read from the source: `{Largest.Group + 1, 0}` and `{Largest.Group, Largest.Object + 1}` (section 5.1.2). `SUBSCRIBE_OK` reports that Location in `LARGEST_OBJECT`.
- A `REQUEST_UPDATE` that sets `Next Group Start` or `Largest Object` is not resolved again: the subscription falls back to `{0, 0}`, the earlier behaviour. A `REQUEST_UPDATE` that turns `FORWARD` from 0 to 1 resumes at the next Object read, possibly inside a Group. The filter is fixed at `SUBSCRIBE`, so both behaviours stay within the drafts.
- The catalog `SUBSCRIBE_OK` reports no `LARGEST_OBJECT`. Each new catalog subscription therefore starts at `{0, 0}`, and the publisher sends the latest catalog Group again, at its own Locations. MSF -01 section 5 asks late catalog subscribers for a Joining `FETCH` (offset 0), which `publish_live_objects` serves on draft 18 from the retained catalog; draft 16 answers `FETCH` with `NOT_SUPPORTED`.
- The resend carries the whole Group from Object 0, never a delta alone: MSF -01 section 5 makes Object 0 the independent catalog and later Objects its deltas. On draft 22, a delta read after its Group's stream was reset goes out with the Group again on a fresh stream rather than being skipped. The repeated Objects are identical. A relay SHOULD deduplicate Objects (draft 16 section 8.3), and draft 22 section 6.3.1 notes that a subscriber or relay can discard duplicates by Group ID and Object ID.

## CMAF packaging assumptions

- Initialization data is represented either as a binary payload or as a dedicated MOQT track with one group and one object.
- Media objects follow the fast path of `styp? + moof + mdat`, with `moof`/`mdat` reused directly from fragmented MP4 input.
- The default CMAF path splits chunks into lower-latency media objects when
  sample boundaries are available; object IDs advance within the group.
  `--coalesce-cmaf-chunks` selects the older one-media-object-per-group path.

## LOC packaging

`--packaging loc --draft 18` maps the clear H.264, HEVC, AV1, VP9, AAC-LC and Opus subset of
[LOC-05](draft-ietf-moq-loc-05.txt) onto draft-18 subgroup properties. This does
not enable MOQT-19. CMAF remains the default.

- One encoded sample per object, with no MP4 box headers in the payload.
- Timestamp `0x10` contains source PTS and Timescale `0x08` the source clock.
- Video frame marking `0x09` is a byte vector: complete frames set S/E;
  independently decodable IDRs also set I. Other marking bits remain zero.
- Video config `0x0D` carries avcC record bytes; audio config `0x0F` carries
  AudioSpecificConfig bytes. Configuration is repeated on every generated object.
  Under MSF-02 (the default) the same bytes are also the track's `0x0D` or
  `0x0F` Track Property in its PUBLISH and SUBSCRIBE_OK, as MSF-02 section 12.2
  requires for configuration that never changes; see [MSF catalog](#msf-catalog).
- Codec String `0x11` carries the catalog's UTF-8 WebCodecs codec string and is
  repeated alongside the configuration. It is not sent as a Track Property.
  Tradeoff: each object grows by the string plus two bytes of ID and length,
  about 11 bytes for `mp4a.40.2` (roughly 4 kbps for 48 kHz AAC) and 13 for
  `avc1.42001e`. Audio uses one object per group by default, so emitting only
  at group starts would save nothing there; for video, and for audio grouped
  with `--audio-group-frames`, it would save the string on every object after
  the first in each group, but objects cached or fetched mid-group would no
  longer carry the codec string. Every object therefore keeps it.
- Video uses one subgroup (zero) per GOP. Audio uses one frame per group by
  default, or N frames per group with `--audio-group-frames <N>` (object IDs 0
  to N-1 in subgroup zero). Every audio frame is independently decodable, so an
  audio group can start at any frame. On the live stdin and SRT paths the frame
  that fills a group is written with the stream FIN, and so is each audio frame
  at the default N=1, instead of the stream ending when the next group starts.
- Property IDs are sorted and delta-encoded using draft-18 vi64; value type
  follows the absolute ID parity. A property-bearing stream retains that framing
  for its lifetime. Duplicate IDs, type mismatches, oversized values/blocks,
  and properties on older transport profiles fail explicitly.
- Catalogs signal `packaging: "loc"` and codec extradata; neither `locVersion`
  nor `locmafVersion` is emitted.

Live queue loss suppresses the remainder of the affected video group until a
new independent entry point. Source decode timing controls ordering; source
presentation timing remains in LOC metadata. SRT source clocks are carried
separately from synthesized CMAF timing; its repeated matching AVC parameter
sets are stripped only on the LOC conversion path. Secure Objects and LOC-01 fallback
are not implemented. See [LOC constraints](quickstart.md#opt-in-to-loc).

## LOCMAF packaging

The opt-in implementation follows the local
[`draft-einarsson-moq-locmaf-01`](draft-einarsson-moq-locmaf-01.txt) text for
LOCMAF version `0.3`, the default, and
[`draft-einarsson-moq-locmaf-02`](draft-einarsson-moq-locmaf-02.txt) for version
`0.4` (`--locmaf-version 0.4`, `PublisherConfig::locmaf_version`). Transport
draft selection remains independent of media packaging; CMAF remains the default.

- Each converted media track advertises `packaging: "locmaf"`. Version `0.3`
  adds `locmafVersion: "0.3"`; version `0.4` adds
  `packagingMetadata: "version=0.4"` (LOCMAF-02 section 5), an MSF-02 field,
  and no `locmafVersion`. Catalog validation requires exactly one of the two
  and refuses `locmafVersion` on other packaging values. The normal
  `initRef`/`initDataList` mechanism carries a single-track CMAF initialization
  segment; `0.4` requires `initRef`.
- Version `0.4` carries the `mfhd` sequence number (LOCMAF-02 sections 10.1
  and 12.3). The publisher sends full headers only, so each object holds a
  nonzero value as field ID 18. The standalone encoder's delta headers hold a
  change of step from the previous chunk as field ID 20.
- In version `0.4`, a box that precedes a segment's `styp` follows the
  previous segment's last `mdat` and is not carried, in a compact or a
  `rawBoxes` Object (section 8.4). The first such drop on a track is logged.
  A chunk with boxes between its `moof` and `mdat` is carried as `rawBoxes`
  in both versions.
- Each object carries one chunk. Objects in a group use a single ordered
  subgroup, subgroup zero. The integrated publisher forces full headers on
  every encoded chunk; it does not publish delta-dependent chunks. The
  standalone encoder also supports delta headers and resets its state on
  group changes, object gaps, and raw-box fallback.
- Supported encoding includes sample timing, signed composition offsets,
  sample flags/sizes, CENC auxiliary data, and generic boxes. Encoded sample
  payloads are preserved. The publisher does not encrypt or decrypt media.
- A chunk outside the compact encoder's model can use the draft's `rawBoxes`
  representation while remaining a LOCMAF object. This differs from a
  track-wide CMAF fallback: excluded sample groups (`sgpd`/`sbgp`), `subs`, or
  fragment-level `pssh` make a track ineligible for LOCMAF.
- Batch preparation converts a track only after all its chunks pass
  preflight; an ineligible track stays CMAF. Live initialization can select
  CMAF before catalog publication. Later LOCMAF encoding failures terminate
  the live path instead of switching an advertised track to CMAF.
- Multiplexed `moof` boxes are rejected before publication; callers must
  demux to one `traf` per `moof`. Malformed input is an error rather than an
  automatic CMAF fallback.

The default session backend supports LOCMAF for file, stdin, SRT, and DASH
input. The libmoq/moq5 publishing backend rejects it. See
[quickstart](quickstart.md#opt-in-to-locmaf) for usage and current limits.

## MSF catalog

- `--msf-version 01|02` (default `02`; `PublisherConfig::msf_version`) selects the
  catalog draft. `MsfCatalog::version` is the single source of truth: `"1"` is
  `draft-ietf-moq-msf-01` and `"draft-02"` is `draft-ietf-moq-msf-02`
  ([text](draft-ietf-moq-msf-02.txt)). The `draft-02` string comes from that
  draft's examples; its section 5.1.1 says only "the version of MSF referenced".
  There is no root `format` field in either.
- The libmoq publishing backend builds its own catalog. With a moq5 whose
  media sender has `catalog_revision` (moq5 `main` from 573955c), `msf_version`
  is passed to it, so the libmoq catalog follows the same revision. An older
  moq5 always writes MSF-01 (`"version":"1"`); because `02` is the default,
  libmoq publishes are not refused for it, and the publisher logs once per
  process that the setting does not apply.
- Initialization data lives in the root `initDataList` array, referenced from
  each track by `initRef`, and is serialized after `tracks`.

### MSF-02 (`draft-02`) differences, all gated on the catalog version

- Table 6 required fields per (packaging, role): `loc` video needs `codec`,
  `bitrate`, `framerate`; `loc` audio needs `codec`, `bitrate`, `samplerate`,
  `channelConfig`; `audiodescription` and `signlanguage` have their own rows;
  `eventtimeline` needs `eventType`. A live LOC video track with no measured
  frame rate advertises an estimated 30 fps and logs a warning, as for `bitrate`.
- LOC decoder config is published through `initDataList` entries of type
  `track-property` (`data` is `"0x0D"` for VIDEO_CONFIG, `"0x0F"` for
  AUDIO_CONFIG). A LOC track's configuration never changes (a change fails the
  publish), so section 12.2 makes it a Track property: on drafts 18 and later
  each LOC track's PUBLISH and SUBSCRIBE_OK carry it as Track Property `0x0D`
  or `0x0F`, after any `DEFAULT_PUBLISHER_PRIORITY` (`0x0E`) in ascending type
  order. FETCH_OK carries no Track Properties, for the catalog or for
  media served from the fetch retention window. LOC
  objects still repeat the configuration as an Object property, which section
  12.2 allows, so a subscriber that reads it there keeps working. The `data`
  spelling is this project's reading of "hex notation". A codec with no
  description (VP9) has no `initRef` and no Track Property. CMAF and LOCMAF
  keep inline Base64 init data, and MSF-01 keeps LOC init data inline and sends
  no Track Property. The validator accepts `object-property` entries but the
  publisher does not emit them.
- Namespace is a `/`-delimited string of 1 to 32 non-empty fields; `depends`
  carries track names and `renderGroup` numbers and every entry must resolve. A
  media timeline that covers every track of a render group references the
  group number and not the tracks (section 7.2).
- Modelled and validated: `packagingMetadata`, `accessibleWindowTime`,
  `keyframeSpacing`, `connectionURI`, `parentName`, `parentNamespace`. They are
  refused under version `"1"`. `keyframeSpacing` is not emitted by any publisher
  path: it needs objects-per-group, which is unknown when a live catalog is
  built. `streamMapping` is not emitted either; group mode is the default and
  is what LOC publishing uses.
- Delta updates carry `generatedAt` and `deltaUpdate` only and may use the
  `update` operation, which names its target with `parentName` and holds only
  the overriding fields. `CatalogPublisher` emits `update` for an expressible
  attribute change; a removed attribute, or a desired catalog without
  `generatedAt`, produces a full independent catalog.
- The SAP event timeline uses the uppercase index key `L`, and the media
  timeline uses the floor of the object's earliest presentation time in
  milliseconds. MSF-01 keeps its lowercase `l` key and rounds the decode time
  (both drafts say "floor", so the MSF-01 rounding is an existing
  nonconformance kept to preserve its bytes).
- The reserved MSF URL fragment parameter is `cat` (was `c4m`); the parser
  accepts both and `build_msf_url` emits the name that matches the version.
- Not implemented: `MSF_COMPRESSION`, secure objects, log and metrics tracks,
  `packaging: "catalog"`, `clone`.
- Media tracks default to `packaging: "cmaf"` per `draft-ietf-moq-cmsf-01`
  section 3.5.1, along with `maxGrpSapStartingType` and
  `maxObjSapStartingType`. LOCMAF opt-in uses the signaling described above.
- All catalog JSON is produced by `serialize_catalog()` in
  `src/msf_catalog.cpp`. Do not hand-assemble catalog JSON.
- The `MsfCatalog::publish_tracks` field models the root `publishTracks` array
  (MSF section 5.1.5), but no emitter populates it yet.
- Catalog track lifecycle (MSF sections 5 and 11.3), owned by
  `CatalogPublisher` in `src/msf_catalog.cpp`:
  - Object 0 of every group holds a full independent catalog; producing an
    independent catalog always starts a new group.
  - Delta updates occupy object IDs 1 and above within the *current* group
    (they never start a new group), and only `add` and `remove` operations
    are emitted -- `clone` is not implemented, since it applies when a new
    track matches an existing one on every field except name, which no
    producer in this project generates. **Scope:** delta updates only happen
    at all inside `MoqtSession`'s two `publish_live()` overloads (the
    SRT-ingest and stdin-ingest live paths), the only callers that ever call
    `CatalogPublisher::publish()` more than once for a session. The batch
    `publish()` plan path and `publish_live_objects()` do not populate
    `CatalogPublisher`, so a broadcast run through either always gets a
    single static, one-shot catalog with no deltas.
    **No delta is emitted on the wire today, even on the two `publish_live()`
    paths:** both build one `LiveCatalog`/`MsfCatalog` snapshot at startup
    and call `catalog_publisher_.publish()` with that same immutable value on
    every SUBSCRIBE and republish tick, so `catalogs_equal()` short-circuits
    after the first call and `publish()` always returns `{}` afterward. The
    add/remove differ and its object-ID/group-ID bookkeeping are exercised
    only from unit tests (`tests/msf_catalog_test.cpp`), not from any
    production code path. Making a delta actually reach the wire needs a
    live producer that detects a track add/remove mid-broadcast (SRT ingest
    noticing a track appear/disappear, or a DASH ingest reconfiguration) and
    calls `catalog_publisher_.publish()` again with an updated `MsfCatalog`;
    wiring that producer is out of scope for the current phase.
  - Every catalog object, independent or delta, maps to MOQT sub-group 0.
  - Section 5.3 freezes a track's attributes once its namespace-and-name
    tuple has been declared: an attribute change on an existing track cannot
    be expressed as a delta, so `CatalogPublisher::publish()` falls back to a
    full independent catalog whenever it detects one, rather than silently
    dropping the change or emitting an invalid delta.
  - `CatalogPublisher::force_independent()` re-emits the last published
    catalog as a fresh independent copy in a new group, for section 5.3's
    "periodically publish a new independent catalog" guidance and for
    section 5's cache-expiry republication; `MoqtSession` calls it on
    `PublisherConfig::catalog_republish_interval` when configured non-zero
    (default zero preserves one-shot delivery). **Scope:** as with deltas,
    this is wired only inside the two `publish_live()` overloads; the batch
    `publish()` path and `publish_live_objects()` never republish.
    **Operator note:** draft-ietf-moq-transport-19 section 10.11 states "A
    sender MUST NOT send PUBLISH_DONE until it has closed all streams it
    will ever open ... for a subscription." `MoqtSession::end_broadcast()`
    can open a further independent-catalog stream on the catalog track's
    alias at any point before the session ends, on every live session,
    regardless of `catalog_republish_interval` -- so `MoqtSession` **always**
    defers PUBLISH_DONE for the catalog subscription, not only when
    republication is enabled. It is sent once, when the `publish_live()`
    polling loop actually winds down (natural end-of-input, or after
    `end_broadcast()` has ended `CatalogPublisher` and no further stream can
    open), never immediately at SUBSCRIBE time. (An earlier revision of this
    document, and of the code, gated the deferral on
    `catalog_republish_interval` being non-zero; that left the default
    configuration -- republication off -- sending PUBLISH_DONE immediately,
    which `end_broadcast()` could then violate by opening one more stream
    afterward. Fixed: the deferral no longer depends on that setting.)
    Operators should expect the catalog subscription to stay open, from the
    receiver's point of view, for the life of the broadcast rather than
    close immediately after the first catalog object.
  - `MoqtSession::end_broadcast()` (MSF section 11.3) uses the same
    `CatalogPublisher` to publish the final independent catalog when a live
    broadcast ends: `isComplete: true` with an empty `tracks` array for
    `kTerminate`, or `isLive: false` (with `trackDuration` for tracks whose
    duration is known) for `kConvertToVod`. This is wired only for the two
    `MoqtSession::publish_live()` overloads, which are the only callers that
    populate `CatalogPublisher` in the first place; a session driven through
    the batch `publish()` plan path or through `publish_live_objects()` does
    not populate it, and `end_broadcast()` correctly skips the final-catalog
    write there rather than guess which track alias is "catalog".
    **Draft conflict on ordering:** MSF section 11.3 lists SUBSCRIBE_DONE
    (i.e. PUBLISH_DONE, in transport terms) before the final catalog object
    in its end-of-broadcast bullet order. This implementation sends the
    final catalog object first and the catalog subscription's PUBLISH_DONE
    afterward -- the reverse of MSF's order -- because MOQT
    draft-ietf-moq-transport-19 section 10.11 forbids sending PUBLISH_DONE
    before every stream a subscription will ever open has closed, and the
    final catalog stream is one such stream. Where the two drafts disagree,
    the transport draft governs what may legally appear on the wire, so its
    ordering wins.
- Not implemented: `clone` delta operations, MSF sections 9/10 log and
  metrics tracks, and MSF section 12 compression signalling. CMSF section 4
  content protection (see the dedicated section below) is implemented for
  the batch/VOD publish path and, for detection and signalling, the live
  paths that receive a real CMAF initialization segment (DASH CTE ingest
  and live stdin ingest); SRT ingest cannot carry CENC metadata. MSF section 11.1 URL parsing has shipped;
  see `## MSF URLs and fragments` below.
- The MSFTS example (`examples/msfts-publisher`) publishes `packaging: "m2ts"`,
  which is not one of the values in MSF v1's Table 3; it is defined by
  `draft-gregoire-moq-msfts` (`examples/msfts-publisher/docs/`) and is correct
  only for that draft's tracks. MSF v1 establishes no IANA registry for
  packaging values, so extensions add them by normative statement in their own
  document -- CMSF does exactly the same for `cmaf`. A validator that treats
  MSF Table 3 as a closed list would reject both.
- That draft now tracks `draft-ietf-moq-msf-01`. It previously referenced
  `msf-00`, which differed in two ways that reach the wire: the catalog
  `version` field was a JSON Number rather than a String (MSF 5.1.1), and
  initialization data was a track-level `initData` field rather than the root
  `initDataList` plus a track `initRef` (MSF 5.1.7 and 5.2.13). The example
  always emitted the MSF v1 shapes, because it builds through the shared
  `serialize_catalog`; it was the draft text that lagged. The `m2ts*` track
  fields are producer extensions permitted by MSF section 5 and collide with
  nothing.

## CMSF content protection

`draft-ietf-moq-cmsf-01` section 4. Implemented for the batch/VOD publish
path, and for detection and signalling on the live paths that receive a real
CMAF initialization segment (the DASH CTE ingest and the live stdin path);
the publisher never decrypts and never encrypts anywhere in this
project -- it detects and signals protection already present in its input.

- Protection data lives at the catalog root as `contentProtections` (CMSF
  4.1.1), never duplicated onto a track. Each protected track instead carries
  `contentProtectionRefIDs` (CMSF 4.1.2) pointing at the root entries by
  `refID`. `attach_content_protection` (`src/msf_catalog.cpp`) reuses an
  existing root entry when its system ID and scheme already match, rather
  than emitting a duplicate, so multiple tracks sharing a KID share one
  entry. A protected track (`TrackDescription::protection` populated) whose
  init segment carries no `pssh` system at all is refused by
  `build_publish_plan` (`src/cmsf_packager.cpp`) rather than silently
  emitted with no `contentProtections` entry: CMSF 4.1.2 defines an absent
  `contentProtectionRefIDs` as meaning the track is unprotected, so
  publishing one for genuinely encrypted content would assert the opposite
  of the truth. `pssh` is only SHOULD-present (CMSF 4.1.1.4.5); ffmpeg's
  `-encryption_scheme cenc-aes-ctr` is a real encoder that omits it
  entirely, so this is the ordinary case, not an exotic one. This also
  closes a second hole: without this refusal, an unrecognised `schm` scheme
  on a pssh-less track would never reach `validate_catalog` at all, since no
  `contentProtections` entry existed for it to reject.
- A protected track's `codec` string is always the `frma` original format
  (e.g. `avc1.64000C`), not the `encv`/`enca` sample-entry type that wraps
  it. `sample_entry_type` separately keeps the raw `encv`/`enca` type, so a
  consumer can distinguish "this track is protected" from "this track's
  codec". Resolving the codec through `frma` requires reading the profile
  bytes (e.g. `avcC`) via the *effective* sample entry, not a bare
  hard-coded string. The same effective, frma-resolved type also gates
  geometry extraction (width/height for video, samplerate/channelConfig for
  audio): `encv`/`enca` are byte-for-byte a VisualSampleEntry/
  AudioSampleEntry, so gating on the raw wrapper type would silently zero
  out a video track's dimensions and, worse, publish a wrong (zero)
  samplerate/channelConfig for an audio track, since `validate_track` makes
  both MUST-present.
- CENC parameters (`scheme`, `default_KID`, `per_sample_iv_size`,
  `is_protected`) come from `sinf`/`schm`/`schi`/`tenc` inside the encrypted
  sample entry (`cenc.h`'s `parse_track_protection`). A track whose
  protection boxes are absent or malformed is never advertised as protected
  -- protection detection fails closed.
- DRM system init data (`pssh` boxes, siblings of `trak` under `moov`) is
  extracted per system and becomes `contentProtections[].pssh` (the JSON
  key; `psshBase64` is only the C++ member name that holds it,
  `MsfContentProtection::pssh_base64`).
  `--drm-config` supplies each system's deployment fields (`laURL`,
  `certURL`, `robustness`) from a JSON file parsed eagerly at CLI startup, so
  a malformed file fails before publishing begins rather than publishing
  with partial configuration.
- **`saio` correction on the CTE ingest path** (`correct_saio_offsets`,
  `src/cmaf_segmenter.cpp`): when the CTE path rebuilds a moof (e.g. to
  materialize `trun` defaults), the rebuild changes only `trun`'s own size --
  every other byte in the traf, moof, and mdat keeps its original position.
  Each `saio` offset is therefore classified against two separate
  boundaries, not one:
  - **Refusal boundary** -- `original_moof_size + mdat_size`. An offset at or
    beyond this cannot be a moof-relative reference within a republished
    MOQT object at all; adjusting it would silently point somewhere
    meaningless and decrypt to garbage. It is refused (the fragment is
    rejected) rather than guessed at.
  - **Shift boundary** -- the *original* `trun` box's end offset, relative to
    the moof. Only an offset at or beyond this point actually moved, since
    the rebuild changed only `trun`'s size: this is normally `mdat` or a
    `senc` placed after `trun` in the traf. An offset below this point
    (inside `tfhd`, or inside a `senc` placed *before* `trun` -- both legal
    ISO/IEC 14496-12 orderings, and ffmpeg produces the latter) is left
    unchanged, not shifted.

  A prior version of this function shifted every offset within the refusal
  boundary regardless of where it fell relative to `trun`, which is only
  correct when every aux-info target happens to sit after `trun` in the
  traf; ffmpeg does not guarantee that ordering. The classification is a
  magnitude heuristic, not a semantic read of which box a saio entry
  targets: ISO/IEC 14496-12's tfhd flags `0x000001`
  (base-data-offset-present) and `0x020000` (default-base-is-moof) would
  give the exact answer instead, and were sanctioned as unnecessary for the
  CTE ingest path's actual inputs.

  Only the first `traf` in a moof is rebuilt (and only its `saio` corrected
  for the delta); a multi-`traf` moof copies every other `traf` verbatim,
  including any `saio` it carries, whose offsets would then be stale
  against the rebuilt moof's new size. `materialize_live_trun_defaults`
  therefore refuses a multi-`traf` moof if any `traf` other than the first
  carries a `saio`, naming the limitation; a single-`traf` moof, and a
  multi-`traf` moof with no `saio` outside the first, are both handled as
  before. Correcting `saio` across multiple `traf`s is not implemented.
- **Refused, not signalled:** the progressive-remux path (`segment_for_cmaf`'s
  non-fragmented branch) synthesises `moof` boxes from scratch and cannot
  carry `senc`, `saiz`, or `saio`. Encrypted input there (any track with a
  populated `CencTrackProtection`) is refused with an error naming the
  progressive-remux path and the offending track, rather than producing
  output that looks like valid CMAF but cannot be decrypted.
- **Live paths:** content protection is detected and signalled wherever a
  real CMAF initialization segment reaches the publisher.
  `MoqtSession::publish_live()`'s stdin ingest and `publish_live_objects()`'s
  DASH ingest both call `attach_content_protection` when building their
  catalog -- via `build_live_catalog` (`src/cmsf_packager.cpp`) for stdin
  ingest, and `build_catalog_locked` (`src/live_dash_ingest.cpp`) for DASH
  ingest. Detection there is independent of `--drm-config`: it comes from
  the init segment's `sinf`/`schm`/`schi`/`tenc` boxes and the moov-level
  `pssh` siblings, exactly as in the batch path, so encrypted live input on
  these two paths is detected and signalled whether or not `--drm-config`
  was supplied. A protected track whose init segment carries no `pssh` is
  refused on these live paths too, matching batch: CMSF 4.1.2 makes an
  absent `contentProtectionRefIDs` mean the content is not protected, so
  publishing one for genuinely encrypted content would be an affirmative
  false claim.

  `parse_cli_options` still refuses `--drm-config` combined with
  `--live-source srt`. SRT carries MPEG-TS; the publisher synthesises a
  CMAF init segment from parsed elementary streams, so there is no `sinf`,
  `tenc`, or `pssh` box for the publisher to detect. This is a property of
  the container, not unfinished work on the live paths, and the refusal
  message now explains that rather than describing it as a gap.

  `--drm-config` itself supplies only optional deployment fields (`laURL`,
  `certURL`, `robustness`) per DRM system; it has never determined whether a
  track is protected. **No live path in the default build
  (`-DOPENMOQ_USE_LIBMOQ_PUBLISHER=OFF`, i.e. the `MoqtSession` backend)
  applies those deployment fields:** detection and signalling work on the
  stdin and DASH live paths, but `MoqtSession` has no access to
  `PublisherConfig::drm_systems` at all, so `laURL`/`certURL`/`robustness`
  never reach a live-built catalog on that backend. Only the batch/VOD path
  applies them. This holds on **both** backends. Building with
  `-DOPENMOQ_USE_LIBMOQ_PUBLISHER=ON` does not change it: that path passes
  `config.drm_systems` into `build_live_catalog`, but consumes only the
  returned `track_initializations` and discards `msf_catalog`/
  `catalog_payload` entirely, so the deployment fields have nothing to reach.
  The argument is passed for correctness should that path ever consume the
  built catalog; today it is inert. The same distinction holds at the library level:
  `PublisherConfig::drm_systems`
  (`include/openmoq/publisher/publisher_api.h`) supplies deployment fields
  to the paths that support them; an SDK consumer combining it with a live
  publish path on the default backend gets detection and signalling from the
  init segment as before, just without those deployment fields applied, and
  combining it with SRT ingest still yields nothing to detect, for the same
  container reason as the CLI.

  **`pssh` is parsed once per ingest path**, from the full initialization
  segment held at registration (`collect_pssh_systems`,
  `src/cmsf_packager.cpp`), rather than re-parsed on every catalog build --
  an efficiency choice, not a limitation. `build_track_specific_init_segment`
  (`src/cmsf_packager.cpp:215-281`) copies every `moov` child that is not
  `trak` or `mvex` verbatim into each per-track init segment, `pssh`
  included, so a subscriber initialising a decoder from a track's `initData`
  still has the `pssh` it needs.
- **Known limitation, `-DOPENMOQ_USE_LIBMOQ_PUBLISHER=ON`:** under this
  non-default backend, the stdin live path's `build_live_catalog` result
  (`src/transport/libmoq_publisher.cpp`) is used only for its
  `track_initializations` -- the per-track init segments handed to
  `moq_media_sender_add_track`. Its `msf_catalog`/`catalog_payload` are never
  read, because libmoq generates the catalog it actually publishes itself,
  from `moq_media_track_cfg_t`/`moq_media_sender_cfg_t`. The libmoq service
  library does model content protection (`moq_media_track_cfg_t`'s
  `content_protection_ref_ids` and `moq_media_sender_cfg_t`'s
  `content_protections`); the limitation is that this project's translation
  from `TrackDescription`/`CencTrackProtection` to those libmoq config
  structs does not populate them. So on this backend the stdin path gains the
  §4.1.2 refusal (still refuses a protected track with no `pssh`, since that
  check runs in `build_live_catalog` before the result is discarded) but
  emits no `contentProtections` in the catalog libmoq actually sends.
- **Not modelled:** MoQ Secure Objects encryption fields (MSF 5.2.38-5.2.41)
  are a separate, LOC-packaged end-to-end encryption mechanism; CMSF uses
  CENC instead. The CMSF 4.1.1.4.4 Authorization URL field is also
  deliberately unmodelled -- the draft describes it but never names its JSON
  key.

## MSF URLs and fragments

`draft-ietf-moq-msf-01` sections 11.1 (URL structure), 11.1.1 (reserved
fragment parameters), and 11.1.2 (namespace-name tuple encoding). Implemented
in `src/msf_url.cpp` and `include/openmoq/publisher/msf_url.h`, both parse and
build directions.

- `--url` configures the session endpoint, track namespace, and transport
  from one MSF URL (mutually exclusive with `--endpoint`/`--namespace`).
  `--print-msf-urls` emits the broadcast's catalog URL only -- the catalog is
  the discovery entry point, and a client learns every media track from it,
  so there is no separate per-media-track URL to print.
- All five reserved fragment parameters (`connection`, `c4m`,
  `wallclock-range`, `mediatime-range`, `location-range`) parse into typed
  values.
- **URL-typed catalog fields are exempt from the 5.4 percent rule.**
  `MsfUrlEntry::url`, `la_url`, and `cert_url` may contain percent-encoding,
  because a license acquisition URL is legitimately percent-encoded under RFC
  3986 and a strict reading of 5.4 would reject DRM configurations that work
  today. The exemption is confined to URL-typed fields.
- **The URL query is preserved.** `--url`'s query string is folded into the
  endpoint path (`path + "?" + query`), the same way `--endpoint` already
  carries a query as part of its path. The fragment is never sent, per the
  draft, but the query is.
- **An MSF tuple element containing a literal slash is refused by `--url`.**
  The publisher's `track_namespace` is a flat string that the transport layer
  splits on `/`, so such an element cannot survive the round-trip. Refusing
  is preferred over silently producing a namespace with the wrong arity.
- **`c4m` supplies authorization credentials.** The CLI decodes the MSF URL's
  token into both setup and action credentials. It conflicts with credential
  file flags, and `--print-msf-urls` omits it. Treat a URL containing `c4m` as
  a credential; see [authorization options](quickstart.md#cat4moq-authorization)
  for encoding and backend constraints.
- **The `--url` track name configures nothing.** The publisher's catalog
  track name is the literal `"catalog"`, hardcoded in `src/cmsf_packager.cpp`.
- **Range parameters are parsed but not acted on.** A publisher does not
  serve subclips.
- **Union merges overlapping ranges only.** Adjacent-but-disjoint ranges stay
  separate; the represented point set is identical either way. Merging is
  restricted to overlap because adjacency is undefined across location group
  boundaries, where an omitted end object means "through the end of that
  group."
- **Section 5.4 is implemented only as emit-side validation.** A `%` in a
  catalog field value is refused unless it forms a well-formed `%name%`
  reference. There is no variable resolver, because resolution is
  client-side per 5.4.2 and this repository has no subscriber.
- **IPv6 authority literals are not supported.**
  `moqt://[::1]:4433/p#msf:ns--t` is refused, but the message says "port is
  not numeric" because the port split takes the first colon inside the
  brackets. The draft does not discuss IPv6; this is a known limitation with
  a misleading message, not a working case.
- **An odd run of hyphens**, such as `a---b`, is refused via "unescaped
  character" rather than the more on-point "more than one '--' delimiter".
  Every malformed input is still refused; only the message is less precise.

## Implementation consequence

The code in this repository intentionally separates:

- MP4/CMAF packaging
- draft-version control-plane mapping
- future transport publication

That separation should make it practical to contribute the packaging path first and wire in a concrete OpenMOQ transport session afterwards.
