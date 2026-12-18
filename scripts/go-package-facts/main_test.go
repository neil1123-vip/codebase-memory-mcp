package main

import (
	"context"
	"encoding/json"
	"fmt"
	"go/ast"
	"go/token"
	"go/types"
	"os"
	"path/filepath"
	"runtime"
	"slices"
	"strings"
	"testing"
	"time"
)

func fixture(t *testing.T) (options, map[string]string) {
	t.Helper()
	root := t.TempDir()
	contents := map[string]string{
		"go.mod": "module example.org/pilot\n\ngo 1.26\n",
		"models/model.go": "package models\n" +
			"type Worker struct{}\nfunc (*Worker) Ping() string { return \"ok\" }\n",
		"globals.go": "package pilot\nimport \"example.org/pilot/models\"\n" +
			"type Holder struct { worker *models.Worker }\nvar hidden = Holder{worker: &models.Worker{}}\n" +
			"func Generic[T any](x T) T { return x }\n",
		"calls.go": "package pilot\nimport \"strings\"\n" +
			"type Pinger interface { Ping() string }\n" +
			"func use(p Pinger, callback func() string) {\n" +
			"    _ = \"中文\"; hidden.worker.Ping()\n" +
			"    p.Ping(); callback(); Generic[int](1); _ = strings.TrimSpace(\"x\")\n}\n",
		"choice_default.go": "//go:build !pilot_tag\n\npackage pilot\nfunc Choice() int { return 1 }\n",
		"choice_tag.go":     "//go:build pilot_tag\n\npackage pilot\nfunc Choice() int { return 2 }\n",
		"calls_test.go": "package pilot\nimport \"testing\"\n" +
			"func TestPrivate(t *testing.T) { hidden.worker.Ping() }\n",
		"external_test.go": "package pilot_test\nimport \"testing\"\nimport \"example.org/pilot\"\n" +
			"func TestPublic(t *testing.T) { pilot.Choice() }\n",
	}
	for name, text := range contents {
		path := filepath.Join(root, filepath.FromSlash(name))
		if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte(text), 0644); err != nil {
			t.Fatal(err)
		}
	}
	opts := options{Root: root, Manifest: filepath.Join(root, "manifest.json"),
		Cache: filepath.Join(root, ".tmp-cache"), Go: os.Getenv("CBM_GO_COMMAND"),
		Patterns: []string{"./..."}, BudgetMS: 60000, MaxSites: 10000, MaxBytes: 16 << 20}
	if opts.Go == "" {
		opts.Go = filepath.Join(runtime.GOROOT(), "bin", "go")
		if runtime.GOOS == "windows" {
			opts.Go += ".exe"
		}
	}
	writeManifest(t, opts.Manifest, contents)
	t.Setenv("GOFLAGS", "")
	t.Setenv("GOWORK", "off")
	t.Setenv("GO111MODULE", "on")
	return opts, contents
}

func writeManifest(t *testing.T, path string, contents map[string]string) {
	t.Helper()
	var files []fileFact
	for name, text := range contents {
		if strings.HasSuffix(name, ".go") {
			files = append(files, fileFact{name, digest([]byte(text))})
		}
	}
	data, err := json.Marshal(struct {
		Files []fileFact `json:"files"`
	}{files})
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, data, 0644); err != nil {
		t.Fatal(err)
	}
}

func runFacts(t *testing.T, opts options) facts {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), time.Minute)
	defer cancel()
	out, err := analyze(ctx, opts)
	if err != nil {
		t.Fatal(err)
	}
	if !out.Complete || out.Status != "ok" {
		t.Fatalf("analysis degraded: %+v, %+v", out.Errors, out.Packages)
	}
	return out
}

func TestPrewarmRequiresCompleteOfflinePackageInventory(t *testing.T) {
	opts, _ := fixture(t)
	opts.Manifest, opts.Cache = "", ""
	ctx, cancel := context.WithTimeout(context.Background(), time.Minute)
	defer cancel()
	if count, err := prewarm(ctx, opts); count == 0 || err != nil {
		t.Fatalf("prewarm did not compile the fixture: packages=%d err=%v", count, err)
	}
	broken := []byte("package pilot\nimport _ \"example.invalid/missing\"\n")
	if err := os.WriteFile(filepath.Join(opts.Root, "missing.go"), broken, 0644); err != nil {
		t.Fatal(err)
	}
	if count, err := prewarm(ctx, opts); count != 0 || err == nil || !strings.Contains(err.Error(), "example.invalid/missing") {
		t.Fatalf("incomplete offline inventory passed: packages=%d err=%v", count, err)
	}
}

func TestPackageFactsLocalClosureIdentity(t *testing.T) {
	opts, contents := fixture(t)
	const source = `package pilot
func replace(*func(string)) {}
func consume(func(string)) {}
func closures() {
	visit := (func(s string) { println(s) })
	consume(visit)
	visit("outer")
	{
		visit := func(s string) { print(s) }
		visit("nested")
	}
	mutable := func(string) {}
	mutable("mutable")
	mutable = func(string) {}
	escaped := func(string) {}
	replace(&escaped)
	escaped("escaped")
}
`
	const path = "closures.go"
	contents[path] = source
	if err := os.WriteFile(filepath.Join(opts.Root, path), []byte(source), 0644); err != nil {
		t.Fatal(err)
	}
	writeManifest(t, opts.Manifest, contents)
	out := runFacts(t, opts)
	want := map[string]int{
		`visit("outer")`:     strings.Index(source, "func(s string) { println"),
		`visit("nested")`:    strings.Index(source, "func(s string) { print(s)"),
		`mutable("mutable")`: -1,
		`escaped("escaped")`: -1,
	}
	for _, site := range out.Sites {
		if site.Path != path {
			continue
		}
		call := source[site.Start:site.End]
		start, check := want[call]
		if !check {
			continue
		}
		delete(want, call)
		if start < 0 {
			if site.Dispatch != "function_value" || site.TargetSymbol != 0 {
				t.Fatalf("%s must stay dynamic: %+v", call, site)
			}
			continue
		}
		if site.Dispatch != "static" || site.TargetSymbol == 0 {
			t.Fatalf("%s has no static target: %+v", call, site)
		}
		target := out.Symbols[site.TargetSymbol-1]
		if decl := target.Declaration; !target.Internal || target.Kind != "function" ||
			target.Name != "func" || decl == nil || decl.Path != path || decl.SHA256 != digest([]byte(source)) ||
			decl.Start != start || decl.NameStart != start || decl.NameEnd != start+4 {
			t.Fatalf("%s: wrong closure declaration: %+v (%+v)", call, target, target.Declaration)
		}
	}
	if len(want) != 0 {
		t.Fatalf("missing call sites: %v", want)
	}
}

func TestPackageFactsExactHandleFuncCallback(t *testing.T) {
	opts, contents := fixture(t)
	const routes = `package pilot
import (
	"net/http"
	"example.org/pilot/models"
)
type routeHandler struct{}
func (*routeHandler) serve(http.ResponseWriter, *http.Request) {}
func serve(http.ResponseWriter, *http.Request) {}
type dynamicHandler interface { serve(http.ResponseWriter, *http.Request) }
func routes(mux *http.ServeMux, h *routeHandler, iface dynamicHandler) {
	http.HandleFunc("/direct", serve)
	mux.HandleFunc("POST /method/{id}", h.serve)
	http.HandleFunc("/import", models.Serve)
	(*http.ServeMux).HandleFunc(mux, "/expression", serve)
	mux.HandleFunc("/interface", iface.serve)
	serve := func(http.ResponseWriter, *http.Request) {}
	mux.HandleFunc("/shadow", serve)
	mux.HandleFunc("/closure", func(http.ResponseWriter, *http.Request) {})
}
`
	contents["routes.go"] = routes
	contents["models/routes.go"] = "package models\nimport \"net/http\"\n" +
		"func Serve(http.ResponseWriter, *http.Request) {}\n"
	for _, path := range []string{"routes.go", "models/routes.go"} {
		if err := os.WriteFile(filepath.Join(opts.Root, filepath.FromSlash(path)), []byte(contents[path]), 0644); err != nil {
			t.Fatal(err)
		}
	}
	writeManifest(t, opts.Manifest, contents)
	out := runFacts(t, opts)
	want := map[string]string{
		`http.HandleFunc("/direct", serve)`:                                       "routes.go:function:serve",
		`mux.HandleFunc("POST /method/{id}", h.serve)`:                            "routes.go:method:serve",
		`http.HandleFunc("/import", models.Serve)`:                                "models/routes.go:function:Serve",
		`(*http.ServeMux).HandleFunc(mux, "/expression", serve)`:                  "",
		`mux.HandleFunc("/interface", iface.serve)`:                               "",
		`mux.HandleFunc("/shadow", serve)`:                                        "",
		`mux.HandleFunc("/closure", func(http.ResponseWriter, *http.Request) {})`: "",
	}
	seen := make(map[string]bool)
	for _, site := range out.Sites {
		if site.Path != "routes.go" {
			continue
		}
		call := routes[site.Start:site.End]
		expected, ok := want[call]
		if !ok || site.Dispatch != "static" || site.TargetPackage != "net/http" {
			t.Fatalf("unexpected registration %q: %+v", call, site)
		}
		data, err := json.Marshal(site)
		if err != nil {
			t.Fatal(err)
		}
		var encoded struct {
			Handler int `json:"handler_symbol"`
		}
		if err := json.Unmarshal(data, &encoded); err != nil {
			t.Fatal(err)
		}
		got := ""
		if encoded.Handler > 0 && encoded.Handler <= len(out.Symbols) {
			symbol := out.Symbols[encoded.Handler-1]
			if symbol.Declaration == nil || !symbol.Internal {
				t.Fatalf("%q links a non-project callback: %+v", call, symbol)
			}
			got = symbol.Declaration.Path + ":" + symbol.Kind + ":" + symbol.Name
		} else if encoded.Handler != 0 {
			t.Fatalf("%q has invalid handler reference %d", call, encoded.Handler)
		}
		if got != expected {
			t.Fatalf("%q: handler %q, want %q", call, got, expected)
		}
		seen[call] = true
	}
	if len(seen) != len(want) {
		t.Fatalf("missing registrations: %v", seen)
	}
}

func TestPackageFactsExactPrivateFieldsAndRuntimeBoundaries(t *testing.T) {
	opts, contents := fixture(t)
	out := runFacts(t, opts)
	var private, field, function, internalVariant, externalVariant bool
	for _, sym := range out.Symbols {
		if sym.Internal && sym.Declaration == nil {
			t.Fatal("internal symbol has no compiler declaration")
		}
		switch {
		case sym.Name == "hidden" && sym.Kind == "global":
			private = true
		case sym.Name == "worker" && sym.Kind == "field":
			field = true
		case sym.Name == "Ping" && sym.Kind == "method":
			function = true
			if sym.Declaration.Path != "models/model.go" ||
				contents[sym.Declaration.Path][sym.Declaration.NameStart:sym.Declaration.NameEnd] != "Ping" {
				t.Fatalf("method declaration identity: %+v", sym.Declaration)
			}
		}
	}
	for _, pkg := range out.Packages {
		internalVariant = internalVariant || pkg.ForTest != "" && pkg.Path == "example.org/pilot"
		externalVariant = externalVariant || pkg.ForTest != "" && pkg.Path == "example.org/pilot_test"
	}
	if !private || !field || !function || !internalVariant || !externalVariant {
		t.Fatalf("missing declarations or test variants: %v %v %v %v %v",
			private, field, function, internalVariant, externalVariant)
	}
	static, iface, dynamic, generic, external := 0, 0, 0, 0, 0
	for _, site := range out.Sites {
		text := contents[site.Path]
		callee := text[site.CalleeStart:site.CalleeEnd]
		switch callee {
		case "hidden.worker.Ping":
			static++
			if site.Dispatch != "static" || site.TargetSymbol == 0 || site.Receiver == 0 ||
				site.TargetPackage != "example.org/pilot/models" {
				t.Fatalf("private field call failed: %+v", site)
			}
			target := out.Symbols[site.TargetSymbol-1]
			if !target.Internal || target.Declaration.Path != "models/model.go" {
				t.Fatalf("private field call target: %+v", target)
			}
		case "p.Ping":
			iface++
			if site.Dispatch != "interface" {
				t.Fatalf("interface target was made concrete: %+v", site)
			}
		case "callback":
			dynamic++
			if site.Dispatch != "function_value" || site.TargetSymbol != 0 {
				t.Fatalf("callback target was made concrete: %+v", site)
			}
		case "Generic[int]":
			generic++
			if site.Dispatch != "static" || len(site.Args) != 1 || site.Type == 0 {
				t.Fatalf("generic instance missing: %+v", site)
			}
		case "strings.TrimSpace":
			external++
			if site.Dispatch != "static" || site.TargetSymbol == 0 {
				t.Fatalf("external compiler identity missing: %+v", site)
			}
			target := out.Symbols[site.TargetSymbol-1]
			if target.Internal || target.Declaration != nil ||
				target.Package != "strings" || target.LocationStatus != "export_only" {
				t.Fatalf("external target was admitted internally: %+v", target)
			}
		}
	}
	if static != 3 || iface != 2 || dynamic != 2 || generic != 2 || external != 2 {
		t.Fatalf("missing exact sites/variants: static=%d interface=%d callback=%d generic=%d external=%d",
			static, iface, dynamic, generic, external)
	}
	again := runFacts(t, opts)
	if !again.Cache.Hit || again.Cache.Key != out.Cache.Key {
		for key, value := range out.Context.Env {
			if again.Context.Env[key] != value {
				t.Logf("effective environment changed: %s %q -> %q", key, value, again.Context.Env[key])
			}
		}
		t.Fatalf("identical inputs did not hit: env %s/%s configs %s/%s sources %s/%s exports %s/%s",
			digestJSON(out.Context.Env), digestJSON(again.Context.Env),
			out.Context.ConfigSHA256, again.Context.ConfigSHA256,
			out.Context.SourceSHA256, again.Context.SourceSHA256,
			out.Context.ExportsSHA256, again.Context.ExportsSHA256)
	}
	contents["models/model.go"] = strings.ReplaceAll(contents["models/model.go"], `"ok"`, `"changed"`)
	if err := os.WriteFile(filepath.Join(opts.Root, "models", "model.go"),
		[]byte(contents["models/model.go"]), 0644); err != nil {
		t.Fatal(err)
	}
	writeManifest(t, opts.Manifest, contents)
	changed := runFacts(t, opts)
	if changed.Cache.Hit || changed.Cache.Key == out.Cache.Key {
		t.Fatal("source change reused stale facts")
	}
	t.Setenv("GOFLAGS", "-tags=pilot_tag")
	tagged := runFacts(t, opts)
	if tagged.Cache.Hit || tagged.Cache.Key == changed.Cache.Key {
		t.Fatal("build tag context reused stale facts")
	}
	for _, sym := range tagged.Symbols {
		if sym.Internal && sym.Name == "Choice" && sym.Declaration.Path != "choice_tag.go" {
			t.Fatalf("build tag selected wrong declaration: %+v", sym.Declaration)
		}
	}
}

func TestStructuredTypeOriginsKeepDeclarationsAcrossInstances(t *testing.T) {
	opts, contents := fixture(t)
	contents["other/model.go"] = "package other\ntype Worker struct{}\n"
	contents["types.go"] = "package pilot\n" +
		"import (\n\"example.org/pilot/models\"\n\"example.org/pilot/other\"\n)\n" +
		"type Box[T any] struct { Value T; Next *Box[T] }\n" +
		"type Alias = models.Worker\n" +
		"type GenericAlias[T any] = Box[T]\n" +
		"type Ordered[Zulu any, Alpha comparable] struct { Second Alpha; First Zulu }\n" +
		"type OrderedAlias[Zulu any, Alpha comparable] = Ordered[Zulu, Alpha]\n" +
		"type Recursive struct { Next *Recursive }\n" +
		"var Left Box[models.Worker]\nvar Right Box[other.Worker]\n" +
		"var Renamed Alias\nvar GenericRenamed GenericAlias[models.Worker]\n" +
		"var Pair Ordered[models.Worker, string]\n" +
		"var PairAlias OrderedAlias[other.Worker, int]\n" +
		"var Root Recursive\n"
	for _, name := range []string{"other/model.go", "types.go"} {
		path := filepath.Join(opts.Root, filepath.FromSlash(name))
		if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte(contents[name]), 0644); err != nil {
			t.Fatal(err)
		}
	}
	writeManifest(t, opts.Manifest, contents)
	out := runFacts(t, opts)
	typeAt := func(id int) typeFact {
		t.Helper()
		if id <= 0 || id > len(out.Types) || out.Types[id-1].ID != id {
			t.Fatalf("invalid type reference %d", id)
		}
		return out.Types[id-1]
	}
	for _, symbol := range out.Symbols {
		typeAt(symbol.Type)
	}
	origin := func(row typeFact, name, path string) symbolFact {
		t.Helper()
		if row.OriginSymbol <= 0 || row.OriginSymbol > len(out.Symbols) {
			t.Fatalf("missing origin symbol: %+v", row)
		}
		symbol := out.Symbols[row.OriginSymbol-1]
		if symbol.ID != row.OriginSymbol || symbol.Kind != "type" || symbol.Name != name ||
			!symbol.Internal || symbol.Declaration == nil || symbol.Declaration.Path != path ||
			contents[path][symbol.Declaration.NameStart:symbol.Declaration.NameEnd] != name {
			t.Fatalf("wrong declaration for %+v: %+v", row, symbol)
		}
		return symbol
	}
	var workers, aliases, instances, recursive, ordered, orderedAliases int
	for _, row := range out.Types {
		if row.Kind != "named" && row.Kind != "alias" {
			if row.OriginSymbol != 0 {
				t.Fatalf("non-nominal type has an origin: %+v", row)
			}
			continue
		}
		switch row.Name {
		case "Worker":
			path := "models/model.go"
			if row.Package == "example.org/pilot/other" {
				path = "other/model.go"
			} else if row.Package != "example.org/pilot/models" {
				t.Fatalf("unexpected same-name package: %+v", row)
			}
			origin(row, "Worker", path)
			workers++
		case "Alias", "GenericAlias":
			symbol := origin(row, row.Name, "types.go")
			if row.Kind != "alias" || len(typeAt(symbol.Type).Args) != 0 {
				t.Fatalf("alias instance did not point to its declaration: %+v", row)
			}
			if row.Name == "Alias" {
				origin(typeAt(row.Underlying), "Worker", "models/model.go")
			}
			aliases++
		case "Box":
			symbol := origin(row, "Box", "types.go")
			declaration := typeAt(symbol.Type)
			if declaration.OriginSymbol != row.OriginSymbol || len(declaration.Args) != 0 {
				t.Fatalf("instance points at an instantiated declaration: %+v", row)
			}
			if len(row.Args) == 1 {
				argument := typeAt(row.Args[0])
				if argument.Name == "Worker" {
					field := typeAt(row.Underlying)
					if field.Kind != "struct" || len(field.Fields) != 2 ||
						field.Fields[0].Type != row.Args[0] ||
						typeAt(field.Fields[1].Type).Elem != row.ID {
						t.Fatalf("instance or recursive field lost type identity: %+v", row)
					}
					instances++
				}
			}
		case "Ordered", "OrderedAlias":
			symbol := origin(row, row.Name, "types.go")
			declaration := typeAt(symbol.Type)
			if len(row.TypeParams) != 2 || len(declaration.TypeParams) != 2 ||
				len(declaration.Args) != 0 {
				t.Fatalf("generic declaration parameter list lost: %+v", row)
			}
			for i, name := range []string{"Zulu", "Alpha"} {
				param := typeAt(row.TypeParams[i])
				if param.Kind != "type_param" || param.Name != name || param.Underlying == 0 ||
					row.TypeParams[i] != declaration.TypeParams[i] {
					t.Fatalf("generic declaration order changed: %+v", row)
				}
			}
			if len(row.Args) == 2 && typeAt(row.Args[0]).Name == "Worker" {
				named := row
				if row.Kind == "alias" {
					named = typeAt(row.Underlying)
					orderedAliases++
				} else {
					ordered++
				}
				fields := typeAt(named.Underlying).Fields
				if len(fields) != 2 || fields[0].Type != row.Args[1] ||
					fields[1].Type != row.Args[0] {
					t.Fatalf("generic arguments followed field order: %+v", row)
				}
			}
		case "Recursive":
			origin(row, "Recursive", "types.go")
			fields := typeAt(row.Underlying).Fields
			if len(fields) != 1 || typeAt(fields[0].Type).Elem != row.ID {
				t.Fatalf("recursive named type was expanded or rebound: %+v", row)
			}
			recursive++
		}
	}
	if workers < 2 || aliases < 2 || instances < 2 || recursive == 0 ||
		ordered == 0 || orderedAliases == 0 {
		t.Fatalf("missing structured identities: workers=%d aliases=%d instances=%d recursive=%d ordered=%d aliases=%d",
			workers, aliases, instances, recursive, ordered, orderedAliases)
	}
	again := runFacts(t, opts)
	if !again.Cache.Hit || digestJSON(again.Types) != digestJSON(out.Types) ||
		digestJSON(again.Symbols) != digestJSON(out.Symbols) {
		t.Fatal("cache did not retain type-to-origin identities")
	}
	for _, key := range out.Cache.PackageKeys {
		path := filepath.Join(opts.Cache, "package-"+key+".json")
		data, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		var entry packageCache
		if err := json.Unmarshal(data, &entry); err != nil {
			t.Fatal(err)
		}
		entry.HelperSHA256 = strings.Repeat("0", 64)
		data, err = json.Marshal(entry)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, data, 0644); err != nil {
			t.Fatal(err)
		}
	}
	current := runFacts(t, opts)
	if current.Cache.Hit || len(current.Cache.Reused) != 0 {
		t.Fatal("facts from a different helper implementation were reused")
	}
}

func TestPackageCacheInvalidatesReverseConsumersAndRemapsLocalIDs(t *testing.T) {
	root, dependency := t.TempDir(), t.TempDir()
	contents := map[string]string{
		"go.mod": "module example.org/cache\n\ngo 1.26\n" +
			"require example.org/dependency v0.0.0\nreplace example.org/dependency => " +
			filepath.ToSlash(dependency) + "\n",
		"leaf/leaf.go": "package leaf\nimport \"example.org/dependency\"\n" +
			"func Use() { dependency.Work() }\n",
		"leaf/leaf_test.go": "package leaf\nfunc privateProbe() { Use() }\n",
		"leaf/external_test.go": "package leaf_test\nimport \"example.org/cache/leaf\"\n" +
			"func externalProbe() { leaf.Use() }\n",
		"mid/mid.go":   "package mid\nimport \"example.org/cache/leaf\"\nfunc Use() { leaf.Use() }\n",
		"app/app.go":   "package app\nimport \"example.org/cache/mid\"\nfunc Run() { mid.Use() }\n",
		"solo/solo.go": "package solo\nfunc Alone() {}\nfunc Use() { Alone() }\n",
	}
	write := func(base, path, text string) {
		t.Helper()
		target := filepath.Join(base, filepath.FromSlash(path))
		if err := os.MkdirAll(filepath.Dir(target), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(target, []byte(text), 0644); err != nil {
			t.Fatal(err)
		}
	}
	write(dependency, "go.mod", "module example.org/dependency\n\ngo 1.26\n")
	write(dependency, "dep.go", "package dependency\nfunc Work() {}\n")
	for path, text := range contents {
		write(root, path, text)
	}
	opts := options{Root: root, Manifest: filepath.Join(root, "manifest.json"),
		Cache: filepath.Join(root, ".tmp-cache"), Go: os.Getenv("CBM_GO_COMMAND"),
		Patterns: []string{"./..."}, BudgetMS: 60000, MaxSites: 10000, MaxBytes: 16 << 20}
	if opts.Go == "" {
		opts.Go = filepath.Join(runtime.GOROOT(), "bin", "go")
		if runtime.GOOS == "windows" {
			opts.Go += ".exe"
		}
	}
	t.Setenv("GOFLAGS", "")
	t.Setenv("GOWORK", "off")
	t.Setenv("GO111MODULE", "on")
	writeManifest(t, opts.Manifest, contents)
	start := time.Now()
	cold := runFacts(t, opts)
	validateMembership := func(out facts) {
		t.Helper()
		admitted := make(map[string]bool)
		for _, file := range out.Files {
			admitted[file.Path] = true
		}
		if len(out.Cache.PackageFiles) != len(out.Cache.PackageKeys) ||
			len(out.Cache.PackageKeys) != len(out.Packages) {
			t.Fatal("package file membership is incomplete")
		}
		for id, paths := range out.Cache.PackageFiles {
			if out.Cache.PackageKeys[id] == "" || len(paths) == 0 {
				t.Fatalf("package membership lacks a key or sources: %s", id)
			}
			for i, path := range paths {
				if !admitted[path] || (i != 0 && paths[i-1] >= path) {
					t.Fatalf("unadmitted or repeated package source: %s: %v", id, paths)
				}
			}
		}
	}
	validateMembership(cold)
	for _, id := range []string{"example.org/cache/leaf", "example.org/cache/leaf [example.org/cache/leaf.test]"} {
		found := false
		for _, path := range cold.Cache.PackageFiles[id] {
			found = found || path == "leaf/leaf.go"
		}
		if !found {
			t.Fatalf("normal/test variant omitted selected source: %s", id)
		}
	}
	coldTime := time.Since(start)
	start = time.Now()
	warm := runFacts(t, opts)
	t.Logf("same-process helper analysis: cold=%s warm=%s (both include fresh go list/export hashing)",
		coldTime, time.Since(start))
	if !warm.Cache.Hit || len(warm.Cache.Checked) != 0 || len(warm.Cache.Reused) != len(cold.Packages) ||
		digestJSON(warm.Types) != digestJSON(cold.Types) ||
		digestJSON(warm.Symbols) != digestJSON(cold.Symbols) ||
		digestJSON(warm.Sites) != digestJSON(cold.Sites) {
		t.Fatalf("warm package facts were retyped or remapped differently: %+v", warm.Cache)
	}
	expect := func(out facts, paths ...string) {
		t.Helper()
		validateMembership(out)
		wanted := make(map[string]bool)
		for id := range cold.Cache.PackageKeys {
			for _, path := range paths {
				if packagePath(id) == "example.org/cache/"+path {
					wanted[id] = true
				}
			}
		}
		if len(out.Cache.Rebuilt) != len(wanted) {
			t.Fatalf("rebuilt packages=%v, want paths=%v", out.Cache.Rebuilt, paths)
		}
		for _, id := range out.Cache.Rebuilt {
			if !wanted[id] {
				t.Fatalf("unrelated package rebuilt: %s (want %v)", id, paths)
			}
		}
		// Mixed reused/rebuilt fragments must keep all local references valid.
		for i, row := range out.Types {
			if row.ID != i+1 || row.OriginSymbol > len(out.Symbols) {
				t.Fatalf("type identity remap failed: %+v", row)
			}
			if row.OriginSymbol != 0 && out.Symbols[row.OriginSymbol-1].Kind != "type" {
				t.Fatalf("origin remapped to a non-type symbol: %+v", row)
			}
		}
		for i, row := range out.Symbols {
			if row.ID != i+1 || row.Type < 0 || row.Type > len(out.Types) {
				t.Fatalf("symbol type remap failed: %+v", row)
			}
		}
		for _, site := range out.Sites {
			if site.TargetSymbol > len(out.Symbols) || site.Type > len(out.Types) {
				t.Fatalf("site remap failed: %+v", site)
			}
			if site.TargetSymbol != 0 {
				target := out.Symbols[site.TargetSymbol-1]
				if !strings.HasSuffix(contents[site.Path][site.CalleeStart:site.CalleeEnd], target.Name) {
					t.Fatalf("site selected another package's symbol: %+v -> %+v", site, target)
				}
			}
		}
	}
	contents["solo/solo.go"] += "func Extra() {}\n"
	write(root, "solo/solo.go", contents["solo/solo.go"])
	writeManifest(t, opts.Manifest, contents)
	independent := runFacts(t, opts)
	expect(independent, "solo")
	if len(independent.Cache.Checked) != 1 || independent.Cache.Checked[0] != "example.org/cache/solo" {
		t.Fatalf("independent edit retyped other packages: %+v", independent.Cache)
	}
	contents["leaf/leaf.go"] += "func Extra() {}\n"
	write(root, "leaf/leaf.go", contents["leaf/leaf.go"])
	writeManifest(t, opts.Manifest, contents)
	expect(runFacts(t, opts), "leaf", "leaf_test", "mid", "app")
	write(dependency, "dep.go", "package dependency\nfunc Work() { _ = 42 }\n")
	expect(runFacts(t, opts), "leaf", "leaf_test", "mid", "app")
	contents["leaf/new.go"] = "package leaf\nfunc New() { New() }\n"
	write(root, "leaf/new.go", contents["leaf/new.go"])
	// Even before admission the new compiled file changes the package key.
	unadmitted := runFacts(t, opts)
	expect(unadmitted, "leaf", "leaf_test", "mid", "app")
	for _, site := range unadmitted.Sites {
		if site.Path == "leaf/new.go" {
			t.Fatal("unadmitted source published cached call sites")
		}
	}
	writeManifest(t, opts.Manifest, contents)
	admitted := runFacts(t, opts)
	expect(admitted, "leaf", "leaf_test", "mid", "app")
	var newTarget bool
	for _, site := range admitted.Sites {
		if site.Path == "leaf/new.go" && site.TargetSymbol != 0 {
			target := admitted.Symbols[site.TargetSymbol-1]
			newTarget = site.Dispatch == "static" && target.Internal &&
				target.Declaration != nil && target.Declaration.Path == "leaf/new.go"
		}
	}
	if !newTarget {
		t.Fatal("new admission did not recover the exact compiler declaration")
	}
	delete(contents, "leaf/new.go")
	if err := os.Remove(filepath.Join(root, "leaf", "new.go")); err != nil {
		t.Fatal(err)
	}
	writeManifest(t, opts.Manifest, contents)
	removed := runFacts(t, opts)
	validateMembership(removed)
	for id, key := range removed.Cache.PackageKeys {
		changed := key != admitted.Cache.PackageKeys[id]
		if changed != (packagePath(id) != "example.org/cache/solo") {
			t.Fatalf("deletion key diff omitted a reverse consumer or included solo: %s", id)
		}
	}
	for _, paths := range removed.Cache.PackageFiles {
		for _, path := range paths {
			if path == "leaf/new.go" {
				t.Fatal("removed source remained in package membership")
			}
		}
	}
	contents["app/app.go"] = "package app\nimport \"example.org/cache/mid\"\n" +
		"func Run(replace bool) { mid := mid.Use; if replace { mid = func() {} }; mid() }\n"
	write(root, "app/app.go", contents["app/app.go"])
	writeManifest(t, opts.Manifest, contents)
	shadowed := runFacts(t, opts)
	expect(shadowed, "app")
	var dynamic bool
	for _, site := range shadowed.Sites {
		if site.Path == "app/app.go" {
			dynamic = site.Dispatch == "function_value" && site.TargetSymbol == 0
		}
	}
	if !dynamic {
		t.Fatal("lexical shadow reused a static dependency target")
	}
	key := shadowed.Cache.PackageKeys["example.org/cache/solo"]
	cachePath := filepath.Join(opts.Cache, "package-"+key+".json")
	data, err := os.ReadFile(cachePath)
	if err != nil {
		t.Fatal(err)
	}
	var damaged packageCache
	if err := json.Unmarshal(data, &damaged); err != nil || len(damaged.Sites) == 0 {
		t.Fatalf("missing cached package sites: %v", err)
	}
	damaged.Sites[0].TargetSymbol = len(damaged.Symbols) + 1
	damaged.PayloadSHA256 = damaged.payloadHash()
	data, err = json.Marshal(damaged)
	if err != nil {
		t.Fatal(err)
	}
	write(opts.Cache, filepath.Base(cachePath), string(data))
	expect(runFacts(t, opts), "solo")
	write(opts.Cache, filepath.Base(cachePath), "{truncated")
	expect(runFacts(t, opts), "solo")
}

func TestSourceIdentitySnapshotRejectsRetargetedAliases(t *testing.T) {
	root := t.TempDir()
	first, second, alias := filepath.Join(root, "first.go"), filepath.Join(root, "second.go"),
		filepath.Join(root, "alias.go")
	for _, path := range []string{first, second} {
		if err := os.WriteFile(path, []byte("package identity\n"), 0644); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.Symlink(first, alias); err != nil {
		t.Skipf("OS does not permit creating the symlink fixture: %v", err)
	}
	l := loader{ctx: context.Background(), root: root, sources: make(map[string]*sourceFile),
		manifest: make(map[string]*sourceFile), identities: make(map[string]string)}
	if _, err := l.source(alias, root); err != nil {
		t.Fatal(err)
	}
	if err := identitiesUnchanged(l.ctx, l.identities); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(alias); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(second, alias); err != nil {
		t.Fatal(err)
	}
	if err := snapshotUnchanged(l.ctx, l.sources); err != nil {
		t.Fatalf("fixture changed bytes rather than only identity: %v", err)
	}
	if err := identitiesUnchanged(l.ctx, l.identities); err == nil {
		t.Fatal("same-byte symlink retarget escaped identity snapshot")
	}
	if _, err := l.source(alias, root); err == nil {
		t.Fatal("retargeted source reused its former identity")
	}
	// A direct input can also become an alias after its identity is cached.
	if err := os.Remove(alias); err != nil {
		t.Fatal(err)
	}
	delete(l.identities, alias)
	if _, err := l.source(second, root); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(l.identities[second]); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(first, second); err != nil {
		t.Fatal(err)
	}
	if err := snapshotUnchanged(l.ctx, l.sources); err != nil {
		t.Fatalf("replacement changed bytes rather than only identity: %v", err)
	}
	if err := identitiesUnchanged(l.ctx, l.identities); err == nil {
		t.Fatal("same-byte replacement of a direct input escaped identity snapshot")
	}
}

func TestSourceIdentitySnapshotChecksAllPathsAndStopsOnCancellation(t *testing.T) {
	root, err := canonical(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	paths := make(map[string]string)
	for index := range 32 {
		path := filepath.Join(root, fmt.Sprintf("%d.go", index))
		if err := os.WriteFile(path, nil, 0644); err != nil {
			t.Fatal(err)
		}
		paths[path] = path
	}
	ctx := context.Background()
	if err := identitiesUnchanged(ctx, paths); err != nil {
		t.Fatal(err)
	}
	missing := filepath.Join(root, "31.go")
	if err := os.Remove(missing); err != nil {
		t.Fatal(err)
	}
	if err := identitiesUnchanged(ctx, paths); err == nil || !strings.Contains(err.Error(), missing) {
		t.Fatalf("missing path %s escaped identity snapshot: %v", missing, err)
	}
	ctx, cancel := context.WithCancel(ctx)
	cancel()
	if err := identitiesUnchanged(ctx, paths); err != context.Canceled {
		t.Fatalf("cancelled identity snapshot returned %v", err)
	}
}

func TestWrapperTypeReferencesPreserveChildIdentity(t *testing.T) {
	pkg := types.NewPackage("example.org/a", "same")
	otherPkg := types.NewPackage("example.org/b", "same")
	named := types.NewNamed(types.NewTypeName(0, pkg, "Value", nil), types.NewStruct(nil, nil), nil)
	otherNamed := types.NewNamed(types.NewTypeName(0, otherPkg, "Value", nil), types.NewStruct(nil, nil), nil)
	alias := types.NewAlias(types.NewTypeName(0, pkg, "Alias", nil), named)
	recursive := types.NewNamed(types.NewTypeName(0, pkg, "Node", nil), nil, nil)
	recursivePointer := types.NewPointer(recursive)
	recursive.SetUnderlying(types.NewStruct([]*types.Var{
		types.NewField(0, pkg, "Next", recursivePointer, false),
	}, nil))
	nonBasicChildren := []types.Type{
		named, alias, otherNamed, recursive,
		types.NewTypeParam(types.NewTypeName(0, pkg, "T", nil), types.NewInterfaceType(nil, nil).Complete()),
		types.NewStruct(nil, nil),
		types.NewSignatureType(nil, nil, nil, nil, nil, false),
	}
	basicChildren := []types.Type{types.Typ[types.Int], types.Typ[types.Byte], types.Typ[types.String]}
	if byteAlias, ok := types.Universe.Lookup("byte").Type().(*types.Basic); ok && byteAlias != types.Typ[types.Uint8] {
		basicChildren = append(basicChildren, byteAlias)
	}
	g := exporter{
		loader:  &loader{ctx: context.Background(), fset: token.NewFileSet()},
		out:     &facts{},
		typeIDs: make(map[types.Type]int),
		symIDs:  make(map[types.Object]int),
	}
	g.ref(types.Typ[types.String])
	if g.wrapperIDs != nil {
		t.Fatal("wrapper index was allocated for a non-wrapper type")
	}
	seen := make(map[int]bool)
	for _, test := range []struct {
		kind string
		make func(types.Type) types.Type
	}{
		{"pointer", func(elem types.Type) types.Type { return types.NewPointer(elem) }},
		{"slice", func(elem types.Type) types.Type { return types.NewSlice(elem) }},
		{"array", func(elem types.Type) types.Type { return types.NewArray(elem, 2) }},
		{"map", func(elem types.Type) types.Type { return types.NewMap(types.Typ[types.String], elem) }},
		{"channel", func(elem types.Type) types.Type { return types.NewChan(types.SendRecv, elem) }},
	} {
		t.Run(test.kind, func(t *testing.T) {
			for _, child := range nonBasicChildren {
				first, second := test.make(child), test.make(child)
				id, otherID := g.ref(first), g.ref(second)
				if id == 0 || otherID == 0 || id == otherID || g.err != nil ||
					g.ref(first) != id || seen[id] || seen[otherID] {
					t.Fatalf("non-basic %s child wrappers were merged: %v", test.kind, child)
				}
				seen[id], seen[otherID] = true, true
			}
			for _, child := range basicChildren {
				first, second := test.make(child), test.make(child)
				id := g.ref(first)
				count := len(g.out.Types)
				if id == 0 || g.err != nil || g.ref(second) != id || g.ref(first) != id ||
					len(g.out.Types) != count || g.typeIDs[second] != id {
					t.Fatalf("distinct %s objects did not reuse the exact child: %v", test.kind, g.err)
				}
				row := g.out.Types[id-1]
				if seen[id] || row.Kind != test.kind || row.Elem != g.typeIDs[child] {
					t.Fatalf("wrapper kind or child identity was merged: %+v", row)
				}
				seen[id] = true
			}
		})
	}
	for _, wrapper := range []types.Type{
		types.NewArray(types.Typ[types.Int], 3),
		types.NewMap(types.Typ[types.Int], types.Typ[types.Int]),
		types.NewChan(types.SendOnly, types.Typ[types.Int]),
		types.NewChan(types.RecvOnly, types.Typ[types.Int]),
	} {
		if id := g.ref(wrapper); id == 0 || seen[id] {
			t.Fatalf("array length, map key or channel direction was merged: %v", wrapper)
		} else {
			seen[id] = true
		}
	}
	if first, second := g.ref(types.NewMap(named, types.Typ[types.Int])),
		g.ref(types.NewMap(named, types.Typ[types.Int])); first == 0 || second == 0 || first == second {
		t.Fatal("map wrappers with a non-basic key were merged")
	}
	outerID := g.ref(types.NewPointer(recursive))
	innerID := g.typeIDs[recursivePointer]
	if outerID == 0 || innerID == 0 || outerID == innerID ||
		g.out.Types[outerID-1].Elem != g.typeIDs[recursive] ||
		g.out.Types[innerID-1].Elem != g.typeIDs[recursive] {
		t.Fatal("recursive named child lost distinct outer and field wrapper identities")
	}
	aliasRow := g.out.Types[g.typeIDs[alias]-1]
	if aliasRow.Kind != "alias" || aliasRow.Underlying != g.typeIDs[named] || aliasRow.OriginSymbol == 0 {
		t.Fatalf("alias metadata was lost: %+v", aliasRow)
	}
	existing := g.ref(types.NewPointer(types.Typ[types.Int]))
	g.out.Types = append(g.out.Types, make([]typeFact, maxTypes-len(g.out.Types))...)
	if g.ref(types.NewPointer(types.Typ[types.Int])) != existing || g.err != nil || len(g.out.Types) != maxTypes {
		t.Fatal("existing wrapper identity was rejected by the type budget")
	}
}

func TestStructuredTypeOriginBudgets(t *testing.T) {
	g := exporter{loader: &loader{ctx: context.Background()},
		out: &facts{Types: make([]typeFact, maxTypes)}}
	if g.ref(types.Typ[types.Int]) != 0 || g.err == nil ||
		!strings.Contains(g.err.Error(), "type or execution budget") || len(g.out.Types) != maxTypes {
		t.Fatal("origin traversal escaped the type budget")
	}
	g = exporter{loader: &loader{ctx: context.Background()},
		out: &facts{Symbols: make([]symbolFact, maxSymbols)}}
	if g.symbol(types.NewTypeName(0, nil, "Bound", nil)) != 0 || g.err == nil ||
		!strings.Contains(g.err.Error(), "symbol or execution budget") ||
		len(g.out.Symbols) != maxSymbols {
		t.Fatal("origin traversal escaped the symbol budget")
	}
}

func TestCombinedPackageBudgetReportsDimensions(t *testing.T) {
	for _, test := range []struct {
		name                  string
		types, symbols, sites int
	}{
		{"types", maxTypes, 0, 0},
		{"symbols", 0, maxSymbols, 0},
		{"sites", 0, 0, 1},
		{"types,symbols,sites", maxTypes, maxSymbols, 1},
	} {
		t.Run(test.name, func(t *testing.T) {
			out := facts{Types: make([]typeFact, test.types),
				Symbols: make([]symbolFact, test.symbols), Sites: make([]siteFact, test.sites)}
			entry := packageCache{Types: []typeFact{{}}, Symbols: []symbolFact{{}}, Sites: []siteFact{{}}}
			err := appendPackage(&out, entry, 1)
			want := fmt.Sprintf("combined package facts budget exceeded: dimensions=%s; types=%d/%d, symbols=%d/%d, sites=%d/%d",
				test.name, test.types+1, maxTypes, test.symbols+1, maxSymbols, test.sites+1, 1)
			if err == nil || err.Error() != want {
				t.Fatalf("budget dimensions: got %v, want %q", err, want)
			}
			if len(out.Packages) != 0 || len(out.Types) != test.types ||
				len(out.Symbols) != test.symbols || len(out.Sites) != test.sites {
				t.Fatal("budget failure appended partial package facts")
			}
		})
	}
}

func runIndex(t *testing.T, opts options) facts {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), time.Minute)
	defer cancel()
	out, err := analyze(ctx, opts)
	if err != nil {
		t.Fatal(err)
	}
	if out.Schema != 2 || out.HelperVersion != indexVersion || out.Index == nil ||
		!out.Index.InventoryComplete || !out.Index.InputSnapshotStable {
		t.Fatalf("index did not validate its inventory/snapshot: %+v", out)
	}
	if len(out.Types) != 0 || len(out.Symbols) != 0 || len(out.Sites) != 0 {
		t.Fatal("index flattened package-local references")
	}
	return out
}

func TestDiscardSyntaxPreservesExactPackageIdentity(t *testing.T) {
	id := "example.org/dep"
	variantID := id + " [" + id + ".test]"
	semantic := types.NewPackage(id, "dep")
	object := types.NewVar(0, semantic, "Value", types.Typ[types.Int])
	meta, source, loc := &listPackage{}, &sourceFile{}, &location{}
	pkg := &checkedPackage{Meta: meta, Types: semantic, Info: &types.Info{}, Files: []*ast.File{{}},
		Fact: packageFact{ID: id, Path: id, IllTyped: true, Errors: []string{"retained error"}}}
	variantInfo, variantFile := &types.Info{}, &ast.File{}
	variant := &checkedPackage{Info: variantInfo, Files: []*ast.File{variantFile}}
	l := &loader{checked: map[string]*checkedPackage{id: pkg, variantID: variant},
		fset: token.NewFileSet(), sources: map[string]*sourceFile{"dep.go": source},
		locations: map[types.Object]*location{object: loc}, pkgIDs: map[*types.Package]string{semantic: id}}
	fset, fact := l.fset, digestJSON(pkg.Fact)
	l.discardSyntax(id)
	l.discardSyntax(id)
	l.discardSyntax("not checked")
	if len(l.checked) != 2 || l.checked[id] != pkg || pkg.Info != nil || pkg.Files != nil ||
		pkg.Meta != meta || pkg.Types != semantic || digestJSON(pkg.Fact) != fact ||
		l.checked[variantID] != variant || variant.Info != variantInfo || len(variant.Files) != 1 ||
		variant.Files[0] != variantFile || l.fset != fset || l.sources["dep.go"] != source ||
		l.locations[object] != loc || l.pkgIDs[semantic] != id {
		t.Fatal("discarding syntax changed semantic state or another package variant")
	}
}

func TestPackageIndexReleasesSyntaxAfterEachExportTurn(t *testing.T) {
	opts, contents := fixture(t)
	opts.PackageIndex = true
	depID := "example.org/pilot/m_dep"
	variantID := depID + " [" + depID + ".test]"
	contents["m_dep/dep.go"] = "package m_dep\n" +
		"type Value struct { Number int }\n" +
		"func (v Value) Method() int { return Generic[int](v.Number) }\n" +
		"func Generic[T any](v T) T { return v }\n" +
		"func Self() int { return Value{Number: 1}.Method() }\n"
	contents["m_dep/dep_test.go"] = "package m_dep\nfunc internalProbe() int { return Generic[int](Self()) }\n"
	for _, name := range []string{"a_use", "z_use"} {
		contents[name+"/use.go"] = "package " + name + "\nimport \"example.org/pilot/m_dep\"\n" +
			"func Use() int { v := m_dep.Value{Number: 1}; return m_dep.Generic[int](v.Method()) }\n"
	}
	write := func(path string) {
		t.Helper()
		target := filepath.Join(opts.Root, filepath.FromSlash(path))
		if err := os.MkdirAll(filepath.Dir(target), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(target, []byte(contents[path]), 0644); err != nil {
			t.Fatal(err)
		}
	}
	for _, path := range []string{"a_use/use.go", "m_dep/dep.go", "m_dep/dep_test.go", "z_use/use.go"} {
		write(path)
	}
	writeManifest(t, opts.Manifest, contents)
	fragment := func(out facts, id string) (packageCache, []byte) {
		t.Helper()
		for _, row := range out.Index.Packages {
			if row.ID != id {
				continue
			}
			if row.Status != "complete" || row.Fragment == nil {
				t.Fatalf("package lost its export turn: %+v", row)
			}
			data, err := os.ReadFile(filepath.Join(opts.Cache, row.Fragment.File))
			if err != nil {
				t.Fatal(err)
			}
			var entry packageCache
			if err := json.Unmarshal(data, &entry); err != nil || entry.Package.ID != id {
				t.Fatalf("wrong fragment identity: %s: %v", id, err)
			}
			return entry, data
		}
		t.Fatalf("missing package variant: %s", id)
		return packageCache{}, nil
	}
	checkCalls := func(out facts, id string) {
		t.Helper()
		entry, _ := fragment(out, id)
		expectedID := depID
		isDependency := id == depID || id == variantID
		if isDependency {
			expectedID = id
			for _, name := range []string{"Method", "Generic", "Self"} {
				if !slices.ContainsFunc(entry.Symbols, func(symbol symbolFact) bool {
					return symbol.Name == name && symbol.PackageID == id && symbol.Internal &&
						symbol.Declaration != nil && symbol.Declaration.Path == "m_dep/dep.go"
				}) {
					t.Fatalf("dependency's own declarations were discarded before export: %s: %s", id, name)
				}
			}
		}
		methods, generics := 0, 0
		for _, site := range entry.Sites {
			text := contents[site.Path]
			if site.Start < 0 || site.Start > site.CalleeStart || site.CalleeStart >= site.CalleeEnd ||
				site.CalleeEnd > site.End || site.End > len(text) || site.SHA256 != digest([]byte(text)) {
				t.Fatalf("released syntax corrupted exact call spans: %+v", site)
			}
			callee := text[site.CalleeStart:site.CalleeEnd]
			method := callee == "v.Method" || callee == "Value{Number: 1}.Method"
			generic := callee == "m_dep.Generic[int]" || callee == "Generic[int]"
			if !method && !generic {
				continue
			}
			if site.TargetSymbol <= 0 || site.TargetSymbol > len(entry.Symbols) || site.Dispatch != "static" {
				t.Fatalf("released syntax lost a static target: %+v", site)
			}
			target := entry.Symbols[site.TargetSymbol-1]
			if target.PackageID != expectedID || !target.Internal || target.Declaration == nil ||
				target.Declaration.Path != "m_dep/dep.go" || target.LocationStatus != "exact" ||
				contents[target.Declaration.Path][target.Declaration.NameStart:target.Declaration.NameEnd] != target.Name {
				t.Fatalf("ordinary dependency and test variant identities overlapped: %+v", target)
			}
			if method {
				methods++
				if target.Name != "Method" || target.Receiver == 0 || site.Receiver == 0 {
					t.Fatalf("method receiver metadata was lost: %+v", site)
				}
			} else {
				generics++
				if target.Name != "Generic" || len(site.Args) != 1 ||
					entry.Types[site.Args[0]-1].Kind != "builtin" || entry.Types[site.Args[0]-1].Name != "int" {
					t.Fatalf("generic instance metadata was lost: %+v", site)
				}
			}
		}
		if methods != 1 || generics < 1 || (!isDependency && generics != 1) {
			t.Fatalf("missing dependency calls after syntax release: %s: methods=%d generics=%d", id, methods, generics)
		}
	}
	cold := runIndex(t, opts)
	if !cold.Complete {
		t.Fatal("cold syntax-release fixture was incomplete")
	}
	for _, id := range []string{"example.org/pilot/a_use", depID, variantID, "example.org/pilot/z_use"} {
		checkCalls(cold, id)
	}
	coldFragments := make(map[string][]byte)
	for _, id := range []string{depID, variantID} {
		_, coldFragments[id] = fragment(cold, id)
	}
	for _, path := range []string{"a_use/use.go", "z_use/use.go"} {
		contents[path] += "\n// rebuild caller only\n"
		write(path)
	}
	writeManifest(t, opts.Manifest, contents)
	mixed := runIndex(t, opts)
	if !mixed.Complete {
		t.Fatal("mixed syntax-release fixture was incomplete")
	}
	for _, id := range []string{depID, variantID} {
		_, after := fragment(mixed, id)
		if !slices.Contains(mixed.Cache.Reused, id) || cold.Cache.PackageKeys[id] != mixed.Cache.PackageKeys[id] ||
			string(coldFragments[id]) != string(after) {
			t.Fatalf("unchanged dependency variant was not reused byte-for-byte: %s", id)
		}
	}
	for _, id := range []string{"example.org/pilot/a_use", "example.org/pilot/z_use"} {
		if !slices.Contains(mixed.Cache.Rebuilt, id) {
			t.Fatalf("changed caller was not rebuilt: %s", id)
		}
		checkCalls(mixed, id)
	}
}

func TestPackageIndexVariantsFailuresAndCache(t *testing.T) {
	opts, contents := fixture(t)
	opts.PackageIndex = true
	out := runIndex(t, opts)
	if !out.Complete || out.Status != "ok" || len(out.Index.Files) != len(out.Files) {
		t.Fatal("complete index lost manifest files")
	}
	referenced := 0
	for _, pkg := range out.Index.Packages {
		if pkg.Status != "complete" || pkg.Fragment == nil || len(pkg.Key) != 64 {
			t.Fatalf("complete package missing descriptor: %+v", pkg)
		}
		data, err := os.ReadFile(filepath.Join(opts.Cache, pkg.Fragment.File))
		if err != nil || len(data) != pkg.Fragment.ByteLength || digest(data) != pkg.Fragment.SHA256 {
			t.Fatalf("descriptor did not identify exact fragment bytes: %v", err)
		}
		var entry packageCache
		if err := json.Unmarshal(data, &entry); err != nil || entry.Package.ID != pkg.ID ||
			entry.Key != pkg.Key || entry.HelperSHA256 != out.Context.HelperSHA256 ||
			entry.PayloadSHA256 != entry.payloadHash() ||
			len(entry.Types) != pkg.Fragment.Types || len(entry.Sites) != pkg.Fragment.Sites {
			t.Fatalf("fragment metadata/hash differs: %v", err)
		}
		for i, row := range entry.Types {
			if row.ID != i+1 {
				t.Fatal("fragment references were offset into another package")
			}
		}
		referenced += len(data)
	}
	if referenced > opts.MaxBytes {
		t.Fatal("aggregate referenced fragments exceeded the byte budget")
	}
	data, err := json.Marshal(out)
	var wire struct {
		Schema              int            `json:"schema"`
		Kind                string         `json:"kind"`
		InventoryComplete   bool           `json:"inventory_complete"`
		InputSnapshotStable bool           `json:"input_snapshot_stable"`
		Files               []indexFile    `json:"files"`
		Packages            []indexPackage `json:"packages"`
		Types               []typeFact     `json:"types"`
	}
	if err != nil || json.Unmarshal(data, &wire) != nil || wire.Schema != 2 ||
		wire.Kind != "go_package_index" || !wire.InventoryComplete || !wire.InputSnapshotStable ||
		len(wire.Files) != len(out.Files) || len(wire.Packages) != len(out.Index.Packages) ||
		len(wire.Types) != 0 {
		t.Fatal("index JSON did not shadow schema 1 collection fields")
	}
	unselected := false
	for _, file := range wire.Files {
		if file.ByteLength != len(contents[file.Path]) {
			t.Fatal("manifest byte length differs")
		}
		if file.Path == "choice_tag.go" {
			unselected = file.Selection == "not_selected" && file.Reason == "not_selected_by_go_list" &&
				file.SelectionVerified && file.PackageIDs != nil && len(file.PackageIDs) == 0
		}
	}
	if !unselected {
		t.Fatal("inactive manifest file lost explicit selection coverage")
	}
	again := runIndex(t, opts)
	if !again.Cache.Hit || len(again.Cache.Reused) != len(out.Index.Packages) {
		t.Fatal("complete index did not reuse package fragments")
	}

	contents["calls_test.go"] += "\nvar broken = doesNotExist\n"
	contents["bad/bad.go"] = "package bad\nvar broken = missingName\n"
	for _, path := range []string{"calls_test.go", "bad/bad.go"} {
		file := filepath.Join(opts.Root, filepath.FromSlash(path))
		if err := os.MkdirAll(filepath.Dir(file), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(file, []byte(contents[path]), 0644); err != nil {
			t.Fatal(err)
		}
	}
	writeManifest(t, opts.Manifest, contents)
	partial := runIndex(t, opts)
	if partial.Complete || partial.Status != "partial" || partial.Cache.Hit {
		t.Fatal("failed variants became a complete index")
	}
	statuses := make(map[string]string)
	for _, pkg := range partial.Index.Packages {
		statuses[pkg.ID] = pkg.Status
		if len(pkg.Key) != 64 || partial.Cache.PackageKeys[pkg.ID] != pkg.Key {
			t.Fatal("failed package lost its snapshot-sensitive key")
		}
		if pkg.Status != "complete" && pkg.Fragment != nil {
			t.Fatal("failed package retained a partial fragment")
		}
	}
	if statuses["example.org/pilot"] != "complete" ||
		statuses["example.org/pilot [example.org/pilot.test]"] != "ill_typed" ||
		statuses["example.org/pilot/bad"] != "ill_typed" ||
		statuses["example.org/pilot/models"] != "complete" {
		t.Fatalf("failed variant/unrelated package blocked good packages: %+v", statuses)
	}
	if !slices.Contains(partial.Cache.Reused, "example.org/pilot/models") {
		t.Fatal("unrelated failure prevented successful package cache reuse")
	}
	for _, file := range partial.Index.Files {
		if file.Path == "calls.go" && len(file.PackageIDs) != 2 {
			t.Fatal("shared source lost a test variant membership")
		}
	}
	if partial.Index.Summary["authoritative_files"] == 0 ||
		partial.Index.Summary["variant_blocked_files"] == 0 {
		t.Fatal("partial index confused successful coverage with blocked shared files")
	}
	oldKey := partial.Cache.PackageKeys["example.org/pilot/models"]
	contents["models/model.go"] = strings.ReplaceAll(contents["models/model.go"], `"ok"`, `"changed"`)
	if err := os.WriteFile(filepath.Join(opts.Root, "models", "model.go"),
		[]byte(contents["models/model.go"]), 0644); err != nil {
		t.Fatal(err)
	}
	writeManifest(t, opts.Manifest, contents)
	changed := runIndex(t, opts)
	if changed.Cache.PackageKeys["example.org/pilot/models"] == oldKey ||
		slices.Contains(changed.Cache.Reused, "example.org/pilot/models") {
		t.Fatal("partial index reused stale complete-package facts")
	}
	rejected := fail(changed, fmt.Errorf("source changed during final validation"))
	if rejected.Index.InputSnapshotStable || rejected.Complete {
		t.Fatal("invalidated index retained snapshot authority")
	}
	for _, pkg := range rejected.Index.Packages {
		if pkg.Fragment != nil {
			t.Fatal("invalidated index continued referencing a complete fragment")
		}
	}
}

func TestPackageIndexSelectionEvidenceRejectsErroredDirectories(t *testing.T) {
	opts, contents := fixture(t)
	opts.PackageIndex = true
	for _, name := range []string{"calls_test.go", "external_test.go"} {
		if err := os.Remove(filepath.Join(opts.Root, name)); err != nil {
			t.Fatal(err)
		}
		delete(contents, name)
	}
	tagged := "other/tagged.go"
	contents[tagged] = "//go:build pilot_tag\n\npackage other\n"
	if err := os.Mkdir(filepath.Join(opts.Root, "other"), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(opts.Root, filepath.FromSlash(tagged)), []byte(contents[tagged]), 0644); err != nil {
		t.Fatal(err)
	}
	writeManifest(t, opts.Manifest, contents)
	before := runIndex(t, opts)
	if err := os.WriteFile(filepath.Join(opts.Root, "other", "untracked.go"),
		[]byte("//go:build windows &&\n\npackage other\n"), 0644); err != nil {
		t.Fatal(err)
	}
	out := runIndex(t, opts)
	if !out.Complete || !before.Complete || out.Context.ManifestSHA256 != before.Context.ManifestSHA256 ||
		digestJSON(out.Index.Summary) != digestJSON(before.Index.Summary) {
		t.Fatal("the undiscovered file should leave the manifest and package summaries intact")
	}
	var priorVerified, omittedVerified, unrelatedVerified bool
	for _, file := range before.Index.Files {
		priorVerified = priorVerified || file.Path == tagged && file.SelectionVerified
	}
	for _, file := range out.Index.Files {
		switch file.Path {
		case tagged:
			omittedVerified = file.Selection == "not_selected" && !file.SelectionVerified
		case "choice_tag.go":
			unrelatedVerified = file.SelectionVerified
		}
	}
	if !priorVerified || !omittedVerified || !unrelatedVerified {
		t.Fatal("the package inventory error must withhold selection evidence only in its directory")
	}
}

func TestPackageIndexBudgetsAndProtocolBoundary(t *testing.T) {
	opts, _ := fixture(t)
	opts.PackageIndex, opts.MaxSites = true, 1
	out := runIndex(t, opts)
	complete, budget := 0, 0
	for _, pkg := range out.Index.Packages {
		switch pkg.Status {
		case "complete":
			complete++
		case "budget":
			budget++
			if pkg.Fragment != nil || !strings.Contains(pkg.Reason, "budget") {
				t.Fatal("site budget published a prefix from the package")
			}
			if _, err := os.Stat(filepath.Join(opts.Cache, "package-"+pkg.Key+".json")); !os.IsNotExist(err) {
				t.Fatalf("budget package wrote a cache fragment: %v", err)
			}
		}
	}
	if out.Complete || out.Status != "partial" || complete == 0 || budget == 0 {
		t.Fatalf("one package budget cleared other complete packages: %+v", out.Index.Packages)
	}
	opts.Cache = ""
	if err := validateOptions(opts); err == nil {
		t.Fatal("index mode accepted no fragment directory")
	}
	failed := fail(initialFacts(opts), fmt.Errorf("inventory truncated"))
	if failed.Schema != 2 || failed.Index.InventoryComplete || failed.Index.InputSnapshotStable ||
		len(failed.Index.Packages) != 0 {
		t.Fatal("failed inventory produced usable partial evidence")
	}
	legacy, err := json.Marshal(initialFacts(options{}))
	if err != nil || strings.Contains(string(legacy), "inventory_complete") ||
		strings.Contains(string(legacy), "go_package_index") ||
		!strings.Contains(string(legacy), `"schema":1`) {
		t.Fatal("index metadata leaked into the default schema 1 protocol")
	}
}

func TestPackageIndexReferencedBytesAreAtomic(t *testing.T) {
	entry := packageCache{Key: strings.Repeat("a", 64), HelperSHA256: strings.Repeat("b", 64),
		Package: packageFact{ID: "p", Path: "p", Name: "p"},
		Types:   []typeFact{{ID: 1, Kind: "builtin", Name: strings.Repeat("x", 1400)}}}
	entry.PayloadSHA256 = entry.payloadHash()
	data, err := json.Marshal(entry)
	if err != nil {
		t.Fatal(err)
	}
	opts := options{Cache: t.TempDir(), MaxBytes: len(data) + 1}
	referenced := 0
	first := indexPackage{Status: "unprocessed"}
	if stop, err := indexFragment(opts, &first, entry, &referenced); err != nil || stop ||
		first.Status != "complete" || first.Fragment == nil || referenced != len(data) {
		t.Fatalf("first fragment was not admitted atomically: %v", err)
	}
	entry.Key = strings.Repeat("c", 64)
	second := indexPackage{Status: "unprocessed"}
	if stop, err := indexFragment(opts, &second, entry, &referenced); err != nil || !stop ||
		second.Status != "unprocessed" || second.Fragment != nil || referenced != len(data) {
		t.Fatalf("aggregate budget admitted a prefix: %v", err)
	}
	if _, err := os.Stat(filepath.Join(opts.Cache, "package-"+entry.Key+".json")); !os.IsNotExist(err) {
		t.Fatalf("unprocessed fragment was published: %v", err)
	}
	opts.MaxBytes = len(data) - 1
	row := indexPackage{Status: "unprocessed"}
	if stop, err := indexFragment(opts, &row, entry, &referenced); err != nil || stop ||
		row.Status != "budget" || row.Fragment != nil || referenced != len(data) {
		t.Fatalf("individual byte budget published partial content: %v", err)
	}
}

func TestPackageIndexRejectsPartiallyCheckedImports(t *testing.T) {
	root := t.TempDir()
	sources := map[string]string{
		"dep/dep.go": "package dep\ntype Value struct{}\nvar broken = missingName\n",
		"use.go":     "package use\nimport \"example.org/dep\"\nvar value dep.Value\n",
	}
	for path, data := range sources {
		file := filepath.Join(root, filepath.FromSlash(path))
		if err := os.MkdirAll(filepath.Dir(file), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(file, []byte(data), 0644); err != nil {
			t.Fatal(err)
		}
	}
	l := &loader{ctx: context.Background(), root: root, fset: token.NewFileSet(), strictImports: true,
		listed: map[string]*listPackage{
			"example.org/dep": {ImportPath: "example.org/dep", Name: "dep", Dir: filepath.Join(root, "dep"),
				GoFiles: []string{"dep.go"}},
			"example.org/use": {ImportPath: "example.org/use", Name: "use", Dir: root, GoFiles: []string{"use.go"}},
		},
		checked: make(map[string]*checkedPackage), loading: make(map[string]bool),
		sources: make(map[string]*sourceFile), manifest: make(map[string]*sourceFile),
		locations: make(map[types.Object]*location), pkgIDs: make(map[*types.Package]string),
		identities: make(map[string]string), goarch: runtime.GOARCH,
	}
	dependency := l.check("example.org/dep")
	if dependency.Types == nil || !dependency.Fact.IllTyped {
		t.Fatal("fixture did not retain a partial Go package")
	}
	consumer := l.check("example.org/use")
	if !consumer.Fact.IllTyped || !strings.Contains(strings.Join(consumer.Fact.Errors, "\n"), "could not be checked") {
		t.Fatalf("partial dependency was accepted as a valid import: %+v", consumer.Fact)
	}
}

func TestPackageIndexSeparatesLegacyImportPolicyCache(t *testing.T) {
	opts, contents := fixture(t)
	external := t.TempDir()
	contents["go.mod"] += "\nrequire example.org/external v0.0.0\n" +
		"replace example.org/external => " + filepath.ToSlash(external) + "\n"
	consumer := "package consumer\nimport \"example.org/pilot/bridge\"\nfunc Run() { bridge.Safe() }\n"
	for _, file := range []struct{ path, data string }{
		{filepath.Join(opts.Root, "go.mod"), contents["go.mod"]},
		{filepath.Join(external, "go.mod"), "module example.org/external\n\ngo 1.26\n" +
			"require example.org/pilot v0.0.0\nreplace example.org/pilot => " +
			filepath.ToSlash(opts.Root) + "\n"},
		{filepath.Join(external, "external.go"), "package external\n" +
			"import \"example.org/pilot/models\"\n" +
			"func New() *models.Worker { return &models.Worker{} }\n"},
		{filepath.Join(opts.Root, "bridge", "bridge.go"), "package bridge\n" +
			"import (\n\"example.org/external\"\n\"example.org/pilot/models\"\n)\n" +
			"var Worker *models.Worker = external.New()\nfunc Safe() {}\n"},
		{filepath.Join(opts.Root, "consumer", "consumer.go"), consumer},
	} {
		if err := os.MkdirAll(filepath.Dir(file.path), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(file.path, []byte(file.data), 0644); err != nil {
			t.Fatal(err)
		}
	}
	// Only the consumer is admitted. Mixed source/export identities make the
	// unadmitted bridge ill-typed without a Go list compilation failure.
	writeManifest(t, opts.Manifest, map[string]string{"consumer/consumer.go": consumer})
	legacy := runFacts(t, opts)
	opts.PackageIndex = true
	shared := runIndex(t, opts)
	opts.Cache = filepath.Join(opts.Root, ".tmp-strict-cache")
	fresh := runIndex(t, opts)
	id := "example.org/pilot/consumer"
	if legacy.Cache.PackageKeys[id] == shared.Cache.PackageKeys[id] {
		t.Fatal("strict package index shared a legacy import-policy cache key")
	}
	for _, out := range []facts{shared, fresh} {
		if out.Complete || out.Status != "partial" || len(out.Cache.Reused) != 0 ||
			len(out.Cache.Checked) == 0 || len(out.Index.Packages) != 1 {
			t.Fatalf("legacy cache bypassed strict import checking: %+v", out.Cache)
		}
		pkg := out.Index.Packages[0]
		if pkg.ID != id || pkg.Status != "ill_typed" || pkg.Fragment != nil ||
			!strings.Contains(strings.Join(pkg.Errors, "\n"), "could not be checked") {
			t.Fatalf("strict import failure admitted cached authority: %+v", pkg)
		}
	}
	if shared.Cache.PackageKeys[id] != fresh.Cache.PackageKeys[id] ||
		digestJSON(shared.Index.Packages) != digestJSON(fresh.Index.Packages) {
		t.Fatal("shared and fresh strict caches produced different package evidence")
	}
}

func TestOriginTraversalRegistersMethodBeforeReceiver(t *testing.T) {
	pkg := types.NewPackage("example.org/receiver", "receiver")
	named := types.NewNamed(types.NewTypeName(0, pkg, "Value", nil), types.NewStruct(nil, nil), nil)
	receiver := types.NewVar(0, pkg, "value", types.NewPointer(named))
	signature := types.NewSignatureType(receiver, nil, nil, nil, nil, false)
	method := types.NewFunc(0, pkg, "start", signature)
	named.AddMethod(method)
	g := exporter{
		loader: &loader{ctx: context.Background(), fset: token.NewFileSet(),
			pkgIDs: map[*types.Package]string{pkg: pkg.Path()}},
		out: &facts{}, typeIDs: make(map[types.Type]int), symIDs: make(map[types.Object]int),
	}
	id := g.symbol(method)
	if g.err != nil || id != 1 || len(g.out.Symbols) != 2 {
		t.Fatalf("method/receiver identities were not registered: %+v", g.out.Symbols)
	}
	for i, symbol := range g.out.Symbols {
		if symbol.ID != i+1 || symbol.Type == 0 {
			t.Fatalf("recursive receiver corrupted symbol IDs/types: %+v", g.out.Symbols)
		}
	}
	parent, origin := g.out.Symbols[0], g.out.Symbols[1]
	if parent.Kind != "method" || parent.Name != "start" || parent.Receiver == 0 ||
		g.out.Types[parent.Type-1].Kind != "signature" || origin.Kind != "type" ||
		g.out.Types[origin.Type-1].Kind != "named" ||
		g.out.Types[origin.Type-1].OriginSymbol != origin.ID {
		t.Fatalf("method and receiver declaration references overlap: %+v", g.out.Symbols)
	}
}

func TestOriginTraversalPreservesParentSymbolType(t *testing.T) {
	pkg := types.NewPackage("example.org/origin", "origin")
	named := types.NewNamed(types.NewTypeName(0, pkg, "Value", nil), types.NewStruct(nil, nil), nil)
	signature := types.NewSignatureType(nil, nil, nil,
		types.NewTuple(types.NewVar(0, pkg, "value", named)), nil, false)
	g := exporter{
		loader:  &loader{ctx: context.Background(), fset: token.NewFileSet()},
		out:     &facts{},
		typeIDs: make(map[types.Type]int),
		symIDs:  make(map[types.Object]int),
	}
	id := g.symbol(types.NewFunc(0, pkg, "Accept", signature))
	if g.err != nil || id != 1 || len(g.out.Symbols) != 2 || g.out.Symbols[0].Type == 0 ||
		g.out.Types[g.out.Symbols[0].Type-1].Kind != "signature" {
		t.Fatalf("recursive symbol growth lost the parent type: %+v", g.out.Symbols)
	}
}

func TestManifestAndBuildFailuresNeverPublishOldFacts(t *testing.T) {
	opts, contents := fixture(t)
	base := runFacts(t, opts)
	if base.Cache.Hit {
		t.Fatal("first snapshot unexpectedly hit")
	}
	calls := filepath.Join(opts.Root, "calls.go")
	broken := contents["calls.go"] + "\nfunc broken() { missing() }\n"
	if err := os.WriteFile(calls, []byte(broken), 0644); err != nil {
		t.Fatal(err)
	}
	ctx := context.Background()
	if _, err := analyze(ctx, opts); err == nil || !strings.Contains(err.Error(), "SHA-256 mismatch") {
		t.Fatalf("stale manifest was accepted: %v", err)
	}
	contents["calls.go"] = broken
	writeManifest(t, opts.Manifest, contents)
	degraded, err := analyze(ctx, opts)
	if err != nil {
		t.Fatal(err)
	}
	if degraded.Complete || degraded.Cache.Hit || degraded.Cache.Key == base.Cache.Key {
		t.Fatal("ill-typed package reused old complete facts")
	}
	for _, site := range degraded.Sites {
		if site.Path == "calls.go" && site.Dispatch == "static" {
			t.Fatalf("ill-typed package published a concrete target: %+v", site)
		}
	}
	opts.Manifest = ""
	if _, err := analyze(ctx, opts); err == nil || !strings.Contains(err.Error(), "manifest") {
		t.Fatalf("missing manifest did not degrade: %v", err)
	}
}

func TestManifestRejectsExcludedAndUnadmittedDeclarations(t *testing.T) {
	opts, contents := fixture(t)
	delete(contents, "models/model.go")
	writeManifest(t, opts.Manifest, contents)
	out := runFacts(t, opts)
	for _, file := range out.Files {
		if file.Path == "models/model.go" {
			t.Fatal("unadmitted file leaked into manifest files")
		}
	}
	for _, site := range out.Sites {
		if site.Path == "calls.go" && strings.HasPrefix(
			contents[site.Path][site.CalleeStart:site.CalleeEnd], "hidden.worker.") &&
			(site.Dispatch != "unknown" || site.TargetSymbol != 0) {
			t.Fatalf("unadmitted target was emitted: %+v", site)
		}
	}
	contents[".tmp-rebase-old/evil.go"] = "package evil\n"
	writeManifest(t, opts.Manifest, contents)
	if _, _, err := readManifest(context.Background(), opts.Root, opts.Manifest, false); err == nil ||
		!strings.Contains(err.Error(), "outside the admitted root") {
		t.Fatalf("temporary rebase path was admitted: %v", err)
	}
}

func TestUnsafeBuildFlagsAndSiteBudget(t *testing.T) {
	modfile := filepath.Join(t.TempDir(), "pilot.mod")
	for _, flags := range []string{"-toolexec=evil", "-mod=mod", "-gcflags=all=-something",
		"-ldflags=-extld=evil", "-overlay=unadmitted.json", "-C=elsewhere",
		"-modfile=", "-modfile=relative.mod", "-modfile=" + modfile + ".txt",
		"-modfile=\"" + modfile + "\"", "-modfile=" + modfile + " invalid.mod",
		"-modfile=" + modfile + " -modfile=" + modfile} {
		if _, err := buildFlags(map[string]string{"GOFLAGS": flags}); err == nil {
			t.Fatalf("unsafe flag was accepted: %s", flags)
		}
	}
	opts, _ := fixture(t)
	opts.MaxSites = 1
	out, err := analyze(context.Background(), opts)
	if err == nil || !strings.Contains(err.Error(), "site budget") {
		t.Fatalf("site budget was not enforced: %v", err)
	}
	out = fail(out, err)
	if out.Complete || len(out.Sites) != 0 || len(out.Symbols) != 0 || len(out.Types) != 0 {
		t.Fatal("budget failure published partial concrete facts")
	}
}

func TestAlternateModfileBindsReplacementAndConfigInputs(t *testing.T) {
	opts, contents := fixture(t)
	private, term := t.TempDir(), filepath.Join(opts.Root, ".tmp-term")
	if err := os.Mkdir(term, 0755); err != nil {
		t.Fatal(err)
	}
	modfile, sumfile := filepath.Join(private, "private.mod"), filepath.Join(private, "private.sum")
	original := contents["go.mod"]
	modtext := original + "\nrequire golang.org/x/term v0.44.0\n" +
		"replace golang.org/x/term => " + fmt.Sprintf("%q", filepath.ToSlash(term)) + "\n"
	contents["terminal.go"] = "package pilot\nimport \"golang.org/x/term\"\n" +
		"func Terminal() bool { return term.IsTerminal(0) }\n"
	for path, text := range map[string]string{
		modfile: modtext, sumfile: "",
		filepath.Join(term, "go.mod"):           "module golang.org/x/term\n\ngo 1.26\n",
		filepath.Join(term, "term.go"):          "package term\nfunc IsTerminal(fd int) bool { return fd == 0 }\n",
		filepath.Join(opts.Root, "terminal.go"): contents["terminal.go"],
	} {
		if err := os.WriteFile(path, []byte(text), 0644); err != nil {
			t.Fatal(err)
		}
	}
	writeManifest(t, opts.Manifest, contents)
	t.Setenv("GOFLAGS", "-modfile="+modfile)
	cold := runFacts(t, opts)
	if cold.Context.Env["GOMOD"] != filepath.Join(opts.Root, "go.mod") || cold.Context.Env["GOWORK"] != "off" ||
		!slices.Equal(cold.Context.BuildFlags, []string{"-modfile=" + modfile, "-mod=readonly"}) {
		t.Fatalf("alternate module context was not bound: %+v", cold.Context)
	}
	found := false
	for _, site := range cold.Sites {
		if site.Path == "terminal.go" {
			if site.TargetSymbol <= 0 || site.TargetSymbol > len(cold.Symbols) {
				t.Fatalf("local replacement lost its compiler symbol: %+v", site)
			}
			symbol := cold.Symbols[site.TargetSymbol-1]
			found = site.Dispatch == "static" && site.TargetPackage == "golang.org/x/term" &&
				symbol.Name == "IsTerminal" && !symbol.Internal && symbol.LocationStatus == "export_only"
		}
	}
	if !found {
		t.Fatal("alternate module did not resolve the private term replacement")
	}
	for _, change := range []struct{ path, text string }{
		{modfile, modtext + "\n// changed alternate configuration\n"},
		{sumfile, "example.org/unused v0.0.0/go.mod h1:AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\n"},
	} {
		snapshot := make(map[string]string)
		for _, path := range []string{modfile, sumfile} {
			if err := addConfig(snapshot, path); err != nil {
				t.Fatal(err)
			}
		}
		if err := inputsUnchanged(context.Background(), snapshot); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(change.path, []byte(change.text), 0644); err != nil {
			t.Fatal(err)
		}
		if err := inputsUnchanged(context.Background(), snapshot); err == nil {
			t.Fatalf("alternate configuration drift was accepted: %s", change.path)
		}
		changed := runFacts(t, opts)
		if changed.Context.ConfigSHA256 == cold.Context.ConfigSHA256 ||
			changed.Context.DependenciesSHA256 == cold.Context.DependenciesSHA256 ||
			changed.Cache.Key == cold.Cache.Key || changed.Cache.Hit {
			t.Fatalf("alternate configuration reused its old fingerprints: %s", change.path)
		}
		cold = changed
	}
	if raw, err := os.ReadFile(filepath.Join(opts.Root, "go.mod")); err != nil || string(raw) != original {
		t.Fatalf("original module file changed: %v", err)
	}
	if _, err := os.Stat(filepath.Join(opts.Root, "go.sum")); !os.IsNotExist(err) {
		t.Fatalf("original module sum file was created: %v", err)
	}
}

func TestInputBoundaries(t *testing.T) {
	opts, _ := fixture(t)
	for _, pattern := range []string{"", "-C=elsewhere", "-overlay=other.json", " ./..."} {
		invalid := opts
		invalid.Patterns = []string{pattern}
		if err := validateOptions(invalid); err == nil {
			t.Fatalf("invalid package pattern accepted: %q", pattern)
		}
	}
	for _, invalid := range []options{
		{BudgetMS: maxBudgetMS + 1, MaxSites: 1, MaxBytes: 1024, Patterns: opts.Patterns},
		{BudgetMS: 1, MaxSites: maxCallSites + 1, MaxBytes: 1024, Patterns: opts.Patterns},
		{BudgetMS: 1, MaxSites: 1, MaxBytes: maxJSONBytes + 1, Patterns: opts.Patterns},
	} {
		if err := validateOptions(invalid); err == nil {
			t.Fatal("unbounded options accepted")
		}
	}
	for _, path := range []string{"../outside.go", "models/../calls.go", "/absolute.go",
		`.tmp-rebase-old/evil.go`, `.TMP-REBASE-OLD/evil.go`, `models\model.go`} {
		data, err := json.Marshal(struct {
			Files []fileFact `json:"files"`
		}{
			[]fileFact{{Path: path, SHA256: strings.Repeat("0", 64)}},
		})
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(opts.Manifest, data, 0644); err != nil {
			t.Fatal(err)
		}
		if _, _, err := readManifest(context.Background(), opts.Root, opts.Manifest, false); err == nil {
			t.Fatalf("unsafe manifest path accepted: %q", path)
		}
	}
	rebaseRoot := filepath.Join(opts.Root, ".TMP-REBASE-ROOT")
	if _, ok := within(rebaseRoot, filepath.Join(rebaseRoot, "main.go")); ok {
		t.Fatal("temporary rebase discovery root was admitted")
	}
	rebaseOpts := opts
	rebaseOpts.Root = rebaseRoot
	if _, err := analyze(context.Background(), rebaseOpts); err == nil ||
		!strings.Contains(err.Error(), "excluded temporary rebase tree") {
		t.Fatalf("temporary root was not rejected before loading: %v", err)
	}
	path := filepath.Join(opts.Root, "late-config")
	snapshot := make(map[string]string)
	if err := addConfig(snapshot, path); err != nil {
		t.Fatal(err)
	}
	if err := inputsUnchanged(context.Background(), snapshot); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte("changed"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := inputsUnchanged(context.Background(), snapshot); err == nil {
		t.Fatal("newly created build input did not invalidate snapshot")
	}
	if err := addConfig(snapshot, path); err == nil {
		t.Fatal("changed input overwrote the original snapshot")
	}
	source, err := readSource(opts.Root, filepath.Join(opts.Root, "calls.go"))
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(source.Abs, []byte("package changed\n"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := snapshotUnchanged(context.Background(), map[string]*sourceFile{source.Abs: source}); err == nil {
		t.Fatal("concurrent source edit did not invalidate snapshot")
	}
}

func TestOfflineDependencyFailureDegrades(t *testing.T) {
	opts, contents := fixture(t)
	contents["missing.go"] = "package pilot\nimport \"example.invalid/offline\"\n" +
		"func missingDependency() { offline.Call() }\n"
	if err := os.WriteFile(filepath.Join(opts.Root, "missing.go"),
		[]byte(contents["missing.go"]), 0644); err != nil {
		t.Fatal(err)
	}
	writeManifest(t, opts.Manifest, contents)
	out, err := analyze(context.Background(), opts)
	if err != nil {
		out = fail(out, err)
	}
	if out.Complete || out.Cache.Hit {
		t.Fatal("missing dependency returned complete or cached facts")
	}
	for _, site := range out.Sites {
		if site.Path == "missing.go" && (site.Dispatch != "unknown" || site.TargetSymbol != 0) {
			t.Fatalf("missing dependency published a concrete target: %+v", site)
		}
	}
}

func TestCgoOnlySelectionDegrades(t *testing.T) {
	opts, _ := fixture(t)
	root := filepath.Join(opts.Root, "cgo-only")
	if err := os.Mkdir(root, 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "go.mod"),
		[]byte("module example.org/cgopilot\n\ngo 1.26\n"), 0644); err != nil {
		t.Fatal(err)
	}
	contents := map[string]string{"cgo.go": "package cgopilot\nimport \"C\"\nfunc Run() {}\n"}
	if err := os.WriteFile(filepath.Join(root, "cgo.go"), []byte(contents["cgo.go"]), 0644); err != nil {
		t.Fatal(err)
	}
	opts.Root, opts.Manifest, opts.Cache = root, filepath.Join(root, "manifest.json"), ""
	writeManifest(t, opts.Manifest, contents)
	out, err := analyze(context.Background(), opts)
	if err == nil {
		t.Fatal("cgo-only selection became a complete empty snapshot")
	}
	out = fail(out, err)
	if out.Complete || len(out.Sites) != 0 || len(out.Symbols) != 0 || len(out.Types) != 0 {
		t.Fatal("cgo-only selection published compiler targets")
	}
}

func TestNativeCgoProjectsOriginalExternalCall(t *testing.T) {
	if os.Getenv("CBM_GO_FACTS_CGO") != "1" {
		t.Skip("native cgo toolchain test is opt-in")
	}
	opts, contents := fixture(t)
	opts.Cgo = true
	t.Setenv("GOCACHE", filepath.Join(opts.Root, ".tmp-go-build"))
	const original = `package pilot
/*
static int value(void) { return 1; }
static int with_pointer(void *p, int n) { return p ? n : 0; }
*/
import "C"
import s "strings"
import "unsafe"
func R() string { return s.TrimSpace(string(rune(C.value()))) }
func method() string { var builder s.Builder; return builder.String() }
func dynamic(builder interface{ String() string }) string { return builder.String() }
func conversion() C.int { return C.int(0) }
func wrappedConversions(p unsafe.Pointer, n int) C.int {
    return C.with_pointer(p, C.int (n)) + C.with_pointer(p, C.int /* comment */ (n))
}
func callback(int) {}
func callbackProbe() { callback(1); var callback func(int); callback(2) }
`
	const other = `package pilot
import "C"
import "strings"
//line fabricated.go:1:1
func other() string { return strings.TrimSpace("x") }
`
	const caller = "package pilot\nfunc useCgo() { R(); other() }\n"
	for name, source := range map[string]string{"cgo.go": original, "directive.go": other, "caller.go": caller} {
		contents[name] = source
		if err := os.WriteFile(filepath.Join(opts.Root, name), []byte(source), 0644); err != nil {
			t.Fatal(err)
		}
	}
	writeManifest(t, opts.Manifest, contents)
	out := runFacts(t, opts)
	if out.Context.CGOPolicy != "explicit-native" {
		t.Fatalf("cgo build context missing: %q", out.Context.CGOPolicy)
	}
	var external, methods, internal, callbacks int
	conversions := map[string]int{"C.int(0)": 0, "C.int (n)": 0, "C.int /* comment */ (n)": 0}
	for _, site := range out.Sites {
		if site.Path == "directive.go" {
			t.Fatalf("user line directive projected a target: %+v", site)
		}
		if site.Path == "caller.go" {
			if caller[site.Start:site.End] == "other()" {
				if site.TargetSymbol != 0 {
					t.Fatalf("user line directive projected a declaration: %+v", site)
				}
				continue
			}
			if site.Dispatch != "static" || site.TargetSymbol == 0 {
				t.Fatalf("missing internal cgo target: %+v", site)
			}
			symbol := out.Symbols[site.TargetSymbol-1]
			decl := symbol.Declaration
			if !symbol.Internal || symbol.Name != "R" || decl == nil || decl.Path != "cgo.go" ||
				original[decl.NameStart:decl.NameEnd] != "R" ||
				original[decl.Start:decl.End] != "func R() string { return s.TrimSpace(string(rune(C.value()))) }" {
				t.Fatalf("wrong original cgo declaration: %+v, %+v", site, decl)
			}
			internal++
			continue
		}
		if site.Path != "cgo.go" {
			continue
		}
		if site.Start == strings.LastIndex(original, "builder.String()") {
			t.Fatalf("interface dispatch projected a static cgo target: %+v", site)
		}
		call := original[site.Start:site.End]
		if _, conversion := conversions[call]; conversion {
			if site.Dispatch != "conversion" || site.TargetSymbol != 0 ||
				original[site.CalleeStart:site.CalleeEnd] != "C.int" {
				t.Fatalf("wrong cgo conversion: %+v", site)
			}
			conversions[call]++
			continue
		}
		if call == "callback(1)" {
			if site.Dispatch == "function_value" {
				t.Fatalf("same-name direct function projected as a callback: %+v", site)
			}
			continue
		}
		if call == "callback(2)" {
			if site.Dispatch != "function_value" || site.TargetSymbol != 0 ||
				original[site.CalleeStart:site.CalleeEnd] != "callback" {
				t.Fatalf("wrong cgo callback: %+v", site)
			}
			callbacks++
			continue
		}
		if site.TargetSymbol == 0 {
			t.Fatalf("missing external cgo target: %+v", site)
		}
		symbol := out.Symbols[site.TargetSymbol-1]
		if call == "builder.String()" {
			if site.Dispatch != "static" || symbol.Internal || symbol.Package != "strings" ||
				symbol.Name != "String" || symbol.Kind != "method" || symbol.Receiver == 0 {
				t.Fatalf("wrong external cgo method: %+v, %+v", site, symbol)
			}
			methods++
			continue
		}
		if site.Dispatch != "static" || symbol.Internal || symbol.Package != "strings" ||
			symbol.Name != "TrimSpace" || original[site.Start:site.End] != "s.TrimSpace(string(rune(C.value())))" ||
			original[site.CalleeStart:site.CalleeEnd] != "s.TrimSpace" {
			t.Fatalf("wrong original cgo call: %+v, %+v", site, symbol)
		}
		external++
	}
	if external != 2 || methods != 2 || internal != 2 || callbacks != 2 {
		t.Fatalf("got %d external functions, %d external methods, %d internal witnesses and %d callbacks, want two each",
			external, methods, internal, callbacks)
	}
	for call, count := range conversions {
		if count != 2 {
			t.Fatalf("got %d conversion proofs for %q, want two", count, call)
		}
	}
	opts.ChunkIndexV2 = true
	chunks := runFacts(t, opts)
	for _, file := range chunks.Index.Files {
		if (file.Path == "cgo.go" || file.Path == "directive.go") &&
			(file.Selection != "selected" || len(file.PackageIDs) != 2) {
			t.Fatalf("cgo variant membership differs: %+v", file)
		}
	}
}

func TestLinuxCgoHeaderTargetUsesCompiledDeclaration(t *testing.T) {
	if runtime.GOOS != "linux" || os.Getenv("CBM_GO_FACTS_CGO") != "1" {
		t.Skip("Linux cgo archive test is opt-in")
	}
	opts, contents := fixture(t)
	opts.Cgo, opts.ChunkIndex = true, true
	caller := `package pilot
/*
#include "included.h"
#include <unistd.h>
static int local_adjust(int n) { return n + 2; }
*/
import "C"
func native() C.int { return C.answer(3) + C.int(C.getpid()) + C.local_adjust(4) }
`
	const header = "static inline int answer(int n) { return n + 1; }\n"
	for name, source := range map[string]string{"native.go": caller, "included.h": header, "unrelated.h": header} {
		contents[name] = source
		if err := os.WriteFile(filepath.Join(opts.Root, name), []byte(source), 0644); err != nil {
			t.Fatal(err)
		}
	}
	check := func(include bool, wantHeader, wantExternal, wantPreamble int) {
		t.Helper()
		writeManifest(t, opts.Manifest, contents)
		data, err := os.ReadFile(opts.Manifest)
		if err != nil {
			t.Fatal(err)
		}
		var manifest struct {
			Files []fileFact `json:"files"`
		}
		if err := json.Unmarshal(data, &manifest); err != nil {
			t.Fatal(err)
		}
		manifest.Files = append(manifest.Files, fileFact{"unrelated.h", digest([]byte(header))})
		if include {
			manifest.Files = append(manifest.Files, fileFact{"included.h", digest([]byte(header))})
		}
		data, err = json.Marshal(manifest)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(opts.Manifest, data, 0644); err != nil {
			t.Fatal(err)
		}
		out := runFacts(t, opts)
		headers, external, preambles := 0, 0, 0
		for _, chunk := range out.Index.Chunks {
			if !slices.Contains(chunk.Files, "native.go") {
				continue
			}
			for _, fragment := range chunk.Fragments {
				entry := readChunkEntry(t, opts.Cache, fragment)
				for _, site := range entry.Sites {
					if site.Path != "native.go" || site.TargetSymbol == 0 {
						continue
					}
					sym := entry.Symbols[site.TargetSymbol-1]
					decl := sym.Declaration
					if caller[site.CalleeStart:site.CalleeEnd] == "C.getpid" {
						if sym.Internal || sym.Package != "C" || sym.Name != "getpid" ||
							sym.LocationStatus != "cgo_external" || decl != nil {
							t.Fatalf("wrong external C target: %+v %+v", site, sym)
						}
						external++
						continue
					}
					if caller[site.CalleeStart:site.CalleeEnd] == "C.local_adjust" {
						if sym.LocationStatus != "cgo_preamble" || decl == nil || decl.Path != site.Path ||
							decl.SHA256 != site.SHA256 || caller[decl.NameStart:decl.NameEnd] != "local_adjust" {
							t.Fatalf("wrong C preamble declaration: %+v %+v", site, sym)
						}
						preambles++
						continue
					}
					if sym.LocationStatus != "cgo_native" || decl == nil || decl.Path != "included.h" ||
						header[decl.NameStart:decl.NameEnd] != "answer" ||
						caller[site.CalleeStart:site.CalleeEnd] != "C.answer" {
						t.Fatalf("wrong C declaration: %+v %+v", site, sym)
					}
					headers++
				}
			}
		}
		if headers != wantHeader || external != wantExternal || preambles != wantPreamble {
			t.Fatalf("got %d header, %d external and %d preamble C targets, want %d, %d and %d",
				headers, external, preambles, wantHeader, wantExternal, wantPreamble)
		}
	}
	check(true, 2, 2, 2)
	check(false, 0, 2, 2)

	caller = strings.Replace(caller, `#include "included.h"`,
		fmt.Sprintf("#line 1 %q\n%s", filepath.Join(opts.Root, "unrelated.h"), header), 1)
	contents["native.go"] = caller
	if err := os.WriteFile(filepath.Join(opts.Root, "native.go"), []byte(caller), 0644); err != nil {
		t.Fatal(err)
	}
	check(true, 0, 0, 0)
}
