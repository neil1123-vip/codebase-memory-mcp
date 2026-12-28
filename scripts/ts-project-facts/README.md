# TypeScript Project Facts

An optional, read-only adapter for the installed TypeScript 5.9.3 Compiler API.
It builds a real Program and exports JSON for the native resolver.
It does not execute project code, plugins or tests, emit compiler output, or
install dependencies.

```text
node scripts/ts-project-facts/main.mjs --root PROJECT --manifest FILE \
  --typescript TYPESCRIPT_DIRECTORY [--config CONFIG] [--cache CACHE_DIRECTORY] \
  [--chunk-index-dir PRIVATE_DIRECTORY]
```

`--root` is the discovery root. `--manifest` contains
`{"files":[{"path":"src/main.ts","sha256":"..."}]}` with discovery's raw UTF-8
source hashes. Paths may be relative or absolute, but their real paths must
remain inside the canonical root. Duplicate, stale and `.tmp-rebase-*` paths
are rejected. `--typescript` accepts an installed package directory or its
`lib/typescript.js`; without it only `PROJECT/node_modules/typescript` is tried.
No global or downloaded toolchain is selected.

`--config` selects a tsconfig/jsconfig relative to the root and its transitive
project references. Otherwise the helper selects the nearest enclosing
tsconfig.json/jsconfig.json for each manifest file, plus the discovery root's
enclosing configuration as a solution entry point. References may name custom
configuration files. Every distinct configuration gets an independent Program,
checker and object cache with its real options, extends chain, includes and
dependency declarations. Referenced sources can be read without building
declaration outputs; no emit or solution build runs.

Manifest TS/JS files without an enclosing configuration form one explicitly
reported inferred project: ES2022 libraries, no automatic `@types` packages,
JavaScript allowed with `checkJs: false`. This inferred environment does not
imply that Node or DOM globals are available. A configured file excluded by
that configuration stays unloaded; it is not silently added to an inferred
project. An explicit `--config` does not select unrelated nearest configurations.

The configured Program may read files outside the manifest for type checking.
Only loaded files with matching discovery hashes can produce internal targets.
Own project files omitted from discovery and temporary paths are excluded as
targets. Dependency declarations retain separate package/file/hash identities.
Consumers must validate the manifest and generation again when merging facts.

## Output

Standard output contains one JSON object; standard error is not a data channel.
Successful analysis has `status: "ok"` and `complete: true`. Tool absence,
unsupported versions, changed discovery files, configuration errors, resource limits
and budgets return `complete: false` with empty fact arrays and a reason.
Inputs changing during analysis return `context_changed`.
They never return an earlier successful snapshot. Invalid CLI arguments exit 2;
analysis success and explicit degradation both exit 0, so consumers must inspect
the JSON status.

Helper 1.1.0 can retain proven local function targets when admitted sources have
TypeScript errors. This envelope has `schema: 2`,
`kind: "typescript_local_target_index"`, `profile: "lexical_target_v1"`,
`status: "partial"` and `complete: false`. Every actual error includes its
project context and original UTF-8 span. Errors outside admitted source files,
or without a source span, still reject the batch.

The partial profile counts every loaded manifest call/new expression in
`summary.observed_calls`; `accepted_calls` counts the sparse exported sites and
`diagnostic_count` counts the complete diagnostics array. Each accepted site
names a unique private function declaration directly inside a function body in
the same module source. Syntax/binding errors, ambient declarations, namespace
bodies, parameter initializers, same-name bindings/writes, `eval` and `with`
prevent proof. Native validation checks the source hash, exact declaration,
callee and enclosing function-body spans against the syntax tree. All type
identities stay 0 and `types` stays empty. Unproven occurrences use native
fallback; the partial profile neither enriches registries nor authorizes
incremental closure repair, and it never publishes a rich project cache entry.
Every Program that loads an exported site's source must supply the same local
proof. If any project requires partial output, Programs with rich cache hits
are rebuilt under the original shared budget to obtain their local proofs.
They count as rebuilt projects; the prior successful cache files stay intact.
Projects with admitted errors can reuse separate `lexical-project-*` snapshots,
tagged with `lexical_target_v1`, their complete diagnostics and observed call
count. These snapshots retain project-local votes before batch consensus.
They remain partial, have no type facts and cannot replace rich snapshots;
healthy projects in a partial batch still rebuild their Programs.
The helper identity binds `main.mjs`, `local-targets.mjs`, `type-rows.mjs`,
`file-index.mjs`, and `browser-pages.mjs`.
The runtime identity binds the canonical Node executable path, its SHA-256,
`execArgv` and `NODE_OPTIONS`. The executable is hashed in 64 KiB chunks and
rechecked with the other global inputs. DLLs and files loaded through startup
options are outside this identity contract.

Native live NOOP for this partial profile requires the complete repository
generation and semantic manifest to match, a fresh validated helper result,
and equal context, cache key, coverage, reason, counts and versioned evidence
digest. The digest covers the verified fact envelope apart from the cache
observations and the time-limit marker. When the deferred proof scan reaches
its time limit and returns fewer sites, the live generation can still be kept
if the complete context, cache key, diagnostics and observed call count match.
The fresh helper's sources, dependencies, resolution probes and ledger are
rechecked before returning. Old databases without an evidence digest, changed
inputs and partial closure planning require full indexing.

Native validation scans each admitted source once with its JS, TS or TSX grammar.
It independently checks local bindings and writes, including destructuring,
loop bindings, updates, `eval` and `with`. Escaped identifiers, implicit
`arguments`, declaration files and syntax trees containing errors are rejected.
The JS grammar accepts adjacent `using.property`; whitespace or comments before
the dot remain a grammar limitation and can conservatively reject the batch.
Validation admits at most 8 MiB per source, 64 MiB of source in total,
8,388,608 visited syntax nodes and a traversal depth of 4,096. These are input
and traversal limits, not a hard Tree-sitter allocation limit or parse deadline.

The common envelope is:

```text
schema, helper_version, language, status, complete, root,
context: {tool_version, options, project, projects, analysis, manifest_sha256,
          config_sha256, source_sha256, dependencies_sha256, helper_sha256,
          discovery: {mode, probes: [{path, exists}]}},
cache: {key, hit},
files, packages, types, symbols, sites, diagnostics, message
```

Type and symbol IDs are positive integers; 0 means no exported identity.
They are globally unique and contiguous across all Programs in the batch.
Package IDs are opaque strings. Types retain primitives, any/unknown, reference
arguments, unions/intersections, signatures, bounded fields and base types.
`params`, `returns`, `args` and `embeds` contain type IDs. Fields contain
`{name,type}`. Large library member sets expose `fields_omitted`; recursive
type expansion stops after 10 levels. These bounds do not establish absence
of other members.

During rich encoding, completed type/signature rows leave the active table and
are written to a private temporary file. A shallower demand reads the latest
row back under the same checker identity and global ID. All latest rows are
restored in the default schema 1 path before project snapshots and cross-context
comparisons. The helper
removes the temporary file before input revalidation and cache publication;
the CLI parent also cleans it on Worker exit, including termination.
Historical row bytes are limited to 32 MiB across the entire batch, and the
complete JSON output retains its separate 32 MiB transport limit. Restoring
rows and snapshots still requires memory; this does not increase the cumulative
20,000 type/signature limit or establish whole-project rich capacity.

`--chunk-index-dir` opts into `schema: 3`, `kind: "typescript_chunk_index"`,
`profile: "file_index_v1"` for complete rich batches. It keeps the same full
Programs and checker identities, but reads final rows from the shared latest
revision store during consensus instead of restoring the whole type array.
This first version skips rich project cache reads, snapshots and writes.
Partial batches retain the existing lexical profile.

The private directory receives one `facts.jsonl` ledger. The root envelope has
empty type/symbol/site arrays, ordered per-row offset/length/SHA-256 descriptors,
global counts and one chunk per discovery file, including unloaded files.
All final allocated rows remain in the ledger, even when no chunk needs them.
Each chunk lists its exact transitive type/symbol/site support, including
callbacks and declaration symbols needed for nominal types from other files.
Shape equality never merges checker identities. Root JSON plus the entire final
ledger share one 32 MiB allowance. Revision history has its separate cumulative
32 MiB allowance; types/signatures, symbols and raw sites remain capped at
20,000, 20,000 and 100,000 across all contexts. `--max-sites` may lower this
profile's raw-site bound, but cannot raise it.

For `proof_index_v1`, a manifest with `compact_ledger_descriptors: true` requests
per-row `[offset, byte_length, sha256]` arrays. Older manifests use descriptors with
named fields. The native reader accepts both shapes for this profile and verifies
the same per-row and whole-ledger SHA-256 values. The compact format allocates
more of the 32 MiB allowance to deferred Playwright Route proofs.

The native runner can request compact coverage in `proof_index_v1` through the
helper environment. The envelope declares `coverage_encoding: "indexed_file_v1"`
and stores each coverage row as `[file_index, context, observed_calls,
admitted_calls, reason, end]`. The zero-based index refers to the envelope's
`files` array in its original order and supplies the path and SHA-256. The
coverage range starts at byte zero. For the same proof rows, both coverage
formats use the same manifest and ledger bytes.

With `indexed_proof_rows: true`, each site stores the source file's zero-based
index and reconstructs its source identity and proof spans from that row. Adding
`indexed_package_ids: true` selects `indexed_proof_v2`, which also stores the
caller's package and any nonempty target package as zero-based indexes into the
envelope's `packages` array. The reader restores the original package IDs and
preserves absent or empty target packages. The row and whole-ledger hashes still
cover the exact bytes on disk.

With `indexed_proof_v2`, `implicit_ledger_offsets: true` requests per-row
`[byte_length, sha256]` descriptors. The ledger marks this format with
`descriptor_encoding: "implicit_offset_v1"`. The reader derives the offsets
in `types`, `symbols`, `sites` order and keeps the same hash checks.

Helper 1.1.0 keeps one record per checker Type or Signature in each Program.
The shallowest demand from the full selected root set determines its exported
depth. A later shallower demand expands that same record again, including
previously omitted fields; crossing the depth limit always yields ID 0 before
cache lookup. For a fixed checker graph and encoder root-demand set, reordering
encoding demands preserves the graph up to ID renumbering and informational
display names. TypeScript's computed-symbol display names contain process-global
IDs; compare their exact declarations instead. Changing a Program's root-file
order can change merged overload resolution and is outside this guarantee.
Adding or removing encoding demands may change shared records, so subset results
do not certify whole-project equivalence. Schema 1 and the 20,000 combined
type/signature limit remain unchanged.

Symbols include an exact declaration identity:
`{path,sha256,start,end,name_start,name_end,external,excluded}`. All spans are
original UTF-8 byte offsets, including BOM, CRLF, Chinese and supplementary
characters. Internal paths are repository relative; dependency paths are
canonical absolute paths. Display names are informational, never join keys.

Class, interface and type alias declarations are enumerated even without call
sites. Their symbols include `declared_type`, the type ID returned by
`getDeclaredTypeOfSymbol`; for a class this describes its instance members.
The existing symbol `type` keeps `getTypeOfSymbolAtLocation` semantics, including
a class's constructor/static members. Consumers must not substitute one for the
other. Aliases and recursive/generic declarations use the same type table and
bounds as call-site types. An unknown declaration remains `kind: "unknown"`;
type ID 0 means no fact was exported at the recursion bound, not an empty type.

`context.projects` records each project's identity, canonical configuration,
compiler options, references, configuration hash, dependency paths/hashes and
analyzed/unloaded manifest paths. `context.project` and `context.options` keep
their single-project shape for one context. Multiple contexts report
`project.mode: "multi"`, batch-wide analyzed/unloaded paths and empty top-level
options, rather than combining browser and Node environments.

`context.discovery` retains every observed default tsconfig/jsconfig candidate,
including absent files, as absolute paths and boolean existence results.
Its mode is `default`, or `explicit` with no discovery probes for `--config`.
The native consumer rechecks these observations before accepting or rebinding
facts; changed or missing discovery evidence rejects the TypeScript snapshot.

Each project must include `probes`, an array of `{method,args:[string],result}`
observations. Paths are absolute with forward slashes; environment arguments are
variable names. `exists`, `fileExists` and `directoryExists` return booleans;
`canonical` returns a canonical path or null; `realpath` returns a canonical path
or its unchanged input when absent; `readable` reports a SHA-256 or null;
`getEnvironmentVariable` returns a string. `entries` returns
`{files:[basename],directories:[basename]}` or null for a missing/non-directory
input. Directory matching uses TypeScript's own `matchFiles`; configuration
include scans and compiler-host scans observe the same directory primitive.
Symlink aliases retain separate canonical observations. Unavailable I/O is
rejected rather than reported as an absent input.

The native consumer rechecks these observations at parse and rebind, including
missing candidates, directory membership and entry types, aliases and environment.
Directory names are compared as sets, independent of JS/native sort order.
Every project's dependency list is also validated: shared canonical paths are
deduplicated and each reported file's SHA-256 is rechecked. Changed configuration,
declarations or package metadata reject the snapshot even when the manifest and
file existence are unchanged. Manifest sources, deduplicated dependencies and
positive `readable` probes share the native 256 MiB byte budget. Dependency records,
resolution probes and directory entries each have a batch-wide 200,000 limit.
Successful helper reads use the existing manifest/dependency hashes; `readable`
observations retain unsuccessful or non-file reads. Cache hits preserve and
recheck both cached probes and new configuration observations.

These checks verify reported observations. They do not independently reconstruct
the compiler's full input set or prove that an unobserved compiler input is absent.

Types carry their originating `context`; symbols and sites retain `contexts`.
One source file may be loaded into several Programs. Sites with equal dispatch,
exact target identity and structural types merge into one occurrence. Conflicting
or bounded, unprovable types produce `ambiguous: true`, `dispatch: "unknown"`,
target/type/signature IDs 0 and no contextual callback facts. A declaration with
conflicting types keeps its exact identity but all versions expose type IDs 0
and `ambiguous: true`. Symbols remain separate contiguous entries and equal
declaration identities share a representative target ID. Type ambiguity alone
does not change a declaration's exact target identity.

Sites include the exact caller-file hash and call/callee spans, `receiver`
type ID, callee `type` ID, resolved `signature`, explicit generic `args`,
runtime `arguments` type IDs and `contextual_params` for inline callbacks.
Callback parameter types and `type_flags` retain any/unknown state.

Dispatch is `static`, `interface`, `function_value`, `dynamic`, `external` or
`unknown`. Only an unmodified, directly named function declaration with an
implementation and a manifest-verified declaration can be `static`.
Signatures, function variables, interfaces and mutable properties do not prove
a runtime implementation. Only `static` may connect an internal graph node;
the consumer must still match exact source identities and declaration spans.
Constructors, higher-order aliases and property calls remain conservative.

## Native Indexer Integration

Set `CBM_TS_FACTS_HELPER` to this file's absolute path and optionally set
`CBM_NODE_COMMAND` to an installed Node executable. `CBM_TYPESCRIPT_PATH`
selects the existing TypeScript 5.9.3 installation. Without the helper setting,
the native indexer starts no adapter process and keeps its lightweight path.
Set `CBM_TS_FACTS_PROFILE=file_index_v1` to request the bounded file index.
Native admission verifies every ledger row and the complete file closures.
It consumes one file view at a time in nondecreasing order, remaps IDs densely
for the existing projection, and rechecks source/context/ledger inputs before
publication. Rebinding repeats validation. Go and TS chunk storage have
independent owners; both finish before staged results can be published.

The native pipeline batches discovered JS/TS/TSX files into one manifest,
rechecks hashes and declaration name spans, then replaces evidence only at
exact raw-source occurrences. Static internal targets use their admitted graph
identity. External symbols remain diagnostics, and dynamic/unknown occurrences
block name-only fallback. Incomplete or failed snapshots report degradation
through the `.compiler-facts` coverage entry and keep native analysis available.

The native adapter makes one batch invocation; the helper schedules its separate
project contexts internally. Verified declaration identities project structured
types into the shared registry and per-file overlays. Instance and static types
remain separate, and ambiguous context facts do not narrow native types.

Native transport files use the platform's temporary directory (`TEMP`/`TMP` on
Windows, `TMPDIR` or `/tmp` elsewhere). After transport cleanup, the native
consumer revalidates TypeScript facts before returning them. If a configured
include scan observed that temporary directory, its removal rejects the facts
and preserves native fallback.

A native live no-op revalidates the helper context and dependency key. A helper
toggle, degraded snapshot or changed TypeScript context forces a full native
rebuild. The helper independently reuses unchanged project facts, verifying its
cache on every invocation; helper reuse does not prove native partial rebuilding.

### Isolated Node test calls

For CommonJS tests that use the Playwright `reader.cjs` helper, list the test
files that run in Node's process-isolated test runner in `.codebase-memory.json`.
Paths are project-relative `.test.cjs` files and must name physical files.

```json
{
  "node_test": {
    "isolation": "process",
    "files": ["internal/gui/tests/example.test.cjs"]
  }
}
```

Run the selected files with the same Node executable and TypeScript installation
used for indexing.

```sh
node scripts/ts-project-facts/main.mjs --run-isolated-node-tests /path/to/project /path/to/typescript
```

The indexer reads the profile without running tests. It verifies the selected
files, module resolution and call targets, and records the profile and startup
environment for revalidation. The launcher requires a Node release with
process isolation and rejects preloads, instrumentation, compile caches,
coverage collection and working-directory-dependent module search paths.

## Cache And Budgets

Each project has a separate on-disk fact snapshot. The helper rediscovers and
parses configurations on every invocation. A project descriptor binds schema,
helper/compiler bytes, Node version/platform/current directory, canonical root,
compiler options, root files, references, configuration/extends files, lockfiles
and analysis limits.

Cache publication is optional. The helper skips writes within any observed
directory tree, including aliases into that tree, so publishing a cache cannot
invalidate its own directory observations. This conservative check also skips
some existing subdirectories where a write could otherwise be safe. Put the
cache outside the observed trees to retain warm reuse. Inputs are rechecked
after permitted cache writes.

Before reusing a snapshot, the helper verifies every actual input's raw SHA-256
and replays CompilerHost file/directory existence queries, directory enumerations,
realpath lookups, failed reads and environment queries, including negative
resolution candidates. It also verifies discovery admission for every Program
source, so newly admitted declarations cannot retain excluded provenance.
New files selected by include patterns are detected during fresh configuration
parsing. New shadow modules and packages invalidate the affected project's
negative probes; changed referenced sources invalidate every Program that read
them. Missing inputs and unreadable probes cannot reuse a successful snapshot.

A verified project skips Program construction, diagnostics and type checking.
Changed projects rebuild independently. Their saved facts use local IDs; every
batch remaps all type/symbol references to contiguous global IDs and performs
the same cross-context ambiguity checks. Successful, complete batches publish
rich `project-*` snapshots; partial batches can publish explicitly marked lexical
snapshots only for projects with admitted errors. Both use temporary files and
atomic rename. Lexical snapshots require nonempty diagnostics and empty type
facts on reuse, and keep the partial profile's native validation and NOOP limits.
Malformed snapshots or failed checks become cache misses. Cached facts and
fresh facts share the same file, site, type, symbol and time budgets.

`cache.hit` means every project was reused. `cache.reused_projects`,
`cache.rebuilt_projects` and `cache.projects: [{id,hit}]` report actual Program
reuse. The batch key additionally binds the full discovery manifest and each
project's `resolution_sha256`; an unrelated manifest change may change that
batch key while retaining an independent project's verified snapshot.

Inputs and probes are checked again before returning facts. The filesystem
does not provide an atomic repository snapshot: a concurrent change after the
last check still requires the caller's normal generation validation. Snapshot
validation never executes project code or installs dependencies.

Default bounds are 30 seconds, 5,000 discovery files and cumulative Program
source-file instances, 100,000 site instances before cross-project merging,
20,000 types and 20,000 symbols. CLI flags `--budget-ms`, `--max-files` and
`--max-sites` override the first three. The CLI worker has a 1,024 MiB V8 old
generation limit and a hard elapsed-time deadline. On Linux x64, the proof
profile uses 1,536 MiB when V8 uses uncompressed pointers and Node reports at
least 3 GiB available. A bound aborts the whole export, so a partial result
cannot be mistaken for complete context.

Type comparisons across contexts have a cumulative one-million-pair bound.
Resolution observations have a cumulative 200,000-probe bound; individual
project cache files larger than 32 MiB are ignored.
Omitted members and recursion-cut type references cannot prove cross-context
type equality and remain conservative. The helper does not infer Playwright's
backward factory constraints; the native bounded callback pass handles that
separate concern.

## Self-Test

```text
node scripts/ts-project-facts/self-test.mjs [TYPESCRIPT_DIRECTORY]
node scripts/ts-project-facts/type-rows-test.mjs
node scripts/ts-project-facts/file-index-test.mjs
```

The default reuses `graph-ui/node_modules/typescript`. The test creates a small
fixture under workspace `.tmp-compiler-rollout/ts/context-probes` and removes it
on success or failure.
It checks class static/instance types, unused interface/alias declarations,
merged interface/value declarations such as DOM `URL`,
same-named symbols across modules, recursive/generic types, static/dynamic
boundaries, exact UTF-8 positions, contextual
parameters, real config/extends handling, dependency and lockfile changes,
cache hits/invalidations, stale manifests, root escapes and explicit fallback.
Multi-project fixtures cover solution and transitive/custom references without
built outputs, sibling tsconfig/jsconfig projects, inferred loose files,
DOM/non-DOM option isolation, identical and conflicting shared source facts,
global IDs, excluded files, explicit configuration scope and per-project cache
invalidation. Cache tests prove zero Program rebuilds across a warm invocation
and a fresh CLI process, one-project rebuilds after local edits, invalidation of
reference dependents, new shadow modules/packages, deleted dependencies,
include-pattern additions and recovery from a malformed snapshot.

## Recorded Native Acceptance

On 2026-11-10, a real two-configuration fixture exercised this helper through
the UBSan native runner. Five TS files cover private `ReturnType` fields,
merged interface/value declarations, DOM `URL`, separate same-named classes
with different result types, contextual callbacks and external declarations
outside discovery. Fifty-five small Python files make the four-worker path
actually run.

With the helper available, every run records 26 invocations: 5 internal,
5 external, 15 dynamic and 1 unknown. The unknown is an `any` member call;
property calls, constructors and callback values remain conservative.
All declaration hashes/spans, 112 type IDs, 28 symbol IDs and their references
were checked. Class static/instance types and merged value/type declarations
remain separate. External same-named targets do not become internal edges.

The warm native run is a live NOOP and preserves IDs and all stored evidence.
Fresh sequential, parallel and forced-spill runs agree on every site,
60 per-file counters and all 878 graph edges. The spill log confirms all
60 results were parked. Separate alpha and beta edits each rebuild only the
changed helper Program. A root-external declaration edit leaves the discovery
manifest unchanged, rebuilds only alpha's Program and still forces a native
full rebuild. The final rebuilt database agrees with a fresh full database on
every site, file counter and graph edge.

| Native run | Seconds | Main peak working set, MiB | Sampled process-tree peak, MiB |
| --- | ---: | ---: | ---: |
| Cold sequential | 14.26 | 50.13 | 377.84 |
| Warm live NOOP | 4.52 | 16.73 | 143.96 |
| Warm parallel | 13.16 | 42.27 | 160.42 |
| Warm forced spill | 11.79 | 42.06 | 143.31 |
| Alpha edit | 14.19 | 41.46 | 365.39 |
| Beta edit | 12.67 | 41.45 | 217.31 |
| External declaration edit | 13.63 | 41.46 | 380.70 |
| Final fresh full | 13.26 | 40.86 | 143.36 |
| Missing TypeScript, alias counting fixed | 12.26 | 41.74 | 80.16 |

An independent helper cache chain measured cold/warm at 1.393/0.410 seconds,
with 2/0 then 0/2 rebuilt/reused Programs. Alpha, beta and external-declaration
edits measured 0.991, 0.639 and 1.004 seconds, each rebuilding one and reusing
one. Their main-process peaks were 357.51, 132.52, 338.23, 180.90 and
358.11 MiB respectively.

These are single observations with other verification running on the machine.
The process tree was sampled every 20 ms; short processes/peaks can be missed
and shared pages can be counted more than once. The native main-process peak
excludes Node. A native live NOOP preserves the previous coverage row's cache
diagnostics. Changed TS contexts currently run preflight and then full native
preparation, so the final published helper snapshot is already warm; that
snapshot alone does not describe the first invocation's invalidation.

The developer probe used for the native runs is:

```powershell
$env:CBM_TS_FACTS_HELPER = "$PWD/scripts/ts-project-facts/main.mjs"
$env:CBM_NODE_COMMAND = "C:/Program Files/nodejs/node.exe"
$env:CBM_TYPESCRIPT_PATH = "$PWD/graph-ui/node_modules/typescript"
$env:CBM_CACHE_DIR = "$PWD/.tmp-resolution-tests/ts-pilot-cache"
.\.tmp-resolution-build\test-runner.exe __cbm_compiler_pipeline_real_probe FIXTURE_ROOT DATABASE
```

The cache directory and databases stay outside `FIXTURE_ROOT`. Reusing the
database checks live NOOP/invalidation; separate databases compare full
sequential, four-worker and forced-spill runs using
`CBM_INDEX_SINGLE_THREAD=1`, `CBM_WORKERS=4` and `CBM_MEM_SPILL=1` respectively.
For the independent helper chain, use the documented CLI with a separate
`--cache` directory and the native limits `--budget-ms 30000 --max-files 50000`.

The missing-tool run successfully publishes native fallback evidence, reports
degraded compiler facts and emits no compiler edges. The developer probe exits
73 because its complete-helper acceptance condition deliberately fails, not
because indexing crashed. A rerun after the native alias-counting fix records
26 rows for 26 exact source occurrences, matching the complete summary:
15 internal, 7 unknown, 3 dynamic and 1 unclassified. All 10 retained diagnostic
samples are distinct occurrences. The two renamed imports each retain their
source leaf and original byte span once; the external negative file has no
internal site target. Native counting and diagnostic sampling use the unique,
exact extractor occurrence to reconcile an import alias with its declaration
spelling. Multiple extractor carriers, missing spans, different source origins
and references keep their separate identities. The sequential, parallel and
spill regression fixtures cover the renamed-import case.
