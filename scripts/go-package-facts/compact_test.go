package main

import (
	"bytes"
	"compress/gzip"
	"encoding/json"
	"fmt"
	"io"
	"math"
	"os"
	"path/filepath"
	"reflect"
	"slices"
	"strings"
	"testing"
)

var oracleNames = [][]string{
	{"Package", "Types", "Symbols", "Sites"},
	{"id", "path", "dir", "name", "for_test", "ill_typed", "errors"},
	{"id", "kind", "name", "package", "origin_symbol", "underlying", "elem", "key", "length",
		"direction", "receiver", "variadic", "params", "returns", "type_params", "args", "fields", "methods", "embeds"},
	{"name", "type", "package", "embedded"},
	{"id", "package_id", "package", "kind", "name", "internal", "type", "receiver", "declaration", "location_status"},
	{"path", "sha256", "start", "end", "name_start", "name_end"},
	{"path", "sha256", "package_id", "start", "end", "callee_start", "callee_end", "dispatch",
		"reason", "target_symbol", "target_package", "receiver", "type", "args", "arguments", "handler_symbol"},
}

type oracleField struct {
	name  string
	value any
}
type oracleObject []oracleField

func (o oracleObject) MarshalJSON() ([]byte, error) {
	var out bytes.Buffer
	out.WriteByte('{')
	for i, field := range o {
		if i != 0 {
			out.WriteByte(',')
		}
		key, err := json.Marshal(field.name)
		if err != nil {
			return nil, err
		}
		value, err := json.Marshal(field.value)
		if err != nil {
			return nil, err
		}
		out.Write(key)
		out.WriteByte(':')
		out.Write(value)
	}
	out.WriteByte('}')
	return out.Bytes(), nil
}

func (o oracleObject) field(name string) (any, bool) {
	for _, field := range o {
		if field.name == name {
			return field.value, true
		}
	}
	return nil, false
}

// Test-only decoder deliberately reads generic JSON tokens, never Go facts.
// This keeps explicit false/zero/empty/null/absent distinctions observable.
func oracleDecode(t *testing.T, raw []byte) (map[string]json.RawMessage, oracleObject) {
	t.Helper()
	var document map[string]json.RawMessage
	if err := json.Unmarshal(raw, &document); err != nil || len(document) != 6 {
		t.Fatalf("compact header: %v", err)
	}
	var texts []string
	var schemas [][]int
	if err := json.Unmarshal(document["Strings"], &texts); err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal(document["Schemas"], &schemas); err != nil {
		t.Fatal(err)
	}
	decoder := json.NewDecoder(bytes.NewReader(document["Root"]))
	decoder.UseNumber()
	var root any
	if err := decoder.Decode(&root); err != nil {
		t.Fatal(err)
	}
	var value func(any) any
	value = func(input any) any {
		switch input := input.(type) {
		case nil, bool:
			return input
		case json.Number:
			n, err := input.Int64()
			if err != nil {
				t.Fatal(err)
			}
			if n < 0 {
				index := -(n + 1)
				if index >= int64(len(texts)) {
					t.Fatal("oracle string range")
				}
				return texts[index]
			}
			return n
		case []any:
			if len(input) == 0 {
				t.Fatal("oracle empty token array")
			}
			tag, ok := input[0].(json.Number)
			if !ok {
				t.Fatal("oracle noninteger tag")
			}
			n, err := tag.Int64()
			if err != nil {
				t.Fatal(err)
			}
			if n == -2 {
				if len(input) != 2 {
					t.Fatal("oracle negative integer arity")
				}
				n, ok := input[1].(json.Number)
				if !ok {
					t.Fatal("oracle negative integer type")
				}
				number, err := n.Int64()
				if err != nil || number >= 0 {
					t.Fatal("oracle negative integer value")
				}
				return number
			}
			if n == -1 {
				out := make([]any, len(input)-1)
				for i := range out {
					out[i] = value(input[i+1])
				}
				return out
			}
			if n < 0 || n >= int64(len(schemas)) {
				t.Fatal("oracle schema range")
			}
			schema := schemas[n]
			if len(schema) != len(input) || schema[0] < 0 || schema[0] >= len(oracleNames) {
				t.Fatal("oracle record arity/family")
			}
			out := make(oracleObject, len(schema)-1)
			for i, slot := range schema[1:] {
				if slot < 0 || slot >= len(oracleNames[schema[0]]) {
					t.Fatal("oracle slot range")
				}
				out[i] = oracleField{oracleNames[schema[0]][slot], value(input[i+1])}
			}
			return out
		default:
			t.Fatalf("oracle unexpected token %T", input)
			return nil
		}
	}
	body, ok := value(root).(oracleObject)
	if !ok {
		t.Fatal("oracle root is not record")
	}
	return document, body
}

func oracleLegacy(t *testing.T, wire []byte) []byte {
	t.Helper()
	document, body := oracleDecode(t, wire)
	var key, helper string
	if err := json.Unmarshal(document["Key"], &key); err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal(document["HelperSHA256"], &helper); err != nil {
		t.Fatal(err)
	}
	legacy := append(oracleObject{{"Key", ""}, {"HelperSHA256", ""}, {"PayloadSHA256", ""}}, body...)
	empty, err := json.Marshal(legacy)
	if err != nil {
		t.Fatal(err)
	}
	legacy[0].value, legacy[1].value, legacy[2].value = key, helper, digest(empty)
	raw, err := json.Marshal(legacy)
	if err != nil {
		t.Fatal(err)
	}
	return raw
}

func compactFixtureEntry(t *testing.T) packageCache {
	t.Helper()
	l, pkg := exportFileFixture(t)
	g := testExporter(l)
	for _, file := range pkg.Files {
		g.exportFile(pkg, file, l.sources[l.fset.PositionFor(file.Pos(), false).Filename], maxCallSites)
	}
	if g.err != nil {
		t.Fatal(g.err)
	}
	return packageCache{Key: strings.Repeat("a", 64), HelperSHA256: strings.Repeat("b", 64),
		Package: pkg.Fact, Types: g.out.Types, Symbols: g.out.Symbols, Sites: g.out.Sites}
}

func TestCompactTypedRoundtripAndWorkLedger(t *testing.T) {
	entry := compactFixtureEntry(t)
	entry.Package.Errors = []string{"\"\\\t\b\f\r\n<html>&\u2028\u2029\u0001中文"}
	entry.Types = append(entry.Types, typeFact{ID: len(entry.Types) + 1, Kind: "array", Length: math.MinInt64})
	entry.PayloadSHA256 = entry.payloadHash()
	legacy, err := json.Marshal(entry)
	if err != nil {
		t.Fatal(err)
	}
	budget := &chunkBudgets{MaxEncodedBytes: maxSourceBytes}
	wire, err := compactWire(entry, budget)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(oracleLegacy(t, wire), legacy) {
		t.Fatal("independent presence-aware oracle changed original canonical bytes")
	}
	if budget.EncodedBytes != len(wire) || wire[len(wire)-1] != '}' || bytes.HasSuffix(wire, []byte("\n")) {
		t.Fatal("direct encoder made uncounted bytes or newline")
	}
	document, _ := oracleDecode(t, wire)
	var payload string
	if err := json.Unmarshal(document["PayloadSHA256"], &payload); err != nil {
		t.Fatal(err)
	}
	suffix := bytes.Index(wire, []byte(",\"Strings\":"))
	if suffix < 0 || digest(append([]byte(compactPrefix), wire[suffix:]...)) != payload {
		t.Fatal("compact empty-header payload hash differs")
	}
	for _, limit := range []int{0, 3, len(wire) - 192, len(wire) - 1} {
		refused := &chunkBudgets{MaxEncodedBytes: limit}
		if data, err := compactWire(entry, refused); err == nil || data != nil ||
			refused.EncodedBytes > limit || (limit == 3 && refused.EncodedBytes != 3) {
			t.Fatalf("failed compact candidate bypassed ledger: limit=%d %+v %v", limit, refused, err)
		}
	}
	cumulative := &chunkBudgets{MaxEncodedBytes: len(wire) + 3}
	if _, err := compactWire(entry, cumulative); err != nil {
		t.Fatal(err)
	}
	if _, err := compactWire(entry, cumulative); err == nil || cumulative.EncodedBytes != len(wire)+3 {
		t.Fatal("failed later candidate was not charged after the earlier complete stream")
	}
	for _, value := range []string{"bad\x00text", string([]byte{0xff})} {
		entry.Package.Name = value
		budget := &chunkBudgets{MaxEncodedBytes: maxSourceBytes}
		if _, err := compactWire(entry, budget); err == nil || budget.EncodedBytes != 0 {
			t.Fatal("invalid dictionary text reached serialization")
		}
	}
}

func TestCompactNilEmptyAndCanonicalFirstEncounter(t *testing.T) {
	entry := packageCache{Key: strings.Repeat("a", 64), HelperSHA256: strings.Repeat("b", 64),
		Package: packageFact{ID: "p", Path: "p", Dir: "d", Name: "n"}}
	wire, err := compactWire(entry, &chunkBudgets{MaxEncodedBytes: 4096})
	if err != nil {
		t.Fatal(err)
	}
	document, root := oracleDecode(t, wire)
	if string(document["Strings"]) != `["p","d","n"]` ||
		string(document["Schemas"]) != `[[0,0,1,2,3],[1,0,1,2,3,5]]` ||
		string(document["Root"]) != `[0,[1,-1,-1,-2,-3,false],null,null,null]` {
		t.Fatalf("first encounter tables differ: %s", wire)
	}
	pkg, _ := root.field("Package")
	if _, exists := pkg.(oracleObject).field("for_test"); exists {
		t.Fatal("typed omitempty manufactured empty optional text")
	}
	if types, exists := root.field("Types"); !exists || types != nil {
		t.Fatal("null collection became absent or empty")
	}
	entry.Types = []typeFact{}
	wire, err = compactWire(entry, &chunkBudgets{MaxEncodedBytes: 4096})
	if err != nil {
		t.Fatal(err)
	}
	_, root = oracleDecode(t, wire)
	types, exists := root.field("Types")
	if !exists || types == nil || len(types.([]any)) != 0 {
		t.Fatal("present empty collection became null")
	}
	// Codec-only explicit presence vectors. The typed exporter intentionally
	// cannot manufacture optional empty/false/zero/null fields.
	const present = `{"Key":"","HelperSHA256":"","PayloadSHA256":"","Strings":["p","d","n","","1"],"Schemas":[[0,0,1,2,3],[1,0,1,2,3,4,5,6],[2,0,1,8,11,12]],"Root":[0,[1,-1,-1,-2,-3,-4,false,[-1]],[ -1,[2,1,-5,0,false,[-1]]],null,null]}`
	_, root = oracleDecode(t, []byte(present))
	pkg, _ = root.field("Package")
	forTest, exists := pkg.(oracleObject).field("for_test")
	errorsValue, errorsExists := pkg.(oracleObject).field("errors")
	if !exists || forTest != "" || !errorsExists || len(errorsValue.([]any)) != 0 {
		t.Fatal("explicit empty text/list presence was lost")
	}
	types, _ = root.field("Types")
	row := types.([]any)[0].(oracleObject)
	id, _ := row.field("id")
	kind, _ := row.field("kind")
	length, lengthPresent := row.field("length")
	variadic, boolPresent := row.field("variadic")
	params, listPresent := row.field("params")
	if id != int64(1) || kind != "1" || !lengthPresent || length != int64(0) ||
		!boolPresent || variadic != false || !listPresent || len(params.([]any)) != 0 {
		t.Fatal("text/integer/zero/false/empty distinctions were lost")
	}
}

func TestCompactFragmentLocalIdentityAndCycles(t *testing.T) {
	const pkg = "example.org/compact"
	entry := packageCache{
		Key: strings.Repeat("a", 64), HelperSHA256: strings.Repeat("b", 64),
		Package: packageFact{ID: pkg, Path: pkg, Dir: "/compact", Name: "compact"},
		Types: []typeFact{
			{ID: 1, Kind: "named", Name: "Node", Package: pkg, OriginSymbol: 1, Underlying: 2,
				Methods: []memberFact{{Name: "Ping", Type: 4}}},
			{ID: 2, Kind: "struct", Fields: []memberFact{{Name: "next", Type: 3, Package: pkg}}},
			{ID: 3, Kind: "pointer", Elem: 1},
			{ID: 4, Kind: "signature", Receiver: 3, Params: []int{5}, Returns: []int{5}},
			{ID: 5, Kind: "builtin", Name: "int"},
			{ID: 6, Kind: "pointer", Elem: 1},
		},
		Symbols: []symbolFact{
			{ID: 1, PackageID: pkg, Package: pkg, Kind: "type", Name: "Node", Type: 1, LocationStatus: "export_only"},
			{ID: 2, PackageID: pkg, Package: pkg, Kind: "method", Name: "Ping", Type: 4, Receiver: 3,
				LocationStatus: "export_only"},
		},
		Sites: []siteFact{{fileFact: fileFact{"calls.go", strings.Repeat("c", 64)}, PackageID: pkg,
			Start: 10, End: 20, CalleeStart: 10, CalleeEnd: 16, Dispatch: "static",
			TargetSymbol: 2, TargetPackage: pkg, Receiver: 3, Type: 4, Arguments: []int{5}, HandlerSymbol: 2}},
	}
	var firstIDs []string
	for _, forTest := range []string{"", pkg} {
		entry.Package.ForTest = forTest
		if forTest != "" {
			entry.Package.ID = pkg + " [" + pkg + ".test]"
		}
		for i := range entry.Symbols {
			entry.Symbols[i].PackageID = entry.Package.ID
		}
		entry.Sites[0].PackageID = entry.Package.ID
		entry.PayloadSHA256 = entry.payloadHash()
		original, err := json.Marshal(entry)
		if err != nil {
			t.Fatal(err)
		}
		budget := &chunkBudgets{MaxEncodedBytes: maxSourceBytes}
		wire, err := compactWire(entry, budget)
		if err != nil || !bytes.Equal(oracleLegacy(t, wire), original) || budget.EncodedBytes != len(wire) {
			t.Fatalf("fragment byte roundtrip or work accounting differs: %v", err)
		}
		document, _ := oracleDecode(t, wire)
		var dictionary []string
		if err := json.Unmarshal(document["Strings"], &dictionary); err != nil || dictionary[0] != entry.Package.ID {
			t.Fatalf("fragment dictionary owner differs: %v", err)
		}
		firstIDs = append(firstIDs, dictionary[0])
		var restored packageCache
		if err := json.Unmarshal(oracleLegacy(t, wire), &restored); err != nil || !reflect.DeepEqual(entry, restored) {
			t.Fatalf("independent records or local refs changed: %v", err)
		}
		if restored.Types[2].ID == restored.Types[5].ID || restored.Types[2].Elem != 1 ||
			restored.Types[5].Elem != 1 || restored.Types[0].Methods[0].Type != 4 ||
			restored.Types[3].Receiver != 3 {
			t.Fatal("distinct equal-shape pointer IDs or named/method/receiver cycle changed")
		}
	}
	if firstIDs[0] == firstIDs[1] {
		t.Fatal("cross-fragment dictionaries merged their first string")
	}
}

func readCompactEntry(t *testing.T, directory string, fragment chunkFragment) packageCache {
	t.Helper()
	data, err := os.ReadFile(filepath.Join(directory, fragment.File))
	if err != nil || len(data) != fragment.ByteLength || digest(data) != fragment.SHA256 {
		t.Fatalf("compact compressed descriptor differs: %v", err)
	}
	reader, err := gzip.NewReader(bytes.NewReader(data))
	if err != nil {
		t.Fatal(err)
	}
	raw, err := io.ReadAll(reader)
	if err != nil {
		t.Fatal(err)
	}
	if err := reader.Close(); err != nil {
		t.Fatal(err)
	}
	if len(raw) != fragment.RawByteLength || digest(raw) != fragment.RawSHA256 {
		t.Fatal("compact expanded descriptor differs")
	}
	var out packageCache
	if err := json.Unmarshal(oracleLegacy(t, raw), &out); err != nil {
		t.Fatal(err)
	}
	if out.Key != fragment.Key || out.Package.ID != fragment.PackageID ||
		len(out.Types) != fragment.Types || len(out.Symbols) != fragment.Symbols || len(out.Sites) != fragment.Sites {
		t.Fatal("compact original counts or package identity differs")
	}
	return out
}

func TestCompactChunkOriginalClosureAndAtomicVariants(t *testing.T) {
	l, pkg := exportFileFixture(t)
	writer := chunkFixtureWriter(t, l, pkg, maxCallSites)
	writer.opts.ChunkIndex, writer.opts.ChunkIndexV2 = false, true
	writer.out.Schema, writer.out.HelperVersion = 4, compactVersion
	group := chunkGroups(writer.out.Index.Files)[0]
	v1Key := *writer
	v1Key.opts.ChunkIndexV2, v1Key.opts.ChunkIndex = false, true
	if writer.key(group) == v1Key.key(group) {
		t.Fatal("v2 chunk key reused v1 profile domain")
	}
	if err := writer.emit(group); err != nil {
		t.Fatal(err)
	}
	chunks := writer.out.Index.Chunks
	if len(chunks) != 1 || chunks[0].Status != "complete" {
		t.Fatal("compact grouped export did not complete")
	}
	entry := readCompactEntry(t, writer.opts.Cache, chunks[0].Fragments[0])
	whole := compactFixtureEntry(t)
	if !reflect.DeepEqual(entry.Types, whole.Types) || !reflect.DeepEqual(entry.Symbols, whole.Symbols) ||
		!reflect.DeepEqual(entry.Sites, whole.Sites) {
		t.Fatal("compact grouped export changed typed original records")
	}
	for _, dimension := range []string{"compressed", "expanded", "encoded", "attempts"} {
		t.Run(dimension, func(t *testing.T) {
			l, pkg := exportFileFixture(t)
			w := chunkFixtureWriter(t, l, pkg, maxCallSites)
			w.opts.ChunkIndex, w.opts.ChunkIndexV2 = false, true
			w.out.Schema, w.out.HelperVersion = 4, compactVersion
			switch dimension {
			case "compressed":
				w.out.Index.Budgets.MaxReferencedCompressedBytes = 1
			case "expanded":
				w.out.Index.Budgets.MaxExpandedBytes = 1
			case "encoded":
				w.out.Index.Budgets.MaxEncodedBytes = 3
			case "attempts":
				w.out.Index.Budgets.MaxExportAttempts = 0
			}
			if err := w.emit(chunkGroups(w.out.Index.Files)[0]); err != nil {
				t.Fatal(err)
			}
			g := w.out.Index.Chunks[0]
			files, err := os.ReadDir(w.opts.Cache)
			if err != nil || len(files) != 0 || g.Status != "unprocessed" || len(g.Fragments) != 0 ||
				w.out.Index.Budgets.ReferencedCompressedBytes != 0 || w.out.Index.Budgets.ExpandedBytes != 0 {
				t.Fatalf("compact group gate published partial fragments: %v", err)
			}
			rejected := fail(*writer.out, fmt.Errorf("source changed"))
			if rejected.Index.InputSnapshotStable || rejected.Index.Chunks[0].Status != "unprocessed" ||
				len(rejected.Index.Chunks[0].Fragments) != 0 || rejected.Index.Packages[0].Status == "complete" {
				t.Fatal("v2 late source invalidation kept authority")
			}
		})
	}
}

func TestCompactAllVariantsReserveBeforePublish(t *testing.T) {
	l, pkg := exportFileFixture(t)
	writer := chunkFixtureWriter(t, l, pkg, maxCallSites)
	writer.opts.ChunkIndex, writer.opts.ChunkIndexV2 = false, true
	writer.out.Schema, writer.out.HelperVersion = 4, compactVersion
	id := pkg.Fact.ID + " [" + pkg.Fact.ID + ".test]"
	second := *pkg
	second.Fact.ID, second.Fact.ForTest = id, pkg.Fact.ID
	meta := *pkg.Meta
	meta.ImportPath, meta.ForTest = id, pkg.Fact.ID
	second.Meta = &meta
	l.listed[id], l.checked[id] = &meta, &second
	writer.out.Cache.PackageKeys[id] = strings.Repeat("c", 64)
	writer.out.Index.Packages = append(writer.out.Index.Packages, indexPackage{
		packageFact: second.Fact, ForTest: second.Fact.ForTest, Status: "unprocessed",
		Key: writer.out.Cache.PackageKeys[id], Files: writer.out.Index.Packages[0].Files,
	})
	writer.packages = make(map[string]*indexPackage)
	for i := range writer.out.Index.Packages {
		writer.packages[writer.out.Index.Packages[i].ID] = &writer.out.Index.Packages[i]
	}
	for i := range writer.out.Index.Files {
		writer.out.Index.Files[i].PackageIDs = []string{pkg.Fact.ID, id}
	}
	// Let the first variant fit exactly, then refuse the complete group's sum.
	entry := compactFixtureEntry(t)
	entry.Package = pkg.Fact
	entry.Key, entry.HelperSHA256 = writer.out.Cache.PackageKeys[pkg.Fact.ID], writer.out.Context.HelperSHA256
	raw, err := compactWire(entry, &chunkBudgets{MaxEncodedBytes: maxSourceBytes})
	if err != nil {
		t.Fatal(err)
	}
	writer.out.Index.Budgets.MaxChunkRawBytes = len(raw)
	group := chunkGroups(writer.out.Index.Files)[0]
	group.Key = writer.key(group)
	split, err := writer.attempt(&group)
	files, readErr := os.ReadDir(writer.opts.Cache)
	if err != nil || readErr != nil || !split || group.Status != "budget" ||
		len(group.Fragments) != 0 || len(files) != 0 ||
		writer.out.Index.Budgets.EncodedBytes <= len(raw) ||
		writer.out.Index.Budgets.ExpandedBytes != 0 || writer.out.Index.Budgets.ReferencedCompressedBytes != 0 {
		t.Fatalf("later variant refusal published or omitted candidate work: %v %v %+v", err, readErr, group)
	}
}

func TestCompactSplitUsesOriginalFileBoundaryAndAttemptLedger(t *testing.T) {
	l, pkg := exportFileFixture(t)
	writer := chunkFixtureWriter(t, l, pkg, 1)
	writer.opts.ChunkIndex, writer.opts.ChunkIndexV2 = false, true
	writer.out.Schema, writer.out.HelperVersion = 4, compactVersion
	if err := writer.emit(chunkGroups(writer.out.Index.Files)[0]); err != nil {
		t.Fatal(err)
	}
	complete, refused := 0, 0
	for _, group := range writer.out.Index.Chunks {
		if len(group.Files) != 1 {
			t.Fatal("compact split changed original file boundaries")
		}
		switch group.Status {
		case "complete":
			complete++
			readCompactEntry(t, writer.opts.Cache, group.Fragments[0])
		case "budget":
			refused++
			if len(group.Fragments) != 0 {
				t.Fatal("compact failed single file kept partial variant")
			}
		default:
			t.Fatalf("unexpected compact split state: %+v", group)
		}
	}
	if complete != 1 || refused != 1 || writer.out.Index.Budgets.ExportAttempts != 3 {
		t.Fatal("compact split lost original outcome/attempt accounting")
	}
}

func TestCompactProfileAndContextIsolation(t *testing.T) {
	opts, _ := fixture(t)
	opts.ChunkIndexV2 = true
	v2 := runFacts(t, opts)
	if v2.Schema != 4 || v2.HelperVersion != compactVersion || v2.Cache.Hit ||
		len(v2.Cache.Reused) != 0 || !v2.Index.InventoryComplete || !v2.Index.InputSnapshotStable {
		t.Fatal("compact profile or no-cache policy differs")
	}
	raw, err := json.Marshal(v2)
	if err != nil {
		t.Fatal(err)
	}
	var document map[string]json.RawMessage
	if err := json.Unmarshal(raw, &document); err != nil ||
		string(document["profile"]) != `"chunk_index_v2"` || string(document["schema"]) != "4" {
		t.Fatalf("v2 outer triplet differs: %v", err)
	}
	v1Opts := opts
	v1Opts.ChunkIndexV2, v1Opts.ChunkIndex = false, true
	v1 := runFacts(t, v1Opts)
	if v1.Cache.Key == v2.Cache.Key || len(v1.Index.Files) != len(v2.Index.Files) ||
		len(v1.Index.Packages) != len(v2.Index.Packages) {
		t.Fatal("v2 cache reused old domain or shrank original inventory")
	}
	for id, key := range v2.Cache.PackageKeys {
		if v1.Cache.PackageKeys[id] == key {
			t.Fatalf("v2 package key reused v1 domain: %s", id)
		}
	}
	for _, opts := range []options{
		{ChunkIndexV2: true, PackageIndex: true, Cache: "cache"},
		{ChunkIndexV2: true, ChunkIndex: true, Cache: "cache"},
		{ChunkIndexV2: true},
	} {
		if validateOptions(opts) == nil {
			t.Fatal("v2 accepted missing cache or mixed route")
		}
	}
	for _, group := range v2.Index.Chunks {
		if group.Status != "complete" || len(group.PackageIDs) != len(group.Fragments) {
			t.Fatal("v2 complete group omitted original variants")
		}
		for _, fragment := range group.Fragments {
			entry := readCompactEntry(t, opts.Cache, fragment)
			for _, site := range entry.Sites {
				if !slices.Contains(group.Files, site.Path) {
					t.Fatal("v2 site escaped its exact file group")
				}
			}
		}
	}
}
