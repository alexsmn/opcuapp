# vcpkg overlay ports

Status: Living reference
Last verified against code: 2026-11-27 (open62541: the root asks for
`openssl`; the Designer's manifest names open62541 too); 2026-11-21 (pcre2 overlay added; vcpkg bumped to
93ad765c7b: qtbase and open62541 re-cut, boost-locale dropped);
2026-11-15 (open62541 overlay added);
2026-11-07 (vcpkg bumped to a2f9862da6: qtbase
re-cut, opentelemetry-cpp dropped; 2026-08-16 for the rest)

<!-- doc-citations: external sdk/ include/boost/ libs/locale/ -->
<!-- `sdk/...` in this document is opentelemetry-cpp's own tree, named so a
     reader can find the upstream code an overlay patches. It is not in this
     repository and must not be repointed at anything that is. -->

Local overrides of upstream vcpkg ports. **An overlay added here reaches every
product automatically — there is nothing to wire up per product, and nothing to
add to a second file.**

That is worth stating plainly, because the arrangement it replaced failed
silently. vcpkg reads `overlay-ports` from the `vcpkg-configuration.json` beside
the *manifest*, not beside the source root, and until ADR 0011 phase 6 there was
one manifest — the repo root's — with the config next to it. Phase 6 gave every
product its own `vcpkg.json`, so every product became its own manifest root and
the root config was beside none of them. All 25 quietly resolved against
unpatched upstream ports for a week: nothing failed, because an overlay's
absence is not an error, and the only visible trace was a missing patch name in
`vcpkg_installed/<triplet>/share/<port>/vcpkg_abi_info.txt`.

What carries the overlay now is `scada_product_prologue()`
(`build-support/ScadaProductBase.cmake`), which runs before `project()` — and so
before the vcpkg toolchain — and appends `<search root>/ports` to
`VCPKG_OVERLAY_PORTS`. The search root is the tree root in the monorepo and the
product root in an export, and `ports/` sits directly beneath it in both
(`tools/export/products.toml` gives every code product its own copy). One
statement of the path, both layouts, every product.
`scada_overlay_ports_check` (ctest, at the repo root) pins it.

Two consequences to know about:

- **A `vcpkg-configuration.json` is no longer how an overlay reaches a build.**
  The repo root still has one, and so does `gcp/free-tier/build/`. Both are now
  belt-and-braces — the prologue covers those configures too, and vcpkg accepts
  the same directory listed twice. Leave them; do not treat them as the place to
  add the next overlay. Whether either was still worth keeping was asked and
  **settled on 2026-08-31: both stay.** The backlog entry that asked is gone,
  so a later reader finding these two files redundant is re-deriving a
  question that has an answer — this paragraph is it.

  **`gcp/free-tier/build/` is not a manifest directory**, whatever its
  `vcpkg.json` used to suggest — that file was deleted on 2026-08-16 and
  `build-package.sh` passes no `VCPKG_MANIFEST_DIR` at all. The directory is
  reached as `-DVCPKG_OVERLAY_TRIPLETS`, for the `*.cmake` triplets in it, and
  `x86_64-linux-gnu.toolchain.cmake` is copied out of it by path. So a
  `vcpkg-configuration.json` there is beside no manifest and can reach no
  build's overlay — which is a sharper reason to leave it alone than
  belt-and-braces.
- **`ports/` must exist or not be named at all.** vcpkg rejects an overlay path
  that is not an existing directory, which is why the prologue guards on
  `IS_DIRECTORY`. Deleting the last overlay therefore means deleting this whole
  directory, and no other edit.

To check whether a given build really got an overlay, read the port's
`vcpkg_abi_info.txt` in that build tree's `vcpkg_installed` — it lists the patch
files by name. Version numbers prove nothing here: the overlays are copied from
the same upstream version they override.

**Port files are stored verbatim, line endings included.** `.gitattributes` here
marks everything under a port directory `-text`, exempting it from the repo-wide
`* text=auto eol=lf`. Seven files in the qtbase port are CRLF upstream (thirteen
until the 2026-11-07 vcpkg bump, when upstream converted six), and normalizing them would make `diff -r` against the vcpkg checkout report
whole-file differences rather than the handful of lines we actually changed —
which is the whole re-sync workflow. The glob covers new port directories
automatically; no per-port line is needed.

**Everything here is temporary by construction.** An overlay port is a patch we
carry because upstream has not taken the fix yet. Each entry below records the
exact condition under which it must be deleted. When that condition is met,
delete the port directory — and, if it was the last one, this whole directory
rather than carrying it forward. Nothing else has to change: the prologue stops
naming a `ports/` that is not there.

## opentelemetry-cpp — dropped 2026-11-07

Carried from 2026-07-25 until the vcpkg bump to `a2f9862da6` (2026-11-07),
which brings opentelemetry-cpp 1.29.0. Both patches it held fixed
a `condition_variable` notifier that did not hold the waiter's mutex, so a
wakeup was lost and the worker slept out its whole interval. Upstream 1.29.0
fixes both, so the overlay was deleted rather than re-synced. Checked against
the v1.29.0 source, not the version number (2026-11-07):

- **`restore-metric-reader-shutdown-lock.patch`** — a `MeterProvider` shutdown
  stall of one export interval; `scada_metrics_unittests` hanging forever. In
  [v1.29.0](https://raw.githubusercontent.com/open-telemetry/opentelemetry-cpp/v1.29.0/sdk/src/metrics/export/periodic_exporting_metric_reader.cc)
  `OnShutDown` stores `is_stop_requested_` under `cv_m_` before notifying,
  which closes the same window the restored lock did. v1.28.0 still notified
  bare.
- **`fix-batch-span-processor-lost-wakeup.patch`** — `OtelTraceSinkTest`
  sporadically seeing zero spans after a ~5 s `ForceFlush`. In
  [v1.29.0](https://raw.githubusercontent.com/open-telemetry/opentelemetry-cpp/v1.29.0/sdk/src/trace/batch_span_processor.cc)
  `ForceFlush`'s `break_condition` and `Shutdown` take `cv_m` around the
  store-and-notify, `NotifyCompletion` holds `force_flush_cv_m` around
  publishing the sequence, and `DoBackgroundWork` releases `cv_m` before
  `Export()` — the same lock order the patch introduced. Upstream's worker
  predicate does not check `is_shutdown`, which the patch added; it does not
  need to, since shutdown now sets the force-wakeup flag under `cv_m`.

The patches themselves are in `git log -- ports/opentelemetry-cpp`, along with
the measurements (19/100 stalled runs unpatched, 0/200 patched).

**If either symptom comes back**, it is this shape again, so look there first.
One instance was never patched and is **still upstream at v1.29.0**:
`CollectAndExportOnce` publishes `force_flush_notified_sequence_` and notifies
`force_flush_cv_` without `force_flush_m_`, while `OnForceFlush` waits on that
sequence under `force_flush_m_`. By analogy it should cost a late metrics
force-flush rather than a wrong result, and it has never been tied to an
observed failure, so it was left alone rather than patched speculatively.

## qtbase

Copied verbatim from vcpkg `93ad765c7b` (qtbase 6.11.3) plus a
two-line addition
to `cmake/qt_install_submodule.cmake` — no patch file, because the changed file
belongs to the port rather than to the upstream source. Same rule as above:
keeping the rest byte-identical is what makes a re-sync on a vcpkg bump
mechanical (`diff -r` against the upstream port should report that one file and
nothing else).

Without it, **every Qt *submodule* port hard-fails on a Mac that has only the
Command Line Tools** — `qtsvg`, `qttranslations` and `qttools` all die during
configure with

```
CMake Error: Can't determine Xcode version. Is Xcode installed?
```

`qtbase` itself builds, which is what makes this confusing: its own portfile
already passes `-DQT_NO_XCODE_MIN_VERSION_CHECK:BOOL=ON`, carrying the comment
"The cmd line tools are missing xcodebuild" (`portfile.cmake`). The shared helper
that every submodule port funnels through passes only
`QT_FORCE_WARN_APPLE_SDK_AND_XCODE_CHECK`, and that flag does not cover this
check: in Qt's `QtPublicAppleHelpers.cmake` it demotes the SDK-version and
Xcode-version *comparisons* to warnings via `${message_type}`, but the
"can't determine the version at all" branch is an unconditional `FATAL_ERROR`
guarded solely by `if(NOT QT_NO_XCODE_MIN_VERSION_CHECK)`. So the overlay adds
that flag to the helper, mirroring what `portfile.cmake` does — including
listing the variable in `MAYBE_UNUSED_VARIABLES`, since it is Apple-only and
would otherwise warn on every other platform.

This is not a baseline-pin problem and bumping vcpkg will not fix it by itself.

Fixing the helper rather than the three leaf ports is deliberate: it is where the
defect is, it covers any Qt submodule port added later, and it is one overlay to
re-sync instead of three. The cost is that `qtbase`'s ABI hash changes, so
`qtbase` and every Qt submodule rebuild from source once — vcpkg hashes the whole
port directory and does not know this file is only copied into
`share/qtbase/` at install time.

**Drop this overlay when:** a vcpkg baseline we upgrade to passes
`QT_NO_XCODE_MIN_VERSION_CHECK` (or otherwise stops the Xcode-version check from
being fatal) inside `ports/qtbase/cmake/qt_install_submodule.cmake`, not merely
in `ports/qtbase/portfile.cmake` — the latter has done so for a long time and is
not what is missing. Absent as of `f3e10653cc` (checked 2026-08-08) and again
at `a2f9862da6` (checked 2026-11-07, when the overlay was
re-cut from that commit), and at `93ad765c7b` (checked 2026-11-21, re-cut again; Qt
6.11.3's
[QtPublicAppleHelpers.cmake](https://raw.githubusercontent.com/qt/qtbase/v6.11.3/cmake/QtPublicAppleHelpers.cmake)
still raises the bare `FATAL_ERROR` under `if(NOT QT_NO_XCODE_MIN_VERSION_CHECK)`). Installing
full Xcode on the affected machine also makes it moot, but the overlay is what
keeps a Command-Line-Tools-only Mac able to build the client from a clean tree.

## open62541

Copied verbatim from vcpkg `93ad765c7b` (open62541 1.4.22), plus one feature,
`alarms-conditions`, in `vcpkg.json` and `portfile.cmake`. Nothing else differs
(`diff -r` against the upstream port shows those two files only). Added
2026-11-15 (backlog 1055), with the user's approval, as a dependency decision.

**Only the superproject root asks for the feature**, for the
`foreign_server_e2e_tests` fixture (`test/e2e/foreign_server/`). Two manifests
name open62541: the root's, and `designer/vcpkg.json` since 2026-11-23 (the
Designer's own OPC UA client, `openssl` and `subscriptions`). Both resolve
through this overlay, so the Designer builds it too, without
`alarms-conditions`. It still travels in every export, because every code
product claims `ports/` whole. That is harmless — an overlay for a package a
product does not depend on is never read — but it does mean the published
client, core and common repositories carry it.

**The root also asks for `openssl`** (2026-11-27), the upstream port's own
feature, which passes `-DUA_ENABLE_ENCRYPTION=OPENSSL`
([portfile.cmake at `93ad765c7b`](https://raw.githubusercontent.com/microsoft/vcpkg/93ad765c7b66ab9ce97469ec23a90b15c3a14ee5/ports/open62541/portfile.cmake),
verified 2026-11-27). The fixture's `--encrypted` mode needs it for its
Basic256Sha256 endpoint and to generate its certificate
(`UA_CreateCertificate`). Nothing in the overlay changed for it. Adding it
changed the root's open62541 package ABI, so **only a root build tree**
re-installs open62541 at its next configure; the Designer already asked for
`openssl` and is not affected.

**What it enables.** open62541's Alarms & Conditions
(`UA_ENABLE_SUBSCRIPTIONS_ALARMS_CONDITIONS`), which the fixture needs to serve
a real Condition. Without it, a foreign server's events carry no ConditionId,
and the client's Part 9 Acknowledge could only be tested by handing it a
target. open62541 refuses A&C without events and the full namespace zero
([CMakeLists.txt at v1.4.21](https://raw.githubusercontent.com/open62541/open62541/v1.4.21/CMakeLists.txt),
the `FATAL_ERROR` "Unable to enable A&C without UA_ENABLE_SUBSCRIPTIONS_EVENTS
and full namespace 0"), so the feature also brings `subscriptions-events` and
`-DUA_NAMESPACE_ZERO=FULL`. Upstream marks A&C EXPERIMENTAL and prints a
configure warning saying so.

**The full namespace zero needs a second source.** It is generated from the
OPC Foundation's `UA-Nodeset`, which open62541 carries as the `deps/ua-nodeset`
git submodule. The release tarball `vcpkg_from_github` fetches does not include
it, and open62541's configure then tries `git submodule update` and fails. The
portfile therefore fetches `OPCFoundation/UA-Nodeset` at
`d1bb6a22125bd7cd986272b1ee98a18a91d76fff`, the commit v1.4.22 pins
([GitHub contents API at v1.4.22](https://api.github.com/repos/open62541/open62541/contents/deps/ua-nodeset?ref=v1.4.22),
verified 2026-11-21; v1.4.21 pinned the same commit), and passes it as `UA_NODESET_DIR`, which is a cache
variable in open62541's CMake. **On a version bump, re-read that pin**:
a different open62541 pins a different nodeset commit, and a mismatched
nodeset fails the namespace-zero generation rather than reporting itself.

**Cost.** The full namespace zero makes open62541 noticeably bigger and slower
to build than the reduced default. It is paid once per cache miss, and only by
a root configure.

**Drop this overlay when:** the upstream vcpkg port exposes Alarms & Conditions
as a feature (with the full namespace zero it requires). Request that feature
from the root manifest instead, and delete this directory. Absent at
`a2f9862da6` (checked 2026-11-15) and at `93ad765c7b`
([portfile.cmake](https://raw.githubusercontent.com/microsoft/vcpkg/93ad765c7b66ab9ce97469ec23a90b15c3a14ee5/ports/open62541/portfile.cmake)),
checked 2026-11-21. A second way out is
for the fixture to stop needing a real Condition, which would also mean
dropping the end-to-end acknowledge test.

## pcre2

Upstream's port at vcpkg `93ad765c7b` (pcre2 10.49, `"port-version": 2`) with
`portfile.cmake` and `vcpkg.json` taken from
[microsoft/vcpkg#55218](https://github.com/microsoft/vcpkg/pull/55218) at its
head `6419fa299c`. That PR was open, not merged, on 2026-11-21. The other four
files are byte-identical to the upstream port, so `diff -r` against it should
report those two files only. Added 2026-11-21.

**Why.** For the `jit` feature, which `platform-default-features` turns on, the
upstream portfile reads the `deps/sljit` gitlink from
`https://api.github.com/repos/PCRE2Project/pcre2/contents/deps/sljit?ref=pcre2-10.49`,
without credentials. GitHub-hosted runners share their addresses, so that call
regularly gets the anonymous rate limit's 403. vcpkg treats a 403 as
non-transient and fails the port. That failed the first Ubuntu CI run on the
new pin (scada-client run 44952051169, 2026-11-21): `curl operation failed with
response code 403`, then `building pcre2:x64-linux failed`. The PR's release
path downloads the official release tarball, which already includes the sljit
sources, and checks its SHA512 instead.

**Checked 2026-11-21:**
- The tarball's SHA512 matches the one in the portfile.
- The tarball contains `pcre2-10.49/deps/sljit/sljit_src/`.
- `vcpkg install pcre2[jit]` from this overlay at `93ad765c7b` (arm64-osx)
  configured with `PCRE2_SUPPORT_JIT=ON` and made no API request.

The PR also rewrites the `--head` path as a shallow git clone. That path is
carried too, unexercised, because we never build `--head`.

**Drop this overlay when** a vcpkg baseline we upgrade to has a pcre2 port that
no longer calls `api.github.com`, whether through #55218 or another change.
Check by grepping that port's `portfile.cmake` for `api.github.com`; the port
version alone does not prove it.

## boost-locale — dropped 2026-11-21

Carried for one day, 2026-11-21, for the 2.6.6 Client release: vcpkg's own
CMake 4.5 fix
([microsoft/vcpkg#55069](https://github.com/microsoft/vcpkg/pull/55069),
commit `5ad42ec00d`), because the GitHub Windows runner's CMake 4.5.0 rejects
boost-locale 1.92.0's `source_group(TREE ...)` with "is not a prefix of file".
Deleted by the bump to `93ad765c7b`, whose boost-locale port is byte-identical to the
overlay (`fix-source-group.patch`, `"port-version": 1`; compared with `diff`,
2026-11-21). The overlay and its full write-up are in
`git log -- ports/boost-locale`.
