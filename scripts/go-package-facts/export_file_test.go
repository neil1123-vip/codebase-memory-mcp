package main

import (
	"context"
	"fmt"
	"go/ast"
	"go/token"
	"go/types"
	"os"
	"path/filepath"
	"reflect"
	"runtime"
	"slices"
	"testing"
)

// Register both directions before following references so cycles retain topology.
type closureMapping struct {
	left, right             *facts
	types, reverseTypes     map[int]int
	symbols, reverseSymbols map[int]int
}

func newClosureMapping(left, right *facts) *closureMapping {
	return &closureMapping{left: left, right: right, types: make(map[int]int),
		reverseTypes: make(map[int]int), symbols: make(map[int]int), reverseSymbols: make(map[int]int)}
}

func (m *closureMapping) typeRefs(left, right []int) error {
	if (left == nil) != (right == nil) || len(left) != len(right) {
		return fmt.Errorf("ordered type reference shape differs")
	}
	for index := range left {
		if err := m.typeRef(left[index], right[index]); err != nil {
			return err
		}
	}
	return nil
}

func (m *closureMapping) members(left, right []memberFact) error {
	if (left == nil) != (right == nil) || len(left) != len(right) {
		return fmt.Errorf("ordered member shape differs")
	}
	for index, a := range left {
		b := right[index]
		if err := m.typeRef(a.Type, b.Type); err != nil {
			return err
		}
		a.Type, b.Type = 0, 0
		if a != b {
			return fmt.Errorf("member scalar/order differs")
		}
	}
	return nil
}

func (m *closureMapping) typeRef(left, right int) error {
	if left == 0 || right == 0 {
		if left != right {
			return fmt.Errorf("zero type reference differs")
		}
		return nil
	}
	if left < 1 || left > len(m.left.Types) || right < 1 || right > len(m.right.Types) {
		return fmt.Errorf("missing type reference")
	}
	if mapped, exists := m.types[left]; exists {
		if mapped != right {
			return fmt.Errorf("type node split")
		}
		return nil
	}
	if _, exists := m.reverseTypes[right]; exists {
		return fmt.Errorf("type nodes merged")
	}
	a, b := m.left.Types[left-1], m.right.Types[right-1]
	if a.ID != left || b.ID != right {
		return fmt.Errorf("type row ID differs from its reference")
	}
	m.types[left], m.reverseTypes[right] = right, left
	if err := m.symbolRef(a.OriginSymbol, b.OriginSymbol); err != nil {
		return err
	}
	for _, pair := range [][2]int{{a.Underlying, b.Underlying}, {a.Elem, b.Elem},
		{a.Key, b.Key}, {a.Receiver, b.Receiver}} {
		if err := m.typeRef(pair[0], pair[1]); err != nil {
			return err
		}
	}
	for _, pair := range [][2][]int{{a.Params, b.Params}, {a.Returns, b.Returns},
		{a.TypeParams, b.TypeParams}, {a.Args, b.Args}, {a.Embeds, b.Embeds}} {
		if err := m.typeRefs(pair[0], pair[1]); err != nil {
			return err
		}
	}
	if err := m.members(a.Fields, b.Fields); err != nil {
		return err
	}
	if err := m.members(a.Methods, b.Methods); err != nil {
		return err
	}
	a.ID, b.ID, a.OriginSymbol, b.OriginSymbol = 0, 0, 0, 0
	a.Underlying, b.Underlying, a.Elem, b.Elem, a.Key, b.Key, a.Receiver, b.Receiver = 0, 0, 0, 0, 0, 0, 0, 0
	a.Params, b.Params, a.Returns, b.Returns, a.TypeParams, b.TypeParams = nil, nil, nil, nil, nil, nil
	a.Args, b.Args, a.Embeds, b.Embeds, a.Fields, b.Fields, a.Methods, b.Methods = nil, nil, nil, nil, nil, nil, nil, nil
	if !reflect.DeepEqual(a, b) {
		return fmt.Errorf("type scalar differs")
	}
	return nil
}

func (m *closureMapping) symbolRef(left, right int) error {
	if left == 0 || right == 0 {
		if left != right {
			return fmt.Errorf("zero symbol reference differs")
		}
		return nil
	}
	if left < 1 || left > len(m.left.Symbols) || right < 1 || right > len(m.right.Symbols) {
		return fmt.Errorf("missing symbol reference")
	}
	if mapped, exists := m.symbols[left]; exists {
		if mapped != right {
			return fmt.Errorf("symbol node split")
		}
		return nil
	}
	if _, exists := m.reverseSymbols[right]; exists {
		return fmt.Errorf("symbol nodes merged")
	}
	a, b := m.left.Symbols[left-1], m.right.Symbols[right-1]
	if a.ID != left || b.ID != right {
		return fmt.Errorf("symbol row ID differs from its reference")
	}
	m.symbols[left], m.reverseSymbols[right] = right, left
	if err := m.typeRef(a.Type, b.Type); err != nil {
		return err
	}
	if err := m.typeRef(a.Receiver, b.Receiver); err != nil {
		return err
	}
	a.ID, b.ID, a.Type, b.Type, a.Receiver, b.Receiver = 0, 0, 0, 0, 0, 0
	if !reflect.DeepEqual(a, b) {
		return fmt.Errorf("symbol scalar or exact declaration differs")
	}
	return nil
}

func (m *closureMapping) site(left, right siteFact) error {
	if err := m.typeRef(left.Type, right.Type); err != nil {
		return err
	}
	if err := m.typeRef(left.Receiver, right.Receiver); err != nil {
		return err
	}
	if err := m.symbolRef(left.TargetSymbol, right.TargetSymbol); err != nil {
		return err
	}
	if err := m.symbolRef(left.HandlerSymbol, right.HandlerSymbol); err != nil {
		return err
	}
	if err := m.typeRefs(left.Args, right.Args); err != nil {
		return err
	}
	if err := m.typeRefs(left.Arguments, right.Arguments); err != nil {
		return err
	}
	left.Type, right.Type, left.Receiver, right.Receiver, left.TargetSymbol, right.TargetSymbol = 0, 0, 0, 0, 0, 0
	left.HandlerSymbol, right.HandlerSymbol = 0, 0
	left.Args, right.Args, left.Arguments, right.Arguments = nil, nil, nil, nil
	if !reflect.DeepEqual(left, right) {
		return fmt.Errorf("site scalar or exact occurrence differs")
	}
	return nil
}

func exportFileFixture(t *testing.T) (*loader, *checkedPackage) {
	t.Helper()
	root := t.TempDir()
	const id = "example.org/fileclosure"
	contents := map[string]string{
		"decls.go": "package fileclosure\n" +
			"type Node struct { next *Node; Value int }; func (n *Node) Ping(v int) int { return v }\n" +
			"type Other struct { value int }; func (o *Other) Ping(v int) int { return v }\n" +
			"type Alias = Node; type Box[T any] struct { value T; Next *Box[T] }\n" +
			"type GenericAlias[T any] = Box[T]; func Id[T any](v T) T { return v }\n" +
			"type Pinger interface { Ping(int) int }\n" +
			"var One struct { value int }; var Two struct { value int }\n" +
			"var IntA []int; var IntB []int; var NodeA *Node; var NodeB *Node\n",
		"use.go": "package fileclosure\n" +
			"func Use(n *Node, o *Other, p Pinger, callback func(int) int) {\n" +
			" n.Ping(1); o.Ping(2); p.Ping(3); callback(4); Id[int](5)\n" +
			" var box GenericAlias[*Node]; box.value = n; _ = box\n" +
			" _ = Alias{Value: 6}; _ = len([]int{1, 2}); _ = int(7)\n" +
			" retain := func(func(int) int) {}\n" +
			" direct := Id[int]; direct(9); (direct)(10); retain((direct))\n" +
			" bound := n.Ping; bound(11); defer retain(bound)\n" +
			" reassigned := n.Ping; retain(reassigned); reassigned, used := o.Ping, 1; reassigned(used)\n" +
			" addressed := n.Ping; func(p *func(int) int) { *p = o.Ping }(&addressed); addressed(12)\n" +
			" dispatched := p.Ping; dispatched(13)\n" +
			" captured := n.Ping; _ = func() { captured = o.Ping }; captured(14)\n" +
			" _ = func() int { return n.next.Ping(8) }()\n}\n",
	}
	l := &loader{ctx: context.Background(), root: root, fset: token.NewFileSet(),
		listed: make(map[string]*listPackage), checked: make(map[string]*checkedPackage),
		loading: make(map[string]bool), sources: make(map[string]*sourceFile),
		manifest: make(map[string]*sourceFile), locations: make(map[types.Object]*location),
		pkgIDs: make(map[*types.Package]string), identities: make(map[string]string), goarch: runtime.GOARCH}
	meta := &listPackage{ImportPath: id, Name: "fileclosure", Dir: root}
	for name, text := range contents {
		path := filepath.Join(root, name)
		if err := os.WriteFile(path, []byte(text), 0600); err != nil {
			t.Fatal(err)
		}
		source, err := readSource(root, path)
		if err != nil {
			t.Fatal(err)
		}
		l.manifest[source.Abs] = source
		meta.GoFiles = append(meta.GoFiles, name)
	}
	slices.Sort(meta.GoFiles)
	l.listed[id] = meta
	pkg := l.check(id)
	if pkg.Fact.IllTyped {
		t.Fatalf("checker fixture failed: %v", pkg.Fact.Errors)
	}
	return l, pkg
}

func testExporter(l *loader) *exporter {
	return &exporter{loader: l, out: &facts{}, typeIDs: make(map[types.Type]int),
		symIDs: make(map[types.Object]int)}
}

func TestExportFileExactLocalCallable(t *testing.T) {
	l, pkg := exportFileFixture(t)
	file := pkg.Files[1]
	source := l.sources[l.fset.PositionFor(file.Pos(), false).Filename]
	want := map[string]string{
		"direct(9)": "Id", "(direct)(10)": "Id", "bound(11)": "Ping",
		"reassigned(used)": "", "addressed(12)": "", "dispatched(13)": "", "captured(14)": "",
	}
	g := testExporter(l)
	g.exportFile(pkg, file, source, maxCallSites)
	if g.err != nil {
		t.Fatal(g.err)
	}
	for _, row := range g.out.Sites {
		text := string(source.Data[row.Start:row.End])
		name, ok := want[text]
		if !ok {
			continue
		}
		if name == "" {
			if row.Dispatch != "function_value" || row.TargetSymbol != 0 {
				t.Errorf("%s: unproven target exported: %+v", text, row)
			}
		} else if row.Dispatch != "static" || row.TargetSymbol == 0 {
			t.Errorf("%s: missing exact %s target: %+v", text, name, row)
		} else if target := g.out.Symbols[row.TargetSymbol-1]; target.Name != name ||
			!target.Internal || target.Declaration == nil || target.Declaration.Path != "decls.go" ||
			(name == "Ping" && string(l.sources[filepath.Join(l.root, "decls.go")].Data[target.Declaration.Start:target.Declaration.End]) !=
				"func (n *Node) Ping(v int) int { return v }") {
			t.Errorf("%s: wrong target: %+v", text, target)
		}
		delete(want, text)
	}
	if len(want) != 0 {
		t.Fatalf("missing call sites: %v", want)
	}
}

func TestExportFileMatchesWholeClosure(t *testing.T) {
	l, pkg := exportFileFixture(t)
	whole := testExporter(l)
	for _, file := range pkg.Files {
		source := l.sources[l.fset.PositionFor(file.Pos(), false).Filename]
		whole.exportFile(pkg, file, source, maxCallSites)
	}
	if whole.err != nil {
		t.Fatal(whole.err)
	}
	kinds, dispatches := map[string]bool{}, map[string]bool{}
	privateField, receiver, generic, crossFile := false, false, false, false
	for _, row := range whole.out.Types {
		kinds[row.Kind] = true
		generic = generic || len(row.TypeParams) != 0 || len(row.Args) != 0
		for _, field := range row.Fields {
			privateField = privateField || field.Name == "next" || field.Name == "value"
		}
	}
	for _, site := range whole.out.Sites {
		dispatches[site.Dispatch] = true
		receiver = receiver || site.Receiver != 0
		if site.TargetSymbol != 0 {
			target := whole.out.Symbols[site.TargetSymbol-1]
			crossFile = crossFile || site.Path == "use.go" && target.Internal &&
				target.Declaration != nil && target.Declaration.Path == "decls.go"
		}
	}
	if !privateField || !receiver || !generic || !crossFile {
		t.Fatal("fixture lacks private fields, receivers, generics or exact cross-file targets")
	}
	for _, kind := range []string{"named", "alias", "type_param", "pointer", "struct", "signature"} {
		if !kinds[kind] {
			t.Fatalf("fixture lacks %s closure", kind)
		}
	}
	for _, dispatch := range []string{"static", "interface", "function_value", "builtin", "conversion"} {
		if !dispatches[dispatch] {
			t.Fatalf("fixture lacks %s call", dispatch)
		}
	}
	for _, pair := range []struct {
		left, right string
		merged      bool
	}{{"IntA", "IntB", true}, {"NodeA", "NodeB", false}, {"One", "Two", false}} {
		left, right := pkg.Types.Scope().Lookup(pair.left).Type(), pkg.Types.Scope().Lookup(pair.right).Type()
		if left == right || (whole.typeIDs[left] == whole.typeIDs[right]) != pair.merged {
			t.Fatalf("fixture did not preserve existing wrapper/object identity policy: %+v", pair)
		}
	}
	for _, file := range pkg.Files {
		source := l.sources[l.fset.PositionFor(file.Pos(), false).Filename]
		local := testExporter(l)
		local.exportFile(pkg, file, source, maxCallSites)
		if local.err != nil {
			t.Fatal(local.err)
		}
		mapping := newClosureMapping(local.out, whole.out)
		ast.Inspect(file, func(node ast.Node) bool {
			if name, ok := node.(*ast.Ident); ok {
				obj := pkg.Info.Defs[name]
				if fn, ok := obj.(*types.Func); ok {
					obj = fn.Origin()
				}
				if obj != nil && obj.Name() != "_" {
					supported := false
					switch obj := obj.(type) {
					case *types.Func, *types.TypeName:
						supported = true
					case *types.Var:
						supported = obj.IsField() || obj.Pkg() != nil && obj.Parent() == obj.Pkg().Scope()
					}
					if supported && (local.symIDs[obj] == 0 || whole.symIDs[obj] == 0) {
						t.Fatalf("exact supported defs root was omitted: %s", name.Name)
					}
				}
				if err := mapping.symbolRef(local.symIDs[obj], whole.symIDs[obj]); err != nil {
					t.Fatalf("%s exact defs root %s: %v", source.Path, name.Name, err)
				}
			}
			return true
		})
		var fileSites []siteFact
		for _, site := range whole.out.Sites {
			if site.Path == source.Path {
				fileSites = append(fileSites, site)
			}
		}
		callIndex := 0
		ast.Inspect(file, func(node ast.Node) bool {
			if call, ok := node.(*ast.CallExpr); ok {
				if callIndex >= len(fileSites) || callIndex >= len(local.out.Sites) {
					t.Fatal("exact AST occurrence lacks an exported site")
				}
				a, b := local.out.Sites[callIndex], fileSites[callIndex]
				if a.Start != l.fset.PositionFor(call.Pos(), false).Offset ||
					a.End != l.fset.PositionFor(call.End(), false).Offset ||
					a.CalleeStart != l.fset.PositionFor(call.Fun.Pos(), false).Offset ||
					a.CalleeEnd != l.fset.PositionFor(call.Fun.End(), false).Offset {
					t.Fatal("site occurrence differs from its exact AST root")
				}
				if err := mapping.site(a, b); err != nil {
					t.Fatalf("%s site %d: %v", source.Path, callIndex, err)
				}
				callIndex++
			}
			return true
		})
		if callIndex != len(fileSites) || callIndex != len(local.out.Sites) ||
			len(mapping.types) != len(local.out.Types) || len(mapping.symbols) != len(local.out.Symbols) {
			t.Fatal("unmatched site or fact row outside complete defs/site closure")
		}
		for object, id := range local.typeIDs {
			if mapping.types[id] != whole.typeIDs[object] {
				t.Fatal("type mapping changed an exact checker object or existing wrapper equivalence")
			}
		}
		for object, id := range local.symIDs {
			if symbol := local.out.Symbols[id-1]; symbol.Name == "func" && symbol.Internal {
				// Anonymous functions have a source identity but no go/types object.
				// symbolRef already verified the exact declaration and type.
				continue
			}
			if mapping.symbols[id] != whole.symIDs[object] {
				t.Fatal("symbol mapping changed an exact checker object")
			}
		}
		if source.Path == "decls.go" && callIndex != 0 {
			t.Fatal("defs-only file unexpectedly contained a call")
		}
	}
}

func TestExportFileKeepsCumulativeSiteBudgetAndCancellation(t *testing.T) {
	l, pkg := exportFileFixture(t)
	file := pkg.Files[1]
	source := l.sources[l.fset.PositionFor(file.Pos(), false).Filename]
	g := testExporter(l)
	g.exportFile(pkg, file, source, maxCallSites)
	if g.err != nil || len(g.out.Sites) == 0 {
		t.Fatal("fixture lacks a complete site traversal")
	}
	count := len(g.out.Sites)
	g.exportFile(pkg, file, source, count)
	if g.err == nil || g.err.Error() != "call site budget exceeded" || len(g.out.Sites) != count {
		t.Fatal("second file traversal reset the cumulative site budget")
	}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	l.ctx = ctx
	g = testExporter(l)
	g.exportFile(pkg, file, source, maxCallSites)
	if g.err != nil || len(g.out.Types) != 0 || len(g.out.Symbols) != 0 || len(g.out.Sites) != 0 {
		t.Fatal("canceled context changed the existing empty traversal result")
	}
}

func TestClosureMappingRejectsGraphChanges(t *testing.T) {
	clone := func(value facts) facts {
		value.Types = slices.Clone(value.Types)
		value.Symbols = slices.Clone(value.Symbols)
		value.Sites = slices.Clone(value.Sites)
		return value
	}
	cycle := facts{Types: []typeFact{{ID: 1, Kind: "pointer", Elem: 2}, {ID: 2, Kind: "pointer", Elem: 1}}}
	self := facts{Types: []typeFact{{ID: 1, Kind: "pointer", Elem: 1}}}
	for _, test := range []struct {
		name        string
		left, right facts
	}{{"two-node-cycle-to-self", cycle, self}, {"self-to-two-node-cycle", self, cycle}} {
		t.Run(test.name, func(t *testing.T) {
			if err := newClosureMapping(&test.left, &test.right).typeRef(1, 1); err == nil {
				t.Fatal("cycle topology change accepted")
			}
		})
	}
	typesGraph := facts{Types: []typeFact{{ID: 1, Kind: "tuple", Args: []int{2, 3}},
		{ID: 2, Kind: "builtin", Name: "int"}, {ID: 3, Kind: "builtin", Name: "int"}}}
	for _, test := range []struct {
		name   string
		mutate func(*facts)
	}{
		{"merge-distinct-types", func(value *facts) { value.Types[0].Args = []int{2, 2} }},
		{"type-scalar", func(value *facts) { value.Types[1].Name = "string" }},
		{"missing-type", func(value *facts) { value.Types[0].Args = []int{2, 4} }},
		{"zero-type", func(value *facts) { value.Types[0].Args = []int{2, 0} }},
		{"nil-versus-empty", func(value *facts) { value.Types[1].Args = []int{} }},
	} {
		t.Run(test.name, func(t *testing.T) {
			changed := clone(typesGraph)
			test.mutate(&changed)
			if err := newClosureMapping(&typesGraph, &changed).typeRef(1, 1); err == nil {
				t.Fatal("type graph mutation accepted")
			}
		})
	}
	ordered := facts{Types: []typeFact{{ID: 1, Kind: "signature", Params: []int{2, 3}},
		{ID: 2, Kind: "builtin", Name: "int"}, {ID: 3, Kind: "builtin", Name: "string"}}}
	changed := clone(ordered)
	changed.Types[0].Params = []int{3, 2}
	if err := newClosureMapping(&ordered, &changed).typeRef(1, 1); err == nil {
		t.Fatal("ordered parameter change accepted")
	}
	members := facts{Types: []typeFact{{ID: 1, Kind: "struct", Fields: []memberFact{
		{Name: "First", Type: 2}, {Name: "Second", Type: 2}}}, {ID: 2, Kind: "builtin", Name: "int"}}}
	changed = clone(members)
	changed.Types[0].Fields = []memberFact{members.Types[0].Fields[1], members.Types[0].Fields[0]}
	if err := newClosureMapping(&members, &changed).typeRef(1, 1); err == nil {
		t.Fatal("ordered member change accepted")
	}
	symbols := facts{Symbols: []symbolFact{{ID: 1, Name: "same"}, {ID: 2, Name: "same"}}}
	mapping := newClosureMapping(&symbols, &symbols)
	if err := mapping.symbolRef(1, 1); err != nil {
		t.Fatal(err)
	}
	if err := mapping.symbolRef(2, 1); err == nil {
		t.Fatal("distinct symbols merged")
	}
	mapping = newClosureMapping(&symbols, &symbols)
	if err := mapping.symbolRef(1, 1); err != nil {
		t.Fatal(err)
	}
	if err := mapping.symbolRef(1, 2); err == nil {
		t.Fatal("one symbol split")
	}
	changed = clone(symbols)
	changed.Symbols[0].Name = "changed"
	if err := newClosureMapping(&symbols, &changed).symbolRef(1, 1); err == nil {
		t.Fatal("symbol scalar change accepted")
	}
	for _, mutate := range []func(*siteFact){
		func(site *siteFact) { site.Start++ },
		func(site *siteFact) { site.Dispatch = "interface" },
		func(site *siteFact) { site.TargetSymbol = 0 },
		func(site *siteFact) { site.TargetSymbol = 3 },
		func(site *siteFact) { site.HandlerSymbol = 3 },
	} {
		a := siteFact{Start: 1, End: 5, Dispatch: "static", TargetSymbol: 1}
		b := a
		mutate(&b)
		if err := newClosureMapping(&symbols, &symbols).site(a, b); err == nil {
			t.Fatal("site scalar, occurrence or reference change accepted")
		}
	}
}
