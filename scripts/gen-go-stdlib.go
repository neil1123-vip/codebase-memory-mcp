//go:build ignore

// Generate the bundled Go declaration snapshot without third-party modules.
//
// Run from the repository root:
//
//	go run scripts/gen-go-stdlib.go
//	go run scripts/gen-go-stdlib.go -check
//
// Use the recorded Go version to reproduce the checked-in snapshot. The target
// context is explicit and does not depend on the generator's host platform.
package main

import (
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"go/importer"
	"go/token"
	"go/types"
	"io"
	"os"
	"os/exec"
	"runtime"
	"sort"
	"strconv"
	"strings"
)

var packages = []string{
	"bufio", "bytes", "context", "crypto", "database/sql", "encoding",
	"encoding/csv", "encoding/json", "encoding/xml", "errors", "fmt", "hash",
	"io", "io/fs", "log", "log/slog", "math", "mime", "net", "net/http",
	"net/http/httptest", "net/url", "os", "os/exec", "path", "path/filepath",
	"regexp", "sort", "strconv", "strings", "sync", "sync/atomic", "testing",
	"text/template", "time", "unicode",
	"encoding/binary", "image",
}

type generator struct {
	ids      map[types.Type]int
	queued   map[string]bool
	pending  []*types.TypeName
	nodes    []string
	typeRows []string
	funcRows []string
	varRows  []string
}

func cstr(s string) string { return strconv.QuoteToASCII(s) }

func (g *generator) enqueueType(obj *types.TypeName) {
	qn := objectQN(obj)
	if !g.queued[qn] {
		g.queued[qn] = true
		g.pending = append(g.pending, obj)
	}
}

func objectQN(obj types.Object) string {
	if obj.Pkg() == nil {
		return "builtin." + obj.Name()
	}
	return obj.Pkg().Path() + "." + obj.Name()
}

func stringsC(values []string) string {
	if len(values) == 0 {
		return "NULL"
	}
	quoted := make([]string, len(values)+1)
	for i, value := range values {
		quoted[i] = cstr(value)
	}
	quoted[len(values)] = "NULL"
	return "(const char*[]){" + strings.Join(quoted, ", ") + "}"
}

func (g *generator) refsC(values []types.Type) string {
	if len(values) == 0 {
		return "NULL"
	}
	refs := make([]string, len(values)+1)
	for i, value := range values {
		refs[i] = g.ref(value)
	}
	refs[len(values)] = "NULL"
	return "(const CBMType*[]){" + strings.Join(refs, ", ") + "}"
}

func tupleTypes(tuple *types.Tuple) []types.Type {
	result := make([]types.Type, tuple.Len())
	for i := range result {
		result[i] = tuple.At(i).Type()
	}
	return result
}

func (g *generator) ref(t types.Type) string {
	// Alias records retain identity; signatures use the canonical target.
	if alias, ok := t.(*types.Alias); ok {
		return g.ref(types.Unalias(alias))
	}
	if id, ok := g.ids[t]; ok {
		return fmt.Sprintf("&go_stdlib_types[%d]", id)
	}
	id := len(g.nodes)
	g.ids[t] = id
	g.nodes = append(g.nodes, "")
	node := ".kind = CBM_TYPE_UNKNOWN"
	switch t := t.(type) {
	case *types.Basic:
		if t.Kind() != types.Invalid {
			node = ".kind = CBM_TYPE_BUILTIN, .data.builtin.name = " + cstr(t.Name())
		}
	case *types.Named:
		g.enqueueType(t.Origin().Obj())
		qn := objectQN(t.Obj())
		if args := t.TypeArgs(); args.Len() > 0 {
			values := make([]types.Type, args.Len())
			for i := range values {
				values[i] = args.At(i)
			}
			node = fmt.Sprintf(".kind = CBM_TYPE_TEMPLATE, .data.template_type = "+
				"{.template_name = %s, .template_args = %s, .arg_count = %d}",
				cstr(qn), g.refsC(values), len(values))
		} else {
			node = ".kind = CBM_TYPE_NAMED, .data.named.qualified_name = " + cstr(qn)
		}
	case *types.Pointer:
		node = ".kind = CBM_TYPE_POINTER, .data.pointer.elem = " + g.ref(t.Elem())
	case *types.Slice:
		node = ".kind = CBM_TYPE_SLICE, .data.slice.elem = " + g.ref(t.Elem())
	case *types.Array:
		// The resolver uses the same element container for arrays and slices.
		node = ".kind = CBM_TYPE_SLICE, .data.slice.elem = " + g.ref(t.Elem())
	case *types.Map:
		node = ".kind = CBM_TYPE_MAP, .data.map = {.key = " + g.ref(t.Key()) +
			", .value = " + g.ref(t.Elem()) + "}"
	case *types.Chan:
		direction := 0
		if t.Dir() == types.SendOnly {
			direction = 1
		} else if t.Dir() == types.RecvOnly {
			direction = 2
		}
		node = fmt.Sprintf(".kind = CBM_TYPE_CHANNEL, .data.channel = "+
			"{.elem = %s, .direction = %d}", g.ref(t.Elem()), direction)
	case *types.Signature:
		names := make([]string, t.Params().Len())
		for i := range names {
			names[i] = t.Params().At(i).Name()
		}
		node = ".kind = CBM_TYPE_FUNC, .data.func = {.param_names = " + stringsC(names) +
			", .param_types = " + g.refsC(tupleTypes(t.Params())) +
			", .return_types = " + g.refsC(tupleTypes(t.Results())) + "}"
	case *types.Interface:
		t.Complete()
		names := make([]string, t.NumMethods())
		signatures := make([]types.Type, t.NumMethods())
		for i := range names {
			names[i] = t.Method(i).Name()
			signatures[i] = t.Method(i).Type()
		}
		node = ".kind = CBM_TYPE_INTERFACE, .data.interface_type = {.method_names = " +
			stringsC(names) + ", .method_sigs = " + g.refsC(signatures) + "}"
	case *types.Struct:
		names, fields, embeds := structFields(t)
		node = ".kind = CBM_TYPE_STRUCT, .data.struct_type = {.field_names = " +
			stringsC(names) + ", .field_types = " + g.refsC(fields) +
			", .embedded_types = " + g.refsC(embeds) + "}"
	case *types.TypeParam:
		node = ".kind = CBM_TYPE_TYPE_PARAM, .data.type_param.name = " + cstr(t.Obj().Name())
	case *types.Tuple:
		node = fmt.Sprintf(".kind = CBM_TYPE_TUPLE, .data.tuple = {.elems = %s, .count = %d}",
			g.refsC(tupleTypes(t)), t.Len())
	case *types.Union:
		values := make([]types.Type, t.Len())
		for i := range values {
			values[i] = t.Term(i).Type()
		}
		node = fmt.Sprintf(".kind = CBM_TYPE_UNION, .data.union_type = {.members = %s, .count = %d}",
			g.refsC(values), len(values))
	default:
		panic(fmt.Sprintf("unsupported Go type %T", t))
	}
	g.nodes[id] = "{ " + node + " }"
	return fmt.Sprintf("&go_stdlib_types[%d]", id)
}

func structFields(t *types.Struct) (names []string, fields, embeds []types.Type) {
	for i := 0; i < t.NumFields(); i++ {
		field := t.Field(i)
		if field.Exported() {
			names = append(names, field.Name())
			fields = append(fields, field.Type())
		}
		if field.Embedded() {
			embeds = append(embeds, field.Type())
		}
	}
	return
}

func typeParams(params *types.TypeParamList) []string {
	names := make([]string, params.Len())
	for i := range names {
		names[i] = params.At(i).Obj().Name()
	}
	return names
}

func (g *generator) addFunc(fn *types.Func, receiver string) {
	sig := fn.Type().(*types.Signature)
	qn := objectQN(fn)
	if receiver != "" {
		qn = receiver + "." + fn.Name()
	}
	min := sig.Params().Len()
	if sig.Variadic() {
		min--
	}
	row := fmt.Sprintf("{.qualified_name = %s, .short_name = %s, .signature = %s, "+
		".min_params = %d, .type_param_names = %s",
		cstr(qn), cstr(fn.Name()), g.ref(sig), min, stringsC(typeParams(sig.TypeParams())))
	if receiver != "" {
		row += ", .receiver_type = " + cstr(receiver)
	}
	g.funcRows = append(g.funcRows, row+"}")
}

func (g *generator) addType(obj *types.TypeName) {
	qn := objectQN(obj)
	row := "{.qualified_name = " + cstr(qn) + ", .short_name = " + cstr(obj.Name())
	t := types.Unalias(obj.Type())
	alias, isAlias := obj.Type().(*types.Alias)
	if isAlias {
		target := types.Unalias(alias)
		if named, ok := target.(*types.Named); ok {
			row += ", .alias_of = " + cstr(objectQN(named.Obj()))
			g.enqueueType(named.Origin().Obj())
		}
	}
	if named, ok := t.(*types.Named); ok {
		row += ", .type_param_names = " + stringsC(typeParams(named.TypeParams()))
		if _, isInterface := named.Underlying().(*types.Interface); !isAlias && !isInterface {
			for i := 0; i < named.NumMethods(); i++ {
				if fn := named.Method(i); fn.Exported() {
					g.addFunc(fn, qn)
				}
			}
		}
	}
	switch underlying := t.Underlying().(type) {
	case *types.Struct:
		names, fields, embeds := structFields(underlying)
		row += ", .field_names = " + stringsC(names) + ", .field_types = " + g.refsC(fields)
		embedQNs := make([]string, 0, len(embeds))
		for _, embed := range embeds {
			embed = types.Unalias(embed)
			if ptr, ok := embed.(*types.Pointer); ok {
				embed = ptr.Elem()
			}
			if named, ok := types.Unalias(embed).(*types.Named); ok {
				embedQNs = append(embedQNs, objectQN(named.Obj()))
				g.enqueueType(named.Origin().Obj())
			}
		}
		row += ", .embedded_types = " + stringsC(embedQNs)
	case *types.Interface:
		underlying.Complete()
		names := make([]string, 0, underlying.NumMethods())
		for i := 0; i < underlying.NumMethods(); i++ {
			fn := underlying.Method(i)
			if fn.Exported() {
				names = append(names, fn.Name())
				if !isAlias {
					g.addFunc(fn, qn)
				}
			}
		}
		row += ", .is_interface = true, .method_names = " + stringsC(names)
	}
	g.typeRows = append(g.typeRows, row+"}")
}

func replaceEnv(env []string, key, value string) []string {
	result := make([]string, 0, len(env)+1)
	for _, entry := range env {
		if !strings.HasPrefix(strings.ToUpper(entry), strings.ToUpper(key)+"=") {
			result = append(result, entry)
		}
	}
	return append(result, key+"="+value)
}

func generate(goCommand, goos, goarch string) ([]byte, error) {
	env := os.Environ()
	for key, value := range map[string]string{
		"GOOS": goos, "GOARCH": goarch, "CGO_ENABLED": "0", "GOTOOLCHAIN": "local",
		"GOWORK": "off", "GOFLAGS": "", "GOEXPERIMENT": "", "GOPROXY": "off", "GOSUMDB": "off",
	} {
		env = replaceEnv(env, key, value)
	}
	versionCmd := exec.Command(goCommand, "env", "GOVERSION")
	versionCmd.Env = env
	version, err := versionCmd.Output()
	if err != nil {
		return nil, fmt.Errorf("Go toolchain version: %w", err)
	}
	if strings.TrimSpace(string(version)) != runtime.Version() {
		return nil, fmt.Errorf("generator %s and export toolchain %s must match",
			runtime.Version(), strings.TrimSpace(string(version)))
	}
	// go list builds stdlib export data for the recorded context. A single
	// importer reuses the same type identities across the selected packages.
	args := append([]string{"list", "-deps", "-export", "-json"}, packages...)
	cmd := exec.Command(goCommand, args...)
	cmd.Env = env
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	listed, err := cmd.Output()
	if err != nil {
		return nil, fmt.Errorf("stdlib export: %w\n%s", err, stderr.String())
	}
	exports := make(map[string]string)
	decoder := json.NewDecoder(bytes.NewReader(listed))
	for {
		var pkg struct{ ImportPath, Export string }
		if err := decoder.Decode(&pkg); err == io.EOF {
			break
		} else if err != nil {
			return nil, err
		}
		exports[pkg.ImportPath] = pkg.Export
	}
	lookup := func(path string) (io.ReadCloser, error) {
		export := exports[path]
		if export == "" {
			return nil, fmt.Errorf("missing export data for %s", path)
		}
		return os.Open(export)
	}
	imp := importer.ForCompiler(token.NewFileSet(), "gc", lookup)
	g := generator{ids: make(map[types.Type]int), queued: make(map[string]bool)}
	var globals []*types.Var
	g.enqueueType(types.Universe.Lookup("error").(*types.TypeName))
	for _, path := range packages {
		pkg, err := imp.Import(path)
		if err != nil {
			return nil, fmt.Errorf("import %s: %w", path, err)
		}
		for _, name := range pkg.Scope().Names() {
			obj := pkg.Scope().Lookup(name)
			if !obj.Exported() {
				continue
			}
			switch obj := obj.(type) {
			case *types.TypeName:
				g.enqueueType(obj)
			case *types.Func:
				g.addFunc(obj, "")
			case *types.Var:
				globals = append(globals, obj)
			}
		}
	}
	for _, obj := range globals {
		g.varRows = append(g.varRows, fmt.Sprintf("{%s, %s}", cstr(objectQN(obj)), g.ref(obj.Type())))
	}
	for i := 0; i < len(g.pending); i++ {
		g.addType(g.pending[i])
	}
	sort.Strings(g.typeRows)
	sort.Strings(g.funcRows)
	sort.Strings(g.varRows)
	var out bytes.Buffer
	fmt.Fprintln(&out, "// AUTO-GENERATED by scripts/gen-go-stdlib.go; DO NOT EDIT.")
	fmt.Fprintf(&out, "// Schema 1; toolchain %s; target %s/%s; CGO_ENABLED=0; default experiments.\n",
		runtime.Version(), goos, goarch)
	fmt.Fprintln(&out, "// Arrays retain their element type; signatures omit array lengths and variadic spelling.")
	fmt.Fprintln(&out, "// Generic instances retain arguments; runtime callback identities are not declaration facts.")
	fmt.Fprintf(&out, "// %d functions, %d types; %d package roots plus reachable types and builtin.error.\n\n",
		len(g.funcRows), len(g.typeRows), len(packages))
	fmt.Fprint(&out, "#include \"../go_lsp.h\"\n#include <stdlib.h>\n#include <string.h>\n\n")
	fmt.Fprintf(&out, "static const CBMType go_stdlib_types[%d];\n", len(g.nodes))
	fmt.Fprintf(&out, "static const CBMType go_stdlib_types[%d] = {\n", len(g.nodes))
	for _, row := range g.nodes {
		fmt.Fprintf(&out, "    %s,\n", row)
	}
	fmt.Fprintln(&out, "};\n\nstatic const CBMRegisteredType go_stdlib_decl_types[] = {")
	for _, row := range g.typeRows {
		fmt.Fprintf(&out, "    %s,\n", row)
	}
	fmt.Fprintln(&out, "};\n\nstatic const CBMRegisteredFunc go_stdlib_decl_funcs[] = {")
	for _, row := range g.funcRows {
		fmt.Fprintf(&out, "    %s,\n", row)
	}
	fmt.Fprintln(&out, "};\n\nstatic const struct go_stdlib_var {")
	fmt.Fprintln(&out, "    const char *qualified_name;")
	fmt.Fprintln(&out, "    const CBMType *type;")
	fmt.Fprintln(&out, "} go_stdlib_vars[] = {")
	for _, row := range g.varRows {
		fmt.Fprintf(&out, "    %s,\n", row)
	}
	fmt.Fprintln(&out, `};

static int go_stdlib_var_compare(const void *key, const void *row) {
    return strcmp(key, ((const struct go_stdlib_var *)row)->qualified_name);
}

const CBMType *cbm_go_stdlib_variable_type(const char *qualified_name) {
    const struct go_stdlib_var *row = bsearch(qualified_name, go_stdlib_vars,
        sizeof(go_stdlib_vars) / sizeof(go_stdlib_vars[0]), sizeof(go_stdlib_vars[0]),
        go_stdlib_var_compare);
    return row ? row->type : NULL;
}

void cbm_go_stdlib_register(CBMTypeRegistry* reg, CBMArena* arena) {`)
	fmt.Fprintln(&out, "    (void)arena;")
	fmt.Fprintln(&out, "    for (size_t i = 0; i < sizeof(go_stdlib_decl_types) / sizeof(go_stdlib_decl_types[0]); i++)")
	fmt.Fprintln(&out, "        cbm_registry_add_type(reg, go_stdlib_decl_types[i]);")
	fmt.Fprintln(&out, "    for (size_t i = 0; i < sizeof(go_stdlib_decl_funcs) / sizeof(go_stdlib_decl_funcs[0]); i++)")
	fmt.Fprintln(&out, "        cbm_registry_add_func(reg, go_stdlib_decl_funcs[i]);")
	fmt.Fprintln(&out, "}")
	return out.Bytes(), nil
}

func main() {
	output := flag.String("output", "internal/cbm/lsp/generated/go_stdlib_data.c", "output C snapshot")
	goCommand := flag.String("go", "go", "Go command for export-data generation")
	goos := flag.String("goos", "linux", "snapshot target GOOS")
	goarch := flag.String("goarch", "amd64", "snapshot target GOARCH")
	check := flag.Bool("check", false, "verify the snapshot without writing it")
	flag.Parse()
	data, err := generate(*goCommand, *goos, *goarch)
	if err == nil && *check {
		var old []byte
		old, err = os.ReadFile(*output)
		if err == nil && !bytes.Equal(old, data) {
			err = fmt.Errorf("%s differs from generated declarations", *output)
		}
	} else if err == nil {
		err = os.WriteFile(*output, data, 0644)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	fmt.Printf("Go stdlib snapshot verified: %s (%d bytes)\n", *output, len(data))
}
