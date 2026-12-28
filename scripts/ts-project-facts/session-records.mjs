export function createReadOnlySessionProof(ts, {
  source, registration, factory, routeFactory, fixtureOwnership, routeTable,
  physicalMethod, referenceSymbol, closedReferences, nativeCall, assertion,
  checkTraversal,
}) {
  const optional = node => !!(node.flags & ts.NodeFlags.OptionalChain);
  const access = (node, name) => node && ts.isPropertyAccessExpression(node) && !optional(node) &&
    (name === undefined || node.name.text === name) && node.expression;
  const call = (node, count) => node && ts.isCallExpression(node) && !optional(node) &&
    !node.typeArguments?.length && (count === undefined || node.arguments.length === count) &&
    !node.arguments.some(ts.isSpreadElement);
  const unique = node => {
    const symbol = node && ts.isIdentifier(node) && referenceSymbol(node);
    return symbol?.declarations?.length === 1 ? symbol.declarations[0] : undefined;
  };
  const ordinaryParam = node => node && ts.isParameter(node) && ts.isIdentifier(node.name) &&
    !node.initializer && !node.dotDotDotToken && !node.questionToken;
  const same = (node, binding) => !!binding && unique(node) === binding;
  const constant = node => node && ts.isVariableDeclaration(node) && ts.isIdentifier(node.name) &&
    ts.isVariableDeclarationList(node.parent) && !!(node.parent.flags & ts.NodeFlags.Const) &&
    ts.isVariableStatement(node.parent.parent) && !node.parent.parent.modifiers?.length;
  const initialValue = node => constant(node) && node.initializer;
  const readonly = node => !ts.isAssignmentTarget(node) && !ts.isDeleteExpression(node.parent);
  const physical = (node, owner, name, count) => call(node, count) && access(node.expression, name) &&
    physicalMethod(owner, node)?.decl?.parent.name.text === owner;
  const field = (node, name, owner) => same(access(node, name), owner);
  const keyed = (node, names) => {
    if (!node || !ts.isObjectLiteralExpression(node) || node.properties.length !== names.length) return;
    const values = new Map();
    for (const item of node.properties) {
      if (!ts.isIdentifier(item.name) || !names.includes(item.name.text) || values.has(item.name.text)) return;
      if (ts.isPropertyAssignment(item)) values.set(item.name.text, item.initializer);
      else if (ts.isShorthandPropertyAssignment(item) && !item.objectAssignmentInitializer)
        values.set(item.name.text, item.name);
      else return;
    }
    return values;
  };
  const directIn = (node, ancestor) => {
    for (let current = node; current && current !== source; current = current.parent) {
      checkTraversal();
      if (current.parent === ancestor) return current;
      if (ts.isFunctionLike(current)) return undefined;
    }
  };
  const routesOwnCapability = fixtureOwnership?.initial?.length === 2 && fixtureOwnership.initial.every(value =>
    value instanceof Map && value.get('capability') instanceof Map &&
    typeof value.get('capability').get('writable') === 'boolean' && Array.isArray(value.get('posted')));
  const routeArgument = registration?.arguments[1], openFixture = factory?.parameters[1];
  const formal = routeFactory?.parameters[0], tail = routeFactory?.body?.statements.at(-1);
  const callback = tail && ts.isReturnStatement(tail) && tail.expression;
  if (!routesOwnCapability || !(fixtureOwnership?.owners?.bindings instanceof Map) ||
      fixtureOwnership.owners.routeFixture !== formal || !routeTable ||
      !physical(registration, 'Page', 'route', 2) || !call(routeArgument, 2) ||
      !same(routeArgument.expression, routeFactory) || !ordinaryParam(formal) ||
      !ordinaryParam(openFixture) || !same(routeArgument.arguments[0], openFixture) ||
      !closedReferences(factory, openFixture, use => use === routeArgument.arguments[0]) ||
      !callback || !ts.isArrowFunction(callback) || !ts.isBlock(callback.body) ||
      callback.parameters.length !== 1 || !ordinaryParam(callback.parameters[0]))
    return;

  const route = callback.parameters[0];
  const requestBranches = prefix => callback.body.statements.filter(node => ts.isIfStatement(node) && call(node.expression, 1) &&
    access(node.expression.expression, 'startsWith') && ts.isStringLiteralLike(node.expression.arguments[0]) &&
    node.expression.arguments[0].text === prefix);
  const groups = requestBranches('/api/sub2api/');
  if (groups.length !== 1) return;
  const branch = groups[0], actionScope = branch.thenStatement;
  if (!ts.isBlock(actionScope) || branch.elseStatement) return;
  const pathname = access(branch.expression.expression, 'startsWith');
  const urlBinding = unique(access(pathname, 'pathname')), url = initialValue(urlBinding);
  const requestURL = url && ts.isNewExpression(url) && !optional(url) && !url.typeArguments?.length &&
    url.arguments?.length === 1 && url.arguments[0];
  const request = requestURL && unique(access(requestURL.expression, 'url'));
  const requestCall = initialValue(request);
  if (!physical(requestCall, 'Route', 'request', 0) || !same(access(requestCall.expression, 'request'), route) ||
      !physical(requestURL, 'Request', 'url', 0) || !nativeCall(url, 'URL', 'constructor') ||
      !nativeCall(branch.expression, 'String', 'startsWith') || urlBinding.parent.parent.parent !== callback.body ||
      url.end >= branch.getStart(source)) return;
  const loggedArray = (statement, prefix, tag) => {
    if (!statement || !ts.isBlock(statement.thenStatement) || statement.elseStatement ||
        !field(access(statement.expression.expression, 'startsWith'), 'pathname', urlBinding) ||
        !nativeCall(statement.expression, 'String', 'startsWith')) return;
    const [locals, log] = statement.thenStatement.statements;
    const declarations = locals && ts.isVariableStatement(locals) && locals.declarationList.declarations;
    const [actionBinding, bodyBinding] = declarations || [];
    const action = initialValue(actionBinding), body = initialValue(bodyBinding);
    const length = action && access(action.arguments?.[0], 'length');
    if (declarations?.length !== 2 || !call(action, 1) || !field(access(action.expression, 'slice'), 'pathname', urlBinding) ||
        !length || !ts.isStringLiteralLike(length) || length.text !== prefix || !nativeCall(action, 'String', 'slice') ||
        !physical(body, 'Request', 'postDataJSON', 0) || !same(access(body.expression, 'postDataJSON'), request))
      return;
    const push = log && ts.isExpressionStatement(log) && log.expression;
    const logFields = call(push, 1) && keyed(push.arguments[0], ['action', 'body']);
    const posted = push && access(push.expression, 'push'), actionValue = logFields && logFields.get('action');
    const actionLabel = tag === undefined ? actionValue : actionValue && ts.isBinaryExpression(actionValue) &&
      actionValue.operatorToken.kind === ts.SyntaxKind.PlusToken && ts.isStringLiteralLike(actionValue.left) &&
      actionValue.left.text === tag && actionValue.right;
    if (!logFields || !field(posted, 'posted', formal) || !same(actionLabel, actionBinding) ||
        !same(logFields.get('body'), bodyBinding) || !nativeCall(push, 'Array', 'push'))
      return;
    return posted;
  };
  const providers = requestBranches('/api/provider/');
  const posted = loggedArray(branch, '/api/sub2api/');
  const providerPosted = providers.length === 1 && loggedArray(providers[0], '/api/provider/', 'provider/');
  if (!posted || !providerPosted) return;

  const gate = actionScope.statements[2];
  const condition = gate && ts.isIfStatement(gate) && !gate.elseStatement && gate.expression;
  const writable = condition && ts.isPrefixUnaryExpression(condition) &&
    condition.operator === ts.SyntaxKind.ExclamationToken && condition.operand;
  const response = gate && ts.isIfStatement(gate) && ts.isReturnStatement(gate.thenStatement) && gate.thenStatement.expression;
  const payload = call(response, 2) && keyed(response.arguments[0], ['error']);
  const reason = payload && payload.get('error');
  const wrapper = payload && unique(response.expression), wrapperValue = initialValue(wrapper);
  const json = wrapperValue && ts.isArrowFunction(wrapperValue) && !wrapperValue.modifiers?.length &&
    !wrapperValue.typeParameters?.length && wrapperValue.parameters.length === 2 && wrapperValue.body;
  const options = physical(json, 'Route', 'fulfill', 1) && keyed(json.arguments[0], ['json', 'status']);
  if (!writable || !field(access(writable, 'writable'), 'capability', formal) ||
      !reason || !field(access(reason, 'reason'), 'capability', formal) ||
      !ts.isNumericLiteral(response.arguments[1]) || Number(response.arguments[1].text) !== 403 ||
      !options || !same(access(json.expression, 'fulfill'), route) ||
      !ordinaryParam(wrapperValue.parameters[0]) || !ts.isIdentifier(wrapperValue.parameters[1].name) ||
      !same(options.get('json'), wrapperValue.parameters[0]) || !same(options.get('status'), wrapperValue.parameters[1]) ||
      wrapper.parent.parent.parent !== callback.body || wrapper.end >= gate.getStart(source))
    return;

  const accesses = new Set([...routeTable.assignments, ...routeTable.reads]), matched = new Set();
  const respondWithCapability = node => {
    const prop = node.parent, value = prop.parent, send = value.parent;
    return ts.isPropertyAssignment(prop) && prop.initializer === node && ts.isIdentifier(prop.name) &&
      prop.name.text === 'capability' && ts.isObjectLiteralExpression(value) && call(send, 1) &&
      same(send.expression, wrapper) && send.arguments[0] === value && ts.isReturnStatement(send.parent) &&
      send.parent.expression === send;
  };
  if (!accesses.size || !closedReferences(routeFactory, formal, use => {
    const value = use.parent;
    if (access(value) !== use) return;
    if (value.name.text === 'capability')
      return (readonly(value) && (value === writable.expression || value === reason.expression ||
        respondWithCapability(value)));
    if (value.name.text === 'posted')
      return value === posted || value === providerPosted;
    if (value.name.text !== 'configs') return true;
    const site = value.parent;
    if (ts.isElementAccessExpression(site) && !optional(site) && site.expression === value) {
      if (!accesses.has(site) || !directIn(site, actionScope) || site.getStart(source) <= gate.end)
        return;
      matched.add(site);
      return true;
    }
    return routeTable.responses.includes(value);
  }) || matched.size !== accesses.size) return;

  const proveFixture = open => {
    if (!call(open) || !same(open.expression, factory)) return;
    const root = unique(open.arguments[1]), state = fixtureOwnership.owners.bindings.get(root);
    if (!constant(root) || state?.opens?.length !== 1 || state.opens[0] !== open) return;
    const scope = root.parent.parent.parent;
    if (!ts.isBlock(scope)) return;
    let capabilityWrite;
    const accepted = closedReferences(scope, root, use => {
      if (use === open.arguments[1]) return true;
      const value = use.parent;
      if (access(value) !== use) return;
      const consumer = value.parent;
      if (value.name.text === 'capability') {
        if (ts.isBinaryExpression(consumer) && consumer.left === value &&
            consumer.operatorToken.kind === ts.SyntaxKind.EqualsToken && ts.isExpressionStatement(consumer.parent) &&
            consumer.parent.parent === scope && root.end < consumer.getStart(source) && consumer.end < open.getStart(source)) {
          const fields = keyed(consumer.right, ['writable', 'reason']);
          if (capabilityWrite || fields?.get('writable')?.kind !== ts.SyntaxKind.FalseKeyword ||
              !ts.isStringLiteralLike(fields.get('reason'))) return false;
          capabilityWrite = consumer;
          return true;
        }
        const sink = consumer.parent;
        return (field(value, 'capability', root) && access(consumer, 'reason') === value && readonly(value) &&
          readonly(consumer) && call(sink) && sink.arguments[0] === consumer &&
          physicalMethod('Locator', sink)?.name === 'getByText');
      }
      if (value.name.text === 'posted') {
        const sink = consumer.parent;
        return access(consumer, 'length') === value && readonly(value) && readonly(consumer) &&
          call(sink) && sink.arguments[0] === consumer && assertion(sink);
      }
      return false;
    });
    if (accepted && capabilityWrite) return {root, capabilityWrite, writable: false};
  };
  return {registration, gate, configSites: [...matched], proveFixture, jsonWrapper: wrapper, jsonCall: json};
}

// Every receiver was checked by fixture ownership. Admit only the ordered accesses of one session.
export function proveUsageConfigSlots(ts, {
  source, open, root, account, tables, ownBoolean, member, call, ref, assignment, clone, assertion, references,
}) {
  if (!tables || tables.length < 2 || tables.length > 4) return;
  const scope = root.parent.parent.parent;
  if (!ts.isBlock(scope)) return;
  const [first, second, third, fourth] = [...tables].sort((a, b) => a.pos - b.pos);
  const rootMember = (node, name) => ref(member(node, name)) === root;
  const accountSlot = table => {
    const slot = table.parent;
    if (ts.isElementAccessExpression(slot) && slot.expression === table && !ts.isOptionalChain(slot) &&
        ref(member(slot.argumentExpression, 'id')) === account) return slot;
  };
  const statement = node => ts.isExpressionStatement(node?.parent) && node.parent.expression === node &&
    node.parent.parent === scope && node.parent;
  const before = node => root.end <= node.getStart(source) && node.end < open.getStart(source);
  const booleanAssertion = (table, name) => {
    const slot = accountSlot(table), field = slot?.parent, sink = field?.parent;
    return ownBoolean(name) && member(field, name) === slot && !!slot && call(sink, 2) &&
      !!member(sink.expression, 'equal') && assertion(sink) && sink.arguments[0] === field &&
      sink.arguments[1].kind === ts.SyntaxKind.FalseKeyword && statement(sink) && open.end < sink.getStart(source);
  };
  const preservedSnapshot = (change, arity) => {
    const snapshot = second.parent, binding = snapshot.parent;
    if (!clone(snapshot) || snapshot.arguments[0] !== second || !ts.isVariableDeclaration(binding) ||
        binding.initializer !== snapshot || !ts.isIdentifier(binding.name) ||
        !(binding.parent.flags & ts.NodeFlags.Const) || binding.parent.parent.parent !== scope ||
        change.end >= snapshot.getStart(source) || !before(snapshot)) return false;
    const equal = third.parent;
    return call(equal, arity) && !!member(equal.expression, 'deepEqual') && assertion(equal) && !!statement(equal) &&
      equal.arguments[0] === third && ref(equal.arguments[1]) === binding &&
      (arity === 2 || ts.isStringLiteralLike(equal.arguments[2])) &&
      references(scope, binding, use => use === equal.arguments[1]) && open.end < equal.getStart(source);
  };

  const slot = accountSlot(first);
  if (!slot) return;
  if (fourth) {
    const enabled = slot.parent, change = enabled.parent;
    if (member(enabled, 'enabled') !== slot || assignment(enabled)?.kind !== ts.SyntaxKind.FalseKeyword ||
        !statement(change) || !before(change)) return;
    if (!preservedSnapshot(change, 2) || !booleanAssertion(fourth, 'enabled')) return;
  } else {
    const row = assignment(slot), install = slot.parent;
    if (!row || !ts.isObjectLiteralExpression(row) || row.properties.length !== 5 ||
        !statement(install) || !before(install) ||
        !(third ? preservedSnapshot(install, 3) : booleanAssertion(second, 'configured'))) return;
    const fields = new Map();
    for (const field of row.properties) {
      if (!ts.isPropertyAssignment(field) || !ts.isIdentifier(field.name) || fields.has(field.name.text)) return;
      fields.set(field.name.text, field.initializer);
    }
    const groups = fields.get('groups'), revision = fields.get('revision');
    if (fields.get('configured')?.kind !== ts.SyntaxKind.FalseKeyword ||
        fields.get('enabled')?.kind !== ts.SyntaxKind.FalseKeyword || !groups || !ts.isArrayLiteralExpression(groups) ||
        groups.elements.length || !revision || !ts.isStringLiteralLike(revision) || revision.text ||
        ref(member(fields.get('generation'), 'generation')) !== account) return;

    const index = scope.statements.indexOf(install.parent);
    const write = offset => {
      const step = scope.statements[index + offset];
      if (step && ts.isExpressionStatement(step) && ts.isBinaryExpression(step.expression) &&
          step.expression.operatorToken.kind === ts.SyntaxKind.EqualsToken) return step.expression;
    };
    const copy = write(third ? -3 : -2), clear = write(-1), setRevision = write(third ? -2 : 1);
    if (!copy || !rootMember(copy.left, 'previewAccount') || !clone(copy.right) || !before(copy) ||
        !clear || !rootMember(member(clear.left, 'accounts'), 'monitor') ||
        !ts.isArrayLiteralExpression(clear.right) || clear.right.elements.length ||
        !setRevision || !rootMember(member(setRevision.left, 'settingsRevision'), 'previewAccount') ||
        !ts.isStringLiteralLike(setRevision.right) || setRevision.right.text || !before(setRevision)) return;
    const entry = copy.right.arguments[0];
    if (!ts.isElementAccessExpression(entry) || ts.isOptionalChain(entry) ||
        !rootMember(member(entry.expression, 'accounts'), 'monitor') ||
        !ts.isNumericLiteral(entry.argumentExpression) || entry.argumentExpression.text !== '0') return;
  }
  return new Set(tables);
}

// Run after the host, receipt of SDK handles, and fixture effects have been verified.
export function selectSessionRecordTargets(ts, {
  source, factory, route, physicalCalls, fixtureOwners, readOnlyGate,
  testContext, referenceSymbol, checkTraversal, openCalls,
  verifiedHandleHelpers = new Map(), browserCallbacks = new Set(), cohortCandidates, finiteOpenArgument = () => false,
  waitPostCalls, waitPostSettlement, finiteOpenView, closedUsageGroups, closedReferences, sdkHostCalls, deferredRouteGates,
  assertion, sdkCleanupHooks,
  includeSessionActions = false,
}) {
  const targets = new Map(), helperTargets = new Map(), waitPostTargets = new Map();
  const waitPostWheelTargets = new Map(), fitsWaitPostWheelTargets = new Map(), remainingTargets = new Map();
  const groups = new Map(), sessionActions = new Map(), nestedUsageTargets = new Map(), usageConfigTargets = new Map();
  const previewRouteTargets = new Map(), providerConfigTargets = new Map(), deferredRouteTargets = new Map();
  const finiteDeferredRouteTargets = new Map(), branchedRouteTargets = new Map();
  const branchedRouteFollowupTargets = new Map();
  const branchedRoutePollingTargets = new Map();
  const branchedRouteToggleTargets = new Map(), branchedRouteCleanupTargets = new Map();
  const helpers = new Set(source.statements.filter(node => ts.isFunctionDeclaration(node) &&
    ['fits', 'wheelTo', 'waitPost'].includes(node.name?.text)));
  const member = (node, name) => node && ts.isPropertyAccessExpression(node) &&
    !(node.flags & ts.NodeFlags.OptionalChain) && node.name.text === name;
  const unique = node => {
    const symbol = node && ts.isIdentifier(node) && referenceSymbol(node);
    return symbol?.declarations?.length === 1 ? symbol.declarations[0] : undefined;
  };
  const plainCall = node => node && ts.isCallExpression(node) && !(node.flags & ts.NodeFlags.OptionalChain) &&
    !node.typeArguments?.length && !node.arguments.some(ts.isSpreadElement);
  const standaloneAwait = call => plainCall(call) && ts.isAwaitExpression(call.parent) &&
    call.parent.expression === call && ts.isExpressionStatement(call.parent.parent) &&
    call.parent.parent.expression === call.parent && call.parent.parent;
  const constant = node => ts.isVariableDeclaration(node) && ts.isVariableDeclarationList(node.parent) &&
    !!(node.parent.flags & ts.NodeFlags.Const) && ts.isVariableStatement(node.parent.parent) &&
    !node.parent.parent.modifiers?.length;
  const scalar = node => ts.isStringLiteralLike(node) || ts.isNumericLiteral(node) ||
    [ts.SyntaxKind.TrueKeyword, ts.SyntaxKind.FalseKeyword, ts.SyntaxKind.NullKeyword].includes(node.kind);
  const caseOf = node => {
    for (let current = node.parent; current && current !== source; current = current.parent) {
      checkTraversal();
      if (!ts.isArrowFunction(current) || !ts.isBlock(current.body) || !current.parameters[0]) continue;
      const call = current.parent;
      if (plainCall(call) && call.arguments.length === 2 && call.arguments[1] === current &&
          testContext(current.parameters[0].name)) return current;
    }
  };
  const screened = new Map();
  for (const [call, helper] of verifiedHandleHelpers) {
    if (!['fits', 'wheelTo'].includes(helper.name.text) && !waitPostCalls?.has(call)) continue;
    const test = caseOf(call);
    if (!test) continue;
    if (!screened.has(test)) screened.set(test, new Set());
    screened.get(test).add(helper.name.text);
  }
  const readonlyBeforeOpen = (test, open, root, assignment) => {
    if (readOnlyGate?.registration !== route || !assignment || !ts.isBinaryExpression(assignment) ||
        assignment.operatorToken.kind !== ts.SyntaxKind.EqualsToken ||
        !ts.isExpressionStatement(assignment.parent) || assignment.parent.parent !== test.body ||
        assignment.end >= open.getStart(source) || assignment.getStart(source) <= root.end ||
        !member(assignment.left, 'capability') ||
        unique(assignment.left.expression) !== root || !ts.isObjectLiteralExpression(assignment.right)) return false;
    const fields = new Map();
    for (const item of assignment.right.properties) {
      if (!ts.isPropertyAssignment(item) || !ts.isIdentifier(item.name) || fields.has(item.name.text)) return false;
      fields.set(item.name.text, item.initializer);
    }
    return fields.size === 2 && fields.get('writable')?.kind === ts.SyntaxKind.FalseKeyword &&
      !!fields.get('reason') && ts.isStringLiteralLike(fields.get('reason')) &&
      open.arguments.length === 4 && ts.isStringLiteralLike(factory.parameters[4]?.initializer) &&
      factory.parameters[4].initializer.text !== 'usage';
  };
  const positiveSize = node => node && ts.isNumericLiteral(node) && Number.isSafeInteger(Number(node.text)) && Number(node.text) > 0;
  const expressionValue = statement => statement && ts.isExpressionStatement(statement) && statement.expression;
  const awaitValue = node => node && ts.isAwaitExpression(node) && node.expression;
  const awaitedValue = statement => awaitValue(expressionValue(statement));
  const assignment = statement => {
    const value = expressionValue(statement);
    return value && ts.isBinaryExpression(value) && value.operatorToken.kind === ts.SyntaxKind.EqualsToken && value;
  };
  const stringValue = node => node && ts.isStringLiteralLike(node) && node.text || undefined;
  const outcomeValue = (node, binding, operator = ts.SyntaxKind.EqualsEqualsEqualsToken) =>
    node && ts.isBinaryExpression(node) && node.operatorToken.kind === operator && unique(node.left) === binding
      ? stringValue(node.right) : undefined;
  const ownFields = (node, ...names) => {
    if (!node || !ts.isObjectLiteralExpression(node) || node.properties.length !== names.length) return;
    const values = names.map(name => node.properties.find(field => ts.isPropertyAssignment(field) &&
      ts.isIdentifier(field.name) && field.name.text === name)?.initializer);
    if (values.every(Boolean)) return values;
  };
  const literalRouteSuffix = node => ts.isStringLiteralLike(node) &&
    /^\*\*\/[\w.-]+(?:\/[\w.-]+)*$/.test(node.text) && node.text.slice(2);
  // Playwright expands the leading **/ to an arbitrary prefix ending in /.
  const overlappingSuffixes = (left, right) => left.endsWith(right) || right.endsWith(left);
  const routeRegistration = (call, test, open, openPage) => {
    if (!deferredRouteGates?.size) return;
    const body = test.body, sdk = physicalCalls.get(call), [matcher, callback] = call.arguments;
    if (sdk?.owner !== 'Page' || sdk.name !== 'route' || !sdk.decl || standaloneAwait(call)?.parent !== body ||
        call.getStart(source) <= open.end || !member(call.expression, 'route') || unique(call.expression.expression) !== openPage ||
        call.arguments.length !== 2 || !ts.isArrowFunction(callback) ||
        callback.modifiers?.length !== 1 || callback.modifiers[0].kind !== ts.SyntaxKind.AsyncKeyword ||
        callback.parameters.length !== 1 || !ts.isBlock(callback.body)) return;
    const [parameter] = callback.parameters;
    if (!ts.isIdentifier(parameter.name) || parameter.initializer || parameter.dotDotDotToken) return;
    return {matcher, callback, parameter, sdkSource: sdk.decl.getSourceFile()};
  };
  const routeCall = (call, parameter, name, arity) => plainCall(call) && call.arguments.length === arity &&
    member(call.expression, name) && unique(call.expression.expression) === parameter && sdkHostCalls?.has(call);
  const routeGate = (use, call, test, open) => {
    const body = test.body, gate = unique(use);
    if (!gate || !constant(gate) || gate.parent.parent.parent !== body || gate.getStart(source) <= open.end ||
        gate.end >= call.getStart(source) || !closedReferences?.(test, gate, ref => ref === use)) return;
    for (const [resolver, proof] of deferredRouteGates) {
      checkTraversal();
      if (proof.node !== gate.initializer) continue;
      if (resolver.parent.parent.parent !== body || proof.cleanup.size !== 1) return;
      const [cleanup] = proof.cleanup;
      if (!plainCall(cleanup) || cleanup.arguments.length !== 1 || unique(cleanup.arguments[0]) !== resolver ||
          !member(cleanup.expression, 'after') || unique(cleanup.expression.expression) !== test.parameters[0] ||
          !ts.isExpressionStatement(cleanup.parent) || cleanup.parent.parent !== body ||
          cleanup.getStart(source) <= gate.end || cleanup.end >= call.getStart(source)) return;
      if ([...proof.invocations].some(release => !plainCall(release) || release.arguments.length ||
          unique(release.expression) !== resolver || !ts.isExpressionStatement(release.parent) ||
          release.getStart(source) <= call.end)) return;
      return proof;
    }
  };
  const deferredRouteRegistration = (call, test, open, openPage) => {
    const registration = routeRegistration(call, test, open, openPage);
    if (!registration || registration.callback.body.statements.length !== 2) return;
    const {matcher, callback, parameter, sdkSource} = registration, body = test.body;
    let matcherBinding, matcherSuffixes;
    if (!ts.isStringLiteralLike(matcher)) {
      matcherBinding = unique(matcher);
      if (!matcherBinding || !constant(matcherBinding) || matcherBinding.parent.parent.parent !== body ||
          matcherBinding.getStart(source) <= open.end || matcherBinding.end >= call.getStart(source)) return;
      const choice = matcherBinding.initializer;
      if (!choice || !ts.isConditionalExpression(choice) || !finiteOpenView?.(choice)) return;
      const first = literalRouteSuffix(choice.whenTrue), second = literalRouteSuffix(choice.whenFalse);
      if (!first || !second || overlappingSuffixes(first, second)) return;
      matcherSuffixes = [first, second];
    }
    const [wait, handle] = callback.body.statements;
    if (!routeCall(awaitedValue(handle), parameter, 'fallback', 0)) return;
    const gate = routeGate(awaitedValue(wait), call, test, open);
    if (gate?.invocations.size !== 1) return;
    const [release] = gate.invocations;
    if (release.parent.parent !== body) return;
    return {call, matcher, matcherBinding, matcherSuffixes, release, sdkSource};
  };
  const branchedRouteRegistration = (call, test, open, openPage, firstSnapshot, routeSnapshot) => {
    const registration = routeRegistration(call, test, open, openPage);
    if (!registration || !literalRouteSuffix(registration.matcher)) return;
    const {matcher, callback, parameter, sdkSource} = registration;
    const body = test.body, statements = callback.body.statements;
    if (statements.length !== 5) return;
    const [later, flipFirst, notify, waitFirst, sendFirst] = statements;
    if (!ts.isIfStatement(later) || later.elseStatement || !ts.isBlock(later.thenStatement) ||
        later.thenStatement.statements.length !== 5) return;
    const [ignore, flipHold, copy, waitWritten, sendWritten] = later.thenStatement.statements;
    if (!ts.isIfStatement(ignore) || ignore.elseStatement || !ts.isReturnStatement(ignore.thenStatement) ||
        !ts.isReturnStatement(sendWritten)) return;
    const oneShot = (guard, flip) => {
      const value = guard.expression, clear = assignment(flip);
      if (!ts.isPrefixUnaryExpression(value) || value.operator !== ts.SyntaxKind.ExclamationToken || !clear) return;
      const read = value.operand, binding = unique(read);
      return binding && ts.isVariableDeclaration(binding) && (binding.parent.flags & ts.NodeFlags.Let) &&
        binding.parent.parent.parent === body && binding.getStart(source) > open.end && binding.end < call.getStart(source) &&
        unique(clear.left) === binding && clear.right.kind === ts.SyntaxKind.FalseKeyword &&
        closedReferences(test, binding, use => use === read || use === clear.left) && binding.initializer;
    };
    const first = oneShot(later, flipFirst), choice = oneShot(ignore, flipHold);
    if (first?.kind !== ts.SyntaxKind.TrueKeyword || !choice || !ts.isBinaryExpression(choice)) return;
    const outcome = unique(choice.left), concurrent = outcome && outcomeValue(choice, outcome);
    const list = outcome?.parent, loop = list?.parent;
    const subtest = standaloneAwait(test.parent);
    if (!concurrent || !ts.isVariableDeclaration(outcome) || outcome.initializer || !ts.isVariableDeclarationList(list) ||
        !(list.flags & ts.NodeFlags.Const) || list.declarations.length !== 1 || !ts.isForOfStatement(loop) ||
        loop.initializer !== list || loop.awaitModifier || !ts.isBlock(loop.statement) ||
        loop.statement.statements.length !== 1 || loop.statement.statements[0] !== subtest ||
        unique(test.parent.arguments[0]) !== outcome || !finiteOpenArgument(choice.left, ts.isStringLiteralLike) ||
        !ts.isArrayLiteralExpression(loop.expression)) return;
    const choices = new Set(loop.expression.elements.map(stringValue));
    if (choices.size !== 5 || choices.has(undefined) || loop.expression.elements.length !== choices.size) return;

    const initialGate = routeGate(awaitedValue(waitFirst), call, test, open);
    const writtenGate = routeGate(awaitedValue(waitWritten), call, test, open);
    const invoke = expressionValue(notify);
    const handshake = plainCall(invoke) && !invoke.arguments.length && deferredRouteGates.get(unique(invoke.expression));
    const handshakeSlot = handshake?.node?.parent;
    if (initialGate?.invocations.size !== 2 || writtenGate?.invocations.size !== 1 || initialGate === writtenGate ||
        !handshakeSlot || !constant(handshakeSlot) || handshakeSlot.initializer !== handshake.node ||
        handshakeSlot.parent.parent.parent !== body || handshakeSlot.getStart(source) <= open.end ||
        handshakeSlot.end >= call.getStart(source) || handshake.cleanup.size || handshake.invocations.size !== 1 ||
        !handshake.invocations.has(invoke)) return;

    const fallback = ignore.thenStatement.expression, firstFulfill = awaitedValue(sendFirst);
    const writtenFulfill = sendWritten.expression;
    if (!routeCall(fallback, parameter, 'fallback', 0) || !routeCall(firstFulfill, parameter, 'fulfill', 1) ||
        !routeCall(writtenFulfill, parameter, 'fulfill', 1) || !closedReferences(callback, parameter, use =>
          [fallback, firstFulfill, writtenFulfill].some(node => node.expression.expression === use))) return;
    const options = firstFulfill.arguments[0];
    if (!ts.isConditionalExpression(options)) return;
    const failure = outcomeValue(options.condition, outcome);
    const errorPayload = options.whenTrue, [status, error] = ownFields(errorPayload, 'status', 'json') ?? [];
    const captured = ownFields(options.whenFalse, 'json')?.[0];
    const written = ownFields(writtenFulfill.arguments[0], 'json')?.[0];
    const firstBinding = unique(captured), writtenBinding = unique(written);
    if (!choices.has(concurrent) || !choices.has(failure) || concurrent === failure ||
        !status || !ts.isNumericLiteral(status) || !/^[45]\d\d$/.test(status.text) ||
        !stringValue(ownFields(error, 'error')?.[0]) ||
        captured !== firstSnapshot.payload || !firstBinding || firstBinding.initializer !== firstSnapshot.copy ||
        firstSnapshot.copy.end >= call.getStart(source) || !closedReferences(test, firstBinding, use => use === captured) ||
        written !== routeSnapshot.payload || !writtenBinding || writtenBinding.initializer !== routeSnapshot.copy ||
        writtenBinding.parent.parent !== copy || !closedReferences(callback, writtenBinding, use => use === written)) return;
    return {call, matcher, sdkSource, initialGate, writtenGate, handshakeSlot, outcome, choices, concurrent, failure,
      captures: [firstSnapshot.copy, routeSnapshot.copy], errorPayload};
  };
  const branchedRouteConsumption = (test, openPage, registration, {
    nested, browser, waitPostStarts, sessionReceiver, observedConfigSlots,
  }) => {
    const {call, matcher, sdkSource, initialGate, writtenGate, handshakeSlot, outcome, choices, concurrent, failure} = registration;
    const binding = statement => {
      const declarations = statement && ts.isVariableStatement(statement) && statement.declarationList.declarations;
      const slot = declarations?.length === 1 && declarations[0];
      return slot && constant(slot) && ts.isIdentifier(slot.name) && slot.initializer && slot;
    };
    const branch = (statement, length) => statement && ts.isIfStatement(statement) && !statement.elseStatement &&
      block(statement.thenStatement, length);
    const block = (node, length) => node && ts.isBlock(node) && node.statements.length === length && node.statements;
    const sdkCall = (node, owner, name, arity, isAsync = true) => {
      const proof = physicalCalls.get(node);
      return proof?.owner === owner && proof.name === name && proof.decl?.getSourceFile() === sdkSource &&
        proof.awaited === isAsync && plainCall(node) && member(node.expression, name) && node.arguments.length === arity && node;
    };
    const pageCall = (node, name, arity, isAsync) => sdkCall(node, 'Page', name, arity, isAsync) &&
      unique(node.expression.expression) === openPage && node;
    const locatorCall = (node, name, arity, isAsync) => sdkCall(node, 'Locator', name, arity, isAsync) &&
      sessionReceiver(node.expression.expression, 0, true) && node;
    const browserCall = (node, name, arity = 1) => pageCall(node, name, arity) &&
      browserCallbacks.has(node.arguments[0]) && node.arguments[0];
    const release = (statement, gate) => gate.invocations.has(expressionValue(statement));
    const post = (statement, method, arity = 0) => {
      const node = awaitedValue(statement);
      if (!plainCall(node) || node.arguments.length !== 3 || !waitPostCalls?.has(node) || !waitPostStarts(node) ||
          unique(node.arguments[0]) !== openPage) return;
      const [, action, callback] = node.arguments, actionName = stringValue(action);
      if (!actionName || !ts.isArrowFunction(callback) || callback.parameters.length || callback.modifiers?.length) return;
      const effect = locatorCall(callback.body, method, arity);
      const receiver = effect && unique(effect.expression.expression);
      return receiver && {effect, receiver, actionName};
    };
    const asserted = (statement, method, arity) => {
      const node = expressionValue(statement);
      if (plainCall(node) && node.arguments.length === arity && assertion?.(node) &&
          (method ? member(node.expression, method) : ts.isIdentifier(node.expression))) return node.arguments;
    };
    const configSlot = node => observedConfigSlots.delete(node);
    const inverse = (node, slot) => node && ts.isPrefixUnaryExpression(node) &&
      node.operator === ts.SyntaxKind.ExclamationToken && unique(node.operand) === slot;
    const statusLocator = node => pageCall(node, 'locator', 1, false) && stringValue(node.arguments[0]);
    const browserConfig = node => {
      if (!plainCall(node) || node.arguments.length !== 1 || !member(node.expression, 'configOf')) return;
      const receiver = ts.skipParentheses(node.expression.expression), load = awaitValue(receiver);
      const account = stringValue(node.arguments[0]);
      const path = plainCall(load) && load.expression.kind === ts.SyntaxKind.ImportKeyword &&
        load.arguments.length === 1 && stringValue(load.arguments[0]);
      if (account && path && /^\/(?:[\w-]+\/)*[\w.-]+\.js$/.test(path)) return {account, path};
    };
    const configPoll = statement => {
      const callback = browserCall(awaitedValue(statement), 'waitForFunction');
      const body = callback && callback.body;
      if (!body || callback.parameters.length || !ts.isBinaryExpression(body) ||
          body.operatorToken.kind !== ts.SyntaxKind.EqualsEqualsEqualsToken || !member(body.left, 'revision')) return;
      const config = browserConfig(body.left.expression), revision = stringValue(body.right);
      if (config && revision) return {...config, revision};
    };
    const sameConfig = (left, right) => left && right && left.account === right.account && left.path === right.path;

    const statements = test.body.statements, start = statements.indexOf(standaloneAwait(call)) + 1;
    if (!start || statements.length !== start + 11) return;
    const [refresh, handshake, choose, releaseLast, drain, frame, read, compare, status, follow, errors] = statements.slice(start);
    const refreshSlot = binding(refresh), refreshAction = refreshSlot && browserCall(refreshSlot.initializer, 'evaluate');
    const refreshBody = refreshAction && refreshAction.body, handshakeUse = awaitedValue(handshake);
    if (!plainCall(refreshBody) || refreshAction.parameters.length || refreshAction.modifiers?.length ||
        !ts.isIdentifier(refreshBody.expression) || refreshBody.expression.text !== 'refreshUsage' ||
        refreshBody.arguments.length !== 1 || refreshBody.arguments[0].kind !== ts.SyntaxKind.FalseKeyword ||
        unique(handshakeUse) !== handshakeSlot || !closedReferences(test, handshakeSlot, ref => ref === handshakeUse)) return;

    if (!ts.isIfStatement(choose)) return;
    const conflict = outcomeValue(choose.expression, outcome);
    const conflictSteps = block(choose.thenStatement, 4), writeSteps = block(choose.elseStatement, 7);
    if (!conflict || !conflictSteps || !writeSteps) return;
    const [setRevision, query, preview, pollConflict] = conflictSteps;
    const revision = assignment(setRevision), previewPost = post(preview, 'click'), conflictRead = configPoll(pollConflict);
    if (!revision || !member(revision.left, 'revision') || !configSlot(revision.left.expression) ||
        !conflictRead || stringValue(revision.right) !== conflictRead.revision || !previewPost ||
        previewPost.receiver !== binding(query)) return;

    const [listen, firstPost, whenPending, early, monitorPoll, monitorCheck, last] = writeSteps;
    const pending = binding(listen), listener = pending && pending.initializer;
    const request = listener && ts.isBinaryExpression(listener) && listener.operatorToken.kind === ts.SyntaxKind.AmpersandAmpersandToken &&
      outcomeValue(listener.left, outcome) === concurrent && pageCall(listener.right, 'waitForRequest', 1);
    const monitor = post(firstPost, 'uncheck');
    if (!request || stringValue(request.arguments[0]) !== matcher.text || !monitor || monitor.actionName === previewPost.actionName) return;
    const concurrentSteps = branch(whenPending, 5);
    if (!concurrentSteps || unique(whenPending.expression) !== pending) return;
    const [drainRequest, toggle, concurrentPost, feedback, releaseWritten] = concurrentSteps;
    const requestUse = awaitedValue(drainRequest), check = locatorCall(awaitedValue(toggle), 'check', 0);
    const checkbox = check && locatorCall(check.expression.expression, 'getByRole', 2, false);
    const [checkboxName, checkboxExact] = ownFields(checkbox?.arguments?.[1], 'name', 'exact') ?? [];
    const repeat = post(concurrentPost, 'click');
    const feedbackWait = locatorCall(awaitedValue(feedback), 'waitFor', 0);
    const feedbackText = feedbackWait && locatorCall(feedbackWait.expression.expression, 'getByText', 2, false);
    const statusSelector = feedbackText && statusLocator(feedbackText.expression.expression);
    if (unique(requestUse) !== pending || !closedReferences(test, pending, ref => ref === whenPending.expression || ref === requestUse) ||
        !checkbox || stringValue(checkbox.arguments[0]) !== 'checkbox' || !stringValue(checkboxName) ||
        checkboxExact.kind !== ts.SyntaxKind.TrueKeyword || repeat?.actionName !== monitor.actionName ||
        repeat.receiver !== monitor.receiver || !statusSelector || !stringValue(feedbackText.arguments[0]) ||
        ownFields(feedbackText.arguments[1], 'exact')?.[0].kind !== ts.SyntaxKind.TrueKeyword ||
        !release(releaseWritten, writtenGate)) return;

    const successFirst = ts.isIfStatement(early) && outcomeValue(early.expression, outcome);
    const lastSteps = branch(last, 3), successLast = lastSteps && outcomeValue(last.expression, outcome);
    const outcomes = new Set([concurrent, conflict, failure, successFirst, successLast]);
    const refreshUse = awaitedValue(drain);
    if (outcomes.size !== choices.size || [...outcomes].some(value => !choices.has(value)) ||
        early.elseStatement || !release(early.thenStatement, initialGate) || !release(releaseLast, initialGate) ||
        unique(refreshUse) !== refreshSlot || !closedReferences(test, refreshSlot, ref => ref === refreshUse)) return;

    const monitorState = browserCall(awaitedValue(monitorPoll), 'waitForFunction');
    const [enabled, disabled] = asserted(monitorCheck, 'equal', 2) ?? [];
    const lastPost = post(lastSteps[0], 'check'), lastRead = configPoll(lastSteps[1]);
    const checked = node => {
      const value = locatorCall(awaitValue(node), 'isChecked', 0);
      return value && unique(value.expression.expression) === monitor.receiver ? value : undefined;
    };
    if (!monitorState || monitorState.parameters.length || !member(enabled, 'enabled') || !configSlot(enabled.expression) ||
        disabled.kind !== ts.SyntaxKind.FalseKeyword || lastPost?.actionName !== monitor.actionName ||
        lastPost.receiver !== monitor.receiver || !sameConfig(conflictRead, lastRead) || lastRead.revision === conflictRead.revision) return;
    const lastChecked = checked(asserted(lastSteps[2], undefined, 1)?.[0]);
    if (!lastChecked) return;

    const current = binding(read), config = current && browserCall(awaitValue(current.initializer), 'evaluate');
    const frameWait = browserCall(awaitedValue(frame), 'evaluate');
    const [currentUse, expected] = asserted(compare, 'deepEqual', 3) ?? [];
    const [message, pattern] = asserted(status, 'doesNotMatch', 3) ?? [];
    const statusMessage = locatorCall(awaitValue(message), 'textContent', 0);
    if (!frameWait || frameWait.parameters.length || !config || config.parameters.length ||
        !sameConfig(conflictRead, browserConfig(config.body)) || unique(currentUse) !== current || !configSlot(expected) ||
        !closedReferences(test, current, ref => ref === currentUse) || !statusMessage ||
        statusLocator(statusMessage.expression.expression) !== statusSelector || !ts.isRegularExpressionLiteral(pattern)) return;

    const nextSteps = branch(follow, 5), nextEnabled = nextSteps && binding(nextSteps[0]);
    if (!nextEnabled || outcomeValue(follow.expression, outcome, ts.SyntaxKind.ExclamationEqualsEqualsToken) !== conflict ||
        outcomeValue(nextEnabled.initializer, outcome) !== successLast) return;
    const [nextActual, nextExpected] = asserted(nextSteps[1], 'equal', 2) ?? [];
    const nextPost = post(nextSteps[2], 'setChecked', 1);
    const nextWait = awaitedValue(nextSteps[3]), nextBrowser = browserCall(nextWait, 'waitForFunction', 2);
    const [nextConfig, nextConfigValue] = asserted(nextSteps[4], 'equal', 3) ?? [];
    const [errorUse, errorExpected] = asserted(errors, 'deepEqual', 2) ?? [];
    const nextChecked = checked(nextActual);
    if (!(nextChecked && unique(nextExpected) === nextEnabled &&
      nextPost?.actionName === monitor.actionName && nextPost.receiver === monitor.receiver &&
      inverse(nextPost.effect.arguments[0], nextEnabled) && nextBrowser && nextBrowser.parameters.length === 1 &&
      inverse(nextWait.arguments[1], nextEnabled) && member(nextConfig, 'enabled') && configSlot(nextConfig.expression) &&
      inverse(nextConfigValue, nextEnabled) && ts.isIdentifier(errorUse) && ts.isArrayLiteralExpression(errorExpected) &&
      !errorExpected.elements.length && !observedConfigSlots.size && browser.length === 7 &&
      nested.filter(([, proof]) => proof.owner === 'Page' && proof.name === 'waitForRequest').length === 1)) return;
    return {
      followups: new Set([request, check, lastPost.effect, lastChecked, nextChecked, feedbackText]),
      polling: [call, awaitedValue(pollConflict), awaitedValue(monitorPoll), awaitedValue(lastSteps[1]), nextWait],
      toggles: [monitor.effect, nextPost.effect],
    };
  };
  const previewOverride = (call, test, open, openPage, root) => {
    const body = test.body;
    if (physicalCalls.get(call)?.owner !== 'Page' || physicalCalls.get(call)?.name !== 'route' ||
        standaloneAwait(call)?.parent !== body || call.getStart(source) <= open.end ||
        unique(call.expression.expression) !== openPage || call.arguments.length !== 2 ||
        !body.statements.every(node => ts.isVariableStatement(node) || ts.isExpressionStatement(node))) return;
    const [path, callback] = call.arguments;
    if (!ts.isStringLiteralLike(path) || path.text !== '**/api/sub2api/preview' ||
        !ts.isArrowFunction(callback) || callback.parameters.length !== 1) return;
    const [routeParameter] = callback.parameters;
    const routeCall = (value, name, size) => plainCall(value) && sdkHostCalls?.has(value) &&
      member(value.expression, name) && unique(value.expression.expression) === routeParameter &&
      value.arguments.length === size;
    const json = (value, fields) => {
      if (!ts.isObjectLiteralExpression(value) || value.properties.length !== fields.length) return;
      const byName = new Map();
      for (const prop of value.properties) {
        if (!ts.isPropertyAssignment(prop) || !ts.isIdentifier(prop.name) ||
            !fields.includes(prop.name.text) || byName.has(prop.name.text)) return;
        byName.set(prop.name.text, prop.initializer);
      }
      if (byName.has('status') && (!ts.isNumericLiteral(byName.get('status')) ||
          ![400, 409, 503].includes(Number(byName.get('status').text)))) return;
      return byName.get('json');
    };
    const errorPayload = value => {
      if (!ts.isObjectLiteralExpression(value) || value.properties.length !== 1) return false;
      const [prop] = value.properties;
      return ts.isPropertyAssignment(prop) && ts.isIdentifier(prop.name) && prop.name.text === 'error' &&
        ts.isStringLiteralLike(prop.initializer);
    };
    if (!ts.isBlock(callback.body)) {
      if (callback.modifiers?.length || !routeCall(callback.body, 'fulfill', 1)) return;
      const [options] = callback.body.arguments;
      if (!ts.isConditionalExpression(options)) {
        const payload = json(options, ['status', 'json']);
        if (payload && errorPayload(payload)) return {payloads: [payload]};
        return;
      }
      const condition = options.condition;
      if (!ts.isBinaryExpression(condition) || condition.operatorToken.kind !== ts.SyntaxKind.EqualsEqualsEqualsToken ||
          !ts.isStringLiteralLike(condition.right) || !finiteOpenArgument(condition.left, ts.isStringLiteralLike)) return;
      const error = json(options.whenTrue, ['status', 'json']), account = json(options.whenFalse, ['json']);
      if (!error || !errorPayload(error) || !account || !ts.isObjectLiteralExpression(account) ||
          account.properties.length !== 3) return;
      const [copy, groups, groupsError] = account.properties;
      if (!ts.isSpreadAssignment(copy) || !plainCall(copy.expression) || copy.expression.arguments.length !== 1 ||
          !ts.isIdentifier(copy.expression.expression) || copy.expression.expression.text !== 'structuredClone' ||
          !ts.isPropertyAssignment(groups) || !ts.isIdentifier(groups.name) || groups.name.text !== 'groups' ||
          !ts.isArrayLiteralExpression(groups.initializer) || groups.initializer.elements.length ||
          !ts.isPropertyAssignment(groupsError) || !ts.isIdentifier(groupsError.name) ||
          groupsError.name.text !== 'groupsError' || !ts.isStringLiteralLike(groupsError.initializer)) return;
      const row = copy.expression.arguments[0];
      if (ts.isElementAccessExpression(row) && !(row.flags & ts.NodeFlags.OptionalChain) &&
          ts.isNumericLiteral(row.argumentExpression) && row.argumentExpression.text === '0' &&
          member(row.expression, 'accounts') && member(row.expression.expression, 'monitor') &&
          unique(row.expression.expression.expression) === root) return {payloads: [error, account], copy: copy.expression};
      return;
    }
    if (callback.modifiers?.length !== 1 || callback.modifiers[0].kind !== ts.SyntaxKind.AsyncKeyword ||
        callback.body.statements.length !== 4) return;
    const [guard, flip, mutation, response] = callback.body.statements;
    if (!ts.isIfStatement(guard) || guard.elseStatement || !ts.isPrefixUnaryExpression(guard.expression) ||
        guard.expression.operator !== ts.SyntaxKind.ExclamationToken || !ts.isReturnStatement(guard.thenStatement) ||
        !routeCall(guard.thenStatement.expression, 'fallback', 0) || !ts.isReturnStatement(response) ||
        !routeCall(response.expression, 'fulfill', 1)) return;
    const assign = node => ts.isExpressionStatement(node) && ts.isBinaryExpression(node.expression) &&
      node.expression.operatorToken.kind === ts.SyntaxKind.EqualsToken && node.expression;
    const switchOff = assign(flip), write = assign(mutation);
    const flag = unique(guard.expression.operand);
    if (!flag || !ts.isVariableDeclaration(flag) || !ts.isVariableDeclarationList(flag.parent) ||
        !(flag.parent.flags & ts.NodeFlags.Let) || !ts.isVariableStatement(flag.parent.parent) ||
        flag.parent.parent.parent !== body || flag.end >= call.getStart(source) ||
        flag.initializer?.kind !== ts.SyntaxKind.TrueKeyword || !switchOff || unique(switchOff.left) !== flag ||
        switchOff.right.kind !== ts.SyntaxKind.FalseKeyword || !closedReferences?.(test, flag,
          use => use === guard.expression.operand || use === switchOff.left) ||
        !write || !member(write.left, 'sub2apiRevision') || !ts.isStringLiteralLike(write.right)) return;
    const provider = write.left.expression;
    if (!ts.isElementAccessExpression(provider) || provider.flags & ts.NodeFlags.OptionalChain ||
        !ts.isNumericLiteral(provider.argumentExpression) ||
        provider.argumentExpression.text !== '0' || !member(provider.expression, 'providers') ||
        unique(provider.expression.expression) !== root) return;
    const payload = json(response.expression.arguments[0], ['status', 'json']);
    if (payload && errorPayload(payload)) return {payloads: [payload], write: write.left};
  };
  const nestedSessionWidth = (test, open) => {
    const [languageArg, widthArg] = open.arguments.slice(2, 4);
    const language = unique(languageArg), width = unique(widthArg), tuple = width?.parent;
    const registration = test.parent, statement = standaloneAwait(registration);
    if (!statement || !member(registration.expression, 'test') || !tuple || !ts.isArrayBindingPattern(tuple) ||
        tuple.elements.length !== 2 || language?.parent !== tuple || language === width ||
        !finiteOpenArgument(languageArg) || !finiteOpenArgument(widthArg)) return;
    const loop = tuple.parent.parent.parent, block = statement.parent;
    if (!ts.isForOfStatement(loop) || loop.initializer !== tuple.parent.parent || loop.statement !== block ||
        !ts.isBlock(block) || block.statements.length !== 1 || !ts.isArrayLiteralExpression(loop.expression) ||
        !loop.expression.elements.length) return;
    const languageColumn = tuple.elements.indexOf(language), widthColumn = tuple.elements.indexOf(width);
    const choices = new Set();
    for (const row of loop.expression.elements) {
      checkTraversal();
      if (!ts.isArrayLiteralExpression(row) || row.elements.length !== 2 ||
          !ts.isStringLiteralLike(row.elements[languageColumn]) || !positiveSize(row.elements[widthColumn])) return;
      choices.add(Number(row.elements[widthColumn].text));
    }
    return {binding: width, choices};
  };
  const cohort = (test, open, ownership) => {
    const {root, capabilityWrite, installedConfigs, assertedConfigRead, usageConfigSlots} = ownership;
    const view = open.arguments[4];
    const providerConfigSession = usageConfigSlots?.size === 3;
    const usageWithoutGroups = open.arguments.length === 6 && !capabilityWrite && (installedConfigs || assertedConfigRead) &&
      ts.isStringLiteralLike(view) && view.text === 'usage' && open.arguments[5].kind === ts.SyntaxKind.FalseKeyword &&
      closedUsageGroups?.();
    const installedConfigSession = usageWithoutGroups && !!installedConfigs;
    const nestedWidth = usageWithoutGroups && assertedConfigRead && nestedSessionWidth(test, open);
    const awaited = open.parent, record = awaited.parent;
    const helperNames = screened.get(test);
    const possibleBrowserOnly = !capabilityWrite && !helperNames?.size;
    if (!ts.isAwaitExpression(awaited) || awaited.expression !== open || !constant(record) ||
        record.initializer !== awaited || record.parent.parent.parent !== test.body || !ts.isObjectBindingPattern(record.name) ||
        !root || !constant(root) || !ts.isIdentifier(root.name) || root.parent.parent.parent !== test.body ||
        root.end >= open.getStart(source) || unique(open.arguments[1]) !== root ||
        open.arguments.length < 4 || open.arguments.length > 5 && !installedConfigSession && !nestedWidth) return;
    const recordFields = record.name.elements;
    const pageAndErrors = recordFields.length === 2;
    const fields = possibleBrowserOnly && pageAndErrors ? ['page', 'errors'] : ['page', 'context', 'errors'];
    if (recordFields.length !== fields.length || !fields.every(name => recordFields.some(field =>
      ts.isIdentifier(field.name) && field.name.text === name && !field.propertyName && !field.initializer &&
      !field.dotDotDotToken))) return;
    const literalView = !view || scalar(view);
    const fitsOnly = helperNames?.size === 1 && helperNames.has('fits');
    if (installedConfigSession && !fitsOnly || nestedWidth &&
        !(helperNames?.size === 2 && helperNames.has('fits') && helperNames.has('wheelTo'))) return;
    const singleHandleHelper = fitsOnly || helperNames?.size === 1 && helperNames.has('wheelTo');
    const waitPostWheel = helperNames?.has('waitPost') && helperNames.has('wheelTo');
    const fitsWaitPostWheel = waitPostWheel && helperNames.has('fits');
    if (usageConfigSlots) {
      if (capabilityWrite || !waitPostWheel ||
          !test.body.statements.every(node => ts.isVariableStatement(node) || ts.isExpressionStatement(node))) return;
      if (providerConfigSession) {
        const defaultView = factory.parameters[4]?.initializer;
        if (open.arguments.length !== 4 || !defaultView || !ts.isStringLiteralLike(defaultView) ||
            defaultView.text !== 'providers' || !fitsWaitPostWheel) return;
      } else if (open.arguments.length !== 5 || !ts.isStringLiteralLike(view) ||
          view.text !== 'usage' || helperNames.size !== 2) return;
    }
    const sessionView = node => ts.isStringLiteralLike(node) && ['usage', 'providers'].includes(node.text);
    const waitView = !literalView && helperNames?.size === 1 && helperNames.has('waitPost') &&
      ts.isConditionalExpression(view) &&
      [view.whenTrue, view.whenFalse].every(sessionView) && finiteOpenView?.(view);
    const wheelView = !literalView && waitPostWheel && !fitsWaitPostWheel && finiteOpenArgument(view, sessionView);
    const browserView = !literalView && possibleBrowserOnly && finiteOpenArgument(view, sessionView);
    if (!literalView && !waitView && !wheelView && !browserView) return;
    if ((waitPostWheel || singleHandleHelper) && view && literalView && !sessionView(view)) return;
    const literalOpen = open.arguments.slice(2, 4).every(scalar);
    if (!literalOpen && (helperNames?.size !== 2 && !fitsWaitPostWheel && !fitsOnly ||
        !open.arguments.slice(2, 4).every(value => scalar(value) || finiteOpenArgument(value)))) return;
    const readonly = readonlyBeforeOpen(test, open, root, capabilityWrite);
    if (capabilityWrite && !readonly) return;
    const nested = [], browser = [], provedHelpers = new Set();
    const helperLeaf = !readonly && (singleHandleHelper || helperNames?.size === 2 || helperNames?.has('waitPost'));
    const openPage = recordFields.find(item => item.name.text === 'page');
    const waitPostStarts = call => {
      const step = verifiedHandleHelpers.get(call)?.body?.statements[0];
      const statement = step && ts.isTryStatement(step) && step.tryBlock.statements[0];
      const pending = statement && ts.isVariableStatement(statement) && statement.declarationList.declarations[0]?.initializer;
      return !!pending && ts.isAwaitExpression(pending) && pending.expression === waitPostSettlement;
    };
    let branchedRouteReceivers;
    const sessionReceiver = (node, depth = 0, locator = false) => {
      checkTraversal();
      if (!node || depth > 24) return false;
      const binding = unique(node);
      if (binding === openPage) return !locator;
      if (binding && constant(binding) && binding.initializer && binding.end < node.getStart(source))
        return sessionReceiver(binding.initializer, depth + 1, locator);
      if (ts.isParenthesizedExpression(node)) return sessionReceiver(node.expression, depth + 1, locator);
      if (physicalCalls.get(node)?.resultOwner === 'Locator' &&
          sessionReceiver(node.expression.expression, depth + 1)) {
        branchedRouteReceivers?.add(node);
        return true;
      }
      return false;
    };
    const sessionElementHandle = node => {
      const binding = unique(node);
      if (!binding || !constant(binding) || binding.end >= node.getStart(source) ||
          !binding.initializer || !ts.isAwaitExpression(binding.initializer)) return false;
      const call = binding.initializer.expression;
      const method = physicalCalls.get(call);
      return method?.owner === 'Locator' && method.name === 'elementHandle' && method.awaited &&
        method.resultOwner === 'ElementHandle' && sessionReceiver(call.expression.expression, 0, true);
    };
    const sessionLocatorIterator = node => {
      const binding = unique(node);
      if (!binding || !ts.isVariableDeclaration(binding) || binding.initializer || !ts.isIdentifier(binding.name))
        return false;
      const list = binding.parent, loop = list.parent;
      if (!ts.isForOfStatement(loop) || loop.initializer !== list || loop.awaitModifier ||
          !(list.flags & ts.NodeFlags.Const) || list.declarations.length !== 1 ||
          !ts.isAwaitExpression(loop.expression) || binding.end >= node.getStart(source) ||
          node.pos < loop.statement.pos || node.end > loop.statement.end) return false;
      const call = loop.expression.expression;
      const method = physicalCalls.get(call);
      return method?.owner === 'Locator' && method.name === 'all' && method.awaited &&
        method.resultOwner === 'Locator[]' && sessionReceiver(call.expression.expression, 0, true);
    };
    const sessionViewport = (call, proof) => {
      const [options] = call.arguments;
      const statement = standaloneAwait(call);
      if (proof?.owner !== 'Page' || !proof.awaited || proof.resultOwner || !statement ||
          !sessionReceiver(call.expression.expression) || call.arguments.length !== 1 ||
          !ts.isObjectLiteralExpression(options) || options.properties.length !== 2) return false;
      if (!nestedWidth) return ['width', 'height'].every(name => options.properties.some(field =>
        ts.isPropertyAssignment(field) && ts.isIdentifier(field.name) && field.name.text === name &&
        ts.isNumericLiteral(field.initializer)));
      const branch = statement.parent;
      const guard = ts.isIfStatement(branch) && branch.thenStatement === statement && !branch.elseStatement &&
        branch.parent === test.body && branch.expression;
      const width = options.properties.find(field => ts.isShorthandPropertyAssignment(field) && field.name.text === 'width');
      const height = options.properties.find(field => ts.isPropertyAssignment(field) &&
        ts.isIdentifier(field.name) && field.name.text === 'height');
      return width && !width.objectAssignmentInitializer && unique(width.name) === nestedWidth.binding &&
        height && positiveSize(height.initializer) && statement.getStart(source) > open.end &&
        guard && ts.isBinaryExpression(guard) && guard.operatorToken.kind === ts.SyntaxKind.EqualsEqualsEqualsToken &&
        unique(guard.left) === nestedWidth.binding && positiveSize(guard.right) && nestedWidth.choices.has(Number(guard.right.text));
    };
    const {firstConfigSnapshot, routeConfigSnapshot, ownsConfigSlot} = ownership;
    let branchedRoute;
    if (includeSessionActions && firstConfigSnapshot && routeConfigSnapshot && ownsConfigSlot && !capabilityWrite &&
        !installedConfigs && !assertedConfigRead && !usageConfigSlots && literalOpen && (!view || sessionView(view))) {
      const routes = test.body.statements.map(awaitedValue).filter(call => plainCall(call) && member(call.expression, 'route'));
      if (routes.length === 1)
        branchedRoute = branchedRouteRegistration(routes[0], test, open, openPage, firstConfigSnapshot, routeConfigSnapshot);
    }
    branchedRouteReceivers = branchedRoute && new Set();
    const observedConfigSlots = branchedRoute && new Set();
    let sawNestedViewport = false, previewRoute, previewRegistration, deferredRoute;
    const visit = node => {
      checkTraversal();
      if (groups.has(node)) return true;
      if (installedConfigSession && installedConfigs.has(node) || nestedWidth && node === assertedConfigRead) return false;
      if (usageConfigSlots?.has(node)) return false;
      if (branchedRoute && (node === firstConfigSnapshot.table || node === routeConfigSnapshot.table)) return false;
      if (ts.isPropertyAccessExpression(node) && node.name.text === 'configs' ||
          ts.isElementAccessExpression(node) && ts.isStringLiteralLike(node.argumentExpression) &&
          node.argumentExpression.text === 'configs') {
        const slot = node.parent;
        if (!branchedRoute || node.getStart(source) <= branchedRoute.call.end || !member(node, 'configs') ||
            unique(node.expression) !== root || !ts.isElementAccessExpression(slot) || slot.expression !== node ||
            slot.flags & ts.NodeFlags.OptionalChain || !ownsConfigSlot(slot)) return true;
        observedConfigSlots.add(slot);
        return false;
      }
      if (ts.isCallExpression(node)) {
        const callee = node.expression, proof = physicalCalls.get(node);
        if ((installedConfigSession || nestedWidth) && ts.isPropertyAccessExpression(callee) &&
            callee.name.text === 'setViewportSize') {
          if (!sessionViewport(node, proof) || nestedWidth && sawNestedViewport) return true;
          if (nestedWidth) sawNestedViewport = true;
        }
        const helper = unique(callee);
        if (helpers.has(helper) || proof?.helper) {
          const name = helper?.name?.text;
          if (readonly || verifiedHandleHelpers.get(node) !== helper) return true;
          if (name === 'waitPost') {
            if (!waitPostCalls?.has(node) || unique(node.arguments[0]) !== openPage ||
                providerConfigSession && !waitPostStarts(node)) return true;
          } else if (!['fits', 'wheelTo'].includes(name)) return true;
          if ((waitPostWheel || singleHandleHelper || nestedWidth) && name !== 'waitPost' &&
              (unique(node.arguments[0]) !== openPage || !(sessionReceiver(node.arguments[1], 0, true) ||
                (fitsWaitPostWheel || fitsOnly) && sessionLocatorIterator(node.arguments[1])))) return true;
          if ((nestedWidth || usageConfigSlots) &&
              (standaloneAwait(node)?.parent !== test.body || node.getStart(source) <= open.end)) return true;
          provedHelpers.add(name);
        }
        if (ts.isPropertyAccessExpression(callee) && ['route', 'unroute', 'unrouteAll'].includes(callee.name.text)) {
          if (branchedRoute) {
            if (node !== branchedRoute.call) return true;
          } else {
            if (previewRoute || deferredRoute || callee.name.text !== 'route' || capabilityWrite || installedConfigs ||
                assertedConfigRead || usageConfigSlots || !literalOpen || view && !sessionView(view)) return true;
            previewRoute = previewOverride(node, test, open, openPage, root);
            if (previewRoute) previewRegistration = node;
            else {
              deferredRoute = deferredRouteRegistration(node, test, open, openPage);
              if (!deferredRoute) return true;
            }
          }
        }
        if (callee.kind === ts.SyntaxKind.ImportKeyword) return true;
        if (proof && ['evaluate', 'evaluateAll', 'waitForFunction'].includes(proof.name)) browser.push(node);
        if (proof) nested.push([node, proof]);
      }
      return false;
    };
    let first = 0, last = cohortCandidates.length;
    while (first < last) {
      const middle = (first + last) >>> 1;
      if (cohortCandidates[middle].pos < test.body.pos) first = middle + 1;
      else last = middle;
    }
    let browserEnd = 0;
    for (let index = first; index < cohortCandidates.length; index++) {
      const node = cohortCandidates[index];
      if (node.pos >= test.body.end) break;
      if (node === test || node.end > test.body.end || node.pos < browserEnd) continue;
      if ((helperLeaf || possibleBrowserOnly) && browserCallbacks.has(node)) {
        browserEnd = node.end;
        continue;
      }
      if (visit(node)) return;
    }
    if (nestedWidth && (!sawNestedViewport || provedHelpers.size !== 2 || !browser.length)) return;
    const scopedHelpers = !nestedWidth && provedHelpers.size === 2 && !provedHelpers.has('waitPost');
    const waitPostOnly = provedHelpers.size === 1 && provedHelpers.has('waitPost');
    const branchedRouteUses = branchedRoute && waitPostOnly && branchedRouteConsumption(test, openPage, branchedRoute,
      {nested, browser, waitPostStarts, sessionReceiver, observedConfigSlots});
    if (branchedRoute && !branchedRouteUses) return;
    const waitPostWithWheel = waitPostWheel && !fitsWaitPostWheel && provedHelpers.size === 2;
    const fitsWithWaitPostWheel = fitsWaitPostWheel && provedHelpers.size === 3;
    if (usageConfigSlots && (browser.length || !(providerConfigSession ? fitsWithWaitPostWheel : waitPostWithWheel))) return;
    const waitPostReceiver = waitPostOnly || waitPostWithWheel || fitsWithWaitPostWheel ? sessionReceiver : undefined;
    const browserOnly = possibleBrowserOnly && !provedHelpers.size && browser.length > 0 && browser.every(call =>
      browserCallbacks.has(call.arguments[0]) && sessionReceiver(call.expression.expression));
    const remainingSession = browserOnly || singleHandleHelper && provedHelpers.size === 1 &&
      provedHelpers.has(fitsOnly ? 'fits' : 'wheelTo');
    if (previewRoute && (browser.length || !nested.some(([call, proof]) => {
      if (proof.owner !== 'Locator' || proof.name !== 'click' || call.getStart(source) <= previewRegistration.end ||
          !sessionReceiver(call.expression.expression, 0, true)) return false;
      if (standaloneAwait(call)?.parent === test.body) return true;
      const callback = call.parent, wait = callback.parent;
      if (!ts.isArrowFunction(callback) || callback.body !== call || !waitPostCalls?.has(wait) ||
          wait.arguments[2] !== callback || standaloneAwait(wait)?.parent !== test.body) return false;
      return waitPostStarts(wait);
    }))) return;
    if (deferredRoute) {
      const {call: registration, matcher, matcherBinding, matcherSuffixes, release, sdkSource} = deferredRoute;
      const waitSlot = name => {
        const calls = nested.filter(([, proof]) => proof.owner === 'Page' && proof.name === name);
        if (calls.length !== 1) return;
        const [[call, proof]] = calls;
        const argument = call.arguments[0], slot = call.parent;
        if (!plainCall(call) || proof.decl?.getSourceFile() !== sdkSource || !proof.awaited ||
            unique(call.expression.expression) !== openPage || call.arguments.length !== 1 ||
            !constant(slot) ||
            slot.initializer !== call || slot.parent.parent.parent !== test.body) return;
        return {call, argument, slot};
      };
      const wait = (pending, consume) => {
        if (!pending) return;
        let statement;
        if (!closedReferences?.(test, pending.slot, use => {
          const next = consume(use);
          if (statement || !next || next.parent !== test.body || next.getStart(source) <= pending.slot.end) return false;
          statement = next;
          return true;
        }) || !statement) return;
        return {...pending, statement};
      };
      const drain = use => awaitedValue(use.parent.parent) === use && use.parent.parent;
      const request = wait(waitSlot('waitForRequest'), drain);
      const pendingResponse = waitSlot('waitForResponse');
      if (matcherBinding) {
        const responseSuffix = pendingResponse && literalRouteSuffix(pendingResponse.argument);
        if (!browserOnly || browser.length !== 2 ||
            !test.body.statements.every(node => ts.isVariableStatement(node) || ts.isExpressionStatement(node)) ||
            !request || unique(request.argument) !== matcherBinding ||
            !closedReferences?.(test, matcherBinding, use => use === matcher || use === request.argument) ||
            !responseSuffix || matcherSuffixes.some(suffix => overlappingSuffixes(suffix, responseSuffix))) return;
        const asserted = value => {
          const call = value.parent, statement = call.parent;
          return plainCall(call) && call.arguments[0] === value && assertion?.(call) &&
            ts.isExpressionStatement(statement) && statement.expression === call && statement;
        };
        const sdkCall = (call, owner, name) => {
          const proof = physicalCalls.get(call);
          return proof?.owner === owner && proof.name === name && proof.decl?.getSourceFile() === sdkSource &&
            plainCall(call) && member(call.expression, name);
        };
        const response = wait(pendingResponse, use => {
          const awaited = use.parent, wrapped = awaited.parent, access = wrapped.parent, status = access.parent;
          return ts.isAwaitExpression(awaited) && awaited.expression === use && ts.isParenthesizedExpression(wrapped) &&
            wrapped.expression === awaited && sdkCall(status, 'Response', 'status') && status.expression === access &&
            access.expression === wrapped && !status.arguments.length && asserted(status);
        });
        const browserCall = (call, name) => sdkCall(call, 'Page', name) && physicalCalls.get(call).awaited &&
          unique(call.expression.expression) === openPage && call.arguments.length === 1 &&
          browserCallbacks.has(call.arguments[0]) && ts.isArrowFunction(call.arguments[0]) &&
          !call.arguments[0].parameters.length && !call.arguments[0].modifiers?.length;
        const [evaluation, polling] = browser;
        if (!browserCall(evaluation, 'evaluate') || !browserCall(polling, 'waitForFunction') || !response ||
            !ts.isAwaitExpression(evaluation.parent) || evaluation.parent.expression !== evaluation ||
            asserted(evaluation.parent)?.parent !== test.body || standaloneAwait(polling)?.parent !== test.body) return;
        const directClick = (start, end) => nested.filter(([call]) =>
          call.getStart(source) > start && call.end < end && sdkCall(call, 'Locator', 'click') &&
          physicalCalls.get(call).awaited && !call.arguments.length && standaloneAwait(call)?.parent === test.body &&
          sessionReceiver(call.expression.expression, 0, true)).length === 1;
        if (request.call.getStart(source) <= registration.end || release.getStart(source) <= request.statement.end ||
            evaluation.getStart(source) <= release.end || response.call.getStart(source) <= evaluation.end ||
            polling.getStart(source) <= response.statement.end ||
            !directClick(request.slot.end, request.statement.getStart(source)) ||
            !directClick(response.slot.end, response.statement.getStart(source))) return;
      } else {
        if (!waitPostOnly || browser.length !== 1) return;
        const response = wait(pendingResponse, drain);
        const [evaluation] = browser, proof = physicalCalls.get(evaluation), callback = evaluation.arguments[0];
        if (!request || !response || ![request.argument, response.argument].every(argument =>
            ts.isStringLiteralLike(argument) && argument.text === matcher.text) ||
            request.call.getStart(source) <= registration.end ||
            response.call.getStart(source) <= request.statement.end || release.getStart(source) <= response.call.end ||
            response.statement.getStart(source) <= release.end || evaluation.getStart(source) <= response.statement.end ||
            proof.owner !== 'Page' || proof.name !== 'evaluate' || !proof.awaited || proof.decl?.getSourceFile() !== sdkSource ||
            unique(evaluation.expression.expression) !== openPage || evaluation.arguments.length !== 1 ||
            !browserCallbacks.has(callback) || callback.parameters.length || !nested.some(([call, method]) => {
              if (method.owner !== 'Locator' || method.name !== 'click' || !method.awaited ||
                  !sessionReceiver(call.expression.expression, 0, true)) return false;
              const action = call.parent, helper = action.parent;
              return ts.isArrowFunction(action) && action.body === call && waitPostCalls?.has(helper) &&
                helper.arguments[2] === action && standaloneAwait(helper)?.parent === test.body && waitPostStarts(helper) &&
                helper.getStart(source) > request.call.end && helper.end < request.statement.getStart(source);
            })) return;
      }
    }
    const receiver = remainingSession || nestedWidth || previewRoute ? sessionReceiver : waitPostReceiver;
    if (installedConfigSession && !remainingSession) return;
    if (provedHelpers.size && !scopedHelpers && !receiver) return;
    if ((!literalView && !waitPostReceiver || pageAndErrors) && !browserOnly) return;
    if (!literalOpen && !scopedHelpers && !waitPostWithWheel && !fitsWithWaitPostWheel && !remainingSession && !nestedWidth) return;
    if (scopedHelpers && !browser.length) return;
    if ((scopedHelpers || receiver) && !browser.every(call => browserCallbacks.has(call.arguments[0]))) return;
    if (!readonly && !scopedHelpers && !receiver && browser.length || readonly && (browser.length !== 1 ||
        physicalCalls.get(browser[0]).owner !== 'Page' || physicalCalls.get(browser[0]).name !== 'evaluate' ||
        browser[0].arguments.length !== 1 || !ts.isArrowFunction(browser[0].arguments[0]) ||
        browser[0].arguments[0].parameters.length)) return;
    return {readonly, nested, evaluations: new Set(browser), scopedHelpers, waitPostReceiver, receiver,
      waitPostWithWheel, fitsWithWaitPostWheel, remainingSession, installedConfigSession, nestedUsageSession: !!nestedWidth,
      usageConfigSession: !!usageConfigSlots && !providerConfigSession, providerConfigSession, previewRoute, deferredRoute: !!deferredRoute,
      finiteDeferredRoute: !!deferredRoute?.matcherBinding, branchedRoute, branchedRouteUses, branchedRouteReceivers,
      waitPostHandle: waitPostWithWheel || fitsWithWaitPostWheel ? sessionElementHandle : undefined};
  };
  if (!route || route.getSourceFile() !== source || !factory.body || route.getStart(source) <= factory.body.getStart(source) ||
      route.end >= factory.body.end) return [];
  for (const open of openCalls) {
    checkTraversal();
    if (!plainCall(open) || unique(open.expression) !== factory) return [];
    const test = caseOf(open);
    if (!test) continue;
    const group = groups.get(test);
    if (group) group.push(open);
    else groups.set(test, [open]);
  }
  for (const [test, opens] of groups) {
    if (opens.length !== 1) continue;
    const [open] = opens;
    const ownership = fixtureOwners.get(open);
    if (!ownership) continue;
    const accepted = cohort(test, open, ownership);
    if (!accepted) continue;
    const {waitPostReceiver, receiver, remainingSession} = accepted;
    const rows = accepted.nested.filter(([call, proof]) => proof.decl &&
      (proof.owner === 'Page' && (proof.name === 'locator' || proof.name === 'evaluate' && accepted.evaluations.has(call)) ||
       proof.owner === 'Locator' && (['locator', 'count', 'click', 'textContent', 'waitFor'].includes(proof.name) ||
         proof.name === 'evaluate' && accepted.evaluations.has(call)) ||
       (accepted.scopedHelpers || accepted.waitPostHandle) && proof.owner === 'ElementHandle' && proof.name === 'evaluate' &&
         proof.decl.parent.name.text === 'JSHandle' && accepted.evaluations.has(call)) &&
      (!receiver || call.getStart(source) > open.end && (proof.owner === 'ElementHandle'
        ? accepted.waitPostHandle?.(call.expression.expression)
        : receiver(call.expression.expression))));
    if (accepted.branchedRouteUses) {
      const {branchedRoute, branchedRouteUses, branchedRouteReceivers} = accepted;
      for (const [call, proof] of accepted.nested) {
        if (proof.decl?.getSourceFile() !== branchedRoute.sdkSource || call.getStart(source) <= open.end) continue;
        if (!branchedRouteUses.followups.has(call)) {
          if (proof.name !== 'getByRole' || !branchedRouteReceivers.has(call) ||
              !['Page', 'Locator'].includes(proof.owner) || proof.awaited || call.arguments.length !== 2 ||
              !plainCall(call) || !member(call.expression, proof.name) || !stringValue(call.arguments[0])) continue;
          const [name, exact] = ownFields(call.arguments[1], 'name', 'exact') ?? [];
          if (!stringValue(name) || exact?.kind !== ts.SyntaxKind.TrueKeyword) continue;
        }
        branchedRouteFollowupTargets.set(call, {...proof, branchedRoute, branchedRouteFollowup: true});
      }
      for (const call of branchedRouteUses.polling) {
        const proof = physicalCalls.get(call);
        const decl = proof.signature.getDeclaration();
        if (!decl || !ts.isMethodSignature(decl) || decl.parent !== proof.decl.parent ||
            !ts.isIdentifier(decl.name) || decl.name.text !== proof.name ||
            proof.signature.minArgumentCount !== call.arguments.length) continue;
        branchedRoutePollingTargets.set(call, {...proof, decl, branchedRoute, branchedRoutePolling: true});
      }
      for (const call of branchedRouteUses.toggles) {
        const proof = physicalCalls.get(call);
        if (proof.signature.getDeclaration() !== proof.decl ||
            proof.signature.minArgumentCount !== call.arguments.length) continue;
        branchedRouteToggleTargets.set(call, {...proof, branchedRoute, branchedRouteToggle: true});
      }
      if (sdkCleanupHooks?.size) {
        const record = open.parent.parent;
        const context = record.name.elements.find(field => field.name.text === 'context');
        const closes = accepted.nested.filter(([call, proof]) => context && proof.owner === 'BrowserContext' &&
          proof.name === 'close' && member(call.expression, 'close') && unique(call.expression.expression) === context);
        if (closes.length === 1) {
          const [[call, proof]] = closes, {decl, signature} = proof;
          const callback = call.parent, hook = callback.parent;
          if (decl?.getSourceFile() === branchedRoute.sdkSource && ts.isMethodSignature(decl) &&
              decl.parent.name?.text === 'BrowserContext' && ts.isIdentifier(decl.name) && decl.name.text === 'close' &&
              signature?.getDeclaration() === decl && signature.minArgumentCount === 0 &&
              plainCall(call) && !call.arguments.length && ts.isArrowFunction(callback) && callback.body === call &&
              !callback.modifiers?.length && !callback.parameters.length && plainCall(hook) &&
              hook.arguments.length === 1 && hook.arguments[0] === callback && member(hook.expression, 'after') &&
              sdkCleanupHooks.get(hook) === 'sdk-cleanup' && unique(hook.expression.expression) === test.parameters[0] &&
              ts.isExpressionStatement(hook.parent) && hook.parent.parent === test.body &&
              hook.getStart(source) > record.end) {
            branchedRouteCleanupTargets.set(call, {...proof, branchedRoute, branchedRouteCleanup: true});
          }
        }
      }
    }
    if (includeSessionActions && !accepted.readonly && !accepted.installedConfigSession && !accepted.nestedUsageSession &&
        !accepted.usageConfigSession && !accepted.providerConfigSession && !accepted.previewRoute && !accepted.deferredRoute &&
        !accepted.branchedRoute) {
      const inTestBranches = statement => {
        for (; statement !== test.body; statement = statement.parent) {
          checkTraversal();
          const parent = statement.parent;
          if (!parent || !ts.isBlock(parent) && !(ts.isIfStatement(parent) &&
              (parent.thenStatement === statement || parent.elseStatement === statement))) return false;
        }
        return true;
      };
      const anchors = new Map();
      for (const [call, proof] of rows) {
        if (proof.owner !== 'Locator' || proof.name !== 'waitFor' || call.arguments.length ||
            !standaloneAwait(call) || call.parent.parent.parent !== test.body) continue;
        const binding = unique(call.expression.expression);
        const initializer = binding?.initializer;
        const getter = initializer && physicalCalls.get(initializer);
        if (!binding || !constant(binding) || binding.parent.parent.parent !== test.body ||
            binding.getStart(source) <= open.end || binding.end >= call.getStart(source) ||
            getter?.owner !== 'Page' || getter.name !== 'getByPlaceholder' || getter.resultOwner !== 'Locator' ||
            !ts.isStringLiteralLike(initializer.arguments[0])) continue;
        const anchor = anchors.get(binding);
        if (!anchor || call.end < anchor.end) anchors.set(binding, call);
      }
      for (const [call, proof] of accepted.nested) {
        if (proof.owner !== 'Locator' || !['press', 'fill'].includes(proof.name) || !proof.decl || !proof.awaited ||
            proof.resultOwner || !(proof.output.flags & ts.TypeFlags.Void) || !standaloneAwait(call) ||
            call.arguments.length !== 1 || !ts.isStringLiteralLike(call.arguments[0]) ||
            !inTestBranches(call.parent.parent)) continue;
        const anchor = anchors.get(unique(call.expression.expression));
        if (anchor && call.getStart(source) > anchor.end) sessionActions.set(call, {...proof, sessionActionAnchor: anchor});
      }
    }
    for (const [call, proof] of rows) {
      if (accepted.branchedRoute) {
        branchedRouteTargets.set(call, {...proof, branchedRoute: accepted.branchedRoute});
        continue;
      }
      if (accepted.previewRoute) {
        previewRouteTargets.set(call, {...proof, previewRoute: accepted.previewRoute});
        continue;
      }
      if (accepted.deferredRoute) {
        if (accepted.finiteDeferredRoute) finiteDeferredRouteTargets.set(call, {...proof, finiteDeferredRoute: true});
        else deferredRouteTargets.set(call, {...proof, deferredRoute: true});
        continue;
      }
      if (accepted.usageConfigSession) {
        usageConfigTargets.set(call, {...proof, usageConfigSession: true});
        continue;
      }
      if (accepted.providerConfigSession) {
        providerConfigTargets.set(call, {...proof, providerConfigSession: true});
        continue;
      }
      if (accepted.nestedUsageSession) {
        nestedUsageTargets.set(call, {...proof, nestedUsageSession: true});
        continue;
      }
      const destination = accepted.fitsWithWaitPostWheel ? fitsWaitPostWheelTargets :
        accepted.waitPostWithWheel ? waitPostWheelTargets :
        waitPostReceiver ? waitPostTargets : remainingSession ? remainingTargets : accepted.scopedHelpers ? helperTargets : targets;
      const signature = proof.owner === 'ElementHandle' && proof.signature.getDeclaration();
      destination.set(call, accepted.fitsWithWaitPostWheel ? {...proof, decl: signature || proof.decl, fitsWithWaitPostWheel: true} :
        accepted.waitPostWithWheel ? {...proof, decl: signature || proof.decl, waitPostWithWheel: true} :
        waitPostReceiver ? {...proof, waitPostOnly: true} :
        accepted.installedConfigSession ? {...proof, installedConfigSession: true} :
        remainingSession ? {...proof, remainingSession: true} :
        signature ? {...proof, decl: signature} : proof);
    }
  }
  return [...targets, ...helperTargets, ...waitPostTargets, ...waitPostWheelTargets, ...fitsWaitPostWheelTargets,
    ...remainingTargets, ...sessionActions, ...nestedUsageTargets, ...usageConfigTargets, ...previewRouteTargets,
    ...providerConfigTargets, ...deferredRouteTargets, ...finiteDeferredRouteTargets, ...branchedRouteTargets,
    ...branchedRouteFollowupTargets, ...branchedRoutePollingTargets, ...branchedRouteToggleTargets, ...branchedRouteCleanupTargets];
}

// The caller owns the factory, SDK members, and host effects. Close every use of its returned record.
export function closedSessionRecordConsumers(ts, factory, {
  referenceSymbol, closedReferences, readHandle, readErrors, onReject,
}) {
  const source = factory.getSourceFile();
  const namedRecords = new Set();
  const destructured = [];
  const checkedLoops = new WeakMap();
  const checkedHelpers = new WeakMap();
  let rejected = false;
  const reject = (node, reason) => {
    if (!rejected) onReject?.(node, reason);
    rejected = true;
    return false;
  };
  const optional = node => !!(node.flags & ts.NodeFlags.OptionalChain);
  const directCall = (node, callee) => ts.isCallExpression(node) && node.expression === callee &&
    !optional(node) && !node.typeArguments?.length && !node.arguments.some(ts.isSpreadElement);
  const constant = node => ts.isVariableDeclaration(node) && ts.isVariableDeclarationList(node.parent) &&
    !!(node.parent.flags & ts.NodeFlags.Const);
  const declarationScope = binding => {
    const statement = binding.parent.parent;
    if (!ts.isVariableStatement(statement) || statement.modifiers?.length) return;
    const scope = statement.parent;
    if (ts.isCaseClause(scope) || ts.isDefaultClause(scope)) return scope.parent;
    if (ts.isBlock(scope) || ts.isSourceFile(scope)) return scope;
  };
  const uniqueBinding = node => {
    const symbol = ts.isIdentifier(node) && referenceSymbol(node);
    if (symbol?.declarations?.length === 1) return symbol.declarations[0];
  };
  const namedRecord = node => {
    const binding = uniqueBinding(node);
    return namedRecords.has(binding) && binding.end < node.getStart(source);
  };
  const recordSlot = name => ['page', 'context', 'errors'].includes(name);
  const readSlot = (use, slot) => {
    if (slot !== 'errors')
      return readHandle(use, slot === 'page' ? 'Page' : 'BrowserContext') ||
        reject(use, 'unclosed record handle');
    const call = use.parent;
    return (ts.isCallExpression(call) && directCall(call, call.expression) && call.arguments.length === 2 &&
      call.arguments[0] === use && ts.isPropertyAccessExpression(call.expression) &&
      call.expression.name.text === 'deepEqual' && ts.isArrayLiteralExpression(call.arguments[1]) &&
      !call.arguments[1].elements.length && readErrors(call)) || reject(use, 'unclosed errors consumer');
  };
  const readRecord = (binding, scope, forward) =>
    closedReferences(scope, binding, use => {
      const field = use.parent;
      if (!ts.isPropertyAccessExpression(field) || field.expression !== use || optional(field))
        return forward?.(use) || reject(use, 'whole record reference');
      if (binding.end >= field.getStart(source) || ts.isAssignmentTarget(field) || ts.isDeleteExpression(field.parent))
        return reject(field, 'record slot write');
      const slot = field.name.text;
      return recordSlot(slot) ? readSlot(field, slot) : reject(field, 'unknown record slot');
    });
  const forwardRecord = use => {
    const expression = use.parent;
    if (ts.isArrayLiteralExpression(expression)) {
      const loop = expression.parent;
      if (!ts.isForOfStatement(loop) || loop.awaitModifier || loop.expression !== expression) return false;
      if (checkedLoops.has(loop)) return checkedLoops.get(loop);
      const bindings = loop.initializer;
      const binding = ts.isVariableDeclarationList(bindings) && bindings.declarations.length === 1 &&
        bindings.declarations[0];
      const closed = !!binding && constant(binding) && ts.isIdentifier(binding.name) && !binding.initializer &&
        expression.elements.length <= 8 && expression.elements.every(namedRecord) && readRecord(binding, loop.statement);
      checkedLoops.set(loop, closed);
      return closed;
    }
    if (!ts.isCallExpression(expression) || !directCall(expression, expression.expression) ||
        expression.arguments.length !== 1 || expression.arguments[0] !== use) return false;
    const helper = uniqueBinding(expression.expression);
    if (!helper || !constant(helper) || !declarationScope(helper)) return false;
    if (checkedHelpers.has(helper)) return checkedHelpers.get(helper);
    const arrow = helper.initializer;
    if (!arrow || !ts.isArrowFunction(arrow) || arrow.modifiers?.length || arrow.typeParameters?.length ||
        arrow.parameters.length !== 1 || ts.isBlock(arrow.body)) return false;
    const [parameter] = arrow.parameters;
    const returned = ts.skipParentheses(arrow.body);
    let receiver = returned;
    while (ts.isCallExpression(receiver) && ts.isPropertyAccessExpression(receiver.expression) &&
        directCall(receiver, receiver.expression))
      receiver = ts.skipParentheses(receiver.expression.expression);
    const closed = ts.isIdentifier(parameter.name) && !parameter.initializer && !parameter.dotDotDotToken &&
      !parameter.questionToken && ts.isPropertyAccessExpression(receiver) &&
      !optional(receiver) && receiver.name.text === 'page' && uniqueBinding(receiver.expression) === parameter &&
      closedReferences(arrow, parameter, use => use === receiver.expression) &&
      readHandle(receiver, 'Page', returned) &&
      closedReferences(declarationScope(helper), helper, ref => {
        const call = ref.parent;
        return (directCall(call, ref) && helper.end < ref.getStart(source) && call.arguments.length === 1 &&
          namedRecord(call.arguments[0]) && readHandle(call, 'Locator')) || reject(ref, 'unclosed record helper call');
      });
    checkedHelpers.set(helper, closed);
    return closed;
  };

  if (!factory.name || !ts.isIdentifier(factory.name) || !closedReferences(source, factory, use => {
    const call = use.parent, awaited = call.parent, binding = awaited.parent;
    if (!directCall(call, use) || !ts.isAwaitExpression(awaited) || awaited.expression !== call ||
        !constant(binding) || binding.initializer !== awaited || !declarationScope(binding))
      return reject(use, 'unclosed record factory reference');
    if (ts.isIdentifier(binding.name)) namedRecords.add(binding);
    else if (ts.isObjectBindingPattern(binding.name) && binding.name.elements.every(field =>
      ts.isIdentifier(field.name) && recordSlot(field.name.text) && !field.propertyName &&
      !field.dotDotDotToken && !field.initializer)) destructured.push(binding);
    else return reject(binding, 'unclosed record destructuring');
    return true;
  })) return false;

  for (const binding of namedRecords)
    if (!readRecord(binding, declarationScope(binding), forwardRecord)) return false;
  for (const binding of destructured) {
    const scope = declarationScope(binding);
    for (const field of binding.name.elements)
      if (!closedReferences(scope, field, use => {
        if (use.getStart(source) <= binding.end) return reject(use, 'record read before initialization');
        if (ts.isAssignmentTarget(use) || ts.isDeleteExpression(use.parent)) return reject(use, 'record binding write');
        return readSlot(use, field.name.text);
      }))
        return false;
  }
  return (namedRecords.size > 0 || destructured.length > 0) && (readHandle.finish?.() ?? true);
}

export function createSessionHandleReads(ts, source, {
  referenceSymbol, closedReferences, physicalMethod, physicalProperty, browserCallback,
  observeCall, observeResult, nativePromise, checkTraversal = () => {}, onReject,
}) {
  const helperInputs = new Map([
    ['waitPost', ['Page', undefined, undefined]],
    ['fits', ['Page', 'Locator']],
    ['wheelTo', ['Page', 'Locator']],
  ]);
  const handleAliases = new WeakMap();
  const helperChecks = new WeakMap();
  const locatorMerges = new Map();
  const browsers = new Map();
  const inputHandles = new Map();
  const helperRoots = new Map();
  const helperCalls = new WeakMap();
  const locatorInputs = new Map();
  const pendingMerges = new Map();
  const requestPredicates = new Map();
  const optional = node => !!(node.flags & ts.NodeFlags.OptionalChain);
  const directCall = (node, callee) => ts.isCallExpression(node) && node.expression === callee &&
    !optional(node) && !node.typeArguments?.length && !node.arguments.some(ts.isSpreadElement);
  const uniqueBinding = node => {
    const symbol = ts.isIdentifier(node) && referenceSymbol(node);
    if (symbol?.declarations?.length === 1) return symbol.declarations[0];
  };
  const localScope = binding => {
    const list = binding.parent, statement = list.parent;
    if (!ts.isVariableDeclarationList(list) || !(list.flags & ts.NodeFlags.Const) ||
        !ts.isVariableStatement(statement) || statement.modifiers?.length) return;
    const scope = statement.parent;
    if (ts.isCaseClause(scope) || ts.isDefaultClause(scope)) return scope.parent;
    if (ts.isBlock(scope) || ts.isSourceFile(scope)) return scope;
  };
  const scopeOfLocalArrow = arrow => {
    const binding = arrow.parent;
    if (ts.isVariableDeclaration(binding) && binding.initializer === arrow && ts.isIdentifier(binding.name))
      return localScope(binding);
  };
  const plainParam = param => ts.isIdentifier(param.name) && !param.initializer &&
    !param.dotDotDotToken && !param.questionToken;
  const returnValue = (node, body) => {
    checkTraversal();
    if (node !== body && ts.isFunctionLike(node)) return false;
    if (ts.isReturnStatement(node)) return !!node.expression;
    return ts.forEachChild(node, child => returnValue(child, body) || undefined);
  };
  const refuse = (node, detail) => {
    onReject?.(node, detail);
    return false;
  };
  const discarded = node => ts.isExpressionStatement(node.parent) && node.parent.expression === node;
  const unwrap = value => {
    while (ts.isParenthesizedExpression(value.parent) && value.parent.expression === value)
      value = value.parent;
    return value;
  };
  const finish = (value, proof) => discarded(value) || observeResult(value, proof) ||
    refuse(value, 'unclosed SDK result');
  const callResult = (call, proof, returned, depth, root) => {
    let value = unwrap(call);
    if (proof.resultOwner)
      return flow(value, proof.resultOwner, returned, {root}, depth + 1, proof.awaited);
    const awaited = proof.awaited && ts.isAwaitExpression(value.parent) && value.parent.expression === value;
    if (awaited) value = unwrap(value.parent);
    if (returned) return refuse(value, 'unproved Locator return');
    return finish(value, proof);
  };
  const localForward = (use, owner, call, depth, root) => {
    if (!directCall(call, call.expression)) return false;
    const helper = uniqueBinding(call.expression);
    if (!helper || !ts.isFunctionDeclaration(helper) || helper.parent !== source || !helper.body || helper.asteriskToken ||
        helper.modifiers?.length !== 1 || helper.modifiers[0].kind !== ts.SyntaxKind.AsyncKeyword ||
        helper.typeParameters?.length || !helper.parameters.every(plainParam)) return false;
    const inputs = helperInputs.get(helper.name.text), index = inputs?.indexOf(owner) ?? -1;
    if (index < 0 || inputs.length !== helper.parameters.length || call.arguments.length !== inputs.length ||
        call.arguments[index] !== use) return false;
    let forwards = helperRoots.get(helper);
    if (!forwards) helperRoots.set(helper, forwards = new Map());
    let parameters = forwards.get(call);
    if (!parameters) forwards.set(call, parameters = new Map());
    const parameter = helper.parameters[index];
    if (parameters.has(parameter) && parameters.get(parameter) !== root) return false;
    parameters.set(parameter, root);
    let checks = helperChecks.get(helper);
    if (!checks) helperChecks.set(helper, checks = new Map());
    if (!checks.has(index)) {
      checks.set(index, false);
      if (!helperCalls.has(helper)) {
        const references = new Set();
        if (!closedReferences(source, helper, ref => {
          const call = ref.parent;
          if (!directCall(call, ref) || call.arguments.length !== inputs.length) return false;
          references.add(call);
          return true;
        })) return false;
        helperCalls.set(helper, references);
      }
      const checked = !returnValue(helper.body, helper.body) &&
        closedReferences(helper, parameter, ref => flow(ref, owner, undefined, undefined, depth + 1, false, parameter));
      checks.set(index, checked);
    }
    if (!checks.get(index)) return false;
    const proof = {helper, awaited: true};
    return observeCall(call, proof) && callResult(call, proof, undefined, depth);
  };
  const mergeLocator = (value, origin, depth) => {
    const parent = value.parent;
    if (ts.isConditionalExpression(parent) && (parent.whenTrue === value || parent.whenFalse === value)) {
      let merge = locatorMerges.get(parent);
      if (!merge) {
        merge = {root: origin.root, seen: new Set(), check: () => merge.seen.has(parent.whenTrue) &&
          merge.seen.has(parent.whenFalse) && flow(parent, 'Locator', undefined, origin, depth + 1)};
        locatorMerges.set(parent, merge);
      }
      if (merge.root !== origin.root) return false;
      merge.seen.add(value);
      return true;
    }
    if (!ts.isBinaryExpression(parent) || parent.right !== value ||
        parent.operatorToken.kind !== ts.SyntaxKind.EqualsToken || !discarded(parent)) return false;
    const binding = uniqueBinding(parent.left);
    if (!binding || !ts.isVariableDeclaration(binding) || binding.initializer ||
        !ts.isVariableDeclarationList(binding.parent) || !(binding.parent.flags & ts.NodeFlags.Let) ||
        !ts.isVariableStatement(binding.parent.parent) || binding.parent.parent.modifiers?.length ||
        !ts.isBlock(binding.parent.parent.parent)) return false;
    let merge = locatorMerges.get(binding);
    if (!merge) {
      const scope = binding.parent.parent.parent;
      const assignedBy = statement => {
        checkTraversal();
        if (ts.isExpressionStatement(statement)) {
          const expression = statement.expression;
          return ts.isBinaryExpression(expression) && merge.seen.has(expression.right);
        }
        if (ts.isBlock(statement)) return statement.statements.some(assignedBy);
        return ts.isIfStatement(statement) && !!statement.elseStatement &&
          assignedBy(statement.thenStatement) && assignedBy(statement.elseStatement);
      };
      const assignedBefore = use => {
        for (let node = use; node !== scope; node = node.parent) {
          checkTraversal();
          if (ts.isFunctionLike(node) && !ts.isArrowFunction(node) && !ts.isFunctionExpression(node)) return false;
          const parent = node.parent;
          if (!ts.isBlock(parent)) continue;
          for (const statement of parent.statements) {
            if (statement === node) break;
            if (assignedBy(statement)) return true;
          }
        }
        return false;
      };
      merge = {root: origin.root, seen: new Set(), check: () => closedReferences(scope, binding, ref => {
        const use = ref.parent;
        if (ts.isBinaryExpression(use) && use.left === ref && use.operatorToken.kind === ts.SyntaxKind.EqualsToken)
          return discarded(use) && merge.seen.has(use.right);
        if (!assignedBefore(ref)) return refuse(ref, 'Locator read without a preceding assignment');
        return flow(ref, 'Locator', undefined, origin, depth + 1);
      })};
      locatorMerges.set(binding, merge);
    }
    if (merge.root !== origin.root) return false;
    merge.seen.add(value);
    return true;
  };
  const browserInput = (value, origin) => {
    let argument = value, call = value.parent;
    if (ts.isShorthandPropertyAssignment(call) && call.name === value) {
      argument = call.parent;
      if (!ts.isObjectLiteralExpression(argument)) return false;
      call = argument.parent;
    }
    if (!ts.isCallExpression(call) || !ts.isPropertyAccessExpression(call.expression) ||
        !directCall(call, call.expression) || call.arguments[1] !== argument ||
        !['evaluate', 'evaluateAll', 'waitForFunction'].includes(call.expression.name.text)) return false;
    let inputs = inputHandles.get(call);
    if (!inputs) inputHandles.set(call, inputs = new Map());
    if (inputs.has(value) && inputs.get(value) !== origin.root) return false;
    inputs.set(value, origin.root);
    return true;
  };
  const readPending = value => {
    const parent = value.parent;
    if (!ts.isArrayLiteralExpression(parent)) return false;
    const call = parent.parent;
    if (!ts.isCallExpression(call) || !ts.isPropertyAccessExpression(call.expression) ||
        !directCall(call, call.expression) || call.arguments.length !== 1 || call.arguments[0] !== parent ||
        !['all', 'allSettled'].includes(call.expression.name.text) || !nativePromise?.(call)) return false;
    const outer = unwrap(call).parent;
    if (!ts.isAwaitExpression(outer)) return false;
    const result = unwrap(outer);
    if (discarded(result)) return true;
    const binding = result.parent;
    if (call.expression.name.text !== 'allSettled' || !ts.isVariableDeclaration(binding) ||
        binding.initializer !== result || !localScope(binding) || !ts.isArrayBindingPattern(binding.name) ||
        !binding.name.elements.length) return false;
    const readStatus = ref => {
      const access = ref.parent;
      if (!ts.isPropertyAccessExpression(access) || access.expression !== ref || optional(access)) return false;
      if (access.name.text === 'status') {
        const compare = access.parent;
        return ts.isBinaryExpression(compare) && compare.left === access &&
          compare.operatorToken.kind === ts.SyntaxKind.EqualsEqualsEqualsToken &&
          ts.isStringLiteralLike(compare.right) && ['fulfilled', 'rejected'].includes(compare.right.text);
      }
      return access.name.text === 'reason' && ts.isThrowStatement(access.parent) && access.parent.expression === access;
    };
    return binding.name.elements.every(el => ts.isBindingElement(el) && plainParam(el) &&
      !el.propertyName && closedReferences(localScope(binding), el, readStatus));
  };
  const mergePending = (value, owner, origin, depth) => {
    const branch = value.parent;
    if (ts.isBinaryExpression(branch) && branch.right === value &&
        branch.operatorToken.kind === ts.SyntaxKind.AmpersandAmpersandToken) {
      const test = branch.left;
      if (!ts.isBinaryExpression(test) || test.operatorToken.kind !== ts.SyntaxKind.EqualsEqualsEqualsToken ||
          !ts.isStringLiteralLike(test.right)) return false;
      if (!pendingMerges.has(branch))
        pendingMerges.set(branch, flow(branch, owner, undefined, origin, depth + 1, true, undefined, true));
      return pendingMerges.get(branch);
    }
    if (!ts.isConditionalExpression(branch) || (branch.whenTrue !== value && branch.whenFalse !== value))
      return false;
    const other = branch.whenTrue === value ? branch.whenFalse : branch.whenTrue;
    if (!ts.isCallExpression(other) || !ts.isPropertyAccessExpression(other.expression) ||
        other.expression.name.text !== 'resolve' || other.arguments.length ||
        !directCall(other, other.expression) || !nativePromise?.(other)) return false;
    if (!pendingMerges.has(branch)) {
      pendingMerges.set(branch, flow(branch, owner, undefined, origin, depth + 1, true, undefined, true));
    }
    return pendingMerges.get(branch);
  };
  const locatorInput = (value, root) => {
    const prop = value.parent;
    if (!ts.isPropertyAssignment(prop) || prop.initializer !== value || !ts.isIdentifier(prop.name) ||
        !['has', 'hasNot'].includes(prop.name.text)) return false;
    const options = prop.parent, call = options.parent;
    if (!ts.isObjectLiteralExpression(options) || !ts.isCallExpression(call) ||
        !ts.isPropertyAccessExpression(call.expression) || !directCall(call, call.expression) ||
        call.arguments[0] !== options || call.expression.name.text !== 'filter') return false;
    let inputs = locatorInputs.get(call);
    if (!inputs) locatorInputs.set(call, inputs = {});
    if (!inputs.roots) inputs.roots = new Set();
    inputs.roots.add(root);
    return true;
  };
  const requestComparison = (value, root) => {
    if (!root) return false;
    const compare = value.parent;
    if (!ts.isBinaryExpression(compare) || compare.operatorToken.kind !== ts.SyntaxKind.EqualsEqualsEqualsToken)
      return false;
    const other = compare.left === value ? compare.right : compare.left;
    const parameter = uniqueBinding(other);
    if (!parameter || !ts.isParameter(parameter) || !plainParam(parameter)) return false;
    const arrow = parameter.parent;
    if (!ts.isArrowFunction(arrow) || arrow.parameters.length !== 1 ||
        ts.skipParentheses(arrow.body) !== compare ||
        !closedReferences(arrow, parameter, ref => ref === other)) return false;
    const prop = arrow.parent;
    const options = ts.isPropertyAssignment(prop) && prop.initializer === arrow && ts.isIdentifier(prop.name) &&
      prop.name.text === 'predicate' && ts.isObjectLiteralExpression(prop.parent) && prop.parent.properties.length === 1;
    const arg = options ? prop.parent : arrow;
    const call = arg.parent;
    if (!ts.isCallExpression(call) || !ts.isPropertyAccessExpression(call.expression) ||
        !directCall(call, call.expression) || call.expression.name.text !== 'waitForEvent' ||
        call.arguments.length !== 2 || call.arguments[1] !== arg ||
        !ts.isStringLiteralLike(call.arguments[0]) || call.arguments[0].text !== 'requestfailed') return false;
    let predicate = requestPredicates.get(call);
    if (!predicate) requestPredicates.set(call, predicate = {});
    if (predicate.input && predicate.input !== root) return false;
    predicate.input = root;
    return true;
  };
  const returnPendingRequest = (value, origin, depth) => {
    const statement = value.parent;
    if (!ts.isReturnStatement(statement) || statement.expression !== value || !ts.isBlock(statement.parent)) return false;
    const body = statement.parent, arrow = body.parent;
    if (!ts.isArrowFunction(arrow) || arrow.parameters.length || arrow.modifiers?.length !== 1 ||
        arrow.modifiers[0].kind !== ts.SyntaxKind.AsyncKeyword || body.statements.at(-1) !== statement ||
        !scopeOfLocalArrow(arrow)) return false;
    const otherReturn = node => {
      checkTraversal();
      return ts.isFunctionLike(node) ? false : ts.isReturnStatement(node) ? node !== statement :
        ts.forEachChild(node, otherReturn);
    };
    if (otherReturn(body)) return false;
    return closedReferences(scopeOfLocalArrow(arrow), arrow.parent, ref => {
      const call = ref.parent;
      return directCall(call, ref) && !call.arguments.length && ts.isAwaitExpression(call.parent) &&
        flow(call, 'Request', undefined, origin, depth + 1, true);
    });
  };
  const sharesContext = (input, output) => {
    if (input && input === output) return true;
    if (input && output && ts.isParameter(input) && ts.isParameter(output) && input.parent === output.parent) {
      const invocations = helperRoots.get(input.parent);
      if (invocations?.size && [...invocations.values()].every(args => {
        const root = args.get(input);
        return root && root === args.get(output);
      })) return true;
    }
    return false;
  };
  const flow = (use, owner, returned, origin, depth, pending = false, receiverRoot, optionalPending = false) => {
    checkTraversal();
    if (depth > 24) return refuse(use, 'SDK handle flow limit');
    const value = unwrap(use);
    if (value === returned || use === returned) return !pending && owner === 'Locator';
    const parent = value.parent;
    const root = origin ? origin.root : receiverRoot;
    if (ts.isAssignmentTarget(value) || ts.isDeleteExpression(parent))
      return refuse(value, 'SDK handle write');
    if (pending && ts.isAwaitExpression(parent) && parent.expression === value)
      return optionalPending && !discarded(unwrap(parent)) ? refuse(parent, 'unclosed optional SDK result') :
        flow(parent, owner, returned, origin, depth + 1, false, root);
    if (optionalPending && ts.isIfStatement(parent) && parent.expression === value) return true;
    if (!pending && !returned && origin && owner === 'Locator' && mergeLocator(value, origin, depth)) return true;
    if (!pending && owner === 'Locator[]' && ts.isForOfStatement(parent) &&
        parent.expression === value && !parent.awaitModifier) {
      const list = parent.initializer;
      const binding = ts.isVariableDeclarationList(list) && list.flags & ts.NodeFlags.Const &&
        list.declarations.length === 1 && list.declarations[0];
      if (!binding || !ts.isIdentifier(binding.name) || binding.initializer)
        return refuse(value, 'unclosed SDK locator iterator');
      return closedReferences(parent.statement, binding, ref => flow(ref, 'Locator', undefined, origin, depth + 1));
    }
    if (!pending && ts.isPropertyAccessExpression(parent) && parent.expression === value && !optional(parent)) {
      const call = parent.parent;
      if (directCall(call, parent)) {
        const proof = physicalMethod(owner, call);
        if (!proof) return refuse(call, 'unproved physical SDK method');
        const member = parent.name.text;
        if (owner === 'Page' && member === 'waitForEvent' && proof.resultOwner === 'Request') {
          const predicate = requestPredicates.get(call) || {};
          if (Object.hasOwn(predicate, 'receiver') && predicate.receiver !== root)
            return refuse(call, 'ambiguous Request predicate context');
          predicate.receiver = root;
          requestPredicates.set(call, predicate);
        }
        if (owner === 'Locator' && member === 'filter') {
          const inputs = locatorInputs.get(call) || {};
          if (Object.hasOwn(inputs, 'receiver') && inputs.receiver !== root)
            return refuse(call, 'ambiguous Locator filter context');
          inputs.receiver = root;
          inputs.proof = proof;
          locatorInputs.set(call, inputs);
        }
        if (['Page', 'Locator', 'JSHandle', 'ElementHandle'].includes(owner) &&
            ['evaluate', 'evaluateAll', 'waitForFunction'].includes(member)) {
          const existing = browsers.get(call);
          if (existing && existing.root !== root) return refuse(call, 'ambiguous browser callback context');
          browsers.set(call, {proof, root});
        } else if (!observeCall(call, proof)) return refuse(call, 'unclosed SDK arguments');
        return callResult(call, proof, returned, depth, root);
      }
      const propertyOwner = physicalProperty(owner, parent);
      if (propertyOwner) return flow(parent, propertyOwner, returned, origin, depth + 1, false, root);
    }
    if (!returned && (origin || owner === 'Locator' && ts.isCallExpression(use)) &&
        ts.isVariableDeclaration(parent) && parent.initializer === value &&
        ts.isIdentifier(parent.name)) {
      const scope = localScope(parent);
      if (!scope) return refuse(value, 'unclosed SDK handle alias');
      const prior = handleAliases.get(parent);
      if (prior) return prior.owner === owner && prior.root === root && prior.pending === pending &&
        prior.optionalPending === optionalPending && prior.closed;
      const alias = {owner, root, pending, optionalPending, closed: false};
      handleAliases.set(parent, alias);
      alias.closed = closedReferences(scope, parent, ref => ref.getStart(source) > parent.end &&
        flow(ref, owner, undefined, origin, depth + 1, pending, root, optionalPending));
      return alias.closed;
    }
    if (!pending && !returned && ts.isCallExpression(parent) && localForward(value, owner, parent, depth, root))
      return true;
    if (!pending && origin && owner === 'ElementHandle' && browserInput(value, origin)) return true;
    if (!pending && origin && owner === 'Locator' && locatorInput(value, root)) return true;
    if (!pending && origin && owner === 'Request' && requestComparison(value, root)) return true;
    if (pending && origin && owner === 'Request' && returnPendingRequest(value, origin, depth)) return true;
    if (pending && !returned && readPending(value)) return true;
    if (pending && !returned && mergePending(value, owner, origin, depth)) return true;
    if (!returned && origin && discarded(value)) return true;
    return refuse(value, 'unclosed SDK handle reference');
  };
  const readHandle = (use, owner, returned) => {
    const receiver = ts.isPropertyAccessExpression(use) ? use.expression : use;
    return flow(use, owner, returned, undefined, 0, false, uniqueBinding(receiver));
  };
  readHandle.finish = () => {
    for (const [node, {check}] of locatorMerges)
      if (!check()) return refuse(node, 'unclosed Locator merge');
    for (const [helper, calls] of helperRoots) {
      const inputs = helperInputs.get(helper.name.text);
      for (const call of helperCalls.get(helper) || []) {
        const args = calls.get(call);
        if (!args || inputs.some((owner, index) => owner && !args.has(helper.parameters[index])))
          return refuse(call, 'unproved SDK helper input');
      }
    }
    for (const [call, {receiver, roots, proof}] of locatorInputs)
      if (roots && (!proof || !receiver || [...roots].some(root => root !== receiver)))
        return refuse(call, 'unproved Locator filter input context');
    for (const [call, {input, receiver}] of requestPredicates)
      if (input && input !== receiver) return refuse(call, 'unproved Request predicate context');
    for (const [call, inputs] of inputHandles) {
      const browser = browsers.get(call);
      if (!browser || [...inputs.values()].some(root => !sharesContext(root, browser.root)))
        return refuse(call, 'unproved browser input context');
    }
    for (const [call, {proof}] of browsers)
      if (!browserCallback(call, proof, inputHandles.get(call)))
        return refuse(call, 'unclosed browser callback');
    return true;
  };
  return readHandle;
}
