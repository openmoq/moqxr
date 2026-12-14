# Build

This document covers local builds, optional picoquic transport dependencies, Windows requirements, release builds, and CI build behavior.

## Baseline Build

This is the default path for local development. It works on Linux, macOS, and Windows:

```bash
cmake -S . -B build -DOPENMOQ_RUN_PICOQUIC_SMOKE_TESTS=OFF
cmake --build build
ctest --test-dir build --output-on-failure
```

Using presets with the same `build/` output directory:

```bash
cmake --preset default
cmake --build --preset default
ctest --preset default
```

On Windows with the Visual Studio generator, the binary lands in `build\Release\` or `build\Debug\` depending on the config passed to `--build`.

The build also produces the reusable publisher API static library:

- Linux/macOS single-config builds: `build/libopenmoq_publisher.a`
- Visual Studio multi-config builds: `build\<config>\openmoq_publisher.lib`

The CMake target remains `openmoq_publisher_lib`, so projects that include this repository with `add_subdirectory(...)` should link that target. Projects that consume the raw archive directly should add `include/` to their include path and link the same transport dependencies used by the build, especially picoquic, picotls, OpenSSL, and platform socket libraries when picoquic transport support is enabled.

Configuring with `-DBUILD_SHARED_LIBS=ON -DOPENMOQ_INSTALL=OFF` builds `libopenmoq_publisher` and the managed picotls/picoquic libraries as shared libraries instead, for build-tree use; see `BUILD_SHARED_LIBS` in `docs/dependencies.md` for the constraints.

The example executables are not part of the default build
(`OPENMOQ_BUILD_EXAMPLES` defaults to `OFF`). To compile the MSFTS Publisher API
example, configure with examples enabled:

```bash
cmake -S . -B build -DOPENMOQ_BUILD_EXAMPLES=ON
cmake --build build --target openmoq-publisher-msfts-example
./build/examples/msfts-publisher/openmoq-publisher-msfts-example --help
```

Its CMake target links only `openmoq_publisher_lib`; it does not consume moq5
or picoquic APIs directly.

See `docs/dependencies.md` for details, including the interaction with
`OPENMOQ_BUILD_TESTS`.

## Managed Pico Dependencies

By default, CMake owns dependency checkouts under `<build>/_deps` and follows:

- `private-octopus/picoquic` `master`
- canonical `h2o/picotls` `master`, including its recorded submodules
- `openmoq/moq5` `main` when `OPENMOQ_USE_LIBMOQ_PUBLISHER=ON`

When managed moq5 is selected, CMake instead builds picoquic and picotls at the
revisions pinned in moq5's `scripts/setup_picoquic_deps.sh` and applies its
`patches/picoquic` and `patches/picotls` series when present. This supplies the
APIs required by moq5's adapters. Explicit picoquic/picotls source overrides
are not patched or updated; callers must supply compatible trees themselves.
An `OPENMOQ_LIBMOQ_SOURCE_DIR` override does not select these managed pins.

The first configure downloads the selected branches or pinned revisions. Later configures use a
successful-check timestamp in that build directory and contact upstream again
after 24 hours. If a required initial download or scheduled refresh cannot
reach upstream, configure fails instead of silently accepting a stale branch.
Configure output records each resolved source directory, tracking branch, and
commit. Run the configure command before an incremental build when you want the
daily dependency check; CI and release builds always configure first.

Set `OPENMOQ_DEPENDENCY_REFRESH_INTERVAL_HOURS` to change the interval. Setting
it to `0` checks on every configure.

## Build with Local Picoquic and Picotls

Explicit source overrides remain available for offline development or testing a
local dependency change. CMake never fetches, checks out, or otherwise modifies
an override directory.

Clone picoquic and canonical picotls to any convenient location and initialize
the picotls submodules:

```bash
git clone https://github.com/private-octopus/picoquic.git /path/to/picoquic
git clone --recurse-submodules https://github.com/h2o/picotls.git /path/to/picotls
```

Then point CMake at them:

```bash
cmake -S . -B build \
  -DOPENMOQ_PICOQUIC_SOURCE_DIR=/path/to/picoquic \
  -DOPENMOQ_PICOTLS_SOURCE_DIR=/path/to/picotls \
  -DOPENMOQ_RUN_PICOQUIC_SMOKE_TESTS=OFF
cmake --build build
ctest --test-dir build --output-on-failure
```

## Build with a System picoquic Package

Distribution packagers usually maintain picoquic and picotls as separate
packages and must not let moqxr download or compile its own copies. Configure
with `OPENMOQ_USE_SYSTEM_PICOQUIC=ON` to link an installed picoquic instead:

```bash
cmake -S . -B build \
  -DOPENMOQ_USE_SYSTEM_PICOQUIC=ON \
  -DCMAKE_PREFIX_PATH=/usr/local \
  -DOPENMOQ_RUN_PICOQUIC_SMOKE_TESTS=OFF
cmake --build build
ctest --test-dir build --output-on-failure
```

In this mode CMake never touches `<build>/_deps`, so it works with
`FETCHCONTENT_FULLY_DISCONNECTED=ON`. picotls is not located separately: the
installed picoquic's CMake export records the picotls it was built against.

The installed picoquic package must provide:

- picoquic's CMake CONFIG package (`picoquic-config.cmake`, installed by
  picoquic under `<prefix>/lib/cmake/picoquic`) exporting
  `picoquic::picoquic-core`, `picoquic::picoquic-log` and
  `picoquic::picohttp-core`. That means picoquic built with `BUILD_HTTP=ON` and
  `BUILD_LOGLIB=ON` (both are picoquic's defaults) and installed with
  `cmake --install`.
- picotls headers and static libraries at the location picoquic's export
  recorded when picoquic was configured (picotls has no install rules of its
  own, so its package stages `include/` and `libpicotls-*.a` by hand and
  picoquic is built with `PTLS_PREFIX` pointing at that prefix).
- `picoquic_internal.h`, `picohash.h`, and `picorbtree.h` next to `picoquic.h`.
  picoquic treats these as private and does not install them, but the
  Publisher's close-drain logic (`src/transport/picoquic_close_drain.h`) reads
  connection and stream state through them. They must be copied from the
  **same source revision** the installed libraries were built from; a header
  from another revision is a silent ABI mismatch. If the package installs them
  elsewhere, point `OPENMOQ_PICOQUIC_INTERNAL_INCLUDE_DIR` at that directory.

Use `CMAKE_PREFIX_PATH` or `picoquic_DIR` to locate a package outside the
default search prefixes. Configure output reports the package version and the
directory the private headers were taken from.

The `system-picoquic` CMake preset configures this mode but reuses `build/` as
its binary directory, the same as `default` and `default-make`. Those presets
configure `build/` with different generators (Ninja vs. Unix Makefiles), and
CMake does not support switching generators in place: reconfiguring an
existing `build/` with a different preset's generator corrupts the cache
rather than reconfiguring cleanly. Remove `build/` (or point the preset at a
separate binary directory) before switching to or from `system-picoquic` in an
existing build tree.

The following are not available with a system picoquic and are rejected at
configure time; use a source tree (managed or `OPENMOQ_PICOQUIC_SOURCE_DIR`)
for them:

- `OPENMOQ_RUN_PICOQUIC_SMOKE_TESTS=ON` (the loopback tests use private logging
  headers and, for most tests, picoquic's test certificates from its source
  tree; the TLS verification test uses the certificates in `tests/certs/`
  instead, see below)
- `OPENMOQ_PICOQUIC_THREAD_CHECK=ON` (requires picoquic itself to be compiled
  with `WITH_THREAD_CHECK`)
- libmoq (`OPENMOQ_USE_LIBMOQ_PUBLISHER=ON` or `OPENMOQ_LIBMOQ_SOURCE_DIR`); its
  drain-capable picoquic adapters are built from the picoquic source tree
- `OPENMOQ_PICOQUIC_SOURCE_DIR` / `OPENMOQ_PICOTLS_SOURCE_DIR` (contradictory)

With `OPENMOQ_INSTALL_DEVELOPMENT=ON`, the installed static Publisher library
does not bundle picoquic or picotls in this mode; consumers link the installed
picoquic package (which brings its picotls) together with OpenSSL.

## Build with quicst

[quicst](https://github.com/mondain/quicst) is a second transport for Raw QUIC and WebTransport. It needs no picoquic, picotls or moq5. OpenSSL is still required, for authorization and content protection.

Unpack a quicst release (0.2.0 or later), or build a source checkout with `cargo build --release -p quic-capi`, then point the build at it:

```sh
cmake -S . -B build -DOPENMOQ_ENABLE_QUICST=ON -DOPENMOQ_QUICST_ROOT=/path/to/quicst \
      -DOPENMOQ_ENABLE_PICOQUIC=OFF
cmake --build build
```

On macOS, the library in the 0.2.0 release records the path it was built at. Rename it before building:

```sh
install_name_tool -id @rpath/libquic_capi.dylib /path/to/quicst/native/macos-arm64/libquic_capi.dylib
```

Leave `OPENMOQ_ENABLE_PICOQUIC` on to build both and choose at run time with `--quic-stack picoquic|quicst`; picoquic is then the default. Asking for quicst also bypasses the moq5 publish route. The publisher links the quicst shared library, which must be present at run time.

Differences from the picoquic transport:

- WebTransport speaks drafts 16 and 17 and requires the relay to send the `reset_stream_at` transport parameter. `--webtransport-allow-missing-reset-stream-at` has no effect. moqx releases 0.3.6 and later send it.
- `--cc-algo` accepts `newreno` (default), `cubic` and `bbr`.
- Path quality reports no timer or spurious loss counts, and its minimum round-trip time is the smallest smoothed value seen.
- CI builds and tests it on Linux x86_64 and arm64 and on Apple silicon. Windows has not been tried; the quicst release has no import library for it.

## Windows Additional Requirements

picotls requires both `pkg-config` and OpenSSL headers and libraries. On Windows, install both and tell CMake where OpenSSL is:

```powershell
# One-time: install pkg-config shim and OpenSSL (skip if already present)
choco install pkgconfiglite openssl

cmake -S . -B build `
  -DOPENSSL_ROOT_DIR="C:\Program Files\OpenSSL-Win64" `
  -DOPENMOQ_RUN_PICOQUIC_SMOKE_TESTS=OFF
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

GitHub Actions workflows set `OPENSSL_ROOT_DIR` automatically from the runner's pre-installed OpenSSL, so no manual step is needed there.

## Useful CMake Options

- `-DOPENMOQ_ENABLE_PICOQUIC=ON|OFF`
- `-DOPENMOQ_ENABLE_SRT=ON|OFF` (default `ON`; SRT ingest is disabled with a
  message when libsrt is not found)
- `-DOPENMOQ_BUILD_TESTS=ON|OFF` (default `ON`)
- `-DOPENMOQ_BUILD_EXAMPLES=ON|OFF` (default `OFF`)
- `-DOPENMOQ_PICOQUIC_THREAD_CHECK=ON|OFF` (default follows
  `OPENMOQ_RUN_PICOQUIC_SMOKE_TESTS`; aborts on picoquic API calls from a thread
  other than the packet-loop thread)
- `-DOPENMOQ_INSTALL=ON|OFF` (default `ON` for a top-level build) and
  `-DOPENMOQ_INSTALL_DEVELOPMENT=ON|OFF` (default `OFF`; installs the public
  headers and a self-contained static Publisher library)
- `-DOPENMOQ_DEPENDENCY_REFRESH_INTERVAL_HOURS=24`
- `-DOPENMOQ_PICOQUIC_SOURCE_DIR=/path/to/picoquic` (explicit local override)
- `-DOPENMOQ_PICOTLS_SOURCE_DIR=/path/to/picotls` (explicit local override)
- `-DOPENMOQ_USE_SYSTEM_PICOQUIC=ON|OFF` (default `OFF`; link an installed
  picoquic package, see above)
- `-DOPENMOQ_PICOQUIC_INTERNAL_INCLUDE_DIR=/path` (system picoquic only:
  directory holding `picoquic_internal.h` when it is not next to `picoquic.h`)
- `-DOPENMOQ_LIBMOQ_SOURCE_DIR=/path/to/moq5` (explicit local override)
- `-DOPENMOQ_OPENSSL_ROOT_DIR=/path/to/openssl`
- `-DOPENSSL_ROOT_DIR=/path/to/openssl`
- `-DOPENMOQ_RUN_PICOQUIC_SMOKE_TESTS=ON|OFF`
- `-DOPENMOQ_USE_LIBMOQ_PUBLISHER=ON|OFF` (default `OFF`)
- `-DOPENMOQ_LIBMOQ_ENABLE_MVFST=ON|OFF` (default `OFF`) with
  `-DOPENMOQ_MVFST_PREFIX=/prefix` holding the mvfst, fizz, folly and fmt
  CMake packages: also builds libmoq's mvfst adapter so
  `--libmoq-backend mvfst` can drive raw QUIC (`moqt://`) endpoints through
  Meta's QUIC stack instead of picoquic. mvfst has no WebTransport facade in
  libmoq, so the option is refused on `--transport webtransport`.
- `-DOPENMOQ_LIBMOQ_ENABLE_MSQUIC=ON|OFF` (default `OFF`), optionally with
  `-DOPENMOQ_MSQUIC_ROOT=/path/to/msquic` (a checkout with the library built
  under `build/bin/`; empty uses an installed msquic CMake package): builds
  libmoq's MsQuic adapter for `--libmoq-backend msquic`. Raw QUIC only, and
  the managed MsQuic facade verifies against the platform trust store, so
  `--ca` and an `--sni` override are refused on that backend.

### Publish backend (temporary migration gate)

moqxr is migrating its publish path from the legacy MoqtSession/moxygen-style
transport onto the **libmoq** service tier. While the migration is being
reviewed, the backend is selectable:

- **`-DOPENMOQ_USE_LIBMOQ_PUBLISHER=ON`** — the production `Publisher` routes
  batch, live stdin, live SRT, and `LiveObjectSource` publishing through a
  managed checkout of `openmoq/moq5` `main`. The libmoq route splits
  `--namespace a/b` into the wire tuple `{a, b}`, resolves the root CA bundle
  the same way the legacy path does (`--ca`, then `SSL_CERT_FILE`, then the
  well-known system bundles) instead of relying on OpenSSL's compiled-in
  default directory, and honours `--paced` and `--loop` for batch input.
- **local libmoq override** — setting `OPENMOQ_LIBMOQ_SOURCE_DIR` builds and
  validates that source tree even when the legacy backend remains selected.
- **Caller-supplied catalog exception** — a `LiveObjectSource` using
  `LiveCatalogMode::kSourceObject` is routed through `MoqtSession` in either
  configuration. This preserves catalog formats such as MSFTS `"m2ts"` that
  libmoq's current RAW/CMAF media sender cannot author.
- **default (`OFF`)** — publishing stays on the legacy MoqtSession path.

Configure-time output reports both, e.g.:

```
-- OpenMOQ: libmoq available .......... ON
-- OpenMOQ: publish backend .......... legacy MoqtSession (set -DOPENMOQ_USE_LIBMOQ_PUBLISHER=ON for libmoq)
```

This gate is **temporary** — it will be removed once the libmoq publish path is
accepted as the default. An injected `TransportFactory` always forces the legacy
path regardless of this option.

For a local checkout override:

```bash
cmake -S . -B build-libmoq \
  -DOPENMOQ_LIBMOQ_SOURCE_DIR=/path/to/moq5 \
  -DOPENMOQ_USE_LIBMOQ_PUBLISHER=ON
cmake --build build-libmoq
ctest --test-dir build-libmoq --output-on-failure
```

## Release Builds

GitHub Actions publishes release archives for Linux, macOS, FreeBSD, and Windows:

- pushing a `v*` tag builds release artifacts and attaches them to the matching GitHub Release
- running the `Release Builds` workflow manually uploads the same archives as workflow artifacts
- manual runs can also publish a GitHub Release when you provide a `release_tag` such as `v0.1.0`
- CI and release use the managed dependency flow. Native-backend jobs resolve
  picoquic `master` and canonical picotls `master` during configure; managed
  libmoq jobs use moq5's pinned revisions and patch series instead
- Linux, macOS, and FreeBSD archives are `.tar.gz` and contain `openmoq-publisher`, `libopenmoq_publisher.a`, `include/`, `docs/`, `README.md`, and `LICENSE`
- Windows archives are `.zip` and contain `openmoq-publisher.exe`, `openmoq_publisher.lib`, `include/`, `docs/`, `README.md`, and `LICENSE`

## CI

GitHub Actions builds and tests the project on:

- the default legacy backend on `ubuntu-24.04`, `macos-latest`, and
  `windows-latest`
- the opt-in libmoq backend on `ubuntu-24.04`, including the
  `openmoq-publisher-libmoq-translation-tests` target
- a build against an installed (system) picoquic on `ubuntu-24.04`
- the quicst transport alone, against the released quicst library, on
  `ubuntu-24.04`, `ubuntu-24.04-arm` and `macos-latest`

The Linux jobs and the Linux release build are pinned to `ubuntu-24.04`, not
`ubuntu-latest`. The release binary links against the runner's glibc, and a
newer image raises the minimum glibc the archive needs (v0.4.19 was built on
an image that required glibc 2.42 and did not start on Ubuntu 24.04).

Every lane runs CMake configure, the full default build, a static-library
existence check, and CTest. The libmoq lane also resolves `openmoq/moq5` `main`
during configure.

## TLS Test Certificates

`openmoq-publisher-picoquic-tls-verify-tests` uses its own test PKI in
`tests/certs/` (a test CA plus RSA, Ed25519, and P-384 server certificates)
instead of picoquic's `certs/`. picoquic's certificates name their hosts only
in the subject CN. OpenSSL 4 no longer matches host names against the CN, so
verified handshakes against them fail with TLS alert 42 (`bad_certificate`)
when moqxr is built against OpenSSL 4, which is Homebrew's default `openssl`.
The test leaves carry their host in `subjectAltName` and have no IP SAN, so the
test's connection to `127.0.0.1` still fails host verification as intended.

`tests/certs/generate.sh [openssl-binary]` recreates the whole set under a new
CA and discards the CA key, so individual certificates cannot be renewed on
their own. The private keys under `tests/certs/` are test-only and used only by
loopback servers. The other loopback tests still use picoquic's `cert.pem`
because their clients do not verify it.
