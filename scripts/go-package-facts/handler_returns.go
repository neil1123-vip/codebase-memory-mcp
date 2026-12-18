package main

import (
	"go/ast"
	"go/token"
	"go/types"
	"maps"
)

type handlerReturnProof struct {
	handler         types.Type
	interfaceMethod types.Object
	target          *types.Func
	returns         map[*types.Func]bool
}

func (l *loader) handlerReturnProof(pkg *checkedPackage) handlerReturnProof {
	standard := l.listed["net/http"]
	if pkg.Types == nil || pkg.Fact.IllTyped || len(pkg.Meta.CgoFiles) != 0 || standard == nil || !standard.Standard {
		return handlerReturnProof{}
	}
	for _, imported := range pkg.Types.Imports() {
		// Source-checked packages can yield internal declarations when the root contains GOROOT.
		if imported.Path() != "net/http" || l.pkgIDs[imported] != "" {
			continue
		}
		var admitted []*ast.File
		for _, file := range pkg.Files {
			if l.manifest[l.fset.PositionFor(file.Pos(), false).Filename] != nil {
				admitted = append(admitted, file)
			}
		}
		return summarizeHandlerReturns(imported, pkg.Types, pkg.Info, admitted)
	}
	return handlerReturnProof{}
}

func summarizeHandlerReturns(http, pkg *types.Package, info *types.Info, files []*ast.File) handlerReturnProof {
	if http == nil || !http.Complete() || http.Path() != "net/http" || http == pkg {
		return handlerReturnProof{}
	}
	handlerName, handlerOK := http.Scope().Lookup("Handler").(*types.TypeName)
	funcName, funcOK := http.Scope().Lookup("HandlerFunc").(*types.TypeName)
	if !handlerOK || !funcOK || !types.IsInterface(handlerName.Type()) {
		return handlerReturnProof{}
	}
	handler, handlerFunc := handlerName.Type(), funcName.Type()
	if _, ok := handlerFunc.Underlying().(*types.Signature); !ok {
		return handlerReturnProof{}
	}
	interfaceMethod, _, _ := types.LookupFieldOrMethod(handler, false, nil, "ServeHTTP")
	method, index, _ := types.LookupFieldOrMethod(handlerFunc, false, nil, "ServeHTTP")
	target, ok := method.(*types.Func)
	if !ok || interfaceMethod == nil || len(index) != 1 || target.Pkg() != http ||
		target.Signature().Recv() == nil || !types.Identical(target.Signature().Recv().Type(), handlerFunc) ||
		!types.Identical(target.Type(), interfaceMethod.Type()) || len(files) == 0 {
		return handlerReturnProof{}
	}

	concrete := make(map[*types.Func]bool)
	forwards := make(map[*types.Func]*types.Func)
	for _, file := range files {
		for _, decl := range file.Decls {
			fn, ok := decl.(*ast.FuncDecl)
			if !ok || fn.Body == nil {
				continue
			}
			obj, ok := info.Defs[fn.Name].(*types.Func)
			if !ok || obj.Pkg() != pkg {
				continue
			}
			sig := obj.Signature()
			if sig.Results().Len() != 1 || sig.Results().At(0).Name() != "" ||
				!types.Identical(sig.Results().At(0).Type(), handler) {
				continue
			}
			switch result := soleReturn(fn.Body).(type) {
			case *ast.CallExpr:
				if handlerFuncConversion(info, result, handlerFunc) {
					concrete[obj] = true
				} else if next := directCall(info, result); next != nil && next.Pkg() == pkg {
					forwards[obj] = next
				}
			case *ast.Ident:
				if assignedHandler(info, fn.Body.List, result, handler, handlerFunc) {
					concrete[obj] = true
				}
			}
		}
	}
	if len(concrete) == 0 {
		return handlerReturnProof{}
	}
	returns := maps.Clone(concrete)
	// shortcut: one same-package forwarder, extend only with cycle and import coverage proof.
	for obj, next := range forwards {
		if concrete[next] {
			returns[obj] = true
		}
	}
	return handlerReturnProof{handler, interfaceMethod, target, returns}
}

func (proof handlerReturnProof) method(info *types.Info, call *ast.CallExpr) *types.Func {
	fun, ok := ast.Unparen(call.Fun).(*ast.SelectorExpr)
	if !ok || proof.target == nil {
		return nil
	}
	selection := info.Selections[fun]
	if selection == nil || selection.Kind() != types.MethodVal || selection.Obj() != proof.interfaceMethod ||
		!types.Identical(selection.Recv(), proof.handler) {
		return nil
	}
	factory, ok := ast.Unparen(fun.X).(*ast.CallExpr)
	if !ok || !proof.returns[directCall(info, factory)] {
		return nil
	}
	return proof.target
}

func directCall(info *types.Info, call *ast.CallExpr) *types.Func {
	var obj types.Object
	switch fun := ast.Unparen(call.Fun).(type) {
	case *ast.Ident:
		obj = info.Uses[fun]
	case *ast.SelectorExpr:
		obj = info.Uses[fun.Sel]
		if selection := info.Selections[fun]; selection != nil {
			if selection.Kind() != types.MethodVal {
				return nil
			}
			obj = selection.Obj()
		}
	}
	fn, _ := obj.(*types.Func)
	if fn != nil {
		if recv := fn.Signature().Recv(); recv != nil && types.IsInterface(recv.Type()) {
			return nil
		}
	}
	return fn
}

func soleReturn(body *ast.BlockStmt) ast.Expr {
	if len(body.List) == 0 {
		return nil
	}
	last, ok := body.List[len(body.List)-1].(*ast.ReturnStmt)
	if !ok || len(last.Results) != 1 {
		return nil
	}
	valid := true
	ast.Inspect(body, func(node ast.Node) bool {
		switch node := node.(type) {
		case *ast.FuncLit:
			return false
		case *ast.DeferStmt:
			valid = false
		case *ast.ReturnStmt:
			valid = valid && node == last
		}
		return valid
	})
	if !valid {
		return nil
	}
	return ast.Unparen(last.Results[0])
}

func handlerFuncConversion(info *types.Info, expr ast.Expr, handlerFunc types.Type) bool {
	call, ok := ast.Unparen(expr).(*ast.CallExpr)
	if !ok || len(call.Args) != 1 || !info.Types[call.Fun].IsType() ||
		!types.Identical(info.TypeOf(call), handlerFunc) {
		return false
	}
	_, literal := ast.Unparen(call.Args[0]).(*ast.FuncLit)
	return literal || info.Types[call.Args[0]].IsNil()
}

func assignedHandler(info *types.Info, body []ast.Stmt, result *ast.Ident, handler, handlerFunc types.Type) bool {
	// shortcut: only declaration, assignment, and return; add value flow for other local shapes.
	if len(body) != 3 {
		return false
	}
	decl, declared := body[0].(*ast.DeclStmt)
	assign, assigned := body[1].(*ast.AssignStmt)
	if !declared || !assigned || assign.Tok != token.ASSIGN || len(assign.Lhs) != 1 || len(assign.Rhs) != 1 {
		return false
	}
	gen, ok := decl.Decl.(*ast.GenDecl)
	if !ok || gen.Tok != token.VAR || len(gen.Specs) != 1 {
		return false
	}
	spec := gen.Specs[0].(*ast.ValueSpec)
	if len(spec.Names) != 1 || len(spec.Values) != 0 {
		return false
	}
	local := info.Defs[spec.Names[0]]
	usesLocal := func(expr ast.Expr) bool {
		name, ok := ast.Unparen(expr).(*ast.Ident)
		return ok && info.Uses[name] == local
	}
	if local == nil || !types.Identical(local.Type(), handler) || !usesLocal(assign.Lhs[0]) ||
		!usesLocal(result) || !handlerFuncConversion(info, assign.Rhs[0], handlerFunc) {
		return false
	}

	stable := true
	ast.Inspect(assign.Rhs[0], func(node ast.Node) bool {
		switch node := node.(type) {
		case *ast.UnaryExpr:
			stable = stable && !(node.Op == token.AND && usesLocal(node.X))
		case *ast.AssignStmt:
			for _, lhs := range node.Lhs {
				stable = stable && !usesLocal(lhs)
			}
		case *ast.RangeStmt:
			stable = stable && !usesLocal(node.Key) && !usesLocal(node.Value)
		}
		return stable
	})
	return stable
}
