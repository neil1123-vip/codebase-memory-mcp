# Go package compiler facts

This optional pilot helper exports a manifest-scoped snapshot from the Go
compiler's package and type information. It uses only the standard library and
does not change the graph or install anything.
One batched `go list` supplies package/build metadata and dependency export
data; selected local packages are checked with `go/parser` and `go/types`.
The helper does not use `golang.org/x/tools`.

## Run

Build the helper with the same Go version used to inspect the target project:

```sh
go build -o .tmp-go-facts-helper ./scripts/go-package-facts/main.go \
  ./scripts/go-package-facts/compact.go ./scripts/go-package-facts/handler_returns.go
.tmp-go-facts-helper --root /path/to/project \
  --manifest /path/to/discovery-manifest.json \
  --go /path/to/matching/go \
  --packages ./... \
  --cache /path/to/compiler-facts-cache
```

The helper requires an existing dependency cache or vendor directory. Its
`go list -deps -e -export -compiled -test -json` step can compile packages into
the Go build cache. It never runs project tests or `go generate`.

Place temporary build/cache files under the workspace's `.tmp-*` paths and
remove them after validation. `GOCACHE` and `GOTMPDIR` can select those paths;
the helper does not redirect `HOME`.

The manifest is mandatory:

```json
{
  "files": [
    {"path": "pkg/client.go", "sha256": "<lowercase SHA-256 of source bytes>"}
  ]
}
```

Paths must be canonical, relative to the explicit root, and use `/`. Root
escapes, duplicate files, symlink aliases, stale hashes and `.tmp-rebase-*`
components are rejected, including case variants and temporary discovery roots.
Only `.go` entries are admitted. Files needed for type
checking can be read outside the manifest, but their declarations cannot become
internal graph targets.

## Output contract

Successful invocation writes one JSON object and a newline to stdout.
Analysis, validation and budget failures also return JSON with
`status: "degraded"` and `complete: false`; check these fields rather than the
process exit status. Invalid CLI syntax is handled by Go's flag parser.

The object has `schema: 1`, `language: "go"` and the following collections:

| Field | Content |
| --- | --- |
| `files` | Sorted manifest-admitted paths and source hashes. |
| `packages` | Checked package IDs, import paths, test variants and errors. |
| `types` | Structured compiler types, including private project fields. |
| `symbols` | Compiler object identities and their declaration information. |
| `sites` | Call spans, dispatch kinds, compiler targets and argument types. |
| `context` | Toolchain, environment, build flags and input fingerprints. |
| `cache` | Context key, per-package keys, admitted package files and reuse/check diagnostics. |
| `errors` | Analysis-level failure messages. |

IDs in `types` and `symbols` are positive integers, starting at 1. A missing or
zero reference means unknown. Package IDs preserve `go list` test variants such
as `example.org/pkg [example.org/pkg.test]`; `packages.path` retains the base
import path and `for_test` names the tested package.

Pointer, slice, array, map and channel wrappers can share an ID only when their
direct children are the same `go/types.Basic` objects; array length, channel
direction and both map children are also part of that identity. Named, alias,
type-parameter and other compound children retain separate wrapper IDs. This
keeps ID-based recursive projection cuts unchanged; serialized shape equality
alone never establishes compiler identity. The ordinary limits still apply.

Helper version `go-package-facts-2` includes `cache.package_files`: each package
key has a sorted, unique list of selected, manifest-admitted root-relative source
paths. Test variants retain their own memberships. At most 50,000 packages and
200,000 package/source memberships are exported. The native loader validates
this contract before using package-key differences to seed incremental work.

Named and alias type records include an optional `origin_symbol` reference into
`symbols`. Generic instances refer to their original TypeName declaration, while
their `args` and underlying fields retain the instantiated types. Consumers
resolve internal type identity through this symbol's admitted declaration;
`name` and `package` are descriptive and must not be used to guess a graph target.
An absent or zero origin means that the declaration was not admitted. External
origins retain export-only provenance. The reference is additive to schema 1.
Generic named and alias records also include `type_params`: references to
`type_param` records in declaration order, with constraints in `underlying`.
Instances keep that declaration order and place concrete arguments in `args`;
field order does not determine the parameter-to-argument mapping.

All spans are UTF-8 byte offsets with exclusive ends. A declaration includes
`path`, `sha256`, `start`, `end`, `name_start` and `name_end`. Call sites include
the whole call's `start`/`end` and the invoked expression's
`callee_start`/`callee_end`. `type` references the invoked expression's compiler
type; `args` contains instantiated generic type arguments and `arguments`
contains the types of value arguments.

Dispatch is `static`, `interface`, `function_value`, `builtin`, `conversion` or
`unknown`. A call on the result of a same-package factory returning
`net/http.Handler` can bind to the external `net/http.HandlerFunc.ServeHTTP`
method. This requires selected manifest source proving a single concrete
`HandlerFunc` return and supports one direct forwarding function. The call
retains the interface receiver type. Other interface calls retain interface
dispatch. A local variable
initialized by a single `:=` from a direct function or concrete method and used
only as a callee or passed directly by value as an argument has a static target
at its own call sites. Calls through the passed value and other unproven
function variable calls retain dynamic dispatch.

For `net/http.HandleFunc` and bound `(*net/http.ServeMux).HandleFunc`
registrations, `handler_symbol` optionally identifies an admitted project
function or concrete method passed directly as the callback. It belongs to the
registration occurrence and does not report an invocation of the callback.
Function variables, literals and interface method values have no such symbol.

Internal symbols require an exact admitted source hash and declaration span,
with `internal: true` and `location_status: "exact"`. A target in an unadmitted
project file becomes `unknown` with `reason: "declaration_not_admitted"`.
External compiler symbols currently use `internal: false`,
`location_status: "export_only"` and omit the declaration span. Their package,
signature, receiver and structured types remain available. Consumers must not
match these symbols to project declarations by name.

Ill-typed packages have their calls downgraded to `unknown` with
`reason: "ill_typed_package"`. Other complete packages can remain in a degraded
snapshot. Whole-run failures clear all `sites`, `symbols` and `types`.
Consumers must check `complete` before publishing a complete compiler snapshot.

## Package index protocol

Pass `--package-index` with a writable `--cache` to select schema 2,
`kind: "go_package_index"` and helper version `go-package-facts-3`. Omitting
this flag retains the schema 1 output and combined budgets described above.
Schema 2 does not flatten all selected packages into global fact arrays.

The index keeps the full `context` and `cache` fields. Every manifest file has
`path`, `sha256`, `byte_length`, `selection` and exact `package_ids`, including
shared base/test memberships. An inactive file has `selection: "not_selected"`,
an empty membership array and `reason: "not_selected_by_go_list"`. This reason
describes the current build context and package patterns; it does not prove
that a build tag caused the exclusion.

Each selected package has its original metadata plus `status`, a SHA-256
`key`, its sorted admitted `files`, and a `fragment` descriptor or null:

| Status | Meaning |
| --- | --- |
| `complete` | One whole package was checked or reused successfully, including packages with no calls. |
| `ill_typed` | Source or dependency checking failed. No fragment is admitted. |
| `budget` | That package exceeded a type, symbol, site or byte limit. No package prefix is admitted. |
| `unprocessed` | A known package could not be admitted before a run limit. No fragment is admitted. |

Successful descriptors contain `file: "package-<key>.json"`, the SHA-256 and
`byte_length` of its exact compact JSON bytes, and `types`/`symbols`/`sites`
counts. Fragment objects retain the existing capitalized `packageCache`
fields: `Key`, `HelperSHA256`, `PayloadSHA256`, `Package`, `Types`, `Symbols`,
`Sites`. IDs are local to each fragment. Consumers must validate the file
descriptor, package/helper/payload identities, local references, membership,
admitted source hashes and exact spans before use.

`cache.package_keys` and `cache.package_files` include every selected package,
even failures. A package without a usable recursive compiler key receives a
context-sensitive diagnostic key; it cannot reuse a successful cache entry.
Recursive package keys bind the selected schema so schema 2's strict local-import
policy cannot reuse schema 1 facts.
Other complete packages can be reused even when an unrelated package or test
variant fails. Source/config/export/path changes invalidate the corresponding
evidence; partially checked local imports propagate errors to consumers.

`inventory_complete` proves that the full Go list stream and actual package
memberships were collected. `input_snapshot_stable` is set only after final
source, configuration, export and path-identity rechecks, including inactive
manifest files. Complete fragments can be written earlier by temporary file
and rename, but they confer no authority until the final index is published.
An invalidated run removes its fragment references. Hard CLI deadlines retain
the existing fail-closed behavior and can return an empty partial index with
both flags false. Unreferenced cache files are never current evidence.

The index is `status: "ok", complete: true` only when every selected package is
complete. Otherwise it is `status: "partial", complete: false`; consumers must
also require both inventory/snapshot flags before using any fragment. A shared
file can gain compiler authority only when all its actual package variants
are complete. An unrelated failed package does not block complete files.
The derived `summary` reports complete/failed/unprocessed packages and
authoritative/variant-blocked/unselected files; it is not an authority check.

Per-package type/symbol/site limits and the whole-run deadline are unchanged.
`--max-bytes` bounds each fragment, the final index, and the sum of referenced
fragment bytes, including reused fragments. After the aggregate byte budget
is exhausted, later packages remain `unprocessed`. Local namespaces avoid
the schema 1 combined type/symbol limit; they do not imply unbounded memory.
Consumers must bound retained projections and preserve fragment lifetimes.

Before schema 2 advances to the next selected package, it drops the previous
exact package variant's direct `types.Info` and AST references. It does not
discard a dependency merely because an earlier caller imported it: the
dependency still needs its own export turn. Semantic packages, declaration
locations, source buffers and file positions remain available for later imports
and exact references. The final package remains until analysis returns. A package
that hit the fragment cache can also acquire syntax through a later import after
its export turn, and that syntax can remain until return. This local release does
not bound all retained type graphs or the helper's peak memory.

## Chunk index protocol

Pass `--chunk-index` with a writable private `--cache` directory to select
schema 3, `kind: "go_chunk_index"`, `profile: "chunk_index_v1"` and helper
version `go-package-facts-4`. This flag excludes `--package-index`; schema 1
and schema 2 retain their existing output and limits. This profile does not
read or reuse earlier chunk files, and `cache.hit` remains false.

The complete manifest, context, package keys and exact file/variant memberships
remain in the index. Files with the same complete sorted `package_ids` set
form one candidate group. Each exact variant uses one exporter for all files
in that group, sharing compiler object identities without JSON-shape merging.
A candidate that exceeds a per-variant or per-group limit splits in half at a
file boundary and retries. Single-file failures remain explicit diagnostics.
Each selected file belongs to exactly one final chunk, including refused and
unprocessed chunks. Unselected files belong to none.

Root `chunks` contains `key`, sorted `files` (path strings), sorted
`package_ids`, `status` and `fragments`; non-complete chunks also carry a
nonempty `reason` and an empty fragments array. A complete chunk has exactly
one fragment per exact package variant, in `package_ids` order. Descriptors
contain `package_id`, the exact package `key`, `file`, compressed `sha256` and
`byte_length`, expanded `raw_sha256` and `raw_byte_length`, and
`types`/`symbols`/`sites` counts. The basename is
`chunk-<sha256(chunk-key + ":" + package-key)>.json.gz`, hashing the 129 ASCII
bytes of the two lowercase SHA-256 strings and colon.

Each independently compressed gzip member expands to the existing seven-field
`packageCache` JSON, including its payload hash and local reference IDs. Sites
must belong to that exact variant and one of the chunk's files. The chunk key
binds the profile, helper hash, configured site/byte limits, ordered file
path/hash pairs and exact variant/package-key map. A package entry has no
schema-2 `fragment` field; it becomes complete only if all its chunks completed.
File authority still requires all actual package variants to be complete.

The root `budgets` makes this profile's separate cumulative contract explicit:

| Field | Bound |
| --- | --- |
| `max_chunk_raw_bytes` | `--max-bytes`, at most 32 MiB across all variants in one chunk |
| `max_chunk_sites` | `--max-sites`, at most 100,000 across all variants in one chunk |
| `max_referenced_compressed_bytes` | `--max-bytes`, at most 32 MiB of referenced gzip files |
| `max_expanded_bytes` | 256 MiB across all published expanded fragments |
| `max_encoded_bytes` | 512 MiB in the bounded wire-encoding ledger |
| `max_export_attempts` | Twice the selected file count, including refused split candidates |

Each variant keeps the original 50,000 type and symbol limits. The ledger
fields `referenced_compressed_bytes`, `expanded_bytes`, `encoded_bytes` and
`export_attempts` report actual usage. `encoded_bytes` counts every byte
accepted by the bounded `json.Encoder` writer, including a failed attempt's
accepted prefix and each newline, plus the exact header-growth bytes reserved
before injecting the three hashes. Each cache body is encoded once with empty
key/helper/payload fields, hashed, and given the fixed canonical header. The
shared suffix is not encoded or charged twice. Candidates later split or refused
remain charged. The resulting wire bytes exactly match `json.Marshal`; the
encoder newline is charged but omitted from the compressed fragment.
Metadata hashes do not count. This ledger does not measure encoder internal
allocations or CPU; the existing context deadline and attempt limit bound
repeated export attempts.

The producer prepares and compresses every variant before reserving the whole
group's cumulative compressed/expanded allowance and writing by temporary file
and atomic rename. No group prefix gains authority. Exhausting a cumulative
limit leaves the current and later chunks unprocessed with full membership
diagnostics. References confer authority only after final source/config/export/
identity checks set `input_snapshot_stable`; invalidation clears all references.
The private directory is session-owned transport, not an indefinitely growing
shared chunk cache. One native preflight and at most one native consumption
pass each have the explicit 256 MiB expanded bound; native type projections
must remain independently bounded and be released between chunks.

## Compact chunk index protocol

Pass `--chunk-index-v2` with a writable private `--cache` to select schema 4,
`kind: "go_chunk_index"`, `profile: "chunk_index_v2"` and helper version
`go-package-facts-5`. It excludes both `--package-index` and `--chunk-index`.
The complete manifest, exact variants, chunk membership, validation, splitting
and all numeric budgets remain unchanged. Earlier routes keep their existing
formats; there is no automatic format fallback or cache reuse.

Each gzip member contains exactly these six fields, in this order:

```json
{"Key":"<sha256>","HelperSHA256":"<sha256>","PayloadSHA256":"<sha256>","Strings":[],"Schemas":[],"Root":[]}
```

`Root` represents the original ordered `Package`, `Types`, `Symbols` and
`Sites`. `Strings` contains unique UTF-8 text in logical first-encounter order;
NUL is rejected. `Schemas` contains unique `[family,slot0,...]` signatures in
object first-encounter order, with increasing field slots. Families 0 through 6
are root, package, type, member, symbol, location and site. Their slots follow
the original field order. A schema describes independent records without
merging their identities.

Site slot 15 is the optional `handler_symbol`. Readers with this slot support
still accept earlier fragments; deploy the updated reader with the helper.

| Logical value | Compact value |
| --- | --- |
| Absent field | Slot omitted from the record's schema |
| Null or boolean | Original JSON token |
| Nonnegative integer | Original integer |
| Negative integer `n` | `[-2,n]` |
| String at index `i` | Scalar `-(i+1)` |
| Array | `[-1,...elements]` |
| Record using schema `s` | `[s,...field values]` |

Null collections, empty arrays, omitted fields, false, zero and text retain
their original distinctions. Type/symbol IDs and reference arrays keep their
original rows, order, values and cycles. Each fragment owns its dictionaries;
equal indices across fragments do not identify equal strings or records.

The producer collects text/schema lookups directly from typed records, then
encodes once through the bounded writer. It does not construct or decode an
old JSON body. The payload hash covers the compact object with all three hash
strings empty. The filled header reserves exactly 192 added bytes; no newline
is generated inside a fragment. `encoded_bytes` includes every emitted byte
of refused candidates as well as retained fragments. The old and new payload
hash domains differ. Schema, helper version and profile isolate the v2 context
and recursive package-key base; chunk keys also bind the v2 profile.

## Native Indexer Integration

Set `CBM_GO_FACTS_HELPER` to this helper's executable to enable the native
pipeline adapter. The helper and Go installation must use the same version;
`GOROOT` and `CBM_GO_COMMAND` can select the existing installation.
No helper is started when this setting is absent.
The adapter's default remains schema 2. Selecting a chunk profile requires
explicit `CBM_GO_FACTS_PROFILE=chunk_index_v1` or `chunk_index_v2`; each requires
its exact schema/helper/profile triplet.

Discovery supplies one complete Go manifest per index run. The native adapter
rechecks file hashes, admits only unique raw declaration name spans from the
current graph, and projects exact static calls after native cross-file analysis.
External package/type/member identities remain diagnostics; interface and
function-value calls cannot create definite internal edges.

The `.compiler-facts` coverage entry reports language status, reasons and
admitted site counts. Rejected, unstable or timed-out snapshots leave the
native resolver available and report degraded analysis. An incomplete schema 1
snapshot also falls back entirely; a validated schema 2 partial index can
contribute sites only from files whose actual variants all completed.
Schema 1 structured types enrich registry overlays through verified declaration
identities. Schema 2 keeps global registry enrichment disabled so fragments
from blocked variants cannot indirectly create concrete native calls.

Incremental indexing revalidates enabled helpers before accepting a live NOOP.
An unchanged, complete helper key and context can keep that NOOP. With stable
Go build context and package membership, differences in `cache.package_keys`
seed a native extraction/resolution closure from `cache.package_files`.
Keys include recursively resolved import keys, so unchanged reverse consumers
and test variants join the closure even when yesterday's graph had no edge
from them to the changed package.

A live-NOOP check that finds changed dependencies passes its prepared snapshot
to the staged planner. After fresh declarations are extracted, the snapshot is
rebound to current source hashes and declaration spans without another helper
process. The published coverage entry belongs to the repaired graph.

Changed package membership, helper/toolchain/build context, a helper toggle or
a degraded result conservatively selects a full rebuild. Changed TypeScript
compiler context also selects a full rebuild. Existing new-file, added-name and
closure-budget guards still apply.

Every helper run still receives the complete discovery manifest and reruns
`go list` and input hashing. Native closure repair limits native extraction and
resolution, while helper package reuse limits fact reconstruction. Neither
`cache.hit` nor a short helper run alone proves that native closure repair ran.
Use the `incremental.go_packages` and `incremental.route` events to distinguish
these paths. A live NOOP preserves the stored coverage row, including the
previous run's cache-reuse diagnostics.

## Build context and cache

The effective context includes `go env`, package patterns, the helper and Go
executable hashes, manifest hashes, module/workspace files and sums, vendor metadata, checked
source bytes and actual compiler export bytes. File mtimes are not cache keys.
The cgo-derived `GOGCCFLAGS` value is omitted because cgo is disabled and the
value embeds a fresh temporary directory on each command.

Each package and test variant stores its own typed facts in
`package-<key>.json`. A package key includes its selected source bytes, resolved
paths, manifest admission, package declaration/build metadata, actual export
bytes and the keys of its imports after `ImportMap` rewriting. Dependency
changes therefore invalidate reverse consumers, while an independent package
can reuse its facts. New compiled files and changes to admission also
invalidate consumers. Module/workspace configuration, build context, helper
and toolchain changes conservatively invalidate the context.

Even on a cache hit the helper reruns `go list` and fingerprints its inputs.
Configuration, source, resolved path identities and export snapshots are
rechecked before publication. A missing dependency key, malformed cache,
checksum/reference/span failure or changed helper causes reconstruction.
Schema 1 publishes package caches only after complete runs, using a temporary
file and rename. Schema 2 can retain complete package fragments from a partial
run, subject to the index validation and byte limits above.
For schema 1, package-local type and symbol references are validated, then
remapped into one output namespace without guessing names or merging distinct identities.
Shared dependency shapes can occur in several fragments; the combined output
still enforces the ordinary type, symbol, site and byte budgets.

`cache.hit` means every selected package's facts were reused.
`reused_packages` and `rebuilt_packages` identify fact reuse;
`checked_packages` reports actual source type checking. Rebuilding a consumer
may type-check unchanged local dependencies to preserve compiler object and
declaration identities, even when their facts are reused. The helper does not
serialize or restore `go/types` objects. A warm helper run still pays for
`go list`, export/source hashing and cache validation; helper timings do not
measure native indexing or the full helper process tree.

The pilot forces `GOTOOLCHAIN=local`, `GOPROXY=off`, `GOSUMDB=off`,
`GONOPROXY=none`, `GOVCS=*:off`, `GOCACHEPROG=` and `GOAUTH=off`.
The helper's Go runtime version must exactly match the selected Go command.

The default sets `CGO_ENABLED=0`. For a trusted Linux project, set
`CBM_GO_FACTS_CGO=1` in the index daemon and helper environment to use the
native platform's C compiler and configured SDK. Use a separate index project
and daemon cache directory for each platform or build-tag combination. The
graph accepts these facts through the package and chunk index profiles.

Generated cgo source supplies external Go function and concrete method targets
when the positions and selector bytes match the admitted source and all package
variants agree. Go declarations in generated files can anchor internal targets
when their names, positions and signature bytes match the original source.
Compiler-confirmed C type conversions retain their original source spans.
On Linux, the helper also reads C declaration locations from native wrapper
objects in the Go package archive. A C call can bind to an existing graph
function in an admitted, same-package header with the matching source hash and
name span. The consumer also checks the original `C.<name>` spelling. The
helper skips header projection when it finds a C line directive in the package's
cgo files or headers. A wrapper pointing to a declaration in a header outside
the repository can identify a C external call without creating a graph target.
A C function defined in the block comment attached to `import "C"` can bind
to its original name span in the same `.go` file. Calls with absent or
conflicting evidence retain native resolution.

On 64-bit Windows, the daemon prewarms a configured Go helper for a root
module when the request has the index scheduler to itself and has no discovery
or worker RSS limit. The prewarm runs under a separate 6 GiB Job. The helper
uses at most eight concurrent Go build tasks by default and honors an explicit
`GOFLAGS=-p=N` setting.

For other entry points, prewarm a cold build cache outside the index Worker
with the same Go toolchain, build context and `GOCACHE` as the index.

```sh
go-package-facts --prewarm --root /path/to/repo --budget-ms 60000
```

This command applies the helper's offline module and compiler settings, checks
every listed package for errors and prints a JSON package count on success.
It exits nonzero on failure and writes only to Go's build cache and temporary
directory. Run it under the caller's process-tree limit and give prewarm and
indexing a shared deadline. The index Worker independently validates the
inventory and export data before publication.

Allowed `GOFLAGS` are `-tags=...`, `-mod=readonly`, `-mod=vendor`, `-trimpath`,
`-buildvcs={false,auto,true}` and positive `-p=...`. Quoted flags and other
options, including `-toolexec`, `-gcflags`, `-ldflags` and `-overlay`, degrade the
snapshot. Without an explicit module mode, an existing module/workspace vendor
directory selects vendor mode; otherwise readonly mode is used.

Build tags and GOOS/GOARCH select the active files. Excluded files do not
contribute compiler facts. A cgo-only selection with no
admitted compiled sources degrades instead of returning a complete empty
snapshot.

## Bounds and checks

| Option or input | Default | Hard maximum |
| --- | --- | --- |
| `--budget-ms` | 60,000 | 300,000 |
| `--max-sites` | 100,000 | 100,000 |
| `--max-bytes` | 32 MiB | 32 MiB |
| Package patterns | `./...` | 256 patterns, 4,096 bytes each |
| Manifest | Required | 16 MiB, 50,000 entries |
| Source files | Build-context dependent | 8 MiB each, 256 MiB total, 50,000 files |
| Structured types | Demand-driven | 50,000 |
| Compiler symbols | Demand-driven | 50,000 |
| Go tool output | Demand-driven | 32 MiB stdout, 64 KiB stderr |

`--max-bytes` must be at least 1,024. Package patterns beginning with `-` are
rejected. The deadline covers analysis and produces degraded JSON when it
expires; the Go command is also started with a cancellation context.

Schema 1 collection limits apply both while reconstructing one package and while
combining all selected packages and test variants into the single snapshot.
Package cache fragments do not remove the combined limits. Combined-budget
errors report the exceeded dimensions and attempted count/limit pairs for
`types`, `symbols` and `sites`. The failure still clears all sites, symbols
and types, and publishes no package caches.

The schema 1 single-snapshot protocol does not support every repository size.
The full Magpie discovery manifest (5,610 Go files) exceeds the combined
facts budget, so this helper is not yet accepted for that whole repository.
A warm Go build cache alone does not fix the limit or prove fact-cache reuse.
Schema 2 adds package fragments and explicit partial coverage. The unchanged
full Magpie input is accepted as bounded partial evidence: 94 of 218 package
variants complete, with 472 authoritative files. Whole-input mode/cache/
dependency/fresh-full checks and process-tree costs are recorded in
`docs/magpie-compiler-rollout.md`; this is not complete compiler coverage.
Raising a budget or selecting fewer files does not establish full acceptance.

Run the bounded fixtures with a matching Go toolchain:

```sh
GO111MODULE=off go test -v ./scripts/go-package-facts
GO111MODULE=off go vet ./scripts/go-package-facts
```

`CBM_GO_COMMAND` can select a Go command when its installation differs from
`GOROOT/bin/go`. Checks cover private cross-file fields, exact declaration/call
spans, generic instantiation, interface/callback boundaries, test variants,
cache reuse and invalidation, manifest exclusions, unsafe inputs, changed
snapshots, missing dependencies and budget failures.
The origin checks include same-named types in different packages, named/alias
generic instances, declaration parameter order independent of field order,
recursive types and cached helper identity mismatches. Package cache checks
cover independent edits, reverse importers, test variants, external replace
exports, new compiled/admitted files, lexical shadowing and damaged references.
Method/receiver recursion is checked with the method exported before its named
receiver, preserving distinct local symbol IDs and signature references.
Symlink-retarget checks run when the OS permits creating a symlink fixture.
Schemas 1 and 2 use the same admitted-file traversal and retain one exporter
across a package, so file boundaries do not reset package budgets or IDs. Tests
also compare fresh per-file closures with that same checked package using
reversible type and symbol ID mappings. This checks the candidate closure
boundary; those closure tests do not publish chunks or relax aggregate byte
limits. Schema 3 retains one exporter per exact variant in each candidate chunk
and may split candidates only at file boundaries.
Schema 4 uses the same grouping and exporter, with independent byte-roundtrip,
presence, fragment-local identity/cycle, work-budget, atomic-variant and profile
checks. These tests use self-contained records and temporary synthetic source
fixtures; they do not depend on frozen target-project artifacts.
