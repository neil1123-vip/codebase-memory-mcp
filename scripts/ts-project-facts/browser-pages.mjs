import path from 'node:path';

// These operations only read page state or change the waiting policy.
const PLAYWRIGHT_PASSIVE_LIBRARY = '9393fa79e1c67c74edc26b610d65a4f7ed73d345a762465cc88340a33a2454ac';
const PLAYWRIGHT_RUNTIME_FILES = new Map([
  ['index.js', 'a58fb2cec4293e7dcf73c58a179898a4f3986666451a19da4e731fa3af63265b'],
  ['lib/bootstrap.js', '4637f4dbfef9cfc01baeb5f5d2cb63fa0901522c96915ea2227290558d27123e'],
  ['lib/coreBundle.js', PLAYWRIGHT_PASSIVE_LIBRARY],
  ['lib/utilsBundle.js', '580f571bf063e2256b51b3946a035bc452fc0e22808d5547b198baea39923a32'],
]);

const REALM_LIBRARY_MEMBERS = new Map([
  ['node:assert/strict', new Set(['equal', 'deepEqual'])],
  ['node:fs/promises', new Set(['readFile'])],
  ['node:path', new Set(['resolve', 'join', 'extname'])],
]);
const REALM_PAGE_METHODS = new Set(['evaluate', 'goto', 'route', 'setDefaultTimeout',
  'setDefaultNavigationTimeout', 'waitForFunction']);
const REALM_LOCATOR_METHODS = new Set(['textContent', 'check', 'click', 'focus', 'evaluate',
  'isChecked', 'inputValue', 'isDisabled', 'fill', 'waitFor']);
const REALM_RESERVED_NAMES = new Set(['__proto__', 'prototype', 'constructor', 'Reflect', 'Proxy', 'eval', 'Function',
  'global', 'globalThis', 'module', 'exports', 'getBuiltinModule', 'mainModule', 'arguments', 'callee', 'caller',
  'Symbol', 'then', 'toString', 'toJSON', 'valueOf', 'call', 'apply', 'bind', 'mock',
  '__defineGetter__', '__defineSetter__', '__lookupGetter__', '__lookupSetter__']);

export const playwrightRuntimeMatches = (root, entry, read, hash, resolve) =>
  absolute(entry) === absolute(path.join(root, 'index.js')) &&
  [...PLAYWRIGHT_RUNTIME_FILES].every(([name, expected]) => {
    const text = read(path.join(root, name));
    return text !== undefined && hash(text) === expected;
  }) &&
  [[entry, './lib/bootstrap'], [entry, './lib/coreBundle'],
    [path.join(root, 'lib/coreBundle.js'), './utilsBundle']].every(([issuer, request]) => {
    const result = resolve(issuer, request);
    return result && absolute(result) === absolute(path.resolve(path.dirname(issuer), `${request}.js`));
  }) &&
  // Node >= 20 provides buffer.isUtf8, so the legacy utf-8-validate branch is inactive.
  ['bufferutil', 'fsevents'].every(request => resolve(path.join(root, 'lib/utilsBundle.js'), request) === null);

const absolute = file => path.resolve(file).replaceAll('\\', '/');

export function createBrowserProof(ts, hash, pageRealm = false, scoped = false) {
  const scriptEffects = new WeakMap();
  const scriptDeclarations = new WeakMap();
  const topLevelDeclarations = script => {
    let names = scriptDeclarations.get(script);
    if (names) return names;
    names = new Map();
    for (const statement of script.statements) {
      const declarations = ts.isVariableStatement(statement) ? statement.declarationList.declarations : [statement];
      for (const item of declarations) {
        if (!item.name || !ts.isIdentifier(item.name)) continue;
        const name = item.name.text;
        if (!names.has(name)) names.set(name, []);
        names.get(name).push(item);
      }
    }
    scriptDeclarations.set(script, names);
    return names;
  };
  let passiveLibraryText, passiveLibraryMatches;
  function nodes(root) {
    const result = [], pending = [root];
    while (pending.length) {
      const node = pending.pop();
      result.push(node);
      const first = pending.length;
      ts.forEachChild(node, child => { pending.push(child); });
      for (let left = first, right = pending.length - 1; left < right; left++, right--) {
        const advanced = pending[left];
        pending[left] = pending[right];
        pending[right] = advanced;
      }
    }
    return result;
  }
  const within = (node, parent) => node?.getSourceFile() === parent.getSourceFile() &&
    node.getStart() >= parent.getStart() && node.getEnd() <= parent.getEnd();
  const span = node => [node.getStart(), node.getEnd()].map(pos =>
    Buffer.byteLength(node.getSourceFile().text.slice(0, pos)));
  const str = node => node && ts.isStringLiteralLike(node) ? node.text : undefined;
  const id = (node, text) => !!node && ts.isIdentifier(node) && node.text === text;
  const stringOption = (node, key) => {
    if (!node || !ts.isObjectLiteralExpression(node) || node.properties.length !== 1) return;
    const [property] = node.properties;
    if (ts.isPropertyAssignment(property) && id(property.name, key)) return str(property.initializer);
  };
  const member = (node, name) => !!node && ts.isPropertyAccessExpression(node) && node.name.text === name;
  const call = (node, name) => !!node && ts.isCallExpression(node) && member(node.expression, name);
  const peel = node => node && (ts.isAwaitExpression(node) || ts.isParenthesizedExpression(node))
    ? peel(node.expression) : node;
  const reason = code => { throw Object.assign(new Error(code), { proofRejected: true }); };
  const demand = (condition, code) => { if (!condition) reason(code); };

  return function prove(root, relative, spanFilter, shared) {
    const sourceFile = absolute(path.join(root, relative));
    const program = shared.program;
    const source = shared.source;
    const checker = program.getTypeChecker();
    const subtrees = new WeakMap();
    const subtreeNodes = root => {
      if (!subtrees.has(root)) subtrees.set(root, nodes(root));
      return subtrees.get(root);
    };
    const fileNodes = subtreeNodes(source);
    const symbols = new WeakMap();
    const symbol = node => {
      if (!node) return;
      if (!symbols.has(node)) symbols.set(node, checker.getSymbolAtLocation(node));
      return symbols.get(node);
    };
    const decl = node => {
      const at = symbol(node);
      return at?.declarations?.length === 1 ? at.declarations[0] : undefined;
    };
    const trackedBindings = new Map(), identifiersBySource = new WeakMap();
    const tracked = node => {
      const binding = symbol(node);
      if (!binding) return;
      if (!trackedBindings.has(binding)) {
        const source = node.getSourceFile();
        if (!identifiersBySource.has(source)) {
          const identifiers = new Map();
          for (const item of subtreeNodes(source)) {
            if (!ts.isIdentifier(item)) continue;
            if (!identifiers.has(item.text)) identifiers.set(item.text, []);
            identifiers.get(item.text).push(item);
          }
          identifiersBySource.set(source, identifiers);
        }
        const names = identifiersBySource.get(source).get(node.text) || [];
        trackedBindings.set(binding, pageRealm
          ? names.filter(item => (ts.isShorthandPropertyAssignment(item.parent) && item.parent.name === item
            ? checker.getShorthandAssignmentValueSymbol(item.parent) : symbol(item)) === binding)
          : names.filter(item => symbol(item) === binding));
      }
      return trackedBindings.get(binding);
    };
    const assigned = node => {
      while (node.parent && (ts.isParenthesizedExpression(node.parent) ||
          ts.isArrayLiteralExpression(node.parent) || ts.isObjectLiteralExpression(node.parent) ||
          ts.isSpreadElement(node.parent) || ts.isSpreadAssignment(node.parent) ||
          ts.isShorthandPropertyAssignment(node.parent) && node.parent.name === node ||
          ts.isPropertyAssignment(node.parent) && node.parent.initializer === node)) node = node.parent;
      const parent = node.parent;
      if (ts.isBinaryExpression(parent) && parent.left === node)
        return parent.operatorToken.kind >= ts.SyntaxKind.FirstAssignment &&
          parent.operatorToken.kind <= ts.SyntaxKind.LastAssignment;
      if ((ts.isPrefixUnaryExpression(parent) || ts.isPostfixUnaryExpression(parent)) && parent.operand === node)
        return parent.operator === ts.SyntaxKind.PlusPlusToken || parent.operator === ts.SyntaxKind.MinusMinusToken;
      return ts.isDeleteExpression(parent) && parent.expression === node;
    };
    const scopeBinding = (node, root) => {
      const name = ts.escapeLeadingUnderscores(node.text);
      for (let parent = node.parent; parent; parent = parent.parent) {
        const binding = parent.locals?.get(name);
        if (binding || parent === root) return binding;
      }
    };
    const globalObject = (node, aliases, root) => {
      if (node && ts.isPropertyAccessExpression(node) && ['window', 'self', 'globalThis'].includes(node.name.text))
        return globalObject(node.expression, aliases, root);
      if (node && ts.isElementAccessExpression(node) && ['window', 'self', 'globalThis'].includes(str(node.argumentExpression)))
        return globalObject(node.expression, aliases, root);
      if (!node || !ts.isIdentifier(node)) return false;
      const global = node.text === 'window' || node.text === 'self' || node.text === 'globalThis';
      if (!global && !aliases.has(node.text)) return false;
      const binding = scopeBinding(node, root);
      return binding ? !!aliases.get(node.text)?.has(binding) : global;
    };
    const browserGlobals = nodes => {
      const aliases = new Map(), root = nodes[0];
      for (const node of nodes) {
        if (ts.isVariableDeclaration(node) && ts.isIdentifier(node.name) && node.initializer &&
          globalObject(peel(node.initializer), aliases, root)) {
          const name = node.name.text;
          if (!aliases.has(name)) aliases.set(name, new Set());
          aliases.get(name).add(scopeBinding(node.name, root));
        }
      }
      return aliases;
    };
    const eventListenerTuples = (tuple, root) => {
      const array = tuple.parent;
      const binding = array?.parent;
      if (!array || !ts.isArrayLiteralExpression(array) || !constDecl(binding) ||
          !ts.isIdentifier(binding.name) || binding.initializer !== array ||
          !array.elements.every(item => ts.isArrayLiteralExpression(item) && item.elements.length >= 3 &&
            item.elements.length <= 4 && item.elements.every(part => !ts.isSpreadElement(part)))) return false;
      const identity = scopeBinding(binding.name, root);
      const block = binding.parent.parent.parent;
      if (!identity || !block || !ts.isBlock(block)) return false;
      return subtreeNodes(block).every(use => {
        if (!id(use, binding.name.text) || scopeBinding(use, root) !== identity || use === binding.name) return true;
        const loop = use.parent;
        if (!ts.isForOfStatement(loop) || loop.expression !== use || loop.awaitModifier ||
            !ts.isVariableDeclarationList(loop.initializer) || loop.initializer.declarations.length !== 1 ||
            !ts.isExpressionStatement(loop.statement)) return false;
        const pattern = loop.initializer.declarations[0].name;
        const expression = loop.statement.expression;
        if (!ts.isArrayBindingPattern(pattern) || !ts.isCallExpression(expression) ||
            !ts.isPropertyAccessExpression(expression.expression) || !pattern.elements.length) return false;
        const names = pattern.elements.map(element => ts.isBindingElement(element) && !element.initializer &&
          !element.dotDotDotToken && ts.isIdentifier(element.name) ? element.name.text : null);
        return names.every(Boolean) && id(expression.expression.expression, names[0]) &&
          ['addEventListener', 'removeEventListener'].includes(expression.expression.name.text) &&
          expression.arguments.length === names.length - 1 &&
          expression.arguments.every((argument, index) => id(argument, names[index + 1]));
      });
    };
    const bindingWrite = (node, name, aliases, root) => {
      if (ts.isVariableDeclaration(node) && node.initializer &&
          !(node.parent.flags & ts.NodeFlags.BlockScoped) && id(node.name, name) &&
          scopeBinding(node.name, root) === root.locals?.get(ts.escapeLeadingUnderscores(name))) return true;
      const computedProperty = ts.isElementAccessExpression(node) &&
        (str(node.argumentExpression) === name || str(node.argumentExpression) === undefined);
      if ((id(node, name) && (!scoped || !scopeBinding(node, root) || scopeBinding(node, root) === root.locals?.get(ts.escapeLeadingUnderscores(name))) ||
          (member(node, name) || computedProperty) && globalObject(node.expression, aliases, root)) &&
          assigned(node)) return true;
      if (ts.isCallExpression(node) && globalObject(node.arguments[0], aliases, root)) {
        const callee = node.expression;
        if (id(callee.expression, 'Reflect') || id(callee.expression, 'Object')) {
          if (['set', 'defineProperty', 'deleteProperty'].some(method => member(callee, method)))
            return str(node.arguments[1]) === name || str(node.arguments[1]) === undefined;
          if (member(callee, 'assign') || member(callee, 'defineProperties'))
            return node.arguments.slice(1).some(value => !ts.isObjectLiteralExpression(value) ||
              value.properties.some(prop => !prop.name || ts.isComputedPropertyName(prop.name) ||
                id(prop.name, name) || str(prop.name) === name));
        }
      }
      if ((ts.isCallExpression(node) || ts.isNewExpression(node)) &&
          node.arguments?.some(argument => globalObject(peel(argument), aliases, root))) return true;
      const parent = node.parent;
      if (!parent || !(ts.isPropertyAssignment(parent) && parent.initializer === node ||
          ts.isShorthandPropertyAssignment(parent) || ts.isArrayLiteralExpression(parent) ||
          ts.isSpreadAssignment(parent) || ts.isSpreadElement(parent) || ts.isReturnStatement(parent) ||
          ts.isBinaryExpression(parent) && parent.right === node &&
            parent.operatorToken.kind >= ts.SyntaxKind.FirstAssignment &&
            parent.operatorToken.kind <= ts.SyntaxKind.LastAssignment)) return false;
      return globalObject(node, aliases, root) &&
        (!ts.isArrayLiteralExpression(parent) || !eventListenerTuples(parent, root));
    };
    const dynamicScripts = (node, inertImport) => {
      if (ts.isWithStatement(node)) return true;
      if (ts.isImportDeclaration(node) || ts.isExportDeclaration(node) && node.moduleSpecifier)
        return !inertImport(str(node.moduleSpecifier));
      if (!ts.isCallExpression(node) && !ts.isNewExpression(node)) return false;
      const {expression, arguments: args} = node;
      if (expression.kind === ts.SyntaxKind.ImportKeyword)
        return args.length !== 1 || !inertImport(str(args[0]));
      if (id(expression, 'eval') || id(expression, 'Function') ||
          member(expression, 'eval') || member(expression, 'Function')) return true;
      if (member(expression, 'write') || member(expression, 'writeln'))
        return id(expression.expression, 'document');
      return args?.some(arg => str(arg)?.toLowerCase() === 'script');
    };
    const hazardousBinding = (nodes, name, inertImport = () => false, permittedWrite) => {
      const root = nodes[0];
      if (!root) return;
      let effects = scriptEffects.get(root);
      if (!effects) {
        const aliases = browserGlobals(nodes);
        const candidates = [];
        const imports = new Map();
        let dynamicHazard;
        for (const node of nodes) {
          let mayWrite;
          if (ts.isIdentifier(node))
            mayWrite = assigned(node) || globalObject(node, aliases, root);
          else if (ts.isPropertyAccessExpression(node) || ts.isElementAccessExpression(node))
            mayWrite = globalObject(node, aliases, root) ||
              assigned(node) && globalObject(node.expression, aliases, root);
          else if (ts.isVariableDeclaration(node))
            mayWrite = node.initializer && !(node.parent.flags & ts.NodeFlags.BlockScoped) && ts.isIdentifier(node.name);
          else if (ts.isCallExpression(node) || ts.isNewExpression(node) ||
              ts.isWithStatement(node) || ts.isImportDeclaration(node) || ts.isExportDeclaration(node)) {
            if (dynamicScripts(node, specifier => {
              if (!imports.has(specifier)) imports.set(specifier, node);
              return true;
            })) {
              // No binding write after this node can be the first hazard.
              dynamicHazard = node;
              break;
            }
            mayWrite = node.arguments?.some(argument => globalObject(peel(argument), aliases, root));
          }
          if (mayWrite) candidates.push(node);
        }
        effects = {aliases, candidates, dynamicHazard, imports, byName: new Map()};
        scriptEffects.set(root, effects);
      }
      const {aliases, candidates, dynamicHazard, imports, byName} = effects;
      if (!byName.has(name))
        byName.set(name, candidates.find(node => bindingWrite(node, name, aliases, root)) ?? dynamicHazard);
      const hazard = permittedWrite && byName.get(name)
        ? candidates.find(node => bindingWrite(node, name, aliases, root) && !permittedWrite(node)) ?? dynamicHazard
        : byName.get(name);
      if (hazard) return hazard;
      for (const [specifier, site] of imports)
        if (!inertImport(specifier)) return site;
    };
    const same = (left, right) => {
      const leftSymbol = symbol(left);
      return !!leftSymbol && leftSymbol === symbol(right);
    };
    const hostGlobal = (node, name) => id(node, name) && (symbol(node)?.declarations ?? []).every(item => {
      const origin = item.getSourceFile();
      return program.isSourceFileDefaultLibrary(origin) ||
        program.isSourceFileFromExternalLibrary(origin) && /\/@types\/node(?:\/|$)/i.test(absolute(origin.fileName));
    });
    let routeIntrinsics;
    const stableRouteIntrinsics = () => routeIntrinsics ??= !fileNodes.some(node =>
      ['String', 'RegExp', 'Object', 'Reflect'].some(name => hostGlobal(node, name)) ||
      hostGlobal(node, 'URL') && (!ts.isNewExpression(node.parent) || node.parent.expression !== node));
    const constDecl = node => node && ts.isVariableDeclaration(node) &&
      (node.parent.flags & ts.NodeFlags.Const) !== 0;
    const exactMethod = (node, owner, name, sdk) => {
      if (!call(node, name)) return;
      const signature = shared.recovered?.get(node) ?? checker.getResolvedSignature(node)?.getDeclaration();
      if (signature && ts.isMethodSignature(signature) && signature.name.text === name &&
          ts.isInterfaceDeclaration(signature.parent) && signature.parent.name.text === owner &&
          (sdk ? signature.getSourceFile() === sdk : shared.playwrightDeclaration(signature.getSourceFile()))) return signature;
    };
    const passiveLibrary = declaration => {
      const runtime = path.resolve(path.dirname(declaration.getSourceFile().fileName), '../lib/coreBundle.js');
      const text = shared.read(runtime);
      if (typeof text !== 'string') return text !== undefined && hash(text) === PLAYWRIGHT_PASSIVE_LIBRARY;
      if (text !== passiveLibraryText) {
        passiveLibraryText = text;
        passiveLibraryMatches = hash(text) === PLAYWRIGHT_PASSIVE_LIBRARY;
      }
      return passiveLibraryMatches;
    };
    const requiredModule = (node, names) => {
      let binding = decl(node);
      if (binding && ts.isBindingElement(binding)) binding = binding.parent.parent;
      if (!constDecl(binding) || !tracked(node)?.every(use => !assigned(use) &&
        (!ts.isPropertyAccessExpression(use.parent) && !ts.isElementAccessExpression(use.parent) ||
          use.parent.expression !== use || !assigned(use.parent)))) return false;
      const init = binding.initializer;
      return !!init && ts.isCallExpression(init) && hostGlobal(init.expression, 'require') &&
        init.arguments.length === 1 && names.includes(str(init.arguments[0]));
    };
    const isBrowser = (node, depth = 0) => {
      if (!node || depth > 8) return false;
      node = peel(node);
      if (ts.isConditionalExpression(node))
        return isBrowser(node.whenTrue, depth + 1) && isBrowser(node.whenFalse, depth + 1);
      if (ts.isIdentifier(node)) {
        const binding = decl(node);
        return constDecl(binding) && isBrowser(binding.initializer, depth + 1);
      }
      return exactMethod(node, 'BrowserType', 'launch') &&
        (shared.recovered?.has(node) || requiredModule(node.expression.expression, ['playwright', 'playwright-core']));
    };
    const pageOrigin = binding => {
      if (!constDecl(binding)) return;
      const init = peel(binding.initializer);
      if (exactMethod(init, 'Browser', 'newPage') && isBrowser(init.expression.expression)) return init;
      if (!exactMethod(init, 'BrowserContext', 'newPage')) return;
      const context = peel(init.expression.expression);
      if (exactMethod(context, 'Browser', 'newContext') && isBrowser(context.expression.expression)) return init;
    };
    const blockOf = node => {
      // Return a single executable statement directly in a lexical block.
      while (node.parent && !ts.isBlock(node.parent) && !ts.isSourceFile(node.parent)) node = node.parent;
      if (node.parent && ts.isBlock(node.parent)) return node;
    };
    const nearest = (node, pred) => {
      for (let p = node.parent; p; p = p.parent) if (pred(p)) return p;
    };
    function provePageRealm() {
      const directCall = node => node && ts.isCallExpression(node) && !(node.flags & ts.NodeFlags.OptionalChain) &&
        !node.typeArguments?.length && !node.arguments.some(ts.isSpreadElement);
      const property = (node, name) => node && ts.isPropertyAccessExpression(node) &&
        !(node.flags & ts.NodeFlags.OptionalChain) && (name === undefined || node.name.text === name);
      const methodUse = node => {
        const access = node.parent, call = access.parent;
        if (property(access) && access.expression === node && directCall(call) && call.expression === access) return call;
      };
      const byteSpan = shared.realmSpan;
      const candidates = [];
      for (const node of fileNodes) {
        shared.check();
        if (!directCall(node) || !id(node.expression, 'load') || node.arguments.length ||
            !spanFilter(node, byteSpan)) continue;
        let arrow = node.parent;
        if (ts.isBinaryExpression(arrow) && arrow.right === node &&
            arrow.operatorToken.kind === ts.SyntaxKind.EqualsToken && property(arrow.left) &&
            id(arrow.left.expression, 'window') && ts.isExpressionStatement(arrow.parent) &&
            ts.isBlock(arrow.parent.parent) && arrow.parent.parent.statements.length === 1)
          arrow = arrow.parent.parent.parent;
        if (!ts.isArrowFunction(arrow) || arrow.parameters.length || arrow.modifiers?.length ||
            arrow.body !== node && !ts.isBlock(arrow.body)) continue;
        const evaluate = arrow.parent;
        if (!directCall(evaluate) || !property(evaluate.expression, 'evaluate') ||
            evaluate.arguments.length !== 1 || evaluate.arguments[0] !== arrow ||
            !ts.isIdentifier(evaluate.expression.expression) ||
            symbol(node.expression)?.declarations?.some(item => within(item, arrow))) continue;
        const declaration = exactMethod(evaluate, 'Page', 'evaluate')?.getSourceFile();
        if (declaration) candidates.push({node, arrow, evaluate, declaration});
      }
      if (!candidates.length) return [];
      const {declaration} = candidates[0];
      const load = fileNodes.find(node => directCall(node) && hostGlobal(node.expression, 'require') &&
        node.arguments.length === 1 && ['playwright', 'playwright-core'].includes(str(node.arguments[0])) &&
        constDecl(node.parent) && node.parent.initializer === node && node.parent.parent.parent.parent === source);
      if (!load) return [];
      const sdk = (call, owner, name) => directCall(call) && property(call.expression, name) &&
        !!exactMethod(call, owner, name, declaration);
      const closed = (binding, accept) => {
        const value = symbol(binding);
        return value?.declarations?.length === 1 &&
          tracked(binding)?.every(use => use === binding || accept(use));
      };
      const launchPattern = load.parent.name;
      if (!ts.isObjectBindingPattern(launchPattern)) return [];
      const engines = new Set();
      for (const binding of launchPattern.elements) {
        const {name} = binding;
        if (!ts.isIdentifier(name) || !['chromium', 'webkit'].includes(name.text) ||
            !id(binding.propertyName ?? name, name.text) || binding.initializer || binding.dotDotDotToken ||
            engines.has(name.text) || !closed(name, use => sdk(methodUse(use), 'BrowserType', 'launch')))
          return [];
        engines.add(name.text);
      }
      const localConst = (node, block) => constDecl(node) && node.initializer && ts.isIdentifier(node.name) &&
        (!block || node.parent.parent.parent === block);
      const discard = node => {
        if (ts.isAwaitExpression(node.parent)) node = node.parent;
        return ts.isExpressionStatement(node.parent);
      };
      const terminal = use => {
        const call = methodUse(use), name = call?.expression.name.text;
        return REALM_LOCATOR_METHODS.has(name) && sdk(call, 'Locator', name);
      };
      const locatorResult = call => localConst(call.parent)
        ? closed(call.parent.name, terminal) : terminal(call);
      const borrowedRequest = call => {
        const local = call.parent;
        return localConst(local) && closed(local.name, use => {
          const read = methodUse(use), name = read?.expression.name.text;
          return (name === 'url' || name === 'postDataJSON') && sdk(read, 'Request', name);
        });
      };
      const closedRoute = route => {
        const handler = route.arguments[1];
        const param = handler && ts.isArrowFunction(handler) && handler.parameters[0];
        return route.arguments.length === 2 && str(route.arguments[0]) !== undefined &&
          param && handler.parameters.length === 1 && ts.isIdentifier(param.name) && !param.initializer &&
          !param.dotDotDotToken && closed(param.name, use => {
            const call = methodUse(use);
            return sdk(call, 'Route', 'fulfill') || sdk(call, 'Route', 'request') && borrowedRequest(call);
          });
      };
      const methodOnPage = use => {
        const call = methodUse(use), name = call?.expression.name.text;
        if (!sdk(call, 'Page', name)) return false;
        if (name === 'locator' || name === 'getByRole') return locatorResult(call);
        return REALM_PAGE_METHODS.has(name) && discard(call) && (name !== 'route' || closedRoute(call));
      };
      const keyboard = node => property(node.parent, 'keyboard') && node.parent.expression === node &&
        sdk(methodUse(node.parent), 'Keyboard', 'press');
      const cleanupHelper = use => {
        const direct = use.parent;
        if (!directCall(direct) || direct.arguments.length !== 1 || direct.arguments[0] !== use ||
            !ts.isIdentifier(direct.expression) || !discard(direct)) return false;
        const binding = decl(direct.expression);
        const arrow = localConst(binding) && binding.initializer;
        if (!arrow || !ts.isArrowFunction(arrow) || arrow.parameters.length !== 1 ||
            !ts.isBlock(arrow.body) || !closed(binding.name, ref =>
              directCall(ref.parent) && ref.parent.expression === ref)) return false;
        const [param] = arrow.parameters;
        if (!ts.isIdentifier(param.name) || param.initializer || param.dotDotDotToken) return false;
        // The helper's inferred parameter is any, so only accept these two confined uses.
        return closed(param.name, ref => property(ref.parent, 'keyboard') && ref.parent.expression === ref &&
          methodUse(ref.parent)?.expression.name.text === 'press' ||
          methodUse(ref)?.expression.name.text === 'locator' && terminalUntyped(methodUse(ref)));
      };
      const terminalUntyped = locator => {
        const call = methodUse(locator);
        return call?.expression.name.text === 'waitFor' && discard(call);
      };
      const directAwait = node => node && ts.isAwaitExpression(node) && peel(node.expression);
      const safeLaunch = node => {
        if (!sdk(node, 'BrowserType', 'launch')) return false;
        const receiver = node.expression.expression, binding = decl(receiver);
        return binding?.parent === launchPattern;
      };
      const fixtureRecords = new Map();
      const fixtureResults = new WeakMap();
      const pageUse = use => methodOnPage(use) || keyboard(use) || cleanupHelper(use);
      const recordFieldUse = (access, field) => {
        const value = field.initializer, parent = access.parent;
        if (value.kind === ts.SyntaxKind.NullKeyword)
          return localConst(parent) && parent.initializer === access || ts.isBinaryExpression(parent) &&
            parent.left === access && parent.operatorToken.kind === ts.SyntaxKind.EqualsToken;
        if (assigned(access) || ts.isAssignmentTarget(access)) return false;
        if (ts.isArrayLiteralExpression(value)) {
          if (property(parent, 'length') && parent.expression === access) return !assigned(parent);
          const call = methodUse(access);
          return call?.expression.name.text === 'push' && discard(call);
        }
        if (property(parent) && parent.expression === access) return !assigned(parent) && !ts.isAssignmentTarget(parent);
        return directCall(parent) && property(parent.expression, 'stringify') &&
          hostGlobal(parent.expression.expression, 'JSON') && parent.arguments.length === 1 && parent.arguments[0] === access;
      };
      const fixtureCallBinding = call => {
        let operand = call;
        while (ts.isParenthesizedExpression(operand.parent)) operand = operand.parent;
        const awaited = operand.parent, binding = awaited.parent;
        if (ts.isAwaitExpression(awaited) && awaited.expression === operand &&
            constDecl(binding) && binding.initializer === awaited) return binding;
      };
      const closedProjection = (call, fields) => {
        const binding = fixtureCallBinding(call);
        if (!binding) return false;
        if (ts.isObjectBindingPattern(binding.name)) {
          const [page] = binding.name.elements;
          return binding.name.elements.length === 1 && id(page.propertyName ?? page.name, 'page') &&
            ts.isIdentifier(page.name) && !page.initializer && !page.dotDotDotToken && closed(page.name, pageUse);
        }
        let projected = false;
        return ts.isIdentifier(binding.name) && closed(binding.name, ref => {
          const access = ref.parent;
          if (!property(access) || access.expression !== ref || !fields.has(access.name.text)) return false;
          if (access.name.text !== 'page') return recordFieldUse(access, fields.get(access.name.text));
          const alias = access.parent;
          if (projected || !localConst(alias) || alias.initializer !== access || !closed(alias.name, pageUse)) return false;
          projected = true;
          return true;
        });
      };
      function closedFixture(fixture) {
        if (!fixture || !ts.isFunctionDeclaration(fixture) || fixture.parent !== source || fixture.asteriskToken ||
            fixture.modifiers?.length !== 1 || fixture.modifiers[0].kind !== ts.SyntaxKind.AsyncKeyword ||
            !fixture.body || !fixture.name) return false;
        if (fixtureResults.has(fixture)) return fixtureResults.get(fixture);
        const body = fixture.body, ret = body.statements.at(-1);
        if (!ret || !ts.isReturnStatement(ret) || !ret.expression || !ts.isIdentifier(ret.expression) ||
            subtreeNodes(body).some(node => node !== ret && ts.isReturnStatement(node) &&
              nearest(node, ts.isFunctionLike) === fixture)) return false;
        const record = decl(ret.expression);
        if (!localConst(record, body) || !ts.isObjectLiteralExpression(record.initializer)) return false;
        const fields = new Map();
        for (const field of record.initializer.properties) {
          if ((!ts.isShorthandPropertyAssignment(field) && !ts.isPropertyAssignment(field)) ||
              !ts.isIdentifier(field.name) || fields.has(field.name.text)) return false;
          if (field.name.text !== 'page' && (!ts.isPropertyAssignment(field) ||
              !(ts.isObjectLiteralExpression(field.initializer) ||
                ts.isArrayLiteralExpression(field.initializer) && !field.initializer.elements.length ||
                field.initializer.kind === ts.SyntaxKind.NullKeyword))) return false;
          fields.set(field.name.text, field);
        }
        const field = fields.get('page');
        if (!field || !ts.isShorthandPropertyAssignment(field)) return false;
        const page = checker.getShorthandAssignmentValueSymbol(field)?.valueDeclaration;
        const created = localConst(page, body) && directAwait(page.initializer);
        if (!sdk(created, 'Browser', 'newPage')) return false;
        const browser = decl(created.expression.expression);
        const launch = localConst(browser, body) && directAwait(browser.initializer);
        if (!launch || !(ts.isConditionalExpression(launch)
            ? safeLaunch(peel(launch.whenTrue)) && safeLaunch(peel(launch.whenFalse)) : safeLaunch(launch))) return false;
        if (!closed(browser.name, use => use === created.expression.expression ||
            sdk(methodUse(use), 'Browser', 'close')) ||
            !closed(page.name, use => use === field.name || methodOnPage(use)) ||
            !closed(record.name, use => use === ret.expression || property(use.parent) &&
              use.parent.expression === use && use.parent.name.text !== 'page' && fields.has(use.parent.name.text) &&
              recordFieldUse(use.parent, fields.get(use.parent.name.text))) ||
            !closed(fixture.name, use => directCall(use.parent) && use.parent.expression === use &&
              closedProjection(use.parent, fields)))
          return false;
        fixtureRecords.set(record, fields);
        fixtureResults.set(fixture, true);
        return true;
      }
      const receiverOrigin = node => {
        const binding = decl(node);
        let init;
        if (binding && ts.isBindingElement(binding) && ts.isObjectBindingPattern(binding.parent) &&
            !binding.initializer && !binding.dotDotDotToken && id(binding.propertyName ?? binding.name, 'page') &&
            constDecl(binding.parent.parent) && binding.parent.elements.every(item =>
              !item.initializer && !item.dotDotDotToken && id(item.propertyName ?? item.name, 'page')) &&
            binding.parent.elements.length === 1) {
          init = binding.parent.parent.initializer;
        } else if (localConst(binding) && property(binding.initializer, 'page')) {
          const record = decl(binding.initializer.expression);
          if (!localConst(record)) return false;
          init = record.initializer;
        }
        const fixtureCall = directAwait(init);
        return directCall(fixtureCall) && ts.isIdentifier(fixtureCall.expression) &&
          closedFixture(decl(fixtureCall.expression));
      };
      const admitted = candidates.filter(candidate => candidate.declaration === declaration &&
        receiverOrigin(candidate.evaluate.expression.expression));
      if (!admitted.length) return admitted;
      for (const node of fileNodes) {
        shared.check();
        if (!safeRealmHost(node)) return [];
      }
      if (!shared.realmRuntime(load, declaration)) return [];
      return admitted.map(({node, arrow, evaluate}) => ({span: byteSpan(node), callee_span: byteSpan(node.expression),
        callback_span: byteSpan(arrow), evaluate_span: byteSpan(evaluate)}));

      function safeRealmHost(node) {
        if ((ts.isIdentifier(node) || ts.isStringLiteralLike(node)) && REALM_RESERVED_NAMES.has(node.text) ||
            ts.isWithStatement(node) || ts.isImportDeclaration(node) || ts.isImportEqualsDeclaration(node) ||
            ts.isExportAssignment(node) || ts.isExportDeclaration(node) || ts.isComputedPropertyName(node) ||
            ts.isGetAccessorDeclaration(node) || ts.isSetAccessorDeclaration(node) ||
            node.kind === ts.SyntaxKind.ImportKeyword || node.kind === ts.SyntaxKind.ThisKeyword ||
            node.kind === ts.SyntaxKind.SuperKeyword) return false;
        if (id(node, 'require')) {
          const call = node.parent, binding = call.parent;
          if (!hostGlobal(node, 'require') || !directCall(call) || call.expression !== node ||
              call.arguments.length !== 1 || !constDecl(binding) || binding.initializer !== call ||
              binding.parent.parent.parent !== source) return false;
          if (call === load) return true;
          const request = str(call.arguments[0]);
          if (request === 'node:test') return ts.isObjectBindingPattern(binding.name) &&
            binding.name.elements.length === 1 && binding.name.elements.every(item =>
              id(item.name, 'test') && !item.propertyName && !item.initializer && !item.dotDotDotToken &&
              closed(item.name, use => directCall(use.parent) && use.parent.expression === use &&
                use.parent.arguments.length === 2 && ts.isArrowFunction(use.parent.arguments[1])));
          const methods = REALM_LIBRARY_MEMBERS.get(request);
          return methods && ts.isIdentifier(binding.name) && closed(binding.name, use => {
            const method = methodUse(use);
            return methods.has(method?.expression.name.text) ||
              request === 'node:assert/strict' && directCall(use.parent) && use.parent.expression === use;
          });
        }
        if (id(node, 'Object')) {
          const call = methodUse(node), [target, patch] = call?.arguments ?? [];
          const record = property(target, 'settings') && property(target.expression, 'state') &&
            fixtureRecords.get(decl(target.expression.expression))?.get('state')?.initializer;
          return hostGlobal(node, 'Object') && call?.expression.name.text === 'assign' &&
            call.arguments.length === 2 && record && ts.isObjectLiteralExpression(record) &&
            record.properties.some(item => ts.isPropertyAssignment(item) &&
              id(item.name, 'settings') && ts.isObjectLiteralExpression(item.initializer)) &&
            ts.isObjectLiteralExpression(patch) &&
            patch.properties.every(item => ts.isPropertyAssignment(item) && ts.isIdentifier(item.name));
        }
        if (id(node, 'process')) {
          const env = node.parent, read = env.parent;
          return hostGlobal(node, 'process') && property(env, 'env') && env.expression === node &&
            property(read) && read.expression === env && !assigned(read) && !ts.isAssignmentTarget(read);
        }
        if (id(node, 'JSON')) return hostGlobal(node, 'JSON') &&
          ['parse', 'stringify'].includes(methodUse(node)?.expression.name.text);
        if (id(node, 'Promise') || id(node, 'URL') || id(node, 'Set')) return hostGlobal(node, node.text) &&
          ts.isNewExpression(node.parent) && node.parent.expression === node;
        if ((property(node, 'evaluate') || ts.isElementAccessExpression(node) && str(node.argumentExpression) === 'evaluate') &&
            (assigned(node) || ts.isAssignmentTarget(node))) return false;
        if (ts.isElementAccessExpression(node)) {
          if (str(node.argumentExpression) !== undefined || ts.isNumericLiteral(node.argumentExpression)) return true;
          // extname only returns an empty string or a value beginning with a dot.
          const key = peel(node.argumentExpression);
          const base = directCall(key) && property(key.expression, 'extname') && decl(key.expression.expression);
          const require = localConst(base, source) && base.initializer;
          return directCall(require) && hostGlobal(require.expression, 'require') &&
            str(require.arguments[0]) === 'node:path' && ts.isObjectLiteralExpression(node.expression) &&
            node.expression.properties.every(item => ts.isPropertyAssignment(item) &&
              str(item.name) !== undefined && str(item.initializer) !== undefined);
        }
        if (ts.isIdentifier(node) && ts.isExpressionNode(node) && !ts.isDeclarationName(node) && !ts.isIdentifierName(node) &&
            !['load', 'window', 'document', '__dirname', 'undefined'].includes(node.text))
          return symbol(node)?.declarations?.every(item => item.getSourceFile() === source) ?? false;
        return true;
      }
    }
    if (pageRealm) return provePageRealm();
    const pathUnderRoot = name => {
      const full = absolute(name);
      demand(full.startsWith(`${root}/`), 'path_escapes_fixture');

      const actual = shared.canonical(full);
      demand(actual, 'response_not_readable');
      demand(actual.startsWith(`${root}/`), 'path_escapes_fixture');
      return actual;
    };
    const assetPath = (node, pathname, depth = 0) => {
      demand(node && depth < 8, 'opaque_body_path');
      if (ts.isIdentifier(node)) {
        const binding = decl(node);
        demand(constDecl(binding), 'mutable_body_path');
        return assetPath(binding.initializer, pathname, depth + 1);
      }
      if (ts.isCallExpression(node) && ['join', 'resolve'].includes(node.expression.name?.text)) {
        const method = node.expression.name.text;
        demand(requiredModule(node.expression.expression, ['node:path', 'path']) &&
          node.arguments.length === 2, 'unproven_path_operation');
        const [base, child] = node.arguments;
        if (method === 'resolve' && hostGlobal(base, '__dirname') && str(child))
          return path.resolve(path.dirname(absolute(node.getSourceFile().fileName)), str(child));
        demand(method === 'join', 'unproven_path_operation');
        if (ts.isConditionalExpression(child)) {
          const component = testPath(child.condition, pathname) ? str(child.whenTrue) : urlPath(child.whenFalse, pathname);
          demand(component !== undefined, 'opaque_body_path');
          return path.join(assetPath(base, pathname, depth + 1), component);
        }
        if (str(child) !== undefined) return path.join(assetPath(base, pathname, depth + 1), str(child));
      }
      reason('opaque_body_path');
    };
    let routeParam;
    const routeMember = (node, name) => call(node, name) && same(node.expression.expression, routeParam);
    const routeRequest = node => routeMember(node, 'request') && node.arguments.length === 0;
    const requestBinding = binding => constDecl(binding) && ts.isIdentifier(binding.name) &&
      routeRequest(binding.initializer) && tracked(binding.name)?.every(use => {
        if (use === binding.name) return true;
        const access = use.parent;
        return ts.isPropertyAccessExpression(access) && access.expression === use &&
          ['url', 'method', 'headers', 'postData', 'postDataJSON'].includes(access.name.text) &&
          call(access.parent, access.name.text) && access.parent.expression === access &&
          !access.questionDotToken && !access.parent.questionDotToken && access.parent.arguments.length === 0;
      });
    function routeURLBinding(node, property) {
      demand(member(node, property), 'opaque_' + property);
      const url = decl(node.expression);
      const init = url?.initializer;
      demand(constDecl(url) && init && ts.isNewExpression(init) && hostGlobal(init.expression, 'URL') &&
        init.arguments?.length === 1, 'opaque_url');
      const urlCall = init.arguments[0];
      const request = urlCall.expression?.expression;
      demand(call(urlCall, 'url') && urlCall.arguments.length === 0 &&
        (routeRequest(request) || requestBinding(decl(request))), 'different_request');
      return url;
    }
    function urlPath(node, pathname) {
      routeURLBinding(node, 'pathname');
      return pathname;
    }
    function testPath(node, pathname) {
      if (ts.isBinaryExpression(node)) {
        if (node.operatorToken.kind === ts.SyntaxKind.BarBarToken)
          return testPath(node.left, pathname) || testPath(node.right, pathname);
        if (node.operatorToken.kind === ts.SyntaxKind.AmpersandAmpersandToken)
          return testPath(node.left, pathname) && testPath(node.right, pathname);
        if (node.operatorToken.kind === ts.SyntaxKind.EqualsEqualsEqualsToken && str(node.right) !== undefined)
          return urlPath(node.left, pathname) === str(node.right);
      }
      if (call(node, 'startsWith') && node.arguments.length === 1 && str(node.arguments[0]) !== undefined)
        return urlPath(node.expression.expression, pathname).startsWith(str(node.arguments[0]));
      reason('opaque_route_condition');
    }
    const importedFactories = new Map();
    const commonJSFactory = expression => {
      const alias = decl(expression);
      if (!alias || !ts.isBindingElement(alias) || alias.initializer || alias.dotDotDotToken ||
          !ts.isObjectBindingPattern(alias.parent)) return;
      const declaration = alias.parent.parent, request = declaration.initializer;
      const specifier = request && str(request.arguments?.[0]);
      demand(constDecl(declaration) && declaration.parent.parent.parent === source &&
        declaration.getEnd() <= expression.getStart() && ts.isCallExpression(request) &&
        !request.questionDotToken && hostGlobal(request.expression, 'require') && request.arguments.length === 1 &&
        specifier && /^\.\/(?:[\w-]+\/)*[\w.-]+\.cjs$/.test(specifier), 'opaque_route_factory');
      if (importedFactories.has(alias)) return importedFactories.get(alias);
      const name = alias.propertyName ?? alias.name;
      demand(ts.isIdentifier(name) && tracked(expression)?.every(use => use === alias.name ||
        ts.isCallExpression(use.parent) && use.parent.expression === use && !use.parent.questionDotToken &&
        ts.isCallExpression(use.parent.parent) && use.parent.parent.arguments[1] === use.parent &&
        exactMethod(use.parent.parent, 'Page', 'route')), 'opaque_route_factory');
      const exported = checker.getTypeAtLocation(request).getProperty(name.text);
      const shorthand = exported?.declarations?.length === 1 && exported.declarations[0];
      demand(shorthand && ts.isShorthandPropertyAssignment(shorthand), 'opaque_route_factory_export');
      const maker = checker.getShorthandAssignmentValueSymbol(shorthand)?.valueDeclaration;
      const unit = shorthand.getSourceFile(), object = shorthand.parent, assignment = object.parent;
      demand(maker && ts.isFunctionDeclaration(maker) && maker.parent === unit && maker.body &&
        !maker.modifiers?.length && !maker.asteriskToken && !unit.parseDiagnostics.length &&
        ts.isBinaryExpression(assignment) && assignment.operatorToken.kind === ts.SyntaxKind.EqualsToken &&
        assignment.right === object && member(assignment.left, 'exports') && id(assignment.left.expression, 'module') &&
        (hostGlobal(assignment.left.expression, 'module') || decl(assignment.left.expression) === assignment.left.expression) &&
        ts.isExpressionStatement(assignment.parent) && assignment.parent === unit.statements.at(-1) &&
        object.properties.every(ts.isShorthandPropertyAssignment), 'opaque_route_factory_export');
      const resolved = pathUnderRoot(path.resolve(path.dirname(sourceFile), specifier));
      demand(resolved === absolute(unit.fileName) && resolved === absolute(path.resolve(path.dirname(sourceFile), specifier)),
        'opaque_route_factory_path');
      const input = shared.read(resolved);
      demand(input !== undefined && !input.includes('\uFFFD') && hash(input) === hash(unit.text),
        'opaque_route_factory_source');
      const pureBinding = statement => ts.isVariableStatement(statement) &&
        (statement.declarationList.flags & ts.NodeFlags.Const) &&
        statement.declarationList.declarations.every(binding => {
          if (!ts.isIdentifier(binding.name)) return false;
          const init = binding.initializer;
          if (!init) return false;
          if (ts.isArrowFunction(init)) return !init.modifiers?.length;
          if (ts.isCallExpression(init) && hostGlobal(init.expression, 'require') && !init.questionDotToken &&
            init.arguments.length === 1 && ['node:fs/promises', 'node:path'].includes(str(init.arguments[0]))) {
            const methods = str(init.arguments[0]) === 'node:path' ? ['resolve', 'join', 'extname'] : ['readFile'];
            return tracked(binding.name)?.every(use => use === binding.name ||
              ts.isPropertyAccessExpression(use.parent) && methods.includes(use.parent.name.text) &&
              use.parent.expression === use && !use.parent.questionDotToken && call(use.parent.parent, use.parent.name.text) &&
              use.parent.parent.expression === use.parent && !use.parent.parent.questionDotToken);
          }
          return call(init, 'resolve') && !init.questionDotToken && !init.expression.questionDotToken &&
            requiredModule(init.expression.expression, ['node:path']) && init.arguments.length === 2 &&
            hostGlobal(init.arguments[0], '__dirname') && str(init.arguments[1]) !== undefined;
        });
      demand(unit.statements.slice(0, -1).every(statement => ts.isFunctionDeclaration(statement) || pureBinding(statement)),
        'opaque_route_factory_module_setup');
      const sourceUnits = [...fileNodes, ...subtreeNodes(unit)];
      const hiddenProperties = ['constructor', '__proto__', 'prototype', 'toJSON'];
      demand(!sourceUnits.some(node => {
        const inside = node.getSourceFile() === unit;
        if (ts.isCallExpression(node) && (node.expression.kind === ts.SyntaxKind.ImportKeyword ||
            ts.isElementAccessExpression(node.expression))) return true;
        if (ts.isWithStatement(node)) return true;
        if (ts.isElementAccessExpression(node)) {
          if (hiddenProperties.includes(str(node.argumentExpression))) return true;
          if (!inside && !ts.isNumericLiteral(node.argumentExpression) &&
              str(node.argumentExpression) === undefined) {
            const assertion = node.parent;
            if (!call(assertion, 'equal') || !assertion.arguments.includes(node) ||
                !requiredModule(assertion.expression.expression, ['node:assert/strict'])) return true;
          }
          if (inside && !ts.isNumericLiteral(node.argumentExpression)) {
            const lookup = node.argumentExpression;
            const fieldCheck = member(lookup, 'id') && ts.isPropertyAccessExpression(node.expression) &&
              nearest(node, ts.isForOfStatement)?.parent === maker.body;
            const mimeLookup = ts.isObjectLiteralExpression(node.expression) && call(lookup, 'extname') &&
              requiredModule(lookup.expression.expression, ['node:path']);
            const indexWrite = assigned(node) && constDecl(decl(node.expression)) &&
              within(decl(node.expression), maker);
            if (!(fieldCheck || mimeLookup || indexWrite)) return true;
          }
        }
        if (!ts.isIdentifier(node)) return false;
        if (hostGlobal(node, 'require')) {
          const call = node.parent;
          if (call === request) return false;
          return !ts.isCallExpression(call) || call.expression !== node || call.questionDotToken ||
            !constDecl(call.parent) || call.parent.initializer !== call || call.arguments.length !== 1 ||
            call.parent.parent.parent.parent !== node.getSourceFile() ||
            !(inside ? ['node:fs/promises', 'node:path'] :
              ['node:assert/strict', 'node:test', 'playwright', 'playwright-core']).includes(str(call.arguments[0]));
        }
        const construct = ts.isNewExpression(node.parent) && node.parent.expression === node;
        const directIntrinsic = name => member(node.parent, name) && !node.parent.questionDotToken &&
          node.parent.expression === node && call(node.parent.parent, name) &&
          node.parent.parent.expression === node.parent && !node.parent.parent.questionDotToken;
        if (hostGlobal(node, 'Date')) return !construct && !directIntrinsic('now');
        if (hostGlobal(node, 'Map') || hostGlobal(node, 'URL')) return !construct;
        if (hostGlobal(node, 'Number')) return !directIntrinsic('isInteger');
        return ['globalThis', 'global', 'eval', 'Function', 'Reflect', 'Proxy', 'String', 'RegExp', 'Array', 'Promise']
          .some(key => hostGlobal(node, key)) ||
          hostGlobal(node, 'process') && (inside || !member(node.parent, 'env') ||
            !member(node.parent.parent, 'BROWSER') || assigned(node.parent.parent)) ||
          inside && (node.text === 'module' && node !== assignment.left.expression ||
            node.text === 'exports' && node !== assignment.left.name) ||
          hiddenProperties.includes(node.text) && ts.isPropertyAccessExpression(node.parent) && node.parent.name === node;
      }), 'mutable_route_intrinsics');
      const imported = {maker, sourceUnits, dependency: {file: path.posix.relative(root, resolved), sha256: hash(input)}};
      importedFactories.set(alias, imported);
      return imported;
    };
    const setupData = (node, depth = 0) => {
      if (!node || depth > 8) return false;
      if (str(node) !== undefined || ts.isNumericLiteral(node) ||
          [ts.SyntaxKind.TrueKeyword, ts.SyntaxKind.FalseKeyword, ts.SyntaxKind.NullKeyword].includes(node.kind)) return true;
      if (ts.isArrayLiteralExpression(node))
        return node.elements.length <= 32 && node.elements.every(item => setupData(item, depth + 1));
      return ts.isObjectLiteralExpression(node) && node.properties.length <= 32 && node.properties.every(prop =>
        ts.isPropertyAssignment(prop) && (ts.isIdentifier(prop.name) || ts.isStringLiteral(prop.name)) &&
        !['__proto__', 'constructor', 'prototype', 'toJSON'].includes(prop.name.text) &&
        setupData(prop.initializer, depth + 1));
    };
    let standardTestImports;
    let testImportsWithFromEntries;
    const hasStandardTestImports = (allowFromEntries = false) => allowFromEntries
      ? (testImportsWithFromEntries ??= standardImports(true))
      : (standardTestImports ??= standardImports(false));
    const standardImports = allowFromEntries => fileNodes.every(node => {
      if (ts.isWithStatement(node) || ts.isCallExpression(node) && node.expression.kind === ts.SyntaxKind.ImportKeyword)
        return false;
      if (!ts.isIdentifier(node)) return !ts.isImportDeclaration(node);
      if (hostGlobal(node, 'require')) {
        const invocation = node.parent, binding = invocation.parent;
        if (!(ts.isCallExpression(invocation) && invocation.expression === node &&
          !invocation.questionDotToken && invocation.arguments.length === 1 && constDecl(binding) &&
          binding.initializer === invocation && binding.parent.parent.parent === source)) return false;
        if (str(invocation.arguments[0]) === 'node:test') {
          if (!ts.isObjectBindingPattern(binding.name) || binding.name.elements.length !== 1) return false;
          const [test] = binding.name.elements;
          return !test.initializer && !test.dotDotDotToken && ts.isIdentifier(test.name) &&
            id(test.propertyName ?? test.name, 'test') && tracked(test.name)?.every(use => use === test.name ||
              ts.isCallExpression(use.parent) && use.parent.expression === use && !use.parent.questionDotToken);
        }
        return ['node:assert/strict', 'node:path', 'node:fs/promises', 'playwright', 'playwright-core']
          .includes(str(invocation.arguments[0]));
      }
      if (allowFromEntries && id(node, 'Object')) {
        const property = node.parent, invocation = property.parent;
        return hostGlobal(node, 'Object') && member(property, 'fromEntries') && property.expression === node &&
          call(invocation, 'fromEntries') && invocation.expression === property &&
          !property.questionDotToken && !invocation.questionDotToken;
      }
      return !['globalThis', 'global', 'eval', 'Function', 'Reflect', 'Object', 'Proxy']
        .some(name => hostGlobal(node, name));
    });
    const closedRecordList = (list, maker) => {
      if (!list || !ts.isArrayLiteralExpression(list) || !list.elements.length || list.elements.length > 16 ||
          !hasStandardTestImports())
        return false;
      const localArrow = (use, scope) => {
        const binding = decl(use), arrow = binding?.initializer;
        if (!constDecl(binding) || binding.parent.parent.parent !== source || binding.getEnd() >= scope.getStart() ||
            !arrow || !ts.isArrowFunction(arrow) || arrow.modifiers?.length ||
            arrow.parameters.some(p => !ts.isIdentifier(p.name) || p.initializer || p.dotDotDotToken) ||
            !tracked(use).every(ref => ref === binding.name || within(ref, scope) &&
              ts.isCallExpression(ref.parent) && ref.parent.expression === ref && !ref.parent.questionDotToken)) return;
        return arrow;
      };
      const integer = node => node && ts.isNumericLiteral(node) && Number.isSafeInteger(Number(node.text)) &&
        Number(node.text) >= 0 && Number(node.text) <= 1e5;
      return list.elements.every(entry => {
        if (!ts.isCallExpression(entry) || entry.questionDotToken || !ts.isIdentifier(entry.expression)) return false;
        const row = localArrow(entry.expression, maker);
        if (!row || row.parameters.length !== entry.arguments.length ||
            !entry.arguments.every(arg => str(arg) !== undefined || integer(arg))) return false;
        const record = peel(row.body);
        if (!ts.isObjectLiteralExpression(record)) return false;
        const argument = node => entry.arguments[row.parameters.findIndex(p => same(node, p.name))];
        const timestamp = value => {
          if (!ts.isCallExpression(value) || value.questionDotToken || !ts.isIdentifier(value.expression) ||
              value.arguments.length !== 1) return false;
          const clock = localArrow(value.expression, row), asISO = clock?.body;
          if (clock?.parameters.length !== 1 || !call(asISO, 'toISOString') || asISO.arguments.length ||
              asISO.questionDotToken || asISO.expression.questionDotToken) return false;
          const date = asISO.expression.expression, delta = date.arguments?.[0];
          if (!ts.isNewExpression(date) || !hostGlobal(date.expression, 'Date') || date.arguments.length !== 1 ||
              !delta || !ts.isBinaryExpression(delta) || delta.operatorToken.kind !== ts.SyntaxKind.MinusToken) return false;
          const {left: now, right: age} = delta;
          const offset = value.arguments[0];
          return (integer(argument(offset)) || ts.isBinaryExpression(offset) && offset.operatorToken.kind === ts.SyntaxKind.PlusToken &&
              integer(argument(offset.left)) && integer(offset.right)) &&
            call(now, 'now') && !now.arguments.length && !now.questionDotToken && !now.expression.questionDotToken &&
            hostGlobal(now.expression.expression, 'Date') &&
            ts.isBinaryExpression(age) && age.operatorToken.kind === ts.SyntaxKind.AsteriskToken &&
            same(age.left, clock.parameters[0].name) && integer(age.right) &&
            fileNodes.every(node => !hostGlobal(node, 'Date') || node === date.expression || node === now.expression.expression);
        };
        return record.properties.every(field => {
          if (ts.isShorthandPropertyAssignment(field))
            return !field.objectAssignmentInitializer && row.parameters.some(p =>
              checker.getShorthandAssignmentValueSymbol(field) === symbol(p.name));
          if (!ts.isPropertyAssignment(field) || !(ts.isIdentifier(field.name) || ts.isStringLiteral(field.name)) ||
              ['constructor', '__proto__', 'prototype', 'toJSON'].includes(field.name.text)) return false;
          const value = field.initializer;
          return setupData(value) || !!argument(value) || ts.isTemplateExpression(value) &&
            value.templateSpans.every(part => argument(part.expression)) || timestamp(value);
        });
      });
    };
    const importedConfigurations = new Map();
    const importedSetup = (factory, imported, handler) => {
      if (importedConfigurations.has(factory)) return importedConfigurations.get(factory);
      const {maker, sourceUnits} = imported;
      const options = maker.parameters.at(-1);
      const input = factory.arguments.at(-1);
      demand(factory.arguments.length === maker.parameters.length && options && ts.isIdentifier(options.name) &&
        !options.dotDotDotToken && ts.isObjectLiteralExpression(input) && factory.arguments.every(item => setupData(item)) &&
        maker.parameters.slice(0, -1).every(parameter => ts.isIdentifier(parameter.name) &&
          !parameter.initializer && !parameter.dotDotDotToken) &&
        tracked(options.name)?.every(use => {
          if (use === options.name) return true;
          let access = use.parent;
          if (!ts.isPropertyAccessExpression(access) || access.expression !== use) return false;
          while ((ts.isPropertyAccessExpression(access.parent) || ts.isElementAccessExpression(access.parent)) &&
              access.parent.expression === access) access = access.parent;
          return !assigned(access);
        }), 'opaque_route_factory_arguments');
      const option = node => node && ts.isPropertyAccessExpression(node) && !node.questionDotToken &&
        same(node.expression, options.name);
      const missingOwn = key => input.properties.every(prop => prop.name.text !== key);
      const dataMap = init => {
        if (!call(init, 'map') || init.questionDotToken || init.expression.questionDotToken ||
            !ts.isArrayLiteralExpression(init.expression.expression) || !setupData(init.expression.expression) ||
            init.arguments.length !== 1) return false;
        const [mapper] = init.arguments;
        if (!ts.isArrowFunction(mapper) || mapper.modifiers?.length || mapper.parameters.length !== 2 ||
            mapper.parameters.some(parameter => !ts.isIdentifier(parameter.name) || parameter.initializer ||
              parameter.dotDotDotToken)) return false;
        const result = peel(mapper.body);
        if (!ts.isObjectLiteralExpression(result)) return false;
        return result.properties.every(prop => {
          if (ts.isSpreadAssignment(prop)) return same(prop.expression, mapper.parameters[0].name);
          if (!ts.isPropertyAssignment(prop) || ts.isComputedPropertyName(prop.name) ||
              ['__proto__', 'constructor', 'prototype', 'toJSON'].includes(prop.name.text)) return false;
          const value = prop.initializer;
          if (setupData(value)) return true;
          if (!call(value, 'toISOString') || value.arguments.length || value.questionDotToken ||
              value.expression.questionDotToken) return false;
          const date = value.expression.expression, delta = date.arguments?.[0];
          const base = delta?.left, offset = delta?.right;
          return ts.isNewExpression(date) && hostGlobal(date.expression, 'Date') && date.arguments?.length === 1 &&
            ts.isBinaryExpression(delta) && delta.operatorToken.kind === ts.SyntaxKind.MinusToken &&
            call(base, 'now') && !base.questionDotToken && !base.expression.questionDotToken &&
            hostGlobal(base.expression.expression, 'Date') && base.arguments.length === 0 &&
            ts.isBinaryExpression(offset) && offset.operatorToken.kind === ts.SyntaxKind.AsteriskToken &&
            same(offset.left, mapper.parameters[1].name) && ts.isNumericLiteral(offset.right) &&
            Number(offset.right.text) >= 0 && Number(offset.right.text) <= 864e5;
        });
      };
      const freshArrays = new Set();
      const optionsRead = expr => option(expr) && missingOwn(expr.name.text);
      const skippedAssignment = statement => {
        const condition = statement.expression;
        const body = statement.thenStatement;
        return !statement.elseStatement && option(condition) && ts.isExpressionStatement(body) &&
          ts.isBinaryExpression(body.expression) && body.expression.operatorToken.kind === ts.SyntaxKind.EqualsToken &&
          same(condition.expression, body.expression.right?.expression) &&
          member(body.expression.right, condition.name.text) && freshArrays.has(decl(body.expression.left)) &&
          (missingOwn(condition.name.text) || input.properties.some(prop =>
            prop.name.text === condition.name.text && ts.isArrayLiteralExpression(prop.initializer)));
      };
      const skippedLoop = statement => {
        if (statement.awaitModifier || !freshArrays.has(decl(statement.expression)) ||
            !ts.isVariableDeclarationList(statement.initializer) ||
            !(statement.initializer.flags & ts.NodeFlags.Const) || statement.initializer.declarations.length !== 1 ||
            !ts.isIdentifier(statement.initializer.declarations[0].name) || !ts.isBlock(statement.statement)) return false;
        return statement.statement.statements.every(branch => ts.isIfStatement(branch) &&
          ts.isElementAccessExpression(branch.expression) && !!branch.expression.questionDotToken &&
          optionsRead(branch.expression.expression));
      };
      const safeDeclaration = (binding, flags) => {
        const value = binding.initializer;
        if (!value || !ts.isIdentifier(binding.name)) return false;
        if (setupData(value)) {
          if (flags & ts.NodeFlags.Let && ts.isArrayLiteralExpression(value)) freshArrays.add(binding);
          return true;
        }
        if (ts.isArrowFunction(value)) return (flags & ts.NodeFlags.Const) && !value.modifiers?.length;
        if (ts.isNewExpression(value)) return hostGlobal(value.expression, 'Map') && value.arguments?.length === 1 &&
          ts.isArrayLiteralExpression(value.arguments[0]) && value.arguments[0].elements.every(entry =>
            ts.isArrayLiteralExpression(entry) && entry.elements.length === 2 &&
            entry.elements.every(element => str(element) !== undefined));
        if (ts.isBinaryExpression(value) && value.operatorToken.kind === ts.SyntaxKind.BarBarToken)
          return optionsRead(value.left) && setupData(value.right);
        if (ts.isPrefixUnaryExpression(value) && value.operator === ts.SyntaxKind.ExclamationToken &&
            ts.isPrefixUnaryExpression(value.operand) && value.operand.operator === ts.SyntaxKind.ExclamationToken)
          return option(value.operand.operand);
        return (flags & ts.NodeFlags.Const) && dataMap(value);
      };
      demand(maker.body.statements.slice(0, -1).every(statement =>
        ts.isVariableStatement(statement) && (statement.declarationList.flags & ts.NodeFlags.BlockScoped) &&
          statement.declarationList.declarations.every(binding => safeDeclaration(binding, statement.declarationList.flags)) ||
        ts.isIfStatement(statement) && skippedAssignment(statement) ||
        ts.isForOfStatement(statement) && skippedLoop(statement)), 'opaque_route_factory_setup');
      demand(sourceUnits.every(node => !hostGlobal(node, 'Object') ||
        member(node.parent, 'assign') && node.parent.expression === node &&
        call(node.parent.parent, 'assign') && node.parent.parent.expression === node.parent &&
        nearest(node, ts.isForOfStatement)?.parent === maker.body &&
        !within(node, handler)), 'mutable_route_intrinsics');
      const configuration = {property: option, missingOwn};
      importedConfigurations.set(factory, configuration);
      return configuration;
    };
    let prototypeSafe, hasHostPromise;
    const routeFactory = (register, requestURL) => {
      const {pathname} = requestURL;
      const [pattern, factory] = register.arguments;
      demand(register.arguments.length === 2 && str(pattern) === '**/*' &&
        ts.isCallExpression(factory) && ts.isIdentifier(factory.expression), 'unsupported_route_registration');
      const imported = commonJSFactory(factory.expression);
      const maker = imported?.maker ?? decl(factory.expression);
      demand(maker && ts.isFunctionDeclaration(maker) && maker.body &&
        tracked(factory.expression).every(use => !assigned(use)), 'opaque_route_factory');
      const returns = maker.body.statements.filter(ts.isReturnStatement);
      demand(returns.length === 1 && returns[0] === maker.body.statements.at(-1), 'ambiguous_route_factory');
      const emptyDefaults = !imported && maker.parameters.slice(factory.arguments.length).filter(parameter =>
        ts.isIdentifier(parameter.name) && !parameter.dotDotDotToken && parameter.initializer &&
        ts.isObjectLiteralExpression(parameter.initializer) && !parameter.initializer.properties.length);
      const closedDefaults = emptyDefaults?.length && !factory.questionDotToken &&
        maker.parameters.every((parameter, index) => ts.isIdentifier(parameter.name) && !parameter.dotDotDotToken &&
          (index < factory.arguments.length || !parameter.initializer || setupData(parameter.initializer))) &&
        factory.arguments.every(argument => setupData(argument) || ts.isIdentifier(argument) && constDecl(decl(argument))) &&
        hasStandardTestImports() && (prototypeSafe ??= fileNodes.every(node => {
          const property = ts.isPropertyAccessExpression(node) ? node.name.text :
            ts.isElementAccessExpression(node) ? str(node.argumentExpression) : undefined;
          return !['__proto__', 'prototype', 'constructor'].includes(property);
        }));
      const dataInitializer = node => ts.isIdentifier(node) || str(node) !== undefined ||
        ts.isNumericLiteral(node) || [ts.SyntaxKind.TrueKeyword, ts.SyntaxKind.FalseKeyword,
          ts.SyntaxKind.NullKeyword].includes(node.kind) ||
        ts.isArrayLiteralExpression(node) && node.elements.every(dataInitializer) ||
        ts.isObjectLiteralExpression(node) && node.properties.every(prop =>
          ts.isShorthandPropertyAssignment(prop) && !prop.objectAssignmentInitializer ||
          ts.isPropertyAssignment(prop) && !ts.isComputedPropertyName(prop.name) &&
          dataInitializer(prop.initializer));
      const dataFactory = init => {
        if (!ts.isCallExpression(init) || init.questionDotToken || init.arguments.length ||
          !ts.isIdentifier(init.expression)) return false;
        const definition = decl(init.expression);
        const arrow = definition?.initializer;
        if (!constDecl(definition) || !arrow || !ts.isArrowFunction(arrow) ||
          definition.getSourceFile() !== source || definition.getEnd() >= factory.getStart() ||
          definition.getEnd() >= maker.getStart() || !ts.isSourceFile(definition.parent.parent.parent) ||
          maker.parent !== source || maker.parameters.some(parameter => !ts.isIdentifier(parameter.name) ||
            parameter.initializer || parameter.dotDotDotToken) || arrow.parameters.length ||
          arrow.modifiers?.length || !tracked(init.expression)?.every(use =>
            use === definition.name || use === init.expression)) return false;
        let result = arrow.body;
        while (ts.isParenthesizedExpression(result)) result = result.expression;
        const literalData = (node, depth = 0) => {
          shared.check?.();
          if (depth >= 12) return false;
          if (ts.isIdentifier(node) || ts.isShorthandPropertyAssignment(node)) {
            const input = ts.isIdentifier(node) ? decl(node) :
              checker.getShorthandAssignmentValueSymbol(node)?.valueDeclaration;
            return constDecl(input) && input.initializer && input.getSourceFile() === source &&
              input.getEnd() < definition.getStart() && !tracked(input.name)?.some(assigned) &&
              literalData(input.initializer, depth + 1);
          }
          if (ts.isArrayLiteralExpression(node))
            return node.elements.every(item => literalData(item, depth + 1));
          if (ts.isObjectLiteralExpression(node))
            return node.properties.every(prop => ts.isShorthandPropertyAssignment(prop)
              ? !prop.objectAssignmentInitializer && literalData(prop, depth + 1)
              : ts.isPropertyAssignment(prop) && !ts.isComputedPropertyName(prop.name) &&
                prop.name.text !== '__proto__' && literalData(prop.initializer, depth + 1));
          return dataInitializer(node);
        };
        return ts.isObjectLiteralExpression(result) && literalData(result);
      };
      for (const statement of imported ? [] : maker.body.statements.slice(0, -1)) {
        demand(ts.isVariableStatement(statement) &&
          statement.declarationList.declarations.every(binding => {
            const init = binding.initializer;
            if (!ts.isIdentifier(binding.name)) return false;
            if (!init) return closedDefaults && !!(statement.declarationList.flags & ts.NodeFlags.Let);
            if (statement.declarationList.flags & ts.NodeFlags.Let)
              return init.kind === ts.SyntaxKind.FalseKeyword || init.kind === ts.SyntaxKind.TrueKeyword ||
                dataFactory(init) || closedRecordList(init, maker);
            if (!(statement.declarationList.flags & ts.NodeFlags.Const)) return false;
            return ts.isArrowFunction(init) || dataInitializer(init);
          }), 'opaque_route_factory_setup');
      }
      const handler = returns[0].expression;
      demand(handler && ts.isArrowFunction(handler) && handler.parameters.length === 1 &&
        ts.isIdentifier(handler.parameters[0].name) && ts.isBlock(handler.body), 'opaque_route_handler');
      const importedConfig = imported && importedSetup(factory, imported, handler);
      if (imported) demand(!handler.parameters[0].initializer && !handler.parameters[0].dotDotDotToken &&
        (handler.modifiers?.length ?? 0) === 1 && handler.modifiers[0].kind === ts.SyntaxKind.AsyncKeyword,
      'opaque_route_handler');
      routeParam = handler.parameters[0].name;
      const directCall = node => !node.questionDotToken && !node.expression.questionDotToken;
      const routeURLRead = (node, property) => {
        const binding = routeURLBinding(node, property);
        demand(!node.questionDotToken && binding.parent.parent.parent === handler.body &&
          binding.getEnd() < node.getStart() && tracked(binding.name)?.every(use => {
            if (use === binding.name) return true;
            const access = use.parent;
            return ts.isPropertyAccessExpression(access) && access.expression === use &&
              !access.questionDotToken && (['pathname', 'host'].includes(access.name.text) ||
                closedDefaults && ['href', 'search'].includes(access.name.text)) &&
              !assigned(access);
          }), 'mutable_route_url');
        demand(stableRouteIntrinsics(), 'mutable_route_intrinsics');
      };
      const pluginPathBranch = binding => {
        const match = binding?.initializer;
        if (!constDecl(binding) || !ts.isIdentifier(binding.name) ||
          binding.parent.parent.parent !== handler.body || !call(match, 'match') ||
          !directCall(match) || match.arguments.length !== 1) return;
        const [pattern] = match.arguments;
        // The admitted pattern can only match within this literal namespace.
        if (!ts.isRegularExpressionLiteral(pattern) ||
          pattern.text !== String.raw`/^\/_magpie\/plugin\/([0-9a-f]{32})\/(.+)$/`) return;
        const statement = binding.parent.parent;
        const branch = handler.body.statements[handler.body.statements.indexOf(statement) + 1];
        if (!branch || !ts.isIfStatement(branch) || !ts.isIdentifier(branch.expression) ||
          !same(branch.expression, binding.name) || !tracked(binding.name)?.every(use =>
            use === binding.name || use === branch.expression || within(use, branch.thenStatement))) return;
        routeURLRead(match.expression.expression, 'pathname');
        return branch;
      };
      const testRouteCondition = node => {
        if (closedDefaults) {
          if (ts.isBinaryExpression(node)) {
            if (node.operatorToken.kind === ts.SyntaxKind.AmpersandAmpersandToken)
              return testRouteCondition(node.left) && testRouteCondition(node.right);
            if (node.operatorToken.kind === ts.SyntaxKind.BarBarToken)
              return testRouteCondition(node.left) || testRouteCondition(node.right);
          }
          if (ts.isPropertyAccessExpression(node) && !node.questionDotToken &&
              !Object.hasOwn(Object.prototype, node.name.text)) {
            const parameter = emptyDefaults.find(item => same(node.expression, item.name));
            if (parameter && tracked(parameter.name)?.every(use => {
              if (use === parameter.name) return true;
              const access = use.parent;
              return member(access, node.name.text) && access.expression === use && !access.questionDotToken &&
                !assigned(access);
            })) return false;
          }
          if (ts.isPrefixUnaryExpression(node) && node.operator === ts.SyntaxKind.ExclamationToken &&
              call(node.operand, 'test') && directCall(node.operand) && node.operand.arguments.length === 1) {
            const filter = node.operand.expression.expression;
            if (ts.isRegularExpressionLiteral(filter) && filter.text === '/^\\/[\\w./-]*$/') {
              routeURLRead(node.operand.arguments[0], 'pathname');
              return !/^\/[\w./-]*$/.test(pathname);
            }
          }
        }
        const branch = ts.isIdentifier(node) && pluginPathBranch(decl(node));
        if (branch?.expression === node) {
          demand(!pathname.startsWith('/_magpie/plugin/'), 'opaque_plugin_path');
          return false;
        }
        if (ts.isBinaryExpression(node) && node.operatorToken.kind === ts.SyntaxKind.ExclamationEqualsEqualsToken &&
          member(node.left, 'host') && str(node.right) !== undefined) {
          routeURLRead(node.left, 'host');
          return requestURL.host !== str(node.right);
        }
        return testPath(node, pathname);
      };
      const routeReply = use => {
        const invocation = use.parent;
        if (!ts.isCallExpression(invocation) || !directCall(invocation) ||
          !ts.isIdentifier(invocation.expression) || invocation.arguments.length !== 1 ||
          invocation.arguments[0] !== use || !ts.isReturnStatement(invocation.parent) ||
          invocation.parent.expression !== invocation || nearest(invocation, ts.isFunctionLike) !== handler)
          return false;
        const binding = decl(invocation.expression), reply = binding?.initializer;
        if (!constDecl(binding) || blockOf(binding)?.parent !== maker.body ||
          binding.getEnd() >= handler.getStart() || !reply || !ts.isArrowFunction(reply) ||
          reply.parameters.length !== 1 || reply.modifiers?.length) return false;
        const [parameter] = reply.parameters;
        const fulfill = reply.body;
        if (!ts.isIdentifier(parameter.name) || parameter.initializer || parameter.dotDotDotToken ||
          !call(fulfill, 'fulfill') || !directCall(fulfill) || !same(fulfill.expression.expression, parameter.name) ||
          fulfill.arguments.length !== 1 || !tracked(parameter.name)?.every(item =>
            item === parameter.name || item === fulfill.expression.expression)) return false;
        const [options] = fulfill.arguments;
        if (!ts.isObjectLiteralExpression(options) || options.properties.length !== 1)
          return false;
        const [json] = options.properties;
        return ts.isPropertyAssignment(json) && id(json.name, 'json') &&
          ts.isObjectLiteralExpression(json.initializer) && json.initializer.properties.every(property => {
            if (ts.isPropertyAssignment(property) && !ts.isComputedPropertyName(property.name) &&
                property.name.text !== '__proto__') return dataInitializer(property.initializer);
            if (!ts.isSpreadAssignment(property) || !ts.isIdentifier(property.expression)) return false;
            const value = decl(property.expression);
            return value && blockOf(value)?.parent === maker.body && value.initializer &&
              dataFactory(value.initializer);
          });
      };
      demand(tracked(routeParam).every(use => !assigned(use) &&
        (use === routeParam || (ts.isPropertyAccessExpression(use.parent) &&
          ['request', 'fulfill'].includes(use.parent.name.text) && ts.isCallExpression(use.parent.parent) &&
          (!imported || use.parent.parent.expression === use.parent && directCall(use.parent.parent))) ||
          routeReply(use))),
      'route_escapes');
      const empty404 = node => {
        if (!routeMember(node, 'fulfill') || node.arguments.length !== 1 ||
          !directCall(node) || !ts.isObjectLiteralExpression(node.arguments[0]) || node.arguments[0].properties.length !== 2) return false;
        const [status, body] = node.arguments[0].properties;
        return ts.isPropertyAssignment(status) && id(status.name, 'status') &&
          ts.isNumericLiteral(status.initializer) && status.initializer.text === '404' &&
          ts.isPropertyAssignment(body) && id(body.name, 'body') && str(body.initializer) === '';
      };
      const caughtRead = binding => {
        if (!constDecl(binding) || !ts.isIdentifier(binding.name) || !binding.initializer ||
          binding.parent.parent.parent !== handler.body || !ts.isAwaitExpression(binding.initializer)) return;
        const init = binding.initializer.expression;
        if (!call(init, 'catch') || !directCall(init) || init.arguments.length !== 1) return;
        const [fallback] = init.arguments;
        const read = init.expression.expression;
        if (!ts.isArrowFunction(fallback) || fallback.parameters.length || fallback.modifiers?.length ||
          fallback.body.kind !== ts.SyntaxKind.NullKeyword || !call(read, 'readFile') || !directCall(read) ||
          read.arguments.length !== 1 || !ts.isIdentifier(read.arguments[0]))
          return;
        const receiver = read.expression.expression;
        if (!requiredModule(receiver, ['node:fs/promises', 'fs/promises']) ||
          !tracked(receiver)?.every(use => use === receiver || use === decl(receiver)?.name)) return;
        if (hasHostPromise ??= fileNodes.some(node => hostGlobal(node, 'Promise'))) return;
        return read;
      };
      function response(statement) {
        if (ts.isVariableStatement(statement)) {
          demand((statement.declarationList.flags & ts.NodeFlags.Const) !== 0, 'mutable_route_binding');
          for (const binding of statement.declarationList.declarations) {
            const init = binding.initializer;
            const knownPath = call(init, 'join') && requiredModule(init.expression.expression, ['node:path', 'path']);
            const knownURL = init && ts.isNewExpression(init) && hostGlobal(init.expression, 'URL');
            const passive = init && (ts.isArrowFunction(init) || ts.isElementAccessExpression(init));
            if (imported) {
              demand(statement.parent === handler.body && ts.isIdentifier(binding.name), 'opaque_route_initializer');
              if (requestBinding(binding) || init && ts.isArrowFunction(init) && !init.modifiers?.length) continue;
              if (knownURL) {
                const url = init.arguments?.[0];
                const request = url?.expression?.expression;
                demand(init.arguments?.length === 1 && call(url, 'url') && directCall(url) && url.arguments.length === 0 &&
                  (routeRequest(request) || requestBinding(decl(request))) && tracked(binding.name)?.every(use =>
                    use === binding.name || ts.isPropertyAccessExpression(use.parent) &&
                    use.parent.expression === use && ['pathname', 'search', 'searchParams'].includes(use.parent.name.text) &&
                    !use.parent.questionDotToken && !assigned(use.parent)), 'mutable_route_url');
                continue;
              }
              demand(knownPath && directCall(init), 'unknown_route_initializer');
              assetPath(binding.name, pathname);
              continue;
            }
            if (knownPath || knownURL || passive || requestBinding(binding) || pluginPathBranch(binding)) continue;
            const read = caughtRead(binding);
            const terminal = handler.body.statements.at(-1);
            const expression = terminal && peel(terminal.expression);
            demand(read && expression && ts.isConditionalExpression(expression) &&
              same(expression.condition, binding.name), 'unknown_route_initializer');
            assetPath(read.arguments[0], pathname);
          }
          return;
        }
        if (ts.isTryStatement(statement)) {
          const fallback = statement.catchClause?.block.statements;
          demand(!statement.finallyBlock && !statement.catchClause?.variableDeclaration &&
            statement.parent === handler.body && statement === handler.body.statements.at(-1) &&
            statement.tryBlock.statements.length === 1 && fallback?.length === 1, 'opaque_response_try');
          const [success] = statement.tryBlock.statements;
          const [failure] = fallback;
          const failedCall = ts.isExpressionStatement(failure) && ts.isAwaitExpression(failure.expression) &&
            failure.expression.expression;
          demand(empty404(failedCall), 'opaque_response_catch');
          demand(ts.isExpressionStatement(success) && ts.isAwaitExpression(success.expression) &&
            routeMember(success.expression.expression, 'fulfill'), 'opaque_response_try_success');
          const served = response(success);
          demand(served?.kind === 'file', 'opaque_response_try_success');
          return served;
        }
        if (ts.isIfStatement(statement)) {
          const taken = testRouteCondition(statement.expression) ? statement.thenStatement : statement.elseStatement;
          return taken && response(taken);
        }
        if (ts.isBlock(statement)) {
          for (const [index, item] of statement.statements.entries()) {
            const value = response(item);
            if (!value) continue;
            const next = statement.statements[index + 1];
            const terminal = ts.isReturnStatement(item) || value.returns ||
              (!next && statement === handler.body) || (next && ts.isReturnStatement(next) && !next.expression);
            demand(terminal, 'response_can_continue');
            return {...value, returns: value.returns || ts.isReturnStatement(item) || !!next};
          }
          return;
        }
        let fulfill = peel(statement.expression), fileRead, readBinding;
        if (fulfill && ts.isConditionalExpression(fulfill)) {
          demand(statement === handler.body.statements.at(-1) && ts.isExpressionStatement(statement) &&
            ts.isAwaitExpression(statement.expression) && ts.isIdentifier(fulfill.condition), 'opaque_file_response_condition');
          readBinding = decl(fulfill.condition);
          fileRead = caughtRead(readBinding);
          demand(fileRead && readBinding.getStart() < fulfill.getStart() && empty404(fulfill.whenFalse),
            'opaque_file_response_condition');
          fulfill = fulfill.whenTrue;
        }
        demand(routeMember(fulfill, 'fulfill'), 'unproven_fulfillment');
        const options = fulfill.arguments[0];
        demand(fulfill.arguments.length === 1 && options && ts.isObjectLiteralExpression(options), 'opaque_response');
        const properties = new Map();
        for (const item of options.properties) {
          demand(ts.isPropertyAssignment(item) || ts.isShorthandPropertyAssignment(item), 'opaque_response');
          const key = item.name.text;
          demand(key && !properties.has(key), 'opaque_response');
          properties.set(key, item.initializer || item.name);
        }
        const bodyNode = properties.get('body');
        if (fileRead) {
          demand(directCall(fulfill) && bodyNode && ts.isShorthandPropertyAssignment(bodyNode.parent) &&
            checker.getShorthandAssignmentValueSymbol(bodyNode.parent) === symbol(readBinding.name), 'opaque_file_response_body');
        }
        const body = fileRead ?? peel(bodyNode);
        const typeNode = properties.get('contentType');
        if (properties.size === 2 && str(typeNode) === 'text/javascript' && str(body) !== undefined) {
          const script = ts.createSourceFile(pathname, str(body), ts.ScriptTarget.Latest, true, ts.ScriptKind.JS);
          if (pathname === '/boot.js' && !script.parseDiagnostics.length && script.statements.length === 1) {
            const [boot] = script.statements;
            const write = ts.isExpressionStatement(boot) && boot.expression;
            if (write && ts.isBinaryExpression(write) && write.operatorToken.kind === ts.SyntaxKind.EqualsToken &&
              member(write.left, 'bootPrefs') && id(write.left.expression, 'window') &&
              ts.isObjectLiteralExpression(write.right) && write.right.properties.length === 3) {
              const [lang, theme, web] = write.right.properties;
              if (ts.isPropertyAssignment(lang) && id(lang.name, 'lang') &&
                /^[a-z-]+$/i.test(str(lang.initializer) || '') && ts.isPropertyAssignment(theme) &&
                id(theme.name, 'theme') && ['light', 'dark'].includes(str(theme.initializer)) &&
                ts.isPropertyAssignment(web) && id(web.name, 'web') &&
                [ts.SyntaxKind.TrueKeyword, ts.SyntaxKind.FalseKeyword].includes(web.initializer.kind))
                return {kind: 'boot', returns: ts.isReturnStatement(statement), fulfillment_span: span(fulfill)};
            }
          }
          if (!script.parseDiagnostics.length && script.statements.every(statement =>
            ts.isVariableStatement(statement) && statement.modifiers?.length === 1 &&
            statement.modifiers[0].kind === ts.SyntaxKind.ExportKeyword &&
            (statement.declarationList.flags & ts.NodeFlags.Const) !== 0 &&
            statement.declarationList.declarations.every(item => ts.isIdentifier(item.name) && item.initializer &&
              ts.isObjectLiteralExpression(item.initializer) && item.initializer.properties.length === 0)))
            return {kind: 'inert_module', returns: ts.isReturnStatement(statement), fulfillment_span: span(fulfill)};
        }
        if (pathname === '/boot.js' && properties.size === 2 && str(typeNode) === 'text/javascript' &&
            body && ts.isTemplateExpression(body) && body.templateSpans.length === 2) {
          const [locale, setting] = body.templateSpans;
          if (!imported && body.head.text === 'window.bootPrefs = {lang:"' &&
              locale.literal.text === '",theme:"light",web:' && setting.literal.text === '};') {
            const omittedDefault = expression => {
              const index = maker.parameters.findIndex(parameter => same(expression, parameter.name));
              if (index < factory.arguments.length) return;
              const parameter = maker.parameters[index];
              if (parameter && tracked(parameter.name)?.every(use => !assigned(use)))
                return parameter.initializer;
            };
            const defaultLanguage = omittedDefault(locale.expression);
            const defaultWeb = omittedDefault(setting.expression);
            demand(!factory.questionDotToken && !maker.asteriskToken && !maker.modifiers?.length &&
              maker.parent === source && directCall(fulfill) && hasStandardTestImports(true) &&
              /^[a-z-]+$/i.test(str(defaultLanguage) || '') &&
              [ts.SyntaxKind.TrueKeyword, ts.SyntaxKind.FalseKeyword].includes(defaultWeb?.kind) &&
              maker.parameters.every((parameter, index) => ts.isIdentifier(parameter.name) &&
                !parameter.dotDotDotToken && (index < factory.arguments.length ||
                  !parameter.initializer || setupData(parameter.initializer))) &&
              factory.arguments.every(argument => setupData(argument) || ts.isIdentifier(argument) &&
                constDecl(decl(argument)) && decl(argument).getEnd() <= factory.getStart()), 'opaque_boot_defaults');
            return {kind: 'boot', returns: ts.isReturnStatement(statement), fulfillment_span: span(fulfill)};
          }
          const styles = factory.arguments[1], styleVar = decl(styles);
          const loop = styleVar?.parent?.parent;
          const styleParameter = maker.parameters[1]?.name;
          const langParameter = maker.parameters[0]?.name;
          demand(body.head.text === 'window.bootPrefs = {lang:"' && locale.literal.text === '",theme:"' &&
            setting.literal.text === '",web:false};' && /^[a-z-]+$/i.test(str(factory.arguments[0]) || '') &&
            same(locale.expression, langParameter) && same(setting.expression, styleParameter) &&
            tracked(langParameter).every(use => !assigned(use)) && tracked(styleParameter).every(use => !assigned(use)) &&
            constDecl(styleVar) && ts.isForOfStatement(loop) && ts.isArrayLiteralExpression(loop.expression) &&
            loop.expression.elements.every(item => ['light', 'dark'].includes(str(item))), 'opaque_boot_script');
          return {kind: 'boot', returns: ts.isReturnStatement(statement), fulfillment_span: span(fulfill)};
        }
        if (pathname === '/boot.js' && properties.size === 2 && str(typeNode) === 'text/javascript' &&
            body && ts.isTemplateExpression(body) && body.templateSpans.length === 1) {
          const [part] = body.templateSpans;
          if (importedConfig) {
            const serialize = part.expression;
            const values = call(serialize, 'stringify') && serialize.arguments.length === 1 && serialize.arguments[0];
            demand(body.head.text === 'window.bootPrefs = ' && part.literal.text === ';' &&
              values && ts.isObjectLiteralExpression(values) && values.properties.length === 4 &&
              hostGlobal(serialize.expression.expression, 'JSON') &&
              imported.sourceUnits.every(node => !hostGlobal(node, 'JSON') || node === serialize.expression.expression),
            'opaque_boot_json');
            const [langField, themeField, webField, spread] = values.properties;
            const includesParameter = (field, name, index) => ts.isShorthandPropertyAssignment(field) &&
              id(field.name, name) && maker.parameters[index] && ts.isIdentifier(maker.parameters[index].name) &&
              checker.getShorthandAssignmentValueSymbol(field) === symbol(maker.parameters[index].name);
            const web = ts.isPropertyAssignment(webField) && id(webField.name, 'web') && webField.initializer;
            const conditional = ts.isSpreadAssignment(spread) && peel(spread.expression);
            const condition = conditional && ts.isConditionalExpression(conditional) && conditional.condition;
            demand(includesParameter(langField, 'lang', 0) && includesParameter(themeField, 'theme', 1) &&
              /^[a-z-]+$/i.test(str(factory.arguments[0]) || '') &&
              ['light', 'dark'].includes(str(factory.arguments[1])) &&
              web && ts.isPrefixUnaryExpression(web) && web.operator === ts.SyntaxKind.ExclamationToken &&
              ts.isPrefixUnaryExpression(web.operand) && web.operand.operator === ts.SyntaxKind.ExclamationToken &&
              importedConfig.property(web.operand.operand) && id(web.operand.operand.name, 'web') &&
              condition && ts.isBinaryExpression(condition) && condition.operatorToken.kind === ts.SyntaxKind.BarBarToken &&
              [condition.left, condition.right].every(node => importedConfig.property(node) &&
                importedConfig.missingOwn(node.name.text)) &&
              ts.isObjectLiteralExpression(conditional.whenFalse) && !conditional.whenFalse.properties.length,
            'opaque_boot_json');
            return {kind: 'boot', returns: ts.isReturnStatement(statement), fulfillment_span: span(fulfill)};
          }
          if (shared.recovered && body.head.text === 'window.bootPrefs = {lang:"' &&
              part.literal.text === '",theme:"light"};' && same(part.expression, maker.parameters[0]?.name) &&
              tracked(maker.parameters[0].name)?.every(use => !assigned(use))) {
            // Exact host bytes bind the locale to the own keys of its literal dictionary.
            return {kind: 'boot', returns: ts.isReturnStatement(statement), fulfillment_span: span(fulfill)};
          }
          const lang = factory.arguments[0], loopVar = decl(lang);
          const loop = loopVar?.parent?.parent;
          const literalLang = /^[a-z-]+$/i.test(str(lang) || '') &&
            maker.parameters[0] && ts.isIdentifier(maker.parameters[0].name) && !maker.parameters[0].initializer &&
            !maker.parameters[0].dotDotDotToken;
          const loopLang = loop && constDecl(loopVar) && ts.isForOfStatement(loop) &&
            ts.isArrayLiteralExpression(loop.expression) &&
            loop.expression.elements.every(item => /^[a-z-]+$/i.test(str(item) || ''));
          demand(literalLang || loopLang, 'opaque_boot_script');
          const literal = body.head.text === 'window.bootPrefs = {lang:"' &&
            ['",theme:"light",web:false};', '",theme:"light",web:true};'].includes(part.literal.text) &&
            same(part.expression, maker.parameters[0]?.name);
          if (!literal) {
            const serialize = part.expression;
            const values = call(serialize, 'stringify') && serialize.arguments.length === 1 && serialize.arguments[0];
            demand(values && hostGlobal(serialize.expression.expression, 'JSON'), 'opaque_boot_json');
            demand(fileNodes.every(node => {
              if (hostGlobal(node, 'JSON')) {
                const property = node.parent;
                return ts.isPropertyAccessExpression(property) && property.expression === node &&
                  ['parse', 'stringify'].includes(property.name.text) && call(property.parent, property.name.text) &&
                  property.parent.expression === property;
              }
              return !(hostGlobal(node, 'Object') && (member(node.parent, 'prototype') ||
                ts.isElementAccessExpression(node.parent) && node.parent.expression === node));
            }), 'mutable_boot_serializer');
            if (body.head.text === 'window.bootPrefs = {lang:' &&
              (loopLang && part.literal.text === ',theme:"light",web:true};' ||
                literalLang && part.literal.text === ',theme:"light",web:false};') &&
              same(values, maker.parameters[0]?.name) &&
              tracked(maker.parameters[0].name).every(use => !assigned(use)))
              return {kind: 'boot', returns: ts.isReturnStatement(statement), fulfillment_span: span(fulfill)};
            demand(loopLang, 'opaque_boot_script');
            demand(body.head.text === 'window.bootPrefs = ' && part.literal.text === ';' &&
              ts.isObjectLiteralExpression(values) && values.properties.length === 3, 'opaque_boot_json');
            const [langField, themeField, webField] = values.properties;
            demand(ts.isShorthandPropertyAssignment(langField) && id(langField.name, 'lang') &&
              checker.getShorthandAssignmentValueSymbol(langField) === symbol(maker.parameters[0]?.name) &&
              ts.isPropertyAssignment(themeField) && id(themeField.name, 'theme') &&
              str(themeField.initializer) === 'light' && ts.isPropertyAssignment(webField) &&
              id(webField.name, 'web') && webField.initializer.kind === ts.SyntaxKind.TrueKeyword,
            'opaque_boot_json');
          }
          demand(loopLang, 'opaque_boot_script');
          return {kind: 'boot', returns: ts.isReturnStatement(statement), fulfillment_span: span(fulfill)};
        }
        demand(properties.size === 2 && call(body, 'readFile') &&
          requiredModule(body.expression.expression, ['node:fs/promises', 'fs/promises']) &&
          body.arguments.length === 1, 'unproven_response_bytes');
        const file = pathUnderRoot(assetPath(body.arguments[0], pathname));
        const typeBinding = typeNode && (ts.isShorthandPropertyAssignment(typeNode.parent)
          ? checker.getShorthandAssignmentValueSymbol(typeNode.parent)?.valueDeclaration : decl(typeNode));
        const access = imported && typeNode && ts.isElementAccessExpression(typeNode) ? typeNode : typeBinding?.initializer;
        demand(access && ts.isElementAccessExpression(access) && call(access.argumentExpression, 'extname') &&
          requiredModule(access.argumentExpression.expression.expression, ['node:path', 'path']) &&
          access.argumentExpression.arguments.length === 1 && same(access.argumentExpression.arguments[0], body.arguments[0]),
        'unproven_content_type');
        const mimeMap = ts.isIdentifier(access.expression) ? decl(access.expression)?.initializer : access.expression;
        demand(mimeMap && ts.isObjectLiteralExpression(mimeMap) && mimeMap.properties.every(ts.isPropertyAssignment),
          'unproven_content_type');
        const mimeEntries = mimeMap.properties.filter(prop => str(prop.name) === path.extname(file));
        demand(mimeEntries.length === 1, 'unproven_content_type');
        const mime = str(mimeEntries[0].initializer);
        const content = shared.read(file);
        demand(content !== undefined, 'response_not_readable');
        const bytes = Buffer.from(content);
        return {kind: 'file', file: path.posix.relative(root, file), bytes, mime,
          sha256: hash(bytes), returns: ts.isReturnStatement(statement), fulfillment_span: span(fulfill)};
      }
      const result = response(handler.body);
      demand(result, 'missing_route_response');
      return {...result, ...(imported && {route_dependency: imported.dependency}),
        handler_span: span(handler), route_method_span: span(exactMethod(register, 'Page', 'route'))};
    };
    const documents = new Map();
    const parsedScripts = shared.parsedScripts ?? new Map();
    const parseScript = response => {
      const key = `${response.file}:${response.sha256}`;
      if (!parsedScripts.has(key)) {
        const script = ts.createSourceFile(response.file, response.bytes.toString('utf8'), ts.ScriptTarget.Latest,
          true, ts.ScriptKind.JS);
        ts.bindSourceFile(script, {});
        parsedScripts.set(key, {script, nodes: nodes(script)});
      }
      return parsedScripts.get(key);
    };
    function documentFor(register, navigation) {
      if (documents.has(register)) return documents.get(register);
      const [destination, options] = navigation.arguments;
      const urlText = str(destination);
      const timeout = options && ts.isObjectLiteralExpression(options) && options.properties.length === 1
        ? options.properties[0] : undefined;
      const literalTimeout = timeout && ts.isPropertyAssignment(timeout) &&
        (id(timeout.name, 'timeout') || str(timeout.name) === 'timeout') &&
        ts.isNumericLiteral(timeout.initializer) && Number.isFinite(Number(timeout.initializer.text));
      demand((navigation.arguments.length === 1 || navigation.arguments.length === 2 && literalTimeout) &&
        urlText && /^https?:\/\//.test(urlText) &&
        URL.canParse(urlText), 'opaque_navigation');
      const url = new URL(urlText);
      const html = routeFactory(register, url);
      demand(html.kind === 'file' && html.mime === 'text/html', 'response_is_not_html');
      const scripts = [];
      const requests = [url.href];
      const document = shared.document(html.file);
      demand(document && document.sha256 === html.sha256, 'html_not_admitted');
      const tags = document.scripts;
      let writesBootPrefs = false;
      for (const tag of tags) {
        const resource = new URL(tag.src, url);
        demand(resource.origin === url.origin && !resource.search && !resource.hash, 'unproven_script_url');
        requests.push(resource.href);
        const response = routeFactory(register, resource);
        demand(response.kind !== 'inert_module', 'module_loaded_as_classic_script');
        writesBootPrefs ||= response.kind === 'boot';
        if (response.kind !== 'file') continue;
        demand(response.mime === 'text/javascript' &&
          response.file === path.posix.join(path.posix.dirname(html.file), tag.src), 'response_is_not_script');
        const parsed = parseScript(response), {script} = parsed;
        demand(!ts.isExternalModule(script) && !script.parseDiagnostics.length, 'invalid_classic_script');
        scripts.push({...parsed, response, scriptSpan: [tag.start, tag.end], url: resource.href});
      }
      const imports = new Map();
      const loadModule = (specifier, from) => {
        if (!specifier || !/^(?:\/(?!\/)|\.\.?\/)[-A-Za-z0-9._/]+$/.test(specifier)) return;
        const resource = new URL(specifier, from);
        if (resource.origin !== url.origin) return;
        if (!imports.has(resource.href)) {
          let found;
          try {
            const response = routeFactory(register, resource);
            if (response.kind === 'inert_module') found = {url: resource.href, nodes: []};
            if (response.kind === 'file' && response.mime === 'text/javascript') {
              const parsed = parseScript(response);
              if (!parsed.script.parseDiagnostics.length) found = {url: resource.href, nodes: parsed.nodes, response};
            }
          } catch (error) { if (!error.proofRejected) throw error; }
          imports.set(resource.href, found);
        }
        return imports.get(resource.href);
      };
      const result = {html, scripts, url: url.href, loadModule, writesBootPrefs, requests};
      documents.set(register, result);
      return result;
    }
    const callbackContext = node => nearest(node, n => (ts.isArrowFunction(n) || ts.isFunctionExpression(n)) &&
      exactMethod(n.parent, 'Page', 'evaluate') && n.parent.arguments[0] === n);
    const isAfterUse = (use, page, block, evaluate) => {
      if (!ts.isAwaitExpression(evaluate.parent) || evaluate.parent.expression !== evaluate ||
          !ts.isExpressionStatement(evaluate.parent.parent) || evaluate.parent.parent.parent !== block) return false;
      const enclosingTest = block.parent, invocation = enclosingTest.parent;
      if (!ts.isArrowFunction(enclosingTest) || enclosingTest.parameters.length !== 1 ||
          !ts.isCallExpression(invocation) || invocation.questionDotToken || invocation.arguments.length !== 2 ||
          invocation.arguments[1] !== enclosingTest || !ts.isIdentifier(invocation.expression) ||
          !requiredModule(invocation.expression, ['node:test']) || !hasStandardTestImports()) return false;
      const input = decl(invocation.expression);
      if (!input || !ts.isBindingElement(input) || input.initializer || input.dotDotDotToken ||
          !id(input.propertyName ?? input.name, 'test')) return false;
      const context = enclosingTest.parameters[0], hook = nearest(use, operation => call(operation, 'after'));
      if (!ts.isIdentifier(context.name) || context.initializer || context.dotDotDotToken ||
          !hook || !same(hook.expression.expression, context.name) || hook.questionDotToken ||
          hook.expression.questionDotToken || !ts.isExpressionStatement(hook.parent) || hook.parent.parent !== block ||
          hook.arguments.length !== 1 || !ts.isArrowFunction(hook.arguments[0]) || !within(use, hook.arguments[0]))
        return false;
      return tracked(context.name)?.every(ref => {
        if (ref === context.name || ref === hook.expression.expression) return true;
        const callback = callbackContext(ref);
        return callback && same(callback.parent.expression.expression, page);
      });
    };
    const matchingCall = (node, name) => exactMethod(node, 'Page', name) &&
      ts.isIdentifier(node.expression.expression);
    const storageInit = operation => {
      const [callback] = operation.arguments;
      if (operation.arguments.length !== 1 || !ts.isArrowFunction(callback) || callback.parameters.length ||
        callback.modifiers?.length || !ts.isBlock(callback.body) || callback.body.statements.length !== 1) return false;
      const [statement] = callback.body.statements;
      return ts.isTryStatement(statement) && !statement.finallyBlock && statement.catchClause &&
        !statement.catchClause.variableDeclaration && !statement.catchClause.block.statements.length &&
        statement.tryBlock.statements.length > 0 && statement.tryBlock.statements.every(item => {
          if (!ts.isExpressionStatement(item) || !call(item.expression, 'setItem')) return false;
          const write = item.expression;
          return !write.questionDotToken && !write.expression.questionDotToken &&
            hostGlobal(write.expression.expression, 'localStorage') &&
            write.arguments.length === 2 && write.arguments.every(argument => str(argument) !== undefined);
        });
    };
    const closedEvaluationHandle = (operation, page, block) => {
      const awaited = operation.parent, binding = awaited.parent;
      if (operation.arguments.length !== 1 || !ts.isAwaitExpression(awaited) || !constDecl(binding) ||
        binding.initializer !== awaited || !ts.isIdentifier(binding.name) || blockOf(binding)?.parent !== block)
        return false;
      return tracked(binding.name)?.every(use => {
        const evaluate = use.parent;
        return use === binding.name || exactMethod(evaluate, 'Page', 'evaluate') &&
          same(evaluate.expression.expression, page) && evaluate.arguments.length === 2 &&
          evaluate.arguments[1] === use && ts.isAwaitExpression(evaluate.parent);
      });
    };
    const indexedLocatorWait = (locator, css, block) => {
      if (locator.arguments.length !== 1 || typeof css !== 'string' ||
          !/^#[-\w]+ \.[-\w]+\[[-\w]+\]$/.test(css)) return;
      const nth = locator.parent.parent;
      if (!call(nth, 'nth') || nth.expression.expression !== locator || nth.questionDotToken ||
          nth.expression.questionDotToken || nth.arguments.length !== 1 || !ts.isNumericLiteral(nth.arguments[0]) ||
          !Number.isSafeInteger(Number(nth.arguments[0].text))) return;
      const wait = nth.parent.parent;
      if (!call(wait, 'waitFor') || wait.expression.expression !== nth || wait.questionDotToken ||
          wait.expression.questionDotToken || wait.arguments.length ||
          !ts.isAwaitExpression(wait.parent) || wait.parent.expression !== wait ||
          !ts.isExpressionStatement(wait.parent.parent) || wait.parent.parent.parent !== block) return;
      const unit = exactMethod(locator, 'Page', 'locator')?.getSourceFile();
      if (!unit || exactMethod(nth, 'Locator', 'nth')?.getSourceFile() !== unit ||
          exactMethod(wait, 'Locator', 'waitFor')?.getSourceFile() !== unit) return;
      return wait;
    };
    const jsonRouteSuffix = operation => {
      const [pattern, callback] = operation.arguments;
      const glob = str(pattern);
      if (operation.questionDotToken || operation.expression.questionDotToken || operation.arguments.length !== 2 ||
          !glob || !/^\*\*\/api\/[-\w]+$/.test(glob) || !ts.isArrowFunction(callback) ||
          callback.modifiers?.length || callback.parameters.length !== 1) return;
      const [parameter] = callback.parameters, fulfill = callback.body;
      if (!ts.isIdentifier(parameter.name) || parameter.initializer || parameter.dotDotDotToken ||
          !call(fulfill, 'fulfill') || !same(fulfill.expression.expression, parameter.name) ||
          fulfill.questionDotToken || fulfill.expression.questionDotToken ||
          !exactMethod(fulfill, 'Route', 'fulfill') || fulfill.arguments.length !== 1) return;
      const [reply] = fulfill.arguments;
      if (!ts.isObjectLiteralExpression(reply) || reply.properties.length !== 2) return;
      const [status, json] = reply.properties;
      if (!ts.isPropertyAssignment(status) || !id(status.name, 'status') ||
          !ts.isNumericLiteral(status.initializer) || !/^[45]\d\d$/.test(status.initializer.text) ||
          !ts.isPropertyAssignment(json) || !id(json.name, 'json') ||
          !/^[a-z0-9 ]+$/i.test(stringOption(json.initializer, 'error') ?? '')) return;
      return glob.slice(2);
    };
    let fileRoutes;
    function proveCall(node) {
      const {expression: callee} = node;
      const callback = callbackContext(node);
      demand(callback, 'no_page_callback');
      const callbackNodes = subtreeNodes(callback);
      const name = ts.escapeLeadingUnderscores(callee.text);
      demand(!symbol(callee)?.declarations?.some(item => within(item, callback)) &&
        !callbackNodes.some(item => item.locals?.has(name) ||
          (ts.isFunctionExpression(item) || ts.isClassExpression(item)) && id(item.name, callee.text)), 'callback_shadow');
      const evaluate = callback.parent;
      const evaluateStatement = blockOf(evaluate);
      demand(evaluateStatement, 'no_lexical_block');
      const page = evaluate.expression.expression;
      const binding = decl(page), origin = pageOrigin(binding);
      const pageBlock = origin && blockOf(binding)?.parent;
      const evaluateBlock = evaluateStatement.parent;
      const loop = evaluateBlock.parent;
      // Every use in the loop body can precede this call on a later iteration.
      const repeats = pageBlock && pageBlock !== evaluateBlock && ts.isForOfStatement(loop) &&
        !loop.awaitModifier && loop.statement === evaluateBlock && loop.parent === pageBlock;
      demand(pageBlock && (pageBlock === evaluateBlock || repeats), 'no_local_page_origin');
      if (repeats) {
        const loopInput = decl(loop.expression);
        const iterable = constDecl(loopInput) && tracked(loop.expression)?.every(use =>
          use === loopInput.name || use === loop.expression) ? loopInput.initializer : loop.expression;
        const literalList = node => node && (str(node) !== undefined ||
          ts.isArrayLiteralExpression(node) && node.elements.every(literalList));
        demand(iterable && ts.isArrayLiteralExpression(iterable) && literalList(iterable), 'opaque_loop_iteration');
      }
      const routes = [], navigations = [], initScripts = [], indexedWaits = [];
      const callbacks = [];
      for (const use of tracked(page)) {
        const nextIteration = repeats && within(use, evaluateBlock);
        if (use === binding.name || use === page || (!nextIteration && use.getStart() >= evaluate.getStart())) continue;
        if (!repeats && isAfterUse(use, page, pageBlock, evaluate)) continue;
        const access = use.parent;
        demand(ts.isPropertyAccessExpression(access) && access.expression === use && ts.isCallExpression(access.parent) &&
          access.parent.expression === access && exactMethod(access.parent, 'Page', access.name.text), 'page_escapes_or_mutates');
        if (['route', 'goto'].includes(access.name.text)) {
          demand(ts.isAwaitExpression(access.parent.parent) && ts.isExpressionStatement(access.parent.parent.parent) &&
            access.parent.parent.parent.parent === pageBlock, 'conditional_route_or_navigation');
          (access.name.text === 'route' ? routes : navigations).push(access.parent);
        } else {
          const args = access.parent.arguments;
          const timeout = ['setDefaultTimeout', 'setDefaultNavigationTimeout'].includes(access.name.text) &&
            args.length === 1 && ts.isNumericLiteral(args[0]);
          if (timeout || access.name.text === 'url' && args.length === 0) {
            demand(passiveLibrary(exactMethod(access.parent, 'Page', access.name.text)),
              timeout ? 'unproven_timeout_setting' : 'unproven_page_url');
            continue;
          }
          const operation = access.parent;
          // Exact host bytes bind the immutable #status alias to passive locator reads.
          if (shared.recovered && access.name.text === 'locator' &&
              passiveLibrary(exactMethod(operation, 'Page', 'locator'))) continue;
          if (access.name.text === 'waitForTimeout' && !operation.questionDotToken && !access.questionDotToken &&
              args.length === 1 && ts.isNumericLiteral(args[0]) && /^[0-9]+$/.test(args[0].text) &&
              Number.isSafeInteger(Number(args[0].text)) && ts.isAwaitExpression(operation.parent) &&
              operation.parent.expression === operation && passiveLibrary(exactMethod(operation, 'Page', 'waitForTimeout')))
            continue;
          if (access.name.text === 'locator' && !operation.questionDotToken && !access.questionDotToken &&
            operation.arguments.length >= 1 && operation.arguments.length <= 2) {
            const [selector] = operation.arguments;
            const selectorBinding = ts.isIdentifier(selector) ? decl(selector) : undefined;
            const css = str(selector) ?? (constDecl(selectorBinding) &&
              selectorBinding.getEnd() < selector.getStart() && tracked(selector)?.every(use => !assigned(use))
              ? str(selectorBinding.initializer) : undefined);
            const member = operation.parent;
            const read = member.parent;
            const name = member.name?.text;
            const locatorArgs = operation.arguments.length === 1 ||
              name === 'count' && !!stringOption(operation.arguments[1], 'hasText');
            const readArgs = ts.isCallExpression(read) && (!read.arguments.length ||
              name === 'waitFor' && read.arguments.length === 1 && stringOption(read.arguments[0], 'state') === 'attached');
            if (typeof css === 'string' && /^(?:[.#][-\w]+)+(?:\[[-\w]+="[-\w#]+"\])?(?: [.#][-\w]+)?$/.test(css) &&
              ['waitFor', 'isVisible', 'count'].includes(name) && locatorArgs && readArgs &&
              exactMethod(read, 'Locator', name) && read.expression === member && member.expression === operation &&
              !read.questionDotToken && !member.questionDotToken && ts.isAwaitExpression(read.parent) &&
              read.parent.expression === read) {
              demand(passiveLibrary(exactMethod(operation, 'Page', 'locator')), 'unproven_locator_wait');
              continue;
            }
            const wait = indexedLocatorWait(operation, css, pageBlock);
            if (wait) {
              indexedWaits.push(wait);
              continue;
            }
          }
          if (access.name.text === 'addInitScript') {
            demand(!operation.questionDotToken && !access.questionDotToken && ts.isAwaitExpression(operation.parent) &&
              ts.isExpressionStatement(operation.parent.parent) && operation.parent.parent.parent === pageBlock &&
              storageInit(operation), 'opaque_init_script');
            initScripts.push(operation);
            continue;
          }
          if (access.name.text === 'evaluateHandle')
            demand(!operation.questionDotToken && !access.questionDotToken &&
              closedEvaluationHandle(operation, page, pageBlock), 'opaque_evaluation_handle');
          if (!['on', 'evaluate', 'waitForFunction', 'evaluateHandle'].includes(access.name.text))
            throw Object.assign(new Error('unknown_page_operation'), {proofRejected: true, operation: access.name.text});
          if (['evaluate', 'waitForFunction', 'evaluateHandle'].includes(access.name.text)) {
            const argument = access.parent.arguments[0];
            demand(argument && (ts.isArrowFunction(argument) || ts.isFunctionExpression(argument)),
              'opaque_prior_callback');
            callbacks.push(argument);
          }
        }
      }
      const [primary, secondary] = routes;
      const [navigation] = navigations;
      const suffix = secondary && jsonRouteSuffix(secondary);
      demand(navigations.length === 1 && primary?.getStart() < navigation.getStart() &&
        (routes.length === 1 && !indexedWaits.length || routes.length === 2 && suffix &&
          !repeats && indexedWaits.length === 1 && navigation.getEnd() < indexedWaits[0].getStart() &&
          indexedWaits[0].getEnd() < secondary.getStart()), 'no_unique_route_and_navigation');
      demand(initScripts.length <= 1 && initScripts.every(script => script.getStart() < navigations[0].getStart()),
        'opaque_init_script_order');
      fileRoutes ??= fileNodes.filter(other => call(other, 'route'));
      for (const other of fileRoutes) {
        if (other.getStart() < binding.getStart() ||
            (other.getStart() > evaluate.getStart() && !(repeats && within(other, evaluateBlock))) ||
            routes.includes(other) || !within(other, pageBlock)) continue;
        const receiver = other.expression.expression;
        demand(!same(receiver, page) && matchingCall(other, 'route') && pageOrigin(decl(receiver)), 'unrelated_route');
      }
      const {html, scripts, url, loadModule, writesBootPrefs, requests} = documentFor(primary, navigation);
      if (secondary) demand(html.route_dependency && passiveLibrary(exactMethod(secondary, 'Page', 'route')),
        'unproven_secondary_route');
      demand(!writesBootPrefs || callee.text !== 'bootPrefs', 'script_binding_write');
      const matches = [];
      for (const {script, response, scriptSpan} of scripts) {
        for (const item of topLevelDeclarations(script).get(callee.text) ?? [])
          matches.push({item, response, scriptSpan});
      }
      if (shared.admittedOnly) demand(matches.length === 1, 'no_unique_classic_function');
      const imported = new Map();
      const inertImport = (specifier, from, depth = 0) => {
        if (depth >= 8 || imported.size >= 64) return false;
        const module = loadModule(specifier, from);
        if (!module) return false;
        if (imported.has(module.url)) return true;
        imported.set(module.url, module.response);
        return !hazardousBinding(module.nodes, callee.text, nested => inertImport(nested, module.url, depth + 1));
      };
      for (const prior of callbacks)
        demand(!hazardousBinding(subtreeNodes(prior), callee.text, specifier => inertImport(specifier, url)),
          'prior_callback_binding_write');
      demand(!hazardousBinding(callbackNodes, callee.text, specifier => inertImport(specifier, url)),
        'callback_binding_write');
      for (const {nodes: scriptNodes, response, url: scriptUrl} of scripts) {
        const hazard = hazardousBinding(scriptNodes, callee.text, specifier => inertImport(specifier, scriptUrl));
        if (hazard) throw Object.assign(new Error('script_binding_write'), {
          proofRejected: true, detail: {file: response.file, expression: hazard.getText().slice(0, 140)},
        });
      }
      if (suffix) {
        // In the checked Playwright runtime, **/literal is anchored at the end of the URL.
        demand([...requests, ...imported.keys()].every(request => {
          const actual = new URL(request);
          actual.hash = '';
          return !actual.href.endsWith(suffix) && !actual.pathname.endsWith(suffix);
        }), 'secondary_route_matches_page_resource');
      }
      demand(matches.length === 1, 'no_unique_classic_function');
      const declaration = matches[0].item;
      const kind = ts.isFunctionDeclaration(declaration) ? 'FunctionDeclaration' :
        constDecl(declaration) && declaration.initializer && ts.isArrowFunction(declaration.initializer)
          ? 'ConstFunction' : undefined;
      demand(kind, 'no_unique_classic_function');
      const {item, response, scriptSpan} = matches[0];
      return {file: relative, sha256: hash(source.text), start: span(node)[0], end: span(node)[1],
        name: callee.text, callee_span: span(callee), callback_span: span(callback),
        evaluate_span: span(evaluate), page_binding_span: span(binding.name), new_page_span: span(origin),
        prior_evaluations: callbacks.filter(prior => call(prior.parent, 'evaluate')).map(prior => ({
          span: span(prior.parent), calls_same_name: subtreeNodes(prior).some(n =>
            ts.isCallExpression(n) && id(n.expression, callee.text)),
        })),
        route_span: span(routes[0]), navigation_span: span(navigations[0]), navigation: url,
        html: {file: html.file, sha256: html.sha256, handler_span: html.handler_span,
        fulfillment_span: html.fulfillment_span, classic_tag_span: scriptSpan, bytes: html.bytes.length},
        ...(html.route_dependency && {route_dependency: html.route_dependency}),
        script_dependencies: [...new Map([...scripts.map(script => script.response), ...imported.values()]
          .filter(Boolean).map(dep => [dep.file, {file: dep.file, sha256: dep.sha256}])).values()],
        target: {file: response.file, sha256: response.sha256, kind, name_span: span(item.name),
        declaration_span: span(item), fulfillment_span: response.fulfillment_span, bytes: response.bytes.length}};
    }
    const inspectSessionProviderReload = ({api, permitted, locate, same}) => {
      const load = locate('loadProviders'), now = locate('loadProvidersNow'), early = locate('providersEarly');
      const prefetch = locate('prefetchProviders'), providers = locate('providers');
      if (!load?.body || !now?.body || !early || !prefetch?.body || !providers || !permitted(load, now, early, providers)) return;
      const call = (node, callee, count) => node && ts.isCallExpression(node) && !node.questionDotToken &&
        same(node.expression, callee) && node.arguments.length === count;
      const read = node => call(node, api, 1) && str(node.arguments[0]) === 'providers';
      const declared = node => ts.isVariableDeclaration(node) && ts.isIdentifier(node.name) && node;
      const statements = now.body.statements;
      const writes = subtreeNodes(now).filter(node => same(node, providers) && assigned(node));
      const assignment = node => node && ts.isBinaryExpression(node) && node.operatorToken.kind === ts.SyntaxKind.EqualsToken && node;
      if (writes.length !== 2 || !writes.every(node => assignment(node.parent)?.left === node)) return;
      const ready = writes[1], committed = ready.parent.parent;
      const index = statements.indexOf(committed);
      const proceed = index >= 2 && statements[index - 1], store = index >= 2 && statements[index - 2];
      const next = store && ts.isVariableStatement(store) && store.declarationList.declarations.length === 1 &&
        declared(store.declarationList.declarations[0]);
      if (!next || !next.initializer || !ts.isAwaitExpression(next.initializer) ||
          !same(ready.parent.right, next) || !proceed || !ts.isIfStatement(proceed) ||
          !ts.isReturnStatement(proceed.thenStatement) || proceed.thenStatement.expression) return;
      const conjunction = proceed.expression, comparison = conjunction.right;
      const local = node => node && scopeBinding(node, api.getSourceFile())?.valueDeclaration;
      const kept = local(conjunction.left), fresh = local(next.initializer.expression);
      if (!ts.isBinaryExpression(conjunction) || conjunction.operatorToken.kind !== ts.SyntaxKind.AmpersandAmpersandToken ||
          !ts.isBinaryExpression(comparison) || comparison.operatorToken.kind !== ts.SyntaxKind.ExclamationEqualsEqualsToken ||
          !same(comparison.left, providers) || !same(comparison.right, kept) ||
          !kept || kept.initializer?.kind !== ts.SyntaxKind.NullKeyword ||
          !fresh || fresh.initializer?.kind !== ts.SyntaxKind.NullKeyword) return;
      const freshWrites = subtreeNodes(now).filter(node => same(node, fresh) && assigned(node));
      if (freshWrites.length !== 2) return;
      const [maybe, required] = freshWrites.map(node => node.parent);
      const fetchEarly = maybe.right, directRead = required.right;
      const borrowed = ts.isConditionalExpression(fetchEarly) && local(fetchEarly.condition);
      if (!assignment(maybe) || !borrowed || !same(borrowed.initializer, early) ||
          !member(fetchEarly.whenTrue, 'read') || !same(fetchEarly.whenTrue.expression, borrowed) ||
          !read(fetchEarly.whenFalse) || required.operatorToken.kind !== ts.SyntaxKind.BarBarEqualsToken || !read(directRead)) return;
      const earlyWrites = subtreeNodes(api.getSourceFile()).filter(node => same(node, early) && assigned(node));
      const populated = earlyWrites.map(node => assignment(node.parent)?.right).filter(node => node && node.kind !== ts.SyntaxKind.NullKeyword);
      if (populated.length !== 1 || !within(populated[0], prefetch) || !ts.isObjectLiteralExpression(populated[0]) ||
          populated[0].properties.length !== 1) return;
      const field = populated[0].properties[0];
      if (!ts.isPropertyAssignment(field) || !id(field.name, 'read') || !read(field.initializer)) return;
      const script = api.getSourceFile();
      const operator = (node, kind) => node && ts.isBinaryExpression(node) && node.operatorToken.kind === kind && node;
      const mounted = populated[0].parent.parent;
      if (!declared(mounted) || mounted.parent.parent.parent !== prefetch.body) return;
      const mountedUses = subtreeNodes(prefetch).filter(node => node !== mounted.name && same(node, mounted));
      const then = mountedUses.map(node => node.parent).find(node => member(node, 'read') && member(node.parent, 'then'));
      const settlement = then?.parent.parent;
      if (!settlement || !ts.isCallExpression(settlement) || settlement.expression !== then.parent ||
          settlement.arguments.length !== 2 || settlement.questionDotToken) return;
      const [accepted, rejected] = settlement.arguments;
      if (!ts.isArrowFunction(accepted) || accepted.modifiers?.length || accepted.parameters.length !== 1 ||
          !ts.isBlock(accepted.body) || !ts.isArrowFunction(rejected) || rejected.modifiers?.length ||
          rejected.parameters.length || !ts.isBlock(rejected.body)) return;
      const got = accepted.body.statements[0];
      const save = got && ts.isExpressionStatement(got) && assignment(got.expression);
      if (!save || !member(save.left, 'got') || !same(save.left.expression, mounted) ||
          !same(save.right, accepted.parameters[0]) || subtreeNodes(accepted).some(node =>
            node !== save.right && node !== accepted.parameters[0].name && same(node, accepted.parameters[0]))) return;
      if (!mountedUses.every(node => node === then.expression || node === save.left.expression ||
          operator(node.parent, ts.SyntaxKind.EqualsEqualsEqualsToken)?.right === node &&
          same(node.parent.left, early) && within(node, rejected))) return;
      if (earlyWrites.some(node => !assignment(node.parent) ||
          node !== populated[0].parent.left && node.parent.right.kind !== ts.SyntaxKind.NullKeyword)) return;
      const borrowedUses = subtreeNodes(now).filter(node => node !== borrowed.name && same(node, borrowed));
      if (!borrowedUses.every(node => node === fetchEarly.condition || node === fetchEarly.whenTrue.expression ||
          member(node.parent, 'got') && node.parent.expression === node && !assigned(node.parent))) return;
      const keptWrites = subtreeNodes(now).filter(node => same(node, kept) && assigned(node));
      const readKept = node => member(node, 'got') && same(node.expression, borrowed);
      const goodRace = node => {
        const race = node && ts.isAwaitExpression(node) && node.expression;
        if (!race || !ts.isCallExpression(race) || race.arguments.length !== 1 || !member(race.expression, 'race') ||
            !id(race.expression.expression, 'Promise') || scopeBinding(race.expression.expression, script)) return false;
        const input = race.arguments[0];
        if (!ts.isArrayLiteralExpression(input) || input.elements.length !== 2) return false;
        const [current, previous] = input.elements;
        return ts.isCallExpression(current) && member(current.expression, 'then') && same(current.expression.expression, fresh) &&
          current.arguments.length === 2 && current.arguments.every(arg => ts.isArrowFunction(arg) &&
            !arg.modifiers?.length && !arg.parameters.length && arg.body.kind === ts.SyntaxKind.NullKeyword) &&
          ts.isCallExpression(previous) && member(previous.expression, 'catch') && call(previous.expression.expression, api, 1) &&
          str(previous.expression.expression.arguments[0]) === 'providers?last=1' && previous.arguments.length === 1 &&
          ts.isArrowFunction(previous.arguments[0]) && !previous.arguments[0].modifiers?.length &&
          !previous.arguments[0].parameters.length && previous.arguments[0].body.kind === ts.SyntaxKind.NullKeyword;
      };
      if (keptWrites.length !== 3 || !keptWrites.map(node => assignment(node.parent)?.right).every((value, index) =>
          index === 0 ? readKept(value) : index === 1 ? goodRace(value) : value?.kind === ts.SyntaxKind.NullKeyword)) return;
      const firstInstall = writes[0].parent;
      const keptGuard = firstInstall.parent.parent.parent;
      if (!same(firstInstall.right, kept) || !ts.isIfStatement(keptGuard) ||
          !same(keptGuard.expression, kept) || keptGuard.thenStatement !== firstInstall.parent.parent) return;
      const pending = subtreeNodes(load).filter(node => declared(node) && call(node.initializer, now, 0));
      const returns = subtreeNodes(load).filter(ts.isReturnStatement);
      if (pending.length !== 1 || returns.length !== 2 || !same(returns[1].expression, pending[0]) ||
          !member(returns[0].expression, 'first') || !same(returns[0].expression.expression, load)) return;
      const allowed = node => member(node, 'first') && same(node.expression, load);
      const first = subtreeNodes(api.getSourceFile()).filter(node => allowed(node) && assigned(node));
      if (first.length !== 2 || !first.every(node => assignment(node.parent) && within(node, load) &&
          (same(node.parent.right, pending[0]) || node.parent.right.kind === ts.SyntaxKind.NullKeyword))) return;
      const action = locate('providerAction');
      if (!action || !ts.isFunctionDeclaration(action) || !action.body || action.parameters.length !== 6 ||
          str(action.parameters[3].initializer) !== 'provider/' || action.parameters[4].initializer ||
          action.parameters[5].initializer) return;
      const [verb, body, , prefix, before] = action.parameters;
      const response = subtreeNodes(action).filter(node => same(node, providers) && assigned(node));
      const initial = assignment(response[0]?.parent), install = initial && initial.parent;
      const tryBlock = install && install.parent;
      const prior = tryBlock?.statements?.[0];
      const awaited = initial && ts.isAwaitExpression(initial.right) && initial.right.expression;
      const endpoint = awaited && operator(awaited.arguments?.[0], ts.SyntaxKind.PlusToken);
      if (response.length !== 3 || !install || !ts.isExpressionStatement(install) ||
          !ts.isTryStatement(tryBlock.parent) || tryBlock.parent.tryBlock !== tryBlock ||
          tryBlock.statements[1] !== install || !prior || !ts.isIfStatement(prior) || prior.elseStatement ||
          !same(prior.expression, before) || !ts.isExpressionStatement(prior.thenStatement) ||
          !ts.isAwaitExpression(prior.thenStatement.expression) || !call(prior.thenStatement.expression.expression, before, 0) ||
          !call(awaited, api, 2) || !endpoint || !same(endpoint.left, prefix) || !same(endpoint.right, verb) ||
          !same(awaited.arguments[1], body) || action.parameters.some(parameter =>
            subtreeNodes(action).some(node => same(node, parameter) && assigned(node)))) return;
      const earlyTop = action.body.statements[3];
      if (!ts.isIfStatement(earlyTop) || earlyTop.elseStatement || !ts.isReturnStatement(earlyTop.thenStatement)) return;
      const deleted = operator(earlyTop.expression, ts.SyntaxKind.AmpersandAmpersandToken);
      const isDelete = deleted && operator(deleted.left, ts.SyntaxKind.EqualsEqualsEqualsToken);
      if (!isDelete || !same(isDelete.left, verb) || str(isDelete.right) !== 'delete') return;
      return {load, now, fresh, ready, prefetch, action, providers, writes, response};
    };
    const inspectSessionModelJson = ({api, scripts, load, assets, generated, callbacks = [], providerCopy = false}) => {
      const script = api.getSourceFile();
      const unit = subtreeNodes(script);
      const same = (node, declaration) => !!node && ts.isIdentifier(node) &&
        scopeBinding(node, script)?.valueDeclaration === declaration;
      const binding = node => !!node && ts.isIdentifier(node) && scopeBinding(node, script)?.valueDeclaration;
      const top = name => script.statements.flatMap(statement => ts.isVariableStatement(statement)
        ? [...statement.declarationList.declarations] : [statement]).filter(node => id(node.name, name));
      const single = rows => rows.length === 1 ? rows[0] : undefined;
      const request = single(top('apiRequest')), cache = single(top('readsSame'));
      const notify = single(top('noteAccounts')), flight = single(top('providerFlight'));
      const isAsync = node => node && ts.isFunctionDeclaration(node) && node.body &&
        node.modifiers?.length === 1 && node.modifiers[0].kind === ts.SyntaxKind.AsyncKeyword;
      if (!isAsync(api) || !isAsync(request) || !cache || !notify || !flight ||
          flight.initializer?.kind !== ts.SyntaxKind.NullKeyword || api.parameters.length !== 4 ||
          request.parameters.length !== 4) return;
      const callOf = (node, count) => node && ts.isCallExpression(node) && !node.questionDotToken &&
        !node.expression.questionDotToken && !node.typeArguments?.length &&
        (count === undefined || node.arguments.length === count) && !node.arguments.some(ts.isSpreadElement);
      const direct = (node, input, count) => callOf(node, count) && same(node.expression, input);
      const op = (node, kind) => node && ts.isBinaryExpression(node) && node.operatorToken.kind === kind && node;
      const equals = node => op(node, ts.SyntaxKind.EqualsEqualsEqualsToken);
      const and = node => op(node, ts.SyntaxKind.AmpersandAmpersandToken);
      const add = node => op(node, ts.SyntaxKind.PlusToken);
      const minus = node => node && ts.isPrefixUnaryExpression(node) &&
        node.operator === ts.SyntaxKind.ExclamationToken && node.operand;
      const regex = (node, text, declaration) => callOf(node, 1) && member(node.expression, 'test') &&
        ts.isRegularExpressionLiteral(node.expression.expression) && node.expression.expression.text === text &&
        same(node.arguments[0], declaration);
      const forwards = (node, declaration, fields) => direct(node, declaration, fields.length) &&
        node.arguments.every((arg, index) => same(arg, fields[index]));
      const [apiPath, apiBody] = api.parameters;
      const [requestPath, requestBody] = request.parameters;
      const gate = api.body.statements[0];
      const condition = gate && ts.isIfStatement(gate) && and(gate.expression);
      const check = condition && and(condition.left);
      const noBody = check && equals(check.left);
      if (!noBody || !same(noBody.left, apiBody) || !id(noBody.right, 'undefined') ||
          !regex(check.right, '/^providers(?:\\?|$)/', apiPath) ||
          !regex(minus(condition.right), '/[?&]last=1(&|$)/', apiPath) ||
          !cache.initializer || !ts.isArrowFunction(cache.initializer) || cache.initializer.parameters.length !== 1 ||
          !regex(cache.initializer.body, '/^sessions(\\?|$)|^sessions\\/stats\\?/', cache.initializer.parameters[0])) return;
      const get = (block, test) => single(subtreeNodes(block).filter(test));
      const settlement = get(gate, node => forwards(node, request, api.parameters) && member(node.parent, 'then'));
      const chain = settlement?.parent.parent, pending = chain?.parent;
      if (!settlement || !callOf(chain, 2) || !pending || !ts.isVariableDeclaration(pending) ||
          pending.initializer !== chain) return;
      const changes = unit.filter(node => same(node, flight) && assigned(node));
      const installs = changes.filter(node => node.parent.right?.kind !== ts.SyntaxKind.NullKeyword);
      if (installs.length !== 1 || !same(installs[0].parent.right, pending) || !within(installs[0], gate) ||
          changes.some(node => op(node.parent, ts.SyntaxKind.EqualsToken)?.left !== node)) return;
      const [good, bad] = chain.arguments;
      if (![good, bad].every(fn => ts.isArrowFunction(fn) && fn.parameters.length === 1 && ts.isBlock(fn.body))) return;
      const result = good.parameters[0];
      const goodReturns = subtreeNodes(good).filter(ts.isReturnStatement);
      const badReturns = subtreeNodes(bad).filter(ts.isReturnStatement);
      if (goodReturns.length !== 2 || badReturns.length !== 1 || !same(goodReturns[1].expression, result)) return;
      const repeat = goodReturns[0].expression;
      const follow = callOf(repeat, 0) && binding(repeat.expression);
      const follows = follow?.initializer;
      if (!follows || !ts.isArrowFunction(follows) || follows.parameters.length || !direct(badReturns[0].expression, follow, 0) ||
          !ts.isConditionalExpression(follows.body) || !same(follows.body.whenTrue, flight) ||
          !direct(follows.body.whenFalse, api, 1) || !same(follows.body.whenFalse.arguments[0], apiPath)) return;
      const returned = get(gate, node => ts.isReturnStatement(node) && node.expression &&
        ts.isAwaitExpression(node.expression) && same(node.expression.expression, pending));
      if (!returned) return;
      for (const node of subtreeNodes(gate)) {
        if (!ts.isReturnStatement(node) || node === returned || goodReturns.includes(node) || badReturns.includes(node)) continue;
        const value = node.expression;
        if (forwards(value, api, api.parameters)) continue;
        const saved = binding(value)?.initializer;
        if (!saved || !ts.isAwaitExpression(saved) || !forwards(saved.expression, request, api.parameters)) return;
      }

      const parse = get(request, node => callOf(node, 1) && member(node.expression, 'parse') &&
        id(node.expression.expression, 'JSON') && !binding(node.expression.expression));
      const text = parse && binding(parse.arguments[0]);
      const rawText = text?.initializer;
      const resultCall = rawText && ts.isAwaitExpression(rawText) && rawText.expression;
      const response = callOf(resultCall, 0) && member(resultCall.expression, 'text') &&
        binding(resultCall.expression.expression);
      const fetchCall = response?.initializer && ts.isAwaitExpression(response.initializer) &&
        response.initializer.expression;
      const endpoint = callOf(fetchCall, 2) && add(fetchCall.arguments[0]);
      if (!endpoint || !id(fetchCall.expression, 'fetch') || binding(fetchCall.expression) ||
          str(endpoint.left) !== '/api/' || !same(endpoint.right, requestPath)) return;
      const jsonValue = parse.parent, assignment = op(jsonValue.parent, ts.SyntaxKind.EqualsToken);
      const last = request.body.statements.at(-1);
      const data = assignment && binding(assignment.left);
      if (!data || !ts.isConditionalExpression(jsonValue) || !same(jsonValue.condition, text) ||
          jsonValue.whenTrue !== parse || jsonValue.whenFalse.kind !== ts.SyntaxKind.NullKeyword ||
          !last || !ts.isReturnStatement(last) || !same(last.expression, data)) return;
      const aWrite = get(request, node => same(node, data) && assigned(node));
      const propWrite = get(request, node => ts.isElementAccessExpression(node) &&
        same(node.expression, data) && assigned(node));
      const delta = propWrite && binding(propWrite.argumentExpression);
      const had = delta && binding(and(delta.initializer)?.left);
      const hadValue = had?.initializer;
      const cacheEnabled = hadValue && ts.isConditionalExpression(hadValue) && binding(hadValue.condition);
      const cacheInput = cacheEnabled && and(cacheEnabled.initializer);
      const noCacheBody = cacheInput && equals(cacheInput.left);
      const onlyCacheReturn = had && get(request, node => ts.isReturnStatement(node) && member(node.expression, 'data') &&
        same(node.expression.expression, had));
      const cacheGuard = onlyCacheReturn && ts.isIfStatement(onlyCacheReturn.parent) && and(onlyCacheReturn.parent.expression);
      if (aWrite !== assignment.left || !cacheInput || !noCacheBody || !same(noCacheBody.left, requestBody) ||
          !id(noCacheBody.right, 'undefined') || !direct(cacheInput.right, cache, 1) ||
          !same(cacheInput.right.arguments[0], requestPath) || !id(hadValue.whenFalse, 'undefined') ||
          !cacheGuard || !same(and(cacheGuard.left)?.left, had)) return;
      const pathWrites = subtreeNodes(request).filter(node => same(node, requestPath) && assigned(node));
      if (!pathWrites.length || pathWrites.some(node => {
        const write = op(node.parent, ts.SyntaxKind.EqualsToken), value = write?.right;
        return !callOf(value, 2) || !member(value.expression, 'replace') || !same(value.expression.expression, requestPath) ||
          value.arguments[0]?.text !== '/#/g' || str(value.arguments[1]) !== '%23' || !within(write, request);
      })) return;
      if (subtreeNodes(request).some(node =>
        ts.isReturnStatement(node) && node !== last && node !== onlyCacheReturn &&
        node.expression?.kind !== ts.SyntaxKind.NullKeyword ||
        ts.isPropertyAccessExpression(node) && same(node.expression, data) && assigned(node))) return;
      const note = get(request, node => direct(node, notify, 1) && same(node.arguments[0], data));
      if (!note) return;
      const notifications = notify.parameters?.[0];
      if (!notifications || !notify.body || subtreeNodes(notify.body).some(node =>
        same(node, notifications) && assigned(node) ||
        (ts.isPropertyAccessExpression(node) || ts.isElementAccessExpression(node)) &&
          same(node.expression, notifications) && assigned(node))) return;

      const noteExport = get(script, node => member(node, 'noteAccounts') && id(node.expression, 'window') &&
        op(node.parent, ts.SyntaxKind.EqualsToken)?.left === node && same(node.parent.right, notify));
      const tracked = new Set();
      const inert = (specifier, from, name) => {
        const base = new URL(from, 'http://magpie.test/');
        const resource = new URL(specifier, base);
        if (resource.origin !== base.origin || resource.search || resource.hash ||
            !/^(?:\/(?!\/)|\.\.?\/)[-A-Za-z0-9._/]+\.js$/.test(specifier)) return false;
        if (generated.get(resource.pathname) === 'module') return true;
        const relative = resource.pathname.slice(1), key = name + '\n' + relative;
        if (tracked.has(key)) return true;
        if (tracked.size >= 768 || relative.startsWith('api/')) return false;
        const imported = load(relative);
        if (!imported) return false;
        tracked.add(key);
        return !hazardousBinding(subtreeNodes(imported.source), name, next => inert(next, relative, name));
      };
      const cloneFallback = (node, source) => {
        const globalClone = input => member(input, 'structuredClone') && !input.questionDotToken &&
          id(input.expression, 'window') && !scopeBinding(input.expression, source);
        const write = op(node.parent, ts.SyntaxKind.EqualsToken);
        const statement = write && write.parent;
        const body = statement && statement.parent;
        const guard = body && body.parent;
        const clone = write && write.right;
        if (!globalClone(node) || write?.left !== node || !ts.isExpressionStatement(statement) ||
            !ts.isBlock(body) || body.statements.length !== 1 || !ts.isIfStatement(guard) ||
            guard.thenStatement !== body || guard.parent !== source || guard.elseStatement ||
            !globalClone(minus(guard.expression)) || !ts.isArrowFunction(clone) ||
            clone.modifiers?.length || clone.parameters.length !== 1) return false;
        const [param] = clone.parameters;
        const value = ts.skipParentheses(clone.body);
        const sameValue = input => id(input, param.name.text) && scopeBinding(input, source)?.valueDeclaration === param;
        const isJson = (node, name) => callOf(node, 1) && member(node.expression, name) &&
          id(node.expression.expression, 'JSON') && !scopeBinding(node.expression.expression, source);
        if (!ts.isIdentifier(param.name) || param.initializer || param.dotDotDotToken || !ts.isConditionalExpression(value))
          return false;
        const missing = equals(value.condition);
        const roundtrip = value.whenFalse;
        return missing && sameValue(missing.left) && id(missing.right, 'undefined') &&
          !scopeBinding(missing.right, source) && sameValue(value.whenTrue) && isJson(roundtrip, 'parse') &&
          isJson(roundtrip.arguments[0], 'stringify') && sameValue(roundtrip.arguments[0].arguments[0]);
      };
      const scanProviderWrites = reload => {
        const {providers, writes, response} = reload;
        const bindings = new WeakMap();
        const symbol = node => {
          if (!bindings.has(node)) bindings.set(node, scopeBinding(node, node.getSourceFile())?.valueDeclaration);
          return bindings.get(node);
        };
        const global = node => id(node, 'providers') && (symbol(node) === providers || !symbol(node));
        const enclosing = node => {
          let inFunction;
          for (let scope = node.parent; scope; scope = scope.parent) {
            if (!inFunction && ts.isFunctionLike(scope)) inFunction = scope;
            if (ts.isFunctionDeclaration(scope)) return scope;
          }
          return inFunction;
        };
        const literalRead = (node, route) => {
          const invocation = node && ts.isAwaitExpression(node) && node.expression;
          if (!callOf(invocation) || !id(invocation.expression, 'api') ||
              symbol(invocation.expression) !== api && symbol(invocation.expression)) return false;
          return route(str(invocation.arguments[0]));
        };
        const directPublisher = name => /^(?:providers(?:[/?]|$)|provider\/|stepfun\/|keys\/)/.test(name || '');
        const sourceOf = (node, guard) => {
          const decl = ts.isIdentifier(node) && symbol(node);
          return decl?.initializer && constDecl(decl) && guard(decl.initializer);
        };
        const knownWrite = node => {
          if (writes.includes(node) || response.includes(node)) return true;
          const assignment = op(node.parent, ts.SyntaxKind.EqualsToken);
          if (!assignment || assignment.left !== node) return false;
          const value = assignment.right, fn = enclosing(node);
          if (!fn) return false;
          const name = fn.name?.text;
          if (literalRead(value, directPublisher)) return true;
          if (member(value, 'state') || member(value, 'providers')) {
            const route = value.name.text === 'state' ? 'importapps' : 'signin/import';
            return sourceOf(value.expression, input => literalRead(input, path => path === route));
          }
          const statement = assignment.parent;
          if (value.kind === ts.SyntaxKind.NullKeyword) {
            return name === 'refreshAfterSync' && statement === fn.body?.statements[0] ||
              ts.isBlock(statement.parent) &&
                ts.isIfStatement(statement.parent.parent) && id(statement.parent.parent.expression, 'spoke');
          }
          if (name === 'reloadProviders')
            return sourceOf(value, input => literalRead(input, path => path === 'providers'));
          if (name === 'refresh') {
            const part = ts.isIdentifier(value) && symbol(value);
            const pattern = part?.parent;
            return part && ts.isBindingElement(part) && ts.isArrayBindingPattern(pattern) &&
              pattern.elements.indexOf(part) === 1 && constDecl(pattern.parent) &&
              ts.isAwaitExpression(pattern.parent.initializer) &&
              callOf(pattern.parent.initializer.expression, 1) && member(pattern.parent.initializer.expression.expression, 'all') &&
              id(pattern.parent.initializer.expression.expression.expression, 'Promise') &&
              !symbol(pattern.parent.initializer.expression.expression.expression) && (() => {
                const args = pattern.parent.initializer.expression.arguments[0];
                const request = ts.isArrayLiteralExpression(args) && args.elements[1];
                return callOf(request, 1) && id(request.expression, 'api') && !symbol(request.expression) &&
                  str(request.arguments[0]) === 'providers';
              })();
          }
          const read = ts.isAwaitExpression(value) && value.expression;
          if (callOf(read, 2) && same(read.expression, api)) {
            if (name === 'accountAction' && same(read.arguments[0], fn.parameters[0])) return true;
            const endpoint = add(read.arguments[0]);
            const mode = endpoint?.right && ts.skipParentheses(endpoint.right);
            if (endpoint && mode) {
              if (str(endpoint.left) === 'provider/' && ts.isConditionalExpression(mode) &&
                  str(mode.whenTrue) === 'on' && str(mode.whenFalse) === 'off') return true;
              if (str(endpoint.left) === 'stepfun/' && str(endpoint.right) === '/session') return true;
            }
            const head = endpoint && add(endpoint.left);
            if (head && str(head.left) === 'stepfun/' && ['/session', '/signout'].includes(str(endpoint.right)))
              return true;
          }
          if (name !== 'arrangeProvider') return false;
          if (ts.isObjectLiteralExpression(value)) {
            const [old, rows] = value.properties;
            return value.properties.length === 2 && ts.isSpreadAssignment(old) &&
              sourceOf(old.expression, global) && ts.isPropertyAssignment(rows) && id(rows.name, 'providers') &&
              callOf(rows.initializer, 1) && member(rows.initializer.expression, 'map') &&
              ts.isIdentifier(rows.initializer.expression.expression);
          }
          const next = ts.isIdentifier(value) && symbol(value);
          const replacements = next && subtreeNodes(fn).filter(node => same(node, next) && assigned(node));
          return next && ts.isVariableDeclaration(next) && !next.initializer && replacements.length === 2 &&
            replacements.every(spec => op(spec.parent, ts.SyntaxKind.EqualsToken)?.left === spec &&
              (literalRead(spec.parent.right, path => path === 'providers/arrange') || sourceOf(spec.parent.right, global)));
        };
        const envelope = 1, rows = 2, row = 4;
        const localCalls = new Map();
        const mutations = [];
        for (const {source} of assets.values()) {
          for (const invocation of subtreeNodes(source)) {
            if (global(invocation) && assigned(invocation) && !knownWrite(invocation)) return;
            if ((ts.isPropertyAccessExpression(invocation) || ts.isElementAccessExpression(invocation)) && assigned(invocation)) {
              mutations.push(invocation);
              continue;
            }
            if (!callOf(invocation)) continue;
            if (ts.isPropertyAccessExpression(invocation.expression) &&
                ['pop', 'push', 'shift', 'unshift', 'reverse', 'splice', 'sort', 'fill', 'copyWithin',
                  'assign', 'defineProperty', 'defineProperties', 'setPrototypeOf', 'set', 'deleteProperty']
                  .includes(invocation.expression.name.text)) mutations.push(invocation);
            if (!invocation.arguments.length || !ts.isIdentifier(invocation.expression)) continue;
            const binding = symbol(invocation.expression);
            const fn = binding && (ts.isFunctionDeclaration(binding) ? binding : constDecl(binding) && binding.initializer);
            if (!fn || !(ts.isFunctionDeclaration(fn) || ts.isFunctionExpression(fn) || ts.isArrowFunction(fn)) ||
                fn.getSourceFile() !== source) continue;
            const calls = localCalls.get(fn);
            if (calls) calls.push(invocation);
            else localCalls.set(fn, [invocation]);
          }
        }
        const alias = (node, depth = 0) => {
          if (!node || depth > 10) return;
          node = ts.skipParentheses(node);
          if (global(node)) return envelope;
          if (ts.isIdentifier(node)) {
            const binding = symbol(node);
            if (constDecl(binding) && !within(node, binding) && binding.end <= node.getStart())
              return alias(binding.initializer, depth + 1);
            if (binding && ts.isParameter(binding) && !binding.dotDotDotToken && ts.isIdentifier(binding.name)) {
              const position = binding.parent.parameters.indexOf(binding);
              let origins = 0;
              for (const call of localCalls.get(binding.parent) || [])
                origins |= alias(call.arguments[position], depth + 1);
              return origins;
            }
            return;
          }
          if (ts.isPropertyAccessExpression(node) || ts.isElementAccessExpression(node)) {
            const source = alias(node.expression, depth + 1);
            const key = ts.isPropertyAccessExpression(node) ? node.name.text : str(node.argumentExpression);
            let origins = 0;
            if (source & envelope && (key === 'providers' || key === undefined)) origins |= rows;
            if (source & rows && ts.isElementAccessExpression(node)) origins |= row;
            return origins;
          }
          if (callOf(node, 1) && member(node.expression, 'find') && alias(node.expression.expression, depth + 1) & rows)
            return row;
        };
        const mutatesBorrow = node => {
          if (!ts.isCallExpression(node)) {
            const origin = alias(node.expression);
            return !!(origin & (row | rows) || origin & envelope && alias(node) & rows);
          }
          const {expression: object, name} = node.expression;
          if (['pop', 'push', 'shift', 'unshift', 'reverse', 'splice', 'sort', 'fill', 'copyWithin'].includes(name.text) &&
              alias(object) & rows) return true;
          if (!node.arguments[0] || !ts.isIdentifier(object) || !['Object', 'Reflect'].includes(object.text) || symbol(object) ||
              !['assign', 'defineProperty', 'defineProperties', 'setPrototypeOf', 'set', 'deleteProperty'].includes(name.text))
            return false;
          return !!alias(node.arguments[0]);
        };
        if (mutations.some(mutatesBorrow)) return;
        return knownWrite;
      };
      const protectedNames = ['api', 'apiRequest', 'readsSame', 'noteAccounts', 'JSON', 'fetch', 'Response', 'Promise'];
      if (providerCopy) protectedNames.push('loadProviders', 'loadProvidersNow', 'prefetchProviders',
        'providerAction', 'structuredClone');
      for (const name of protectedNames) {
        for (const {name: file, source} of scripts) {
          const permittedWrite = name === 'structuredClone' ? node => cloneFallback(node, source) :
            name === 'noteAccounts' && source === script && noteExport ? node => node === noteExport : undefined;
          if (hazardousBinding(subtreeNodes(source), name, specifier => inert(specifier, file, name), permittedWrite)) return;
        }
        for (const callback of callbacks)
          if (hazardousBinding(subtreeNodes(callback), name, specifier => inert(specifier, 'index.html', name))) return;
      }
      for (const {source} of assets.values()) {
        for (const node of subtreeNodes(source)) {
          if (!id(node, 'JSON') || scopeBinding(node, source)) continue;
          const property = node.parent, use = property.parent;
          if (!ts.isPropertyAccessExpression(property) || property.expression !== node ||
              !['parse', 'stringify'].includes(property.name.text) || !callOf(use) ||
              use.expression !== property || assigned(property)) return;
        }
      }
      const reload = providerCopy && inspectSessionProviderReload({
        api, same, locate: name => single(top(name)),
        permitted: (...declarations) => declarations.every(declaration => declaration.getSourceFile() === script),
      });
      if (providerCopy) {
        const knownWrite = reload && scanProviderWrites(reload);
        if (!knownWrite) return;
        for (const {source} of assets.values()) {
          if (hazardousBinding(subtreeNodes(source), 'providers', () => true, node =>
            id(node, 'providers') && assigned(node) && (scopeBinding(node, source)?.valueDeclaration &&
              scopeBinding(node, source).valueDeclaration !== reload.providers || knownWrite(node)))) return;
        }
        for (const callback of callbacks)
          if (hazardousBinding(subtreeNodes(callback), 'providers', specifier => inert(specifier, 'index.html', 'providers')))
            return;
      }
      return {valueProtocol: 'json', reload};
    };
    if (shared.modelAssets) return inspectSessionModelJson(shared.modelAssets);
    const admitted = [], rejected = [];
    for (const node of fileNodes) {
      shared.check?.();
      if (!ts.isCallExpression(node) || !ts.isIdentifier(node.expression) || !spanFilter(node, span)) continue;
      try { admitted.push(proveCall(node)); }
      catch (error) {
        if (!error.proofRejected) throw error;
        if (!shared.admittedOnly) rejected.push({name: node.expression.text, span: span(node),
          reason: error.message, operation: error.operation, detail: error.detail});
      }
    }
    return {admitted, rejected};
  }
}
