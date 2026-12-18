# Relay Interoperability

## Basic Relay Publish

To attempt a live publish against a relay:

```bash
OPENMOQ_PICOQUIC_TRACE=1 ./build/openmoq-publisher \
  --input sample.mp4 \
  --endpoint moqt://relay.example.com:443/moq \
  --namespace interop \
  --forward 0 \
  --timeout 10 \
  --paced
```

## Choose a File Publishing Mode

For file input on the default native backend, the publisher first sends
`PUBLISH_NAMESPACE`. The following options select how tracks become subscribed:

| Options | Track signaling | Relay behavior needed |
| --- | --- | --- |
| `--forward 0` without `--publish-catalog` (default) | Waits for inbound `SUBSCRIBE` for catalog and media tracks; sends no proactive `PUBLISH` | Accept the namespace and request tracks through `SUBSCRIBE` |
| `--forward 0 --publish-catalog` | Sends `PUBLISH` for the catalog, then waits for media `SUBSCRIBE` requests | Accept catalog `PUBLISH` and request media tracks through `SUBSCRIBE` |
| `--forward 1` | Sends `PUBLISH` for catalog and media tracks | Accept track `PUBLISH` requests and permit forwarding before objects are sent |

The catalog is generated and available for subscription without
`--publish-catalog`. That option enables proactive catalog publication. With
the default subscription-driven mode, a subscriber that needs track discovery
must request `catalog` and then request the desired media tracks. Start it before
the publisher's `--timeout` expires. The basic example above uses this mode.

Both namespace publishing followed by `SUBSCRIBE` and track publishing through
`PUBLISH` are defined in [draft 16 section 8.5](draft-ietf-moq-transport-16.txt)
and [draft 18 section 9.5](draft-ietf-moq-transport-18.txt). Section 4 of both
drafts requires relays to implement all MOQT messages, including `PUBLISH`.
Some implementations nevertheless route tracks only through namespace
announcements and `SUBSCRIBE`; use the first mode for compatibility with them.

### Troubleshoot `PUBLISH is not supported`

A relay may accept `PUBLISH_NAMESPACE` and then reject a track `PUBLISH` with
`NOT_SUPPORTED`. For example, the publisher may report:

```text
transport publish failed: request failed: PUBLISH is not supported
```

Draft 16 reports the rejection as `peer rejected track publish: ...`. With
`--forward 0 --publish-catalog`, the rejected track is the proactively published
catalog; the rejection stops this publish attempt before serving media
subscriptions. Namespace acceptance alone does not imply that catalog or media
publication succeeded.

For a relay that requests tracks through `SUBSCRIBE`, keep `--forward 0` and
remove `--publish-catalog`. For example, with a local self-signed relay:

```bash
./build/openmoq-publisher \
  --input clip.mp4 \
  --transport raw \
  --draft 18 \
  --endpoint moqt://127.0.0.1:4592/anon \
  --namespace a5 \
  --forward 0 \
  --loop --paced --insecure --timeout 20
```

The subscriber must use the same namespace and request catalog/media tracks.
There is no automatic fallback from a rejected `PUBLISH` to subscription-driven
publishing. A rejection advances to the next configured endpoint, or returns
an error after the last endpoint; `--retry` does not change publishing modes.

## Relay Failover

List relays in preferred order by repeating `--endpoint`. `--retry N` retries
the current connection `N` times after the initial attempt, waiting one second
before each retry. Only after that budget is exhausted does the publisher move
to the next endpoint.

```bash
OPENMOQ_PICOQUIC_TRACE=1 ./build/openmoq-publisher \
  --input sample.mp4 \
  --transport webtransport \
  --endpoint https://primary.example.com:443/moq \
  --endpoint https://backup.example.com:443/moq \
  --retry 2 \
  --namespace interop \
  --forward 1 \
  --paced
```

Transport closure, connection failure, readiness/subscriber timeout, and a
draft-18 `GOAWAY` migration signal are retryable. Namespace or track rejection
is endpoint-permanent and advances without spending retries. Fatal local errors
and cancellation do not fail over. The standard-error records identify each
attempt and transition:

```text
endpoint_attempt endpoint=primary.example.com:443 attempt=1/3
endpoint_retry endpoint=primary.example.com:443 retry=1/2 delay_ms=1000 reason="..."
endpoint_failover from=primary.example.com:443 to=backup.example.com:443 reason="..."
endpoints_exhausted count=2 reason="..."
```

All endpoints use the same command-line transport, ALPN, SNI, and TLS trust
configuration. WebTransport therefore requires an explicit path on every
endpoint, and an explicit `--sni` must be valid for every target. Without
`--sni`, each connection uses its endpoint host for server-name verification.

Publish the same stream with SAP timeline tracks included:

```bash
OPENMOQ_PICOQUIC_TRACE=1 ./build/openmoq-publisher \
  --input sample.mp4 \
  --endpoint moqt://relay.example.com:443/moq \
  --namespace interop \
  --forward 0 \
  --timeout 10 \
  --paced \
  --sap
```

## SNI Override

If you need to connect to a relay by IP while still presenting the relay hostname in TLS SNI:

```bash
OPENMOQ_PICOQUIC_TRACE=1 ./build/openmoq-publisher \
  --input sample.mp4 \
  --endpoint 203.0.113.10:443 \
  --sni relay.example.com \
  --namespace interop \
  --forward 0 \
  --timeout 10
```

Use `--insecure` only when intentionally testing a relay with an untrusted or self-signed certificate. Public relays should be exercised with normal TLS verification so certificate and SNI regressions are visible.

Server certificate verification is enforced for both the raw QUIC and WebTransport transports unless `--insecure` is passed. The trust anchors are resolved in this order: `--ca <bundle.pem>` if provided, then the `SSL_CERT_FILE` environment variable, then the platform's system CA bundle (e.g. `/etc/ssl/certs/ca-certificates.crt`). If none of these yields a usable PEM bundle, the connection fails with an explanatory error instead of silently skipping verification. Hostname (or IP address) checking is performed against `--sni` when given, otherwise against the host used to connect, so relays reached by IP need a certificate with a matching IP subjectAltName or an explicit `--sni` matching the certificate. Note that verified TLS also broadens the signature algorithms offered in the ClientHello (adding e.g. Ed25519), so relays with Ed25519 certificates require verification to be enabled.

## Verified-TLS WebTransport Examples

```bash
OPENMOQ_PICOQUIC_TRACE=1 ./build/openmoq-publisher \
  --input tmp-relay-test.mp4 \
  --transport webtransport \
  --endpoint https://<moqx-relay-host>:4433/moq-relay \
  --namespace live/paul1 \
  --forward 0 \
  --timeout 10 \
  --paced \
  --draft 16
```

```bash
OPENMOQ_PICOQUIC_TRACE=1 ./build/openmoq-publisher \
  --input tmp-relay-test.mp4 \
  --transport webtransport \
  --endpoint https://moq-relay.red5.net:4433/moq \
  --namespace live/paul1 \
  --forward 0 \
  --timeout 10 \
  --paced \
  --draft 16
```

`moq-relay.red5.net:4433` currently accepts WebTransport on `/moq`; `/moq-relay` returns HTTP `404` during CONNECT. The moqx relay examples use a placeholder hostname because those relay hostnames are not public yet; moqx uses `/moq-relay`.

moqx does not currently send the `reset_stream_at` transport parameter that WebTransport over HTTP/3 requires of servers, so the moqx WebTransport example above ends with `webtransport CONNECT not sent: server does not meet the WebTransport over HTTP/3 requirements ...; missing reset_stream_at transport parameter` until [openmoq/moqx#752](https://github.com/openmoq/moqx/issues/752) is fixed. Use `--transport raw` with a `moqt://` endpoint for moqx meanwhile, or pass `--webtransport-allow-missing-reset-stream-at` to publish over WebTransport anyway. See [WebTransport compliance](webtransport-compliance.md).

## CAT4MOQ Authorization with moqx

For moqx services with auth enabled, the publisher CLI accepts
`--auth-profile moqx-compat --auth-token-file /path/to/token.cwt`.
The auth example obtains credential bytes from a file or Catapult command,
configures `PublisherConfig::authorization`, and publishes a deterministic
live-object track. See its [profile and build instructions](../examples/auth/README.md).

Build the example:

```bash
cmake --build build --target openmoq-publisher-auth-example
```

Run against an already-started relay:

```bash
CAT4MOQ_TOKEN_FILE=/tmp/publish-token.cwt \
CAT4MOQ_ENDPOINT='https://127.0.0.1:4433/moq-relay' \
CAT4MOQ_NAMESPACE='cat4moq.example' \
CAT4MOQ_TRACK='video' \
./examples/auth/run-cat4moq-auth-example.sh
```

Run with separate setup/action tokens:

```bash
CAT4MOQ_SETUP_TOKEN_FILE=/tmp/setup.cwt \
CAT4MOQ_ACTION_TOKEN_FILE=/tmp/publish.cwt \
CAT4MOQ_ENDPOINT='https://127.0.0.1:4433/moq-relay' \
./examples/auth/run-cat4moq-auth-example.sh
```

Run with moqx as the Catapult/CAT4MOQ issuer command:

```bash
CATAPULT_CAT4MOQ_COMMAND='../moqx/build/default/moqx-issuer --config /tmp/moqx-auth.yaml --auth-service live --auth-key-id cat-dev --auth-actions client_setup,publish_namespace,publish --auth-namespace {namespace} --auth-track {track}' \
CAT4MOQ_ENDPOINT='https://127.0.0.1:4433/moq-relay' \
./examples/auth/run-cat4moq-auth-example.sh
```

When using the default CAT wrapper, configure moqx service auth with
`token_type: 16`, matching the token type wrapped by moqxr. If using
`CAT4MOQ_TOKEN_WRAPPER=out-of-band`, configure `token_type: 0`. See
[examples/auth/README.md](../examples/auth/README.md) for the local moqx auth
config, token generation, token encoding, and focused-test workflow.

## Trace CSV

If you want a per-object CSV trace for pacing and enqueue correlation, set `OPENMOQ_PICOQUIC_TRACE_CSV` alongside `OPENMOQ_PICOQUIC_TRACE`:

```bash
OPENMOQ_PICOQUIC_TRACE=1 \
OPENMOQ_PICOQUIC_TRACE_CSV=/tmp/openmoq-publisher-trace.csv \
./build/openmoq-publisher \
  --input sample.mp4 \
  --endpoint moqt://relay.example.com:443/moq \
  --namespace interop \
  --forward 0 \
  --timeout 10 \
  --paced
```

Rows include `pacing_before`, `pacing_after`, `enqueue`, and `served`/`sent` events for media objects.

## Behavior Notes

- `--forward 0` waits for inbound `SUBSCRIBE` requests before sending matching media objects
- with `--forward 0`, subscribers are still expected to request tracks explicitly
- by default, subscribers should subscribe to `catalog` if they need track discovery
- for file input, `--publish-catalog` proactively sends catalog `PUBLISH`; the catalog is available through `SUBSCRIBE` without it (see [publishing modes](#choose-a-file-publishing-mode))
- `--sap` adds per-track `*_sap` event timeline tracks and metadata objects
- With `--paced` a media timeline track grows during the publish (MSF-02 section 7.3 groups: an independent object, then incremental ones), so a player can seek while the clip is still being sent; DASH ingest (`--live-source dash`) grows its timeline the same way with real wallclock values; stdin and SRT live input do the same, listing only media that was published; unpaced, `--vod` and `--loop` publishes send one whole-clip object
- `--msf-timeline` adds one `timeline` media timeline track covering every media track; `--msf-timeline-per-track` adds one `timeline_<track>` track per media track instead, which is the form to use when a player seeks by applying a timeline entry to each track it depends on
- media packaging defaults to lower-latency split MOQT objects per group when chunk/sample boundaries are available
- `--coalesce-cmaf-chunks` disables that split and falls back to one media object per group
- when multiple tracks are subscribed, matching objects are served in publish-plan order so time-aligned audio/video stay interleaved
- `--forward 1` proactively publishes tracks and objects after namespace setup completes
- a relay may answer `PUBLISH_OK` with forward=0 until a subscriber arrives, then switch the track on with a `REQUEST_UPDATE`: on the control stream for draft 16 (naming the PUBLISH request id), on the PUBLISH request stream for draft 18 and later. The file publish waits for it, up to `--timeout` from the last switch, and replays a track switched on after its first pass from the start of the plan; a looping publish picks it up on its next cycle. Draft 14 and 15 do not wait. A downstream `SUBSCRIBE` that arrives while it waits is served afterwards
- `--timeout <seconds>` controls how long the publisher waits for inbound `SUBSCRIBE` requests; the default is 30 seconds
- repeated `--endpoint` options define the ordered failover list; `--retry <count>` is the number of retries after each endpoint's initial attempt
- `--sni <value>` overrides the TLS SNI sent to the relay, useful when `--endpoint` uses a raw IP address
- the authority sent to the relay (SETUP `AUTHORITY` on raw QUIC, `:authority` on WebTransport) is the endpoint host and port, without the port when it is 443, and with an IPv6 address in brackets; WebTransport to an IP address sends the `--sni` name instead of the address. Two cases differ: WebTransport with `--quic-stack quicst` always sends the port, and the `--sni` name whenever one is given; the libmoq backend always sends the endpoint host and port
- `--webtransport-allow-missing-reset-stream-at` sends the WebTransport CONNECT even when the relay omits the `reset_stream_at` transport parameter; the publisher logs a warning and stream resets use plain RESET_STREAM (see [WebTransport compliance](webtransport-compliance.md))
- `--paced` applies pacing only to media-object sends; setup and publish control messages are sent immediately. A media object whose media time has not arrived is set aside rather than waited on, so a higher-priority track (a lower SUBSCRIBE subscriber priority number, or an opt-in publisher priority) never holds back a lower-priority object that is already due. Before this, a paced publish where one track had the higher priority sent that track in real time and held the other until it finished
- `--loop` replays the input until the subscriber leaves. Each cycle advances group IDs and the media timestamps carried in each object (the CMAF `tfdt`, the LOCMAF base media decode time, or the LOC presentation timestamp) by the input's duration, so players see one continuous timeline. The loop period is the end of the video media, because video is the timeline master: audio that starts at or after that point is left out of the loop so it cannot overlap the next pass, and audio that ends before it leaves a short silent gap at the boundary. (Before, the period was the longest track, so a clip whose audio ran longer than its video left a video gap of the difference at every boundary.) The `--msf-timeline` and `--sap` timeline tracks are not rebased yet: they repeat the first pass each cycle, and the publisher warns about this. The opt-in `loop` case of `scripts/test-cat4moq-interop.py` (`--cases valid loop`) checks the CMAF `tfdt` advance against a Red5 relay with Playa
