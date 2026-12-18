package main

import (
	"bytes"
	"compress/gzip"
	"context"
	"encoding/json"
	"io"
	"os"
	"path/filepath"
	"reflect"
	"slices"
	"sort"
	"strings"
	"testing"
)

func readChunkEntry(t *testing.T, directory string, fragment chunkFragment) packageCache {
	t.Helper()
	compressed, err := os.ReadFile(filepath.Join(directory, fragment.File))
	if err != nil {
		t.Fatal(err)
	}
	if len(compressed) != fragment.ByteLength || digest(compressed) != fragment.SHA256 {
		t.Fatal("compressed chunk descriptor differs")
	}
	reader, err := gzip.NewReader(bytes.NewReader(compressed))
	if err != nil {
		t.Fatal(err)
	}
	data, err := io.ReadAll(io.LimitReader(reader, int64(fragment.RawByteLength)+1))
	if err != nil {
		t.Fatal(err)
	}
	if err := reader.Close(); err != nil {
		t.Fatal(err)
	}
	if len(data) != fragment.RawByteLength || digest(data) != fragment.RawSHA256 {
		t.Fatal("expanded chunk descriptor differs")
	}
	var entry packageCache
	if err := json.Unmarshal(data, &entry); err != nil {
		t.Fatal(err)
	}
	if entry.Key != fragment.Key || entry.PayloadSHA256 != entry.payloadHash() ||
		entry.Package.ID != fragment.PackageID ||
		len(entry.Types) != fragment.Types || len(entry.Symbols) != fragment.Symbols ||
		len(entry.Sites) != fragment.Sites {
		t.Fatal("chunk cache identity/counts differ")
	}
	return entry
}

func TestChunkIndexGroupsCompleteVariantsAndKeepsIdentity(t *testing.T) {
	opts, _ := fixture(t)
	opts.ChunkIndex = true
	out := runFacts(t, opts)
	if out.Schema != 3 || out.HelperVersion != chunkVersion || out.Cache.Hit ||
		len(out.Cache.Reused) != 0 || !out.Index.InputSnapshotStable {
		t.Fatal("chunk profile identity or cache policy differs")
	}
	data, err := json.Marshal(out)
	if err != nil {
		t.Fatal(err)
	}
	var document map[string]json.RawMessage
	if err := json.Unmarshal(data, &document); err != nil {
		t.Fatal(err)
	}
	if string(document["kind"]) != `"go_chunk_index"` ||
		string(document["profile"]) != `"chunk_index_v1"` {
		t.Fatal("chunk profile wire identity differs")
	}
	var packages []map[string]json.RawMessage
	if err := json.Unmarshal(document["packages"], &packages); err != nil {
		t.Fatal(err)
	}
	for _, row := range packages {
		if _, present := row["fragment"]; present {
			t.Fatal("schema-2 fragment field leaked into schema 3")
		}
	}
	membership := make(map[string][]string)
	for _, file := range out.Index.Files {
		if file.Selection == "selected" {
			membership[file.Path] = file.PackageIDs
		}
	}
	seen := make(map[string]bool)
	var compressed, expanded, sites int
	var sharedVariants bool
	for _, chunk := range out.Index.Chunks {
		if chunk.Status != "complete" || len(chunk.Fragments) != len(chunk.PackageIDs) ||
			!sort.StringsAreSorted(chunk.Files) || !sort.StringsAreSorted(chunk.PackageIDs) {
			t.Fatal("complete chunk omitted a variant or sorting")
		}
		if len(chunk.Files) > 1 && len(chunk.PackageIDs) > 1 {
			sharedVariants = true
		}
		for _, path := range chunk.Files {
			if seen[path] || !slices.Equal(membership[path], chunk.PackageIDs) {
				t.Fatalf("chunk file membership differs: %s", path)
			}
			seen[path] = true
		}
		groupRaw, groupSites := 0, 0
		for i, fragment := range chunk.Fragments {
			if fragment.PackageID != chunk.PackageIDs[i] ||
				fragment.File != "chunk-"+digest([]byte(chunk.Key+":"+fragment.Key))+".json.gz" {
				t.Fatal("chunk fragment variant/filename differs")
			}
			entry := readChunkEntry(t, opts.Cache, fragment)
			for _, site := range entry.Sites {
				if !slices.Contains(chunk.Files, site.Path) || site.PackageID != fragment.PackageID {
					t.Fatal("site escaped its chunk's exact variant or files")
				}
			}
			compressed += fragment.ByteLength
			expanded += fragment.RawByteLength
			groupRaw += fragment.RawByteLength
			groupSites += fragment.Sites
			sites += fragment.Sites
		}
		if groupRaw > opts.MaxBytes || groupSites > opts.MaxSites {
			t.Fatal("chunk exceeded a group budget")
		}
	}
	budget := out.Index.Budgets
	if len(seen) != len(membership) || !sharedVariants || sites == 0 ||
		compressed != budget.ReferencedCompressedBytes || expanded != budget.ExpandedBytes ||
		compressed > opts.MaxBytes || expanded > maxSourceBytes ||
		budget.EncodedBytes < expanded || budget.EncodedBytes > 2*maxSourceBytes ||
		budget.ExportAttempts > 2*len(membership) ||
		budget.MaxExportAttempts != 2*len(membership) {
		t.Fatal("chunk grouping, work ledger or cumulative accounting differs")
	}
}

func chunkFixtureWriter(t *testing.T, l *loader, pkg *checkedPackage, maxSites int) *chunkWriter {
	t.Helper()
	opts := options{ChunkIndex: true, Cache: t.TempDir(), MaxBytes: maxJSONBytes, MaxSites: maxSites}
	out := initialFacts(opts)
	out.Context.HelperSHA256 = strings.Repeat("a", 64)
	key := strings.Repeat("b", 64)
	out.Cache.PackageKeys = map[string]string{pkg.Fact.ID: key}
	row := indexPackage{packageFact: pkg.Fact, ForTest: pkg.Fact.ForTest,
		Status: "unprocessed", Key: key}
	for _, source := range l.manifest {
		out.Index.Files = append(out.Index.Files, indexFile{fileFact: fileFact{source.Path, source.SHA256},
			ByteLength: len(source.Data), Selection: "selected", PackageIDs: []string{pkg.Fact.ID}})
		row.Files = append(row.Files, source.Path)
	}
	sort.Slice(out.Index.Files, func(i, j int) bool { return out.Index.Files[i].Path < out.Index.Files[j].Path })
	sort.Strings(row.Files)
	out.Index.Packages = []indexPackage{row}
	out.Index.Budgets.MaxExportAttempts = 2 * len(row.Files)
	return &chunkWriter{opts: opts, out: &out, loader: l,
		packages: map[string]*indexPackage{row.ID: &out.Index.Packages[0]}}
}

func TestChunkIndexGroupedWireMatchesWholeCompilerClosure(t *testing.T) {
	l, pkg := exportFileFixture(t)
	writer := chunkFixtureWriter(t, l, pkg, maxCallSites)
	if err := writer.emit(chunkGroups(writer.out.Index.Files)[0]); err != nil {
		t.Fatal(err)
	}
	chunks := writer.out.Index.Chunks
	if len(chunks) != 1 || chunks[0].Status != "complete" {
		t.Fatal("whole fixture did not fit a single chunk")
	}
	entry := readChunkEntry(t, writer.opts.Cache, chunks[0].Fragments[0])
	whole := testExporter(l)
	for _, file := range pkg.Files {
		source := l.sources[l.fset.PositionFor(file.Pos(), false).Filename]
		whole.exportFile(pkg, file, source, maxCallSites)
	}
	if whole.err != nil || !reflect.DeepEqual(entry.Types, whole.out.Types) ||
		!reflect.DeepEqual(entry.Symbols, whole.out.Symbols) ||
		!reflect.DeepEqual(entry.Sites, whole.out.Sites) {
		t.Fatal("grouped wire changed the exact whole export identities or values")
	}
}

func TestChunkIndexWireHeaderMatchesCanonicalMarshal(t *testing.T) {
	l, pkg := exportFileFixture(t)
	whole := testExporter(l)
	for _, file := range pkg.Files {
		source := l.sources[l.fset.PositionFor(file.Pos(), false).Filename]
		whole.exportFile(pkg, file, source, maxCallSites)
	}
	if whole.err != nil {
		t.Fatal(whole.err)
	}
	entry := packageCache{Key: strings.Repeat("a", 64), HelperSHA256: strings.Repeat("b", 64),
		Package: pkg.Fact, Types: whole.out.Types, Symbols: whole.out.Symbols, Sites: whole.out.Sites}
	entry.Package.Errors = []string{"escaping: \"quote\" <html> 中文"}
	entry.PayloadSHA256 = entry.payloadHash()
	want, err := json.Marshal(entry)
	if err != nil {
		t.Fatal(err)
	}
	budget := &chunkBudgets{MaxEncodedBytes: len(want) + 1}
	wire, err := chunkWire(entry, budget)
	if err != nil || !bytes.Equal(wire, want) || budget.EncodedBytes != len(want)+1 {
		t.Fatalf("injected header changed canonical bytes or newline ledger: %v", err)
	}
	var decoded packageCache
	if err := json.Unmarshal(wire, &decoded); err != nil ||
		decoded.PayloadSHA256 != decoded.payloadHash() {
		t.Fatalf("canonical payload hash differs: %v", err)
	}
	for _, limit := range []int{0, 3, len(want)} {
		refused := &chunkBudgets{MaxEncodedBytes: limit}
		if data, err := chunkWire(entry, refused); err == nil || data != nil ||
			refused.EncodedBytes > limit {
			t.Fatal("header injection bypassed cumulative encoding ledger")
		}
	}
	entry.Key = strings.Repeat("x", 64)
	if _, err := chunkWire(entry, &chunkBudgets{MaxEncodedBytes: maxSourceBytes}); err == nil {
		t.Fatal("unescaped header injection accepted a non-hash key")
	}
}

func TestChunkIndexSplitsAtFileBoundariesAndBlocksIncompleteVariants(t *testing.T) {
	l, pkg := exportFileFixture(t)
	writer := chunkFixtureWriter(t, l, pkg, 1)
	group := chunkGroups(writer.out.Index.Files)[0]
	if err := writer.emit(group); err != nil {
		t.Fatal(err)
	}
	if len(writer.out.Index.Chunks) != 2 || writer.out.Index.Budgets.ExportAttempts != 3 {
		t.Fatal("over-budget group did not split at the file boundary")
	}
	var complete, failed bool
	for _, chunk := range writer.out.Index.Chunks {
		if len(chunk.Files) != 1 {
			t.Fatal("split lost single-file boundary")
		}
		switch chunk.Status {
		case "complete":
			complete = true
		case "budget":
			failed = true
			if len(chunk.Fragments) != 0 || chunk.Reason == "" {
				t.Fatal("failed file published fragments")
			}
		default:
			t.Fatalf("unexpected split result: %s", chunk.Status)
		}
	}
	if !complete || !failed {
		t.Fatal("fixture failed to retain both accepted and refused files")
	}
	out := fail(*writer.out, context.Canceled)
	for _, chunk := range out.Index.Chunks {
		if chunk.Status != "unprocessed" || len(chunk.Fragments) != 0 {
			t.Fatal("unstable snapshot retained chunk authority")
		}
	}
	if out.Complete || out.Index.InputSnapshotStable ||
		out.Index.Budgets.ReferencedCompressedBytes != 0 || out.Index.Budgets.ExpandedBytes != 0 {
		t.Fatal("unstable snapshot retained authoritative coverage")
	}
}

func TestChunkIndexCumulativeGatesWriteNoPartialGroup(t *testing.T) {
	for _, dimension := range []string{"compressed", "expanded", "encoded", "attempts", "cancelled"} {
		t.Run(dimension, func(t *testing.T) {
			l, pkg := exportFileFixture(t)
			writer := chunkFixtureWriter(t, l, pkg, maxCallSites)
			budget := writer.out.Index.Budgets
			switch dimension {
			case "compressed":
				budget.MaxReferencedCompressedBytes = 1
			case "expanded":
				budget.MaxExpandedBytes = 1
			case "encoded":
				budget.MaxEncodedBytes = 3
			case "attempts":
				budget.MaxExportAttempts = 0
			case "cancelled":
				ctx, cancel := context.WithCancel(context.Background())
				cancel()
				l.ctx = ctx
			}
			if err := writer.emit(chunkGroups(writer.out.Index.Files)[0]); err != nil {
				t.Fatal(err)
			}
			chunks := writer.out.Index.Chunks
			if len(chunks) != 1 || chunks[0].Status != "unprocessed" ||
				chunks[0].Reason == "" || len(chunks[0].Fragments) != 0 ||
				budget.ReferencedCompressedBytes != 0 || budget.ExpandedBytes != 0 ||
				budget.EncodedBytes > budget.MaxEncodedBytes ||
				budget.ExportAttempts > budget.MaxExportAttempts {
				t.Fatal("cumulative gate published a partial group or crossed its ledger")
			}
			files, err := os.ReadDir(writer.opts.Cache)
			if err != nil || len(files) != 0 {
				t.Fatalf("cumulative gate wrote cache bytes: %v", err)
			}
			if dimension == "encoded" && budget.EncodedBytes != 3 {
				t.Fatal("failed encode omitted its accepted prefix from the ledger")
			}
		})
	}
}

func TestChunkIndexCumulativeRefusalPreservesEarlierCompleteChunk(t *testing.T) {
	l, pkg := exportFileFixture(t)
	writer := chunkFixtureWriter(t, l, pkg, maxCallSites)
	group := chunkGroups(writer.out.Index.Files)[0]
	if err := writer.emit(chunkFact{Files: group.Files[:1], PackageIDs: group.PackageIDs}); err != nil {
		t.Fatal(err)
	}
	budget := writer.out.Index.Budgets
	compressed, expanded := budget.ReferencedCompressedBytes, budget.ExpandedBytes
	budget.MaxExpandedBytes = expanded
	if err := writer.emit(chunkFact{Files: group.Files[1:], PackageIDs: group.PackageIDs}); err != nil {
		t.Fatal(err)
	}
	chunks := writer.out.Index.Chunks
	if len(chunks) != 2 || chunks[0].Status != "complete" || chunks[1].Status != "unprocessed" ||
		len(chunks[1].Fragments) != 0 || budget.ReferencedCompressedBytes != compressed ||
		budget.ExpandedBytes != expanded {
		t.Fatal("cumulative refusal changed earlier evidence or admitted a later prefix")
	}
	files, err := os.ReadDir(writer.opts.Cache)
	if err != nil || len(files) != 1 {
		t.Fatalf("refused chunk left cache output: %v", err)
	}
}

func TestChunkIndexOptionsAndIllTypedVariant(t *testing.T) {
	opts, contents := fixture(t)
	opts.ChunkIndex = true
	invalid := opts
	invalid.Cache = ""
	if err := validateOptions(invalid); err == nil {
		t.Fatal("chunk index accepted a missing cache")
	}
	invalid = opts
	invalid.PackageIndex = true
	if err := validateOptions(invalid); err == nil {
		t.Fatal("chunk index mixed legacy schema-2 mode")
	}
	contents["calls_test.go"] += "\nfunc brokenChunkVariant() { missingChunkSymbol() }\n"
	if err := os.WriteFile(filepath.Join(opts.Root, "calls_test.go"), []byte(contents["calls_test.go"]), 0600); err != nil {
		t.Fatal(err)
	}
	writeManifest(t, opts.Manifest, contents)
	out, err := analyze(context.Background(), opts)
	if err != nil {
		t.Fatal(err)
	}
	if out.Complete || out.Status != "partial" || out.Index.Summary["variant_blocked_files"] == 0 {
		t.Fatal("ill-typed test variant became authoritative")
	}
	var blocked bool
	for _, chunk := range out.Index.Chunks {
		if slices.Contains(chunk.Files, "calls.go") {
			blocked = true
			if chunk.Status != "ill_typed" || len(chunk.Fragments) != 0 {
				t.Fatal("shared file ignored its ill-typed test variant")
			}
		}
	}
	if !blocked {
		t.Fatal("diagnostic chunk omitted selected source")
	}
}
