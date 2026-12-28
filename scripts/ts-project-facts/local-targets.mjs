function forwardedCallbacks(ts, checker, source, calls, check) {
  if (!source.fileName.endsWith('.cjs') || Buffer.byteLength(source.text) > 16384) return [];
  const registrations = calls.filter(call => ts.isCallExpression(call.parent) && call.parent.arguments[1] === call &&
    ts.isPropertyAccessExpression(call.parent.expression) && call.parent.expression.name.text === 'route');
  if (!registrations.length) return [];
  const identifiers = new Map();
  const scan = node => {
    check();
    if (ts.isIdentifier(node) && !(node.parent.name === node &&
        (ts.isPropertyAccessExpression(node.parent) || ts.isPropertyAssignment(node.parent)))) {
      if (!identifiers.has(node.text)) identifiers.set(node.text, []);
      identifiers.get(node.text).push(node);
    }
    ts.forEachChild(node, scan);
  };
  scan(source);
  if (identifiers.has('eval') || identifiers.has('arguments')) return [];
  const refs = node => identifiers.get(node.text).filter(reference => reference !== node);
  const symbol = node => checker.getSymbolAtLocation(node);
  const stable = node => symbol(node)?.valueDeclaration === node.parent && symbol(node).declarations?.length === 1;
  const direct = node => ts.isIdentifier(node) && ts.isCallExpression(node.parent) && node.parent.expression === node &&
    !node.parent.questionDotToken && !node.parent.arguments.some(ts.isSpreadElement);
  const parameters = owner => owner.parameters.every(param => ts.isIdentifier(param.name) &&
    !param.initializer && !param.dotDotDotToken && stable(param.name));
  const contains = (scope, node) => node.pos >= scope.pos && node.end <= scope.end;
  const owner = node => {
    for (let parent = node.parent; parent; parent = parent.parent) if (ts.isFunctionLike(parent)) return parent;
  };
  const declaredIn = (call, suffix, parentName) => {
    const decl = checker.getResolvedSignature(call)?.getDeclaration();
    return decl?.getSourceFile().fileName.replaceAll('\\', '/').endsWith(suffix) &&
      (!parentName || decl.parent.name?.text === parentName);
  };
  const result = [];
  for (const call of registrations) {
    check();
    const registration = call.parent;
    const awaited = registration.parent, statement = awaited.parent;
    if (registration.questionDotToken || registration.expression.questionDotToken || registration.arguments.length !== 2 ||
        registration.arguments.some(ts.isSpreadElement) || !ts.isAwaitExpression(awaited) || !ts.isExpressionStatement(statement)) continue;
    const test = statement.parent.parent;
    if (!test || !ts.isArrowFunction(test) || test.body !== statement.parent || !ts.isCallExpression(test.parent) ||
        test.parent.arguments.length !== 2 || !direct(test.parent.expression) ||
        test.parent.arguments[1] !== test || owner(test.parent)) continue;
    const testDeclarations = symbol(test.parent.expression)?.declarations;
    const testBinding = testDeclarations?.length === 1 ? testDeclarations[0] : undefined;
    if (!testBinding || !ts.isBindingElement(testBinding) || !ts.isIdentifier(testBinding.name) ||
        testBinding.name.text !== 'test' || testBinding.propertyName || testBinding.initializer || testBinding.dotDotDotToken ||
        !ts.isObjectBindingPattern(testBinding.parent) || testBinding.parent.elements.length !== 1 ||
        !ts.isVariableDeclaration(testBinding.parent.parent) || !(testBinding.parent.parent.parent.flags & ts.NodeFlags.Const) ||
        testBinding.parent.parent.parent.parent.parent !== source) continue;
    const loader = testBinding.parent.parent.initializer;
    if (!loader || !ts.isCallExpression(loader) ||
        !direct(loader.expression) || loader.expression.text !== 'require' || loader.arguments.length !== 1 ||
        !ts.isStringLiteral(loader.arguments[0]) || loader.arguments[0].text !== 'node:test' ||
        refs(testBinding.name).length !== 1 || refs(testBinding.name)[0] !== test.parent.expression ||
        refs(loader.expression).some(reference => !direct(reference))) continue;
    const factory = symbol(call.expression)?.valueDeclaration;
    if (!direct(call.expression) || !factory || !ts.isFunctionDeclaration(factory) || !factory.name || !stable(factory.name) ||
        !factory.body || factory.parent !== source || factory.asteriskToken || factory.modifiers?.length ||
        !parameters(factory) || call.arguments.length !== factory.parameters.length ||
        refs(factory.name).length !== 1 || refs(factory.name)[0] !== call.expression) continue;
    const returns = factory.body.statements.filter(ts.isReturnStatement);
    const handler = returns[0]?.expression;
    if (returns.length !== 1 || !handler || !ts.isArrowFunction(handler) || !ts.isBlock(handler.body)) continue;
    const forwardedTargets = [];
    for (const [factorySlot, consumer] of call.arguments.entries()) {
      if (!ts.isArrowFunction(consumer) || !ts.isBlock(consumer.body) || !parameters(consumer) ||
          !consumer.getChildren(source).some(node => node.kind === ts.SyntaxKind.OpenParenToken)) continue;
      const forwarded = factory.parameters[factorySlot].name;
      const transferUses = refs(forwarded).filter(reference => contains(factory, reference));
      if (transferUses.length !== 1 || !direct(transferUses[0]) || symbol(transferUses[0]) !== symbol(forwarded) ||
          owner(transferUses[0]) !== handler) continue;
      const transfer = transferUses[0].parent;
      if (transfer.arguments.length !== consumer.parameters.length) continue;
      for (const [targetSlot, argument] of transfer.arguments.entries()) {
        if (!ts.isIdentifier(argument)) continue;
        const decl = symbol(argument)?.valueDeclaration;
        if (!decl || !ts.isVariableDeclaration(decl) || !ts.isIdentifier(decl.name) || !stable(decl.name) ||
            !(decl.parent.flags & ts.NodeFlags.Const) || decl.parent.parent.parent !== handler.body ||
            !decl.initializer || !ts.isArrowFunction(decl.initializer) || decl.end >= transfer.getStart(source)) continue;
        const uses = refs(decl.name).filter(reference => contains(handler.body, reference));
        if (uses.some(reference => reference !== argument && !direct(reference))) continue;
        const parameter = consumer.parameters[targetSlot].name;
        if (parameter.text !== decl.name.text) continue;
        const callees = refs(parameter).filter(reference => contains(consumer, reference));
        if (!callees.length || result.length + forwardedTargets.length + callees.length > 16 ||
            callees.some(reference => !direct(reference) || symbol(reference) !== symbol(parameter) || owner(reference) !== consumer)) continue;
        for (const reference of callees) forwardedTargets.push({call: reference.parent, decl, scope: handler.body,
          forwarding: {factory, transfer, factorySlot, targetSlot}});
      }
    }
    // Resolve signatures only when a closed forwarding path can produce a fact.
    if (forwardedTargets.length && declaredIn(test.parent, '/@types/node/test.d.ts') &&
        declaredIn(registration, '/playwright-core/types/types.d.ts', 'Page')) result.push(...forwardedTargets);
  }
  return result;
}

function deferredPromiseParameter(ts, program, checker, source, call, receiver, check) {
  if (!ts.isIdentifier(receiver) || call.arguments.length !== 1) return;
  const symbol = node => checker.getSymbolAtLocation(node);
  const parameter = symbol(receiver)?.valueDeclaration;
  if (!parameter || !ts.isParameter(parameter) || !ts.isIdentifier(parameter.name)) return;
  const factory = parameter.parent;
  if (!ts.isFunctionDeclaration(factory) || factory.parent !== source || !factory.name || !factory.body ||
      factory.modifiers?.length || factory.asteriskToken || factory.parameters.some(param =>
        !ts.isIdentifier(param.name) || param.initializer || param.dotDotDotToken)) return;
  const factorySlot = factory.parameters.indexOf(parameter);
  const returned = factory.body.statements.filter(ts.isReturnStatement);
  const handler = returned[0]?.expression;
  if (returned.length !== 1 || !handler || !ts.isArrowFunction(handler)) return;
  const owner = node => {
    for (let parent = node.parent; parent; parent = parent.parent) if (ts.isFunctionLike(parent)) return parent;
  };
  if (owner(call) !== handler) return;

  const references = [];
  const visit = node => {
    check();
    if (ts.isIdentifier(node) && !(node.parent.name === node &&
        (ts.isPropertyAccessExpression(node.parent) || ts.isPropertyAssignment(node.parent)))) references.push(node);
    ts.forEachChild(node, visit);
  };
  visit(source);
  const named = node => references.filter(ref => ref !== node && ref.text === node.text);
  if (named(parameter.name).some(ref => ref !== receiver && ref.pos >= factory.pos && ref.end <= factory.end)) return;
  const direct = node => ts.isCallExpression(node.parent) && node.parent.expression === node &&
    !node.parent.questionDotToken && !node.parent.arguments.some(ts.isSpreadElement);
  const factoryCalls = named(factory.name);
  if (!factoryCalls.length || factoryCalls.length > 8) return;
  const declarations = [];
  for (const use of factoryCalls) {
    check();
    if (!direct(use) || symbol(use) !== symbol(factory.name) || use.parent.arguments.length !== factory.parameters.length) return;
    const invocation = use.parent, route = invocation.parent;
    if (!ts.isCallExpression(route) || route.arguments.length !== 2 || route.arguments[1] !== invocation ||
        route.questionDotToken || route.arguments.some(ts.isSpreadElement) || !ts.isPropertyAccessExpression(route.expression) ||
        route.expression.name.text !== 'route' || route.expression.questionDotToken || !ts.isAwaitExpression(route.parent) ||
        !ts.isExpressionStatement(route.parent.parent)) return;
    const routeDecl = checker.getResolvedSignature(route)?.getDeclaration();
    const test = owner(route), run = test?.parent;
    if (!test || !ts.isArrowFunction(test) || test.body !== route.parent.parent.parent || !run ||
        !ts.isCallExpression(run) || run.arguments.length !== 2 || run.arguments[1] !== test || owner(run) ||
        !ts.isIdentifier(run.expression) || run.expression.text !== 'test' || !direct(run.expression)) return;
    const testDecl = checker.getResolvedSignature(run)?.getDeclaration();
    const testBinding = symbol(run.expression)?.declarations?.[0];
    if (routeDecl?.parent.name?.text !== 'Page' || !/[\\/]playwright-core[\\/]types[\\/]types\.d\.ts$/.test(routeDecl.getSourceFile().fileName) ||
        !testDecl || !/[\\/]@types[\\/]node[\\/]test\.d\.ts$/.test(testDecl.getSourceFile().fileName) ||
        !testBinding || !ts.isBindingElement(testBinding) || !ts.isObjectBindingPattern(testBinding.parent)) return;
    const testImport = testBinding.parent.parent, loader = testImport.initializer;
    if (!ts.isVariableDeclaration(testImport) || !(testImport.parent.flags & ts.NodeFlags.Const) ||
        testImport.parent.parent.parent !== source || testBinding.parent.elements.length !== 1 || testBinding.initializer ||
        testBinding.propertyName || !loader || !ts.isCallExpression(loader) || !ts.isIdentifier(loader.expression) ||
        loader.expression.text !== 'require' || loader.arguments.length !== 1 || !ts.isStringLiteral(loader.arguments[0]) ||
        loader.arguments[0].text !== 'node:test' || named(loader.expression).some(ref => !direct(ref)) ||
        named(testBinding.name).some(ref => !direct(ref))) return;

    const input = invocation.arguments[factorySlot];
    const fresh = ts.isNewExpression(input) && ts.isIdentifier(input.expression) && input.expression.text === 'Promise' &&
      input.arguments?.length === 1 && ts.isArrowFunction(input.arguments[0]);
    const resolved = ts.isCallExpression(input) && ts.isPropertyAccessExpression(input.expression) && !input.questionDotToken &&
      !input.expression.questionDotToken && ts.isIdentifier(input.expression.expression) && input.expression.expression.text === 'Promise' &&
      input.expression.name.text === 'resolve' && !input.arguments.length;
    if (!fresh && !resolved) return;
    const construct = checker.getResolvedSignature(input)?.getDeclaration()?.getSourceFile();
    const then = checker.getPropertyOfType(checker.getTypeAtLocation(input), 'then')?.declarations?.[0]?.getSourceFile();
    if (!construct || !then || !program.isSourceFileDefaultLibrary(construct) || !program.isSourceFileDefaultLibrary(then) ||
        !/[\\/]lib\.es2015\.promise\.d\.ts$/.test(construct.fileName) || !/[\\/]lib\.es5\.d\.ts$/.test(then.fileName)) return;
    const inputs = [then, construct, routeDecl.getSourceFile(), testDecl.getSourceFile()];
    if (!declarations.length) declarations.push(...inputs);
    else if (inputs.some((file, index) => file !== declarations[index])) return;
  }
  return {kind: 'promise_parameter', declarations, factorySlot};
}

function deferredCallback(ts, program, checker, source, arrow, check) {
  const wrapper = arrow.parent;
  if (!source.fileName.endsWith('.cjs') || Buffer.byteLength(source.text) > 16384 ||
      !ts.isArrowFunction(arrow) || !ts.isCallExpression(wrapper) || wrapper.arguments[0] !== arrow ||
      wrapper.questionDotToken || wrapper.arguments.some(ts.isSpreadElement)) return;
  const callee = wrapper.expression;
  let proof;
  const signature = checker.getResolvedSignature(wrapper)?.getDeclaration();
  if (ts.isIdentifier(callee) && callee.text === 'setTimeout') {
    const declaration = signature?.getSourceFile();
    if (!declaration || !program.isSourceFileFromExternalLibrary(declaration) ||
        !/[\\/]@types[\\/]node[\\/](?:web-globals[\\/])?timers\.d\.ts$/.test(declaration.fileName)) return;
    proof = {kind: 'timer', declarations: [declaration]};
  } else {
    if (!ts.isPropertyAccessExpression(callee) || callee.questionDotToken || callee.name.text !== 'then') return;
    if (ts.isIdentifier(callee.expression)) {
      proof = deferredPromiseParameter(ts, program, checker, source, wrapper, callee.expression, check);
      if (!proof) return;
    } else {
      if (!ts.isNewExpression(callee.expression) || !ts.isIdentifier(callee.expression.expression) ||
          callee.expression.expression.text !== 'Promise' || callee.expression.arguments?.some(ts.isSpreadElement)) return;
      const then = signature?.getSourceFile();
      const construct = checker.getResolvedSignature(callee.expression)?.getDeclaration()?.getSourceFile();
      if (!then || !construct || signature.parent.name?.text !== 'Promise' ||
          !program.isSourceFileDefaultLibrary(then) || !program.isSourceFileDefaultLibrary(construct) ||
          !/[\\/]lib\.es5\.d\.ts$/.test(then.fileName) || !/[\\/]lib\.es2015\.promise\.d\.ts$/.test(construct.fileName)) return;
      proof = {kind: 'promise', declarations: [then, construct]};
    }
  }
  const parameter = proof.kind === 'promise_parameter';
  const guarded = node => {
    check();
    if (node.kind === ts.SyntaxKind.ThisKeyword) return false;
    if (parameter && ts.isElementAccessExpression(node) && ts.isStringLiteralLike(node.argumentExpression) &&
        ['__proto__', 'prototype', 'constructor'].includes(node.argumentExpression.text)) return false;
    if (ts.isIdentifier(node)) {
      const parent = node.parent;
      if (['arguments', 'eval', 'Function', 'globalThis', 'global', 'self', 'constructor', '__proto__',
        'getPrototypeOf', 'setPrototypeOf', 'defineProperty', 'defineProperties', 'Reflect'].includes(node.text)) return false;
      if (parameter && ['Object', 'Proxy'].includes(node.text)) return false;
      if (node.text === 'setTimeout' && (!ts.isCallExpression(parent) || parent.expression !== node ||
          parent.questionDotToken || parent.arguments.some(ts.isSpreadElement))) return false;
      if (node.text === 'Promise' && (!ts.isNewExpression(parent) || parent.expression !== node) &&
          (!parameter || !ts.isPropertyAccessExpression(parent) || parent.expression !== node || parent.name.text !== 'resolve' ||
           parent.questionDotToken || !ts.isCallExpression(parent.parent) || parent.parent.expression !== parent ||
           parent.parent.questionDotToken || parent.parent.arguments.length)) return false;
      if (node.text === 'then') {
        const call = parent.parent;
        if (!ts.isPropertyAccessExpression(parent) || parent.name !== node || !ts.isCallExpression(call) ||
            call.expression !== parent) return false;
      }
    }
    return !ts.forEachChild(node, child => !guarded(child));
  };
  return guarded(source) ? proof : undefined;
}

export function collectLocalTargets(ts, program, sources, check, proofIndex = false) {
  check();
  const checker = program.getTypeChecker();
  const result = {sources: [], callCount: 0};
  const seen = new Set();
  const bindingKinds = new Set([
    ts.SyntaxKind.VariableDeclaration, ts.SyntaxKind.Parameter, ts.SyntaxKind.BindingElement,
    ts.SyntaxKind.FunctionDeclaration, ts.SyntaxKind.FunctionExpression,
    ts.SyntaxKind.ClassDeclaration, ts.SyntaxKind.ClassExpression,
    ts.SyntaxKind.InterfaceDeclaration, ts.SyntaxKind.TypeAliasDeclaration,
    ts.SyntaxKind.TypeParameter, ts.SyntaxKind.EnumDeclaration, ts.SyntaxKind.ModuleDeclaration,
    ts.SyntaxKind.ImportClause, ts.SyntaxKind.NamespaceImport, ts.SyntaxKind.ImportSpecifier,
    ts.SyntaxKind.ImportEqualsDeclaration,
  ]);
  const ambient = node => !!(node.flags & ts.NodeFlags.Ambient) ||
    !!node.modifiers?.some(item => item.kind === ts.SyntaxKind.DeclareKeyword ||
      item.kind === ts.SyntaxKind.AbstractKeyword);
  const blockedContext = node => ambient(node) || ts.isTypeNode(node) ||
    ts.isInterfaceDeclaration(node) || ts.isTypeAliasDeclaration(node) ||
    ts.isEnumDeclaration(node) || ts.isModuleDeclaration(node) || ts.isParameter(node);
  const functionBody = node => ts.isBlock(node) && ts.isFunctionLike(node.parent) &&
    node.parent.body === node;
  const isConst = list => ts.isVariableDeclarationList(list) &&
    (list.flags & ts.NodeFlags.BlockScoped) === ts.NodeFlags.Const;
  const boundary = node => ts.isFunctionLike(node) || ts.isClassLike(node);
  const immediatelyInvokedArrow = (node, source) => {
    if (!ts.isArrowFunction(node)) return false;
    let value = node;
    while (ts.isParenthesizedExpression(value.parent)) value = value.parent;
    const call = value.parent;
    if (!ts.isCallExpression(call) || call.expression !== value || call.questionDotToken) return false;
    const start = call.getStart(source);
    let prefix = call.parent;
    while (prefix?.getStart(source) === start) prefix = prefix.parent;
    // shortcut: native JavaScript can parse `await (fn)()` as a call to `await`.
    return !prefix || !ts.isAwaitExpression(prefix) && !ts.isYieldExpression(prefix);
  };
  const indirectEvalCall = (identifier, source) => {
    const sequence = identifier.parent;
    if (!ts.isBinaryExpression(sequence) || sequence.operatorToken.kind !== ts.SyntaxKind.CommaToken ||
        sequence.right !== identifier || !ts.isNumericLiteral(sequence.left) ||
        sequence.left.getText(source) !== '0') return false;
    const paren = sequence.parent, call = paren.parent;
    return ts.isParenthesizedExpression(paren) && ts.isCallExpression(call) &&
      call.expression === paren && !call.questionDotToken && !call.typeArguments;
  };
  for (const {source} of sources) {
    check();
    if (!source || program.getSourceFile(source.fileName) !== source || seen.has(source))
      throw new Error('Local target source must be a unique Program source');
    seen.add(source);
    const output = {source, calls: 0, targets: [], checkerCalls: [], checkerWrites: [], checkerDeletes: [],
      callbackParameters: new Set()};
    result.sources.push(output);
    const bindings = new Map(), candidates = new Map(), parameters = new Map(), writeRoots = [];
    const calls = [];
    const addCandidate = (name, candidate) => {
      if (!candidates.has(name)) candidates.set(name, []);
      candidates.get(name).push(candidate);
    };
    const moduleScope = proofIndex && ts.isExternalModule(source) &&
      source.statements.some(node => ts.isImportDeclaration(node) || ts.isExportDeclaration(node) ||
        node.modifiers?.some(item => item.kind === ts.SyntaxKind.ExportKeyword));
    const mayHaveEscapedIdentifier = source.text.includes('\\u');
    let unsafe = false;
    function inventory(node, blocked = false) {
      check();
      blocked ||= blockedContext(node);
      if (mayHaveEscapedIdentifier && (ts.isIdentifier(node) || ts.isPrivateIdentifier(node)) &&
          node.getText(source).includes('\\')) unsafe = true;
      if (ts.isIdentifier(node)) {
        // The comma expression yields a value, so this call cannot see local bindings.
        if (node.text === 'eval' && (!proofIndex || !indirectEvalCall(node, source))) unsafe = true;
        if (node.parent?.name === node && bindingKinds.has(node.parent.kind))
          bindings.set(node.text, (bindings.get(node.text) || 0) + 1);
      }
      if (ts.isWithStatement(node)) unsafe = true;
      if (proofIndex && ts.isParameter(node) && ts.isIdentifier(node.name) &&
          (ts.isArrowFunction(node.parent) || ts.isFunctionExpression(node.parent)))
        output.callbackParameters.add(node.name.text);
      if (proofIndex && ts.isParameter(node) && ts.isIdentifier(node.name) &&
          !node.initializer && !node.dotDotDotToken) {
        const owner = node.parent;
        if (owner.body && (ts.isArrowFunction(owner) || ts.isFunctionExpression(owner) ||
            ts.isFunctionDeclaration(owner))) {
          const name = node.name.text;
          if (!parameters.has(name)) parameters.set(name, []);
          parameters.get(name).push(owner);
        }
      }
      if (ts.isCallExpression(node) || ts.isNewExpression(node)) {
        output.calls++;
        if (proofIndex && ts.isCallExpression(node) && ts.isPropertyAccessExpression(node.expression))
          output.checkerCalls.push(node);
        if (!blocked && ts.isCallExpression(node) && ts.isIdentifier(node.expression)) calls.push(node);
      }
      if (proofIndex && ts.isDeleteExpression(node)) output.checkerDeletes.push(node.expression);
      let writeRoot;
      if (ts.isBinaryExpression(node) &&
          node.operatorToken.kind >= ts.SyntaxKind.FirstAssignment &&
          node.operatorToken.kind <= ts.SyntaxKind.LastAssignment) writeRoot = node.left;
      else if ((ts.isPrefixUnaryExpression(node) || ts.isPostfixUnaryExpression(node)) &&
          (node.operator === ts.SyntaxKind.PlusPlusToken ||
           node.operator === ts.SyntaxKind.MinusMinusToken)) writeRoot = node.operand;
      else if (ts.isForOfStatement(node) || ts.isForInStatement(node)) writeRoot = node.initializer;
      if (writeRoot) {
        if (!ts.isVariableDeclarationList(writeRoot)) writeRoots.push(writeRoot);
        if (proofIndex) output.checkerWrites.push(writeRoot);
      }
      if (!blocked && ts.isFunctionDeclaration(node) && node.name && node.body &&
          node.name.text !== 'eval' && node.name.text !== 'arguments' &&
          ((moduleScope && node.parent === source && !node.asteriskToken) ||
           functionBody(node.parent)) &&
          !node.modifiers?.some(item => item.kind === ts.SyntaxKind.ExportKeyword ||
            item.kind === ts.SyntaxKind.DefaultKeyword)) {
        addCandidate(node.name.text, {decl: node, body: node.parent});
      }
      if (proofIndex && !blocked && ts.isVariableDeclaration(node) && ts.isIdentifier(node.name) &&
          node.name.text !== 'eval' && node.name.text !== 'arguments' &&
          isConst(node.parent) &&
          ts.isVariableStatement(node.parent.parent) && functionBody(node.parent.parent.parent) &&
          node.initializer &&
          (ts.isArrowFunction(node.initializer) ||
            (ts.isFunctionExpression(node.initializer) && !node.initializer.asteriskToken))) {
        const statement = node.parent.parent;
        addCandidate(node.name.text, {decl: node, body: statement.parent, statement});
      }
      ts.forEachChild(node, child => inventory(child, blocked));
    }
    inventory(source);
    result.callCount += output.calls;
    // CJS is also a module after binding, even without an import/export indicator.
    const module = ts.isExternalModule(source) || !!source.commonJsModuleIndicator;
    if (unsafe || source.isDeclarationFile || (!module && !proofIndex) ||
        ![ts.ScriptKind.TS, ts.ScriptKind.TSX, ts.ScriptKind.JS].includes(source.scriptKind) ||
        !/\.(?:[cm]?ts|tsx|[cm]?js)$/i.test(source.fileName) ||
        program.getSyntacticDiagnostics(source).length ||
        !Array.isArray(source.bindDiagnostics) || source.bindDiagnostics.length) continue;
    if (proofIndex) output.targets.push(...forwardedCallbacks(ts, checker, source, calls, check));
    for (const [name, group] of candidates) {
      const sameNameParameters = parameters.get(name);
      let unrelated = 0;
      if (sameNameParameters && group.every(item => item.statement)) {
        const start = group[0].body.getStart(source), end = group.at(-1).body.end;
        for (const owner of sameNameParameters) {
          if (owner.end <= start || owner.getStart(source) >= end) unrelated++;
        }
      }
      let previousEnd = 0;
      if (bindings.get(name) - unrelated !== group.length || group.some(({body, statement}) => {
        const valid = statement ? body.pos >= previousEnd : module && group.length === 1;
        previousEnd = body.end;
        return !valid;
      })) candidates.delete(name);
    }
    if (!candidates.size) continue;
    const writes = new Set();
    function collectWrites(node) {
      check();
      if (ts.isIdentifier(node) && candidates.has(node.text)) writes.add(node.text);
      ts.forEachChild(node, collectWrites);
    }
    for (const root of writeRoots) collectWrites(root);
    const symbols = new Map();
    for (const [name, group] of candidates) {
      if (writes.has(name)) continue;
      for (const {decl, statement} of group) {
        check();
        const symbol = checker.getSymbolAtLocation(decl.name);
        const flag = statement ? ts.SymbolFlags.BlockScopedVariable : ts.SymbolFlags.Function;
        if (symbol && (symbol.flags & flag) &&
            !(symbol.flags & ts.SymbolFlags.Alias) && symbol.valueDeclaration === decl &&
            symbol.declarations?.length === 1 && symbol.declarations[0] === decl &&
            checker.resolveName(name, decl.name, ts.SymbolFlags.Value, false) === symbol)
          symbols.set(decl, symbol);
      }
    }
    const closures = new Map();
    const deferredClosures = new Map();
    let closureChecks = 0;
    function directClosure(fn, candidate) {
      if (!(ts.isArrowFunction(fn) || ts.isFunctionExpression(fn) && !fn.name && !fn.asteriskToken))
        return false;
      const decl = fn.parent;
      if (!ts.isVariableDeclaration(decl) || decl.initializer !== fn ||
          !ts.isIdentifier(decl.name) || !isConst(decl.parent)) return false;
      const statement = decl.parent.parent, block = statement.parent;
      if (!ts.isVariableStatement(statement) || !ts.isBlock(block) ||
          statement.getStart(source) < candidate.statement.end) return false;
      let owner = block.parent;
      while (owner && !boundary(owner)) owner = owner.parent;
      if (owner !== candidate.body.parent) return false;
      if (closures.has(fn)) return closures.get(fn);
      // shortcut: cap closure scans by block size and count until reference inventories are shared.
      if (closureChecks >= 32 || Buffer.byteLength(block.getText(source)) > 16384) return false;
      closureChecks++;
      const name = decl.name.text, symbol = checker.getSymbolAtLocation(decl.name);
      let valid = symbol?.valueDeclaration === decl && symbol.declarations?.length === 1;
      let used = false;
      function inspect(node, blocked) {
        if (!valid) return;
        check();
        if (ts.isIdentifier(node)) {
          if (node.text === 'arguments') valid = false;
          else if (node.text === name && node !== decl.name) {
            const call = node.parent;
            valid = !blocked && ts.isCallExpression(call) && call.expression === node &&
              !call.questionDotToken && node.getStart(source) >= statement.end &&
              checker.getSymbolAtLocation(node) === symbol;
            used = true;
          }
        }
        // A nested direct invocation still cannot transfer the closure as a value.
        ts.forEachChild(node, child => inspect(child, blocked || blockedContext(child)));
      }
      inspect(block, false);
      closures.set(fn, valid && used);
      return valid && used;
    }
    for (const call of calls) {
      check();
      const name = call.expression.text;
      const group = candidates.get(name);
      if (!group || writes.has(name)) continue;
      const candidate = group.find(({body}) => call.pos >= body.pos && call.end <= body.end);
      if (!candidate) continue;
      let deferred;
      if (candidate.statement) {
        let owner = call.parent;
        let invoked = false;
        for (; owner && owner !== candidate.body.parent; owner = owner.parent) {
          if (!boundary(owner)) continue;
          if (!immediatelyInvokedArrow(owner, source)) break;
          invoked = true;
        }
        if (call.getStart(source) < candidate.statement.end) continue;
        if (owner !== candidate.body.parent && (invoked || !owner || !directClosure(owner, candidate))) {
          if (!proofIndex || invoked || !owner || owner.getStart(source) < candidate.statement.end) continue;
          let outer = owner.parent;
          while (outer && !boundary(outer)) outer = outer.parent;
          if (outer !== candidate.body.parent) continue;
          if (!deferredClosures.has(owner)) {
            // shortcut: keep the extra full-source scans bounded until closure inventories are shared.
            if (deferredClosures.size >= 32) continue;
            deferredClosures.set(owner, deferredCallback(ts, program, checker, source, owner, check));
          }
          deferred = deferredClosures.get(owner);
          if (!deferred) continue;
        }
      }
      const symbol = symbols.get(candidate.decl);
      if (symbol && checker.getSymbolAtLocation(call.expression) === symbol &&
          checker.resolveName(call.expression.text, call.expression,
            ts.SymbolFlags.Value, false) === symbol)
        output.targets.push({call, decl: candidate.decl, scope: candidate.body, deferred});
    }
  }
  return result;
}
