package main

import (
	"go/ast"
	"go/importer"
	"go/parser"
	"go/token"
	"go/types"
	"os"
	"path/filepath"
	"testing"
)

func TestPackageFactsHandlerReturnTarget(t *testing.T) {
	opts, contents := fixture(t)
	const providers = `package pilot
import "net/http"

//line handler_sites.go:100
type Server struct { next http.Handler }
func (s Server) Handler() http.Handler {
    next := s.next
    return socketEntry(next)
}
func socketEntry(next http.Handler) http.Handler {
    var self http.Handler
    self = http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
        _ = struct { via http.Handler }{via: self}
        next.ServeHTTP(w, r)
    })
    return self
}

type HandlerFunc func(http.ResponseWriter, *http.Request)
func (f HandlerFunc) ServeHTTP(w http.ResponseWriter, r *http.Request) { f(w, r) }
func shadow() http.Handler { return HandlerFunc(nil) }
func mixed(other bool) http.Handler {
    if other { return HandlerFunc(nil) }
    return http.HandlerFunc(nil)
}
func delegate(h http.Handler) http.Handler { return http.Handler(h) }
func typedNil() http.Handler { return http.HandlerFunc(nil) }
func nilInterface() http.Handler { return http.Handler(nil) }
func rebound() http.Handler {
    var self http.Handler
    self = http.HandlerFunc(func(http.ResponseWriter, *http.Request) {})
    self = HandlerFunc(nil)
    return self
}
func replace(h *http.Handler) { *h = HandlerFunc(nil) }
func escaped() http.Handler {
    var self http.Handler
    self = http.HandlerFunc(func(http.ResponseWriter, *http.Request) { replace(&self) })
    return self
}
func changedByDefer() (h http.Handler) {
    defer func() { h = HandlerFunc(nil) }()
    return http.HandlerFunc(nil)
}
`
	const sites = `package pilot
import "net/http"
func serve(s Server, w http.ResponseWriter, r *http.Request, flag bool) {
    s.Handler().ServeHTTP(w, r)
    typedNil().ServeHTTP(w, r)
    mixed(flag).ServeHTTP(w, r)
    delegate(s.next).ServeHTTP(w, r)
    shadow().ServeHTTP(w, r)
    nilInterface().ServeHTTP(w, r)
    rebound().ServeHTTP(w, r)
    escaped().ServeHTTP(w, r)
    changedByDefer().ServeHTTP(w, r)
}
`
	for path, text := range map[string]string{"handler_providers.go": providers, "handler_sites.go": sites} {
		contents[path] = text
		if err := os.WriteFile(filepath.Join(opts.Root, path), []byte(text), 0644); err != nil {
			t.Fatal(err)
		}
	}
	writeManifest(t, opts.Manifest, contents)
	want := map[string]bool{
		"s.Handler().ServeHTTP(w, r)":      true,
		"typedNil().ServeHTTP(w, r)":       true,
		"mixed(flag).ServeHTTP(w, r)":      false,
		"delegate(s.next).ServeHTTP(w, r)": false,
		"shadow().ServeHTTP(w, r)":         false,
		"nilInterface().ServeHTTP(w, r)":   false,
		"rebound().ServeHTTP(w, r)":        false,
		"escaped().ServeHTTP(w, r)":        false,
		"changedByDefer().ServeHTTP(w, r)": false,
	}
	for _, mode := range []struct {
		name              string
		compact, admitted bool
	}{{"ordinary", false, true}, {"compact", true, true}, {"unadmitted_factory", false, false}} {
		t.Run(mode.name, func(t *testing.T) {
			if !mode.admitted {
				delete(contents, "handler_providers.go")
				writeManifest(t, opts.Manifest, contents)
			}
			opts.ChunkIndexV2 = mode.compact
			out := runFacts(t, opts)
			variants := make(map[string]map[string]bool)
			assertSites := func(rows []siteFact, symbols []symbolFact, ts []typeFact) {
				for _, site := range rows {
					if site.Path != "handler_sites.go" {
						continue
					}
					text := sites[site.Start:site.End]
					static, check := want[text]
					if !check {
						continue
					}
					if variants[text] == nil {
						variants[text] = make(map[string]bool)
					}
					if variants[text][site.PackageID] {
						t.Fatalf("duplicate %q in %s", text, site.PackageID)
					}
					variants[text][site.PackageID] = true
					dispatch, kind, recv := "interface", "interface_method", "Handler"
					if static && mode.admitted {
						dispatch, kind, recv = "static", "method", "HandlerFunc"
					}
					if site.Dispatch != dispatch || site.TargetSymbol == 0 || site.HandlerSymbol != 0 || site.Receiver == 0 {
						t.Fatalf("%q in %s: %+v", text, site.PackageID, site)
					}
					target := symbols[site.TargetSymbol-1]
					if site.TargetPackage != "net/http" || target.Package != "net/http" || target.Kind != kind ||
						target.Name != "ServeHTTP" || target.Internal || target.LocationStatus != "export_only" || target.Receiver == 0 {
						t.Fatalf("%q target: %+v", text, target)
					}
					if ts[target.Receiver-1].Name != recv || ts[site.Receiver-1].Name != "Handler" {
						t.Fatalf("%q receiver: declaration=%+v expression=%+v", text, ts[target.Receiver-1], ts[site.Receiver-1])
					}
				}
			}
			if mode.compact {
				for _, chunk := range out.Index.Chunks {
					for _, fragment := range chunk.Fragments {
						entry := readCompactEntry(t, opts.Cache, fragment)
						assertSites(entry.Sites, entry.Symbols, entry.Types)
					}
				}
			} else {
				assertSites(out.Sites, out.Symbols, out.Types)
			}
			for text := range want {
				if len(variants[text]) != 2 || !variants[text]["example.org/pilot"] {
					t.Fatalf("%q variants: %v", text, variants[text])
				}
			}
		})
	}
}

func TestHandlerReturnProofRequiresStandardDeclarations(t *testing.T) {
	http := types.NewPackage("net/http", "http")
	http.MarkComplete()
	if proof := summarizeHandlerReturns(http, nil, nil, nil); proof.target != nil {
		t.Fatal("accepted an incomplete standard-library scope")
	}
}

func TestHandlerReturnProofRequiresExternalStandardLibrary(t *testing.T) {
	fset := token.NewFileSet()
	const path = "factory.go"
	file, err := parser.ParseFile(fset, path, `package pilot
import "net/http"
func factory() http.Handler { return http.HandlerFunc(nil) }
`, parser.SkipObjectResolution)
	if err != nil {
		t.Fatal(err)
	}
	pkg := &checkedPackage{Meta: &listPackage{}, Files: []*ast.File{file}, Info: &types.Info{
		Types: make(map[ast.Expr]types.TypeAndValue), Defs: make(map[*ast.Ident]types.Object),
	}}
	config := types.Config{Importer: importer.ForCompiler(fset, "gc", nil)}
	pkg.Types, err = config.Check("example.org/pilot", fset, pkg.Files, pkg.Info)
	if err != nil {
		t.Fatal(err)
	}
	http := pkg.Types.Imports()[0]
	l := &loader{
		fset: fset, listed: map[string]*listPackage{"net/http": {Standard: true}},
		manifest: map[string]*sourceFile{path: {Abs: path}}, pkgIDs: make(map[*types.Package]string),
		checked: map[string]*checkedPackage{"example.org/pilot": pkg},
	}
	pkg.HandlerReturns = l.handlerReturnProof(pkg)
	if pkg.HandlerReturns.target == nil {
		t.Fatal("exported standard library failed to prove the factory")
	}
	l.pkgIDs[http] = "net/http"
	if proof := l.handlerReturnProof(pkg); proof.target != nil || len(proof.returns) != 0 {
		t.Fatal("source-checked standard library supplied a proof")
	}
	delete(l.pkgIDs, http)
	pkg.Meta.CgoFiles = []string{"cgo.go"}
	if proof := l.handlerReturnProof(pkg); proof.target != nil {
		t.Fatal("cgo package supplied a proof")
	}
	pkg.Meta.CgoFiles, pkg.Fact.IllTyped = nil, true
	if proof := l.handlerReturnProof(pkg); proof.target != nil {
		t.Fatal("ill-typed package supplied a proof")
	}
	l.discardSyntax("example.org/pilot")
	if pkg.HandlerReturns.target != nil || len(pkg.HandlerReturns.returns) != 0 {
		t.Fatal("the package retained its proof after export")
	}
}
