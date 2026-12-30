#!/usr/bin/env node
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import {spawnSync} from 'node:child_process';
import {createRequire} from 'node:module';
import {pathToFileURL} from 'node:url';
import {collectFacts} from './main.mjs';
import {proveUsageConfigSlots, selectSessionRecordTargets} from './session-records.mjs';

const repo = path.resolve(import.meta.dirname, '../..');
const args = process.argv.slice(2);
const routeRequestsOnly = args.includes('--route-request');
const dateConstructorsOnly = args.includes('--date-constructor');
const configSessionOnly = args.includes('--config-session');
const [typescript, nativeRunner] = args.filter(arg =>
  !['--route-request', '--date-constructor', '--config-session'].includes(arg));
const parent = routeRequestsOnly || dateConstructorsOnly || configSessionOnly ? os.tmpdir() : path.join(repo, '.tmp-ts-proof-tests');
fs.mkdirSync(parent, {recursive: true});
const temporary = fs.mkdtempSync(path.join(parent, 'producer-'));
const root = path.join(temporary, 'project');
const installedModules = path.join(repo, 'graph-ui/node_modules');
const tool = typescript || path.join(installedModules, 'typescript');
const helperFiles = ['main.mjs', 'local-targets.mjs', 'type-rows.mjs', 'file-index.mjs',
  'browser-pages.mjs', 'node-resolution.cjs', 'session-records.mjs'];
const hash = bytes => crypto.createHash('sha256').update(bytes).digest('hex');
const write = (file, value) => {
  fs.mkdirSync(path.dirname(file), {recursive: true});
  fs.writeFileSync(file, value);
};
const manifest = path.join(temporary, 'manifest.json');
const options = {root, manifest, typescript: tool, cache: path.join(temporary, 'cache'),
  budgetMs: 30000, profile: 'proof_index_v1'};
let counter = 0;
function collect(extra = {}, produce = collectFacts) {
  const directory = path.join(temporary, `index-${++counter}`);
  const facts = produce({...options, chunkIndexDir: directory, ...extra});
  if (facts.status !== 'partial') return {facts, directory};
  assert.equal(facts.profile, 'proof_index_v1');
  assert.equal(facts.complete, false);
  assert.equal(facts.cache.hit, false);
  assert.equal(facts.cache.reused_projects, 0);
  const raw = fs.readFileSync(path.join(directory, 'facts.jsonl'));
  assert.equal(hash(raw), facts.ledger.sha256);
  if (facts.ledger.descriptor_encoding)
    assert.equal(facts.ledger.descriptor_encoding, 'implicit_offset_v1');
  let next = 0;
  const rows = Object.fromEntries(['types', 'symbols', 'sites'].map(kind => [kind,
    facts.ledger[kind].map(descriptor => {
      const [offset, byteLength, sha256] = facts.ledger.descriptor_encoding ? [next, ...descriptor] :
        Array.isArray(descriptor) ? descriptor : [descriptor.offset, descriptor.byte_length, descriptor.sha256];
      assert.equal(offset, next);
      next += byteLength;
      const bytes = raw.subarray(offset, offset + byteLength);
      assert.equal(hash(bytes), sha256);
      return JSON.parse(bytes);
    })]));
  assert.equal(facts.coverage.reduce((sum, row) => sum + row.observed_calls, 0),
    facts.counts.observed_calls);
  assert.equal(facts.coverage.reduce((sum, row) => sum + row.admitted_calls, 0),
    facts.counts.raw_sites);
  if (nativeRunner) {
    const index = path.join(directory, 'index.json');
    write(index, JSON.stringify(facts));
    const probe = spawnSync(nativeRunner, ['__cbm_ts_type_rows_probe', 'proof', facts.root, index,
      directory], {encoding: 'utf8', timeout: 30000});
    assert.equal(probe.status, 0, probe.stderr + probe.stdout);
    assert(probe.stdout.includes('proof_index_native=accepted'));
  }
  return {facts, rows, directory};
}
function discover(compact = false) {
  write(manifest, JSON.stringify({files: ['api.ts', 'main.ts'].map(file =>
    ({path: file, sha256: hash(fs.readFileSync(path.join(root, file)))})),
  ...(compact ? {compact_ledger_descriptors: true} : {})}));
}
function writePlaywrightFixture(realmRoot) {
  const sdkFiles = ['package.json', 'index.js', 'index.d.ts', 'types/types.d.ts', 'types/structs.d.ts',
    'types/protocol.d.ts', 'lib/bootstrap.js', 'lib/coreBundle.js', 'lib/utilsBundle.js'];
  for (const file of sdkFiles) {
    const dependency = path.join('playwright-core', file);
    write(path.join(realmRoot, 'node_modules', dependency), fs.readFileSync(path.join(installedModules, dependency)));
  }
  for (const file of ['package.json', 'index.js', 'index.d.ts']) {
    const dependency = path.join('playwright', file);
    write(path.join(realmRoot, 'node_modules', dependency), fs.readFileSync(path.join(installedModules, dependency)));
  }
}
function writeReaderManifest(files, implicitOffsets = false) {
  write(manifest, JSON.stringify({files: Object.entries(files).map(([path, text]) => ({path, sha256: hash(text)})),
    compact_ledger_descriptors: true, indexed_proof_rows: true, indexed_package_ids: true,
    ...(implicitOffsets ? {implicit_ledger_offsets: true} : {})}));
}
function testInstalledConfigSession() {
  const ts = createRequire(import.meta.url)(tool);
  const reset = 'f.configs = {};';
  const install = 'for (const id of ["one"]) f.configs[id] = {revision: "one"};';
  const viewport = 'await page.setViewportSize({width: 1267, height: 921});';
  const target = 'page.locator("body")';
  const nestedViewport = 'if (width === 1410) await page.setViewportSize({width, height: 1116});';
  const evaluation = 'page.evaluate(() => 0)';
  const wheelStep = 'await wheelTo(page, locator);';
  const providerWheel = 'await wheelTo(page, query);';
  const providerFits = 'await fits(page, box);';
  const providerAssertion = 'assert.deepEqual(f.configs, settings, "a one-time query does not configure or enable monitoring");';
  const providerSettlement = 'const [response, actionResult] = await Promise.allSettled([page.waitForResponse(), callback()]);';
  const usageSetups = {
    snapshot: 'f.configs[account.id].enabled = false; const settings = structuredClone(f.configs);',
    replacement: `f.previewAccount = structuredClone(f.monitor.accounts[0]);
      f.monitor.accounts = [];
      f.configs[account.id] = {configured: false, enabled: false, groups: [], revision: "", generation: account.generation};
      f.previewAccount.settingsRevision = "";`,
    providers: `f.previewAccount = structuredClone(f.monitor.accounts[0]);
      f.previewAccount.settingsRevision = "";
      f.monitor.accounts = [];
      f.configs[account.id] = {configured: false, enabled: false, groups: [], revision: "", generation: account.generation};
      Object.assign(f.providers[0].sub2api, {groupId: "", groupName: "", keyIds: []});
      const settings = structuredClone(f.configs), snapshot = structuredClone(f.monitor);`,
  };
  const run = ({nested = false, usage, provider = usage === 'providers',
    usageWheel = provider ? providerWheel : wheelStep, setup = usage ? usageSetups[usage] : nested ? '' : `${reset}\n${install}`,
    extra = usage ? '' : ', false', view = provider ? null : 'usage', resize = usage ? '' : nested ? nestedViewport : viewport,
    closedGroups = true, proveConfigs = true, physicalViewport = true,
    matrix = '[["en", 420], ["zh", 1410]]', beforeChild = '', beforeConfig = '', afterConfig = '',
    configHasOwnEnabled = true, wheelLocator = 'locator', distinctWidthBinding = false,
    defaultView = 'providers', fits = providerFits, sameConfig = providerAssertion, beforeSettlement = ''} = {}) => {
    const child = nested ? `for (const [lang, width] of ${matrix}) { ${beforeChild} await t.test("child", async st => {` : '';
    const locale = nested ? 'lang, width' : provider ? '"en", 420' : '"zh", 1267';
    const openArgs = `${locale}${view === null ? '' : `, "${view}"`}${extra}`;
    const providerBody = `await page.locator(".row.provider", {hasText: "Relay"}).click();
  const box = page.locator(".s2-editor"), pick = box.locator(".s2-group-value").first();
  await pick.waitFor();
  const query = box.getByRole("button", {name: "Query once", exact: true});
  assert.equal(await query.count(), 1);
  ${usageWheel}
  await waitPost(page, "preview", () => query.click());
  await pick.filter({hasText: "Premium"}).waitFor();
  await wheelTo(page, pick);
  ${beforeConfig}
  ${sameConfig}
  assert.deepEqual(f.monitor, snapshot);
  ${fits}
  assert.deepEqual(errors, []);`;
    const source = ts.createSourceFile('session.test.cjs', `
async function open(browser, f, lang, width, view = "${defaultView}", groups = true) { await page.route(); }
async function fits(page, locator) {}
async function wheelTo(page, locator) {}
test("case", async t => {
  ${child}
  const f = fixture();
  ${setup}
  const {page, context, errors} = await open(browser, f, ${openArgs});
  ${resize}
  ${provider ? providerBody : `const locator = ${target};
  ${usage ? `${usageWheel}
  await waitPost(page, "preview", () => locator.click());
  ${beforeConfig}
  ${usage === 'snapshot' ? 'assert.deepEqual(f.configs, settings);' : ''}
  assert.equal(f.configs[account.id].${usage === 'snapshot' ? 'enabled' : 'configured'}, false);` : 'await fits(page, locator);'}`}
  ${nested ? `${beforeConfig}
  assert.equal(f.configs[account.id].enabled, true);
  ${afterConfig}
  await ${evaluation};
  await wheelTo(page, ${wheelLocator});
  }); }` : ""}
});
async function waitPost(page, action, callback) { try { ${beforeSettlement} ${providerSettlement} } catch (error) { throw error; } }
const account = {id: 'main', generation: 1};`, ts.ScriptTarget.Latest, true, ts.ScriptKind.JS);
    assert.deepEqual(source.parseDiagnostics, []);
    const [factory, helper, wheel, registration, waitPost, accountStatement] = source.statements;
    const [account] = accountStatement.declarationList.declarations;
    const outer = registration.expression.arguments[1];
    const loop = nested && outer.body.statements[0];
    const tuple = nested ? loop.initializer.declarations[0].name.elements : [];
    const test = nested ? loop.statement.statements.at(-1).expression.expression.arguments[1] : outer;
    const [root] = test.body.statements[0].declarationList.declarations;
    const calls = new Map(), candidates = [], configNodes = [], declarations = [];
    const visit = node => {
      if (ts.isCallExpression(node)) {
        candidates.push(node);
        calls.set(node.expression.getText(source), node);
      } else if (ts.isVariableDeclaration(node) && ts.isIdentifier(node.name)) {
        declarations.push(node);
      } else if (ts.isArrowFunction(node)) candidates.push(node);
      else if (ts.isPropertyAccessExpression(node) && node.name.text === 'configs') {
        configNodes.push(node);
        candidates.push(node);
      }
      ts.forEachChild(node, visit);
    };
    visit(test.body);
    const open = calls.get('open');
    const record = open.parent.parent;
    const locatorCall = calls.get('page.locator');
    const bindings = new Map([factory, helper, wheel, waitPost, account, ...record.name.elements,
      ...tuple, ...declarations].map(decl => [decl.name.text, {declarations: [decl]}]));
    const physicalCalls = new Map([[locatorCall, {owner: 'Page', name: 'locator', resultOwner: 'Locator', decl: locatorCall}]]);
    const resizeCall = [...calls.values()].find(call => call.expression.name?.text === 'setViewportSize');
    if (resizeCall && physicalViewport) physicalCalls.set(resizeCall, {owner: 'Page', name: 'setViewportSize', awaited: true});
    const installedConfigs = !nested && !usage && proveConfigs && new Set(configNodes.slice(0, 2));
    const configAssertion = calls.get('assert.equal');
    const assertedConfigRead = nested && proveConfigs && configHasOwnEnabled &&
      configAssertion.arguments[0].expression.expression;
    const otherLocator = calls.get('otherPage.locator');
    if (otherLocator) physicalCalls.set(otherLocator, {owner: 'Page', name: 'locator', resultOwner: 'Locator', decl: otherLocator});
    const shadowWidth = {declarations: [source]};
    const verifiedHandleHelpers = new Map(usage ? [] : [[calls.get('fits'), helper]]);
    const browserCallbacks = new Set();
    const waitPostCall = calls.get('waitPost');
    let usageConfigSlots, waitPostSettlement;
    if (usage) {
      verifiedHandleHelpers.set(waitPostCall, waitPost);
      for (const candidate of candidates) {
        if (!ts.isCallExpression(candidate)) continue;
        if (candidate.expression.getText(source) === 'wheelTo') verifiedHandleHelpers.set(candidate, wheel);
        if (!provider) continue;
        if (candidate.expression.getText(source) === 'fits') verifiedHandleHelpers.set(candidate, helper);
        if (!ts.isPropertyAccessExpression(candidate.expression)) continue;
        const {name, expression: receiver} = candidate.expression;
        const resultOwner = ['locator', 'first', 'filter', 'getByRole'].includes(name.text) ? 'Locator' : undefined;
        if (resultOwner || ['waitFor', 'count', 'click'].includes(name.text))
          physicalCalls.set(candidate, {owner: receiver.getText(source) === 'page' ? 'Page' : 'Locator',
            name: name.text, resultOwner, decl: candidate});
      }
      if (provider) {
        const declaration = waitPost.body.statements[0].tryBlock.statements.at(-1).declarationList.declarations[0];
        waitPostSettlement = declaration.initializer.expression;
      } else {
        const click = calls.get('locator.click');
        physicalCalls.set(click, {owner: 'Locator', name: 'click', decl: click});
      }
      const member = (node, name) => node && ts.isPropertyAccessExpression(node) &&
        (!name || node.name.text === name) && node.expression;
      const call = (node, size) => node && ts.isCallExpression(node) && node.arguments.length === size;
      const ref = node => node && ts.isIdentifier(node) && bindings.get(node.text)?.declarations[0];
      const references = (scope, binding, accept) => {
        const escaped = node => node !== binding.name && ref(node) === binding && !accept(node) ||
          ts.forEachChild(node, escaped);
        return !escaped(scope);
      };
      if (proveConfigs) usageConfigSlots = proveUsageConfigSlots(ts, {
        source, open, root, account, tables: configNodes, ownBoolean: () => configHasOwnEnabled, member, call, ref, references,
        assignment: node => ts.isBinaryExpression(node.parent) && node.parent.left === node &&
          node.parent.operatorToken.kind === ts.SyntaxKind.EqualsToken && node.parent.right,
        clone: node => call(node, 1) && node.expression.getText(source) === 'structuredClone',
        assertion: node => member(node.expression)?.text === 'assert',
      });
    }
    if (nested) {
      const evaluateCall = calls.get('page.evaluate');
      physicalCalls.set(evaluateCall, {owner: 'Page', name: 'evaluate', decl: evaluateCall});
      browserCallbacks.add(evaluateCall.arguments[0]);
      verifiedHandleHelpers.set(calls.get('wheelTo'), wheel);
    }
    return selectSessionRecordTargets(ts, {
      source, factory, route: factory.body.statements[0].expression.expression, physicalCalls,
      fixtureOwners: new Map([[open, {root, installedConfigs, assertedConfigRead, usageConfigSlots}]]), openCalls: [open],
      cohortCandidates: candidates, referenceSymbol: node =>
        distinctWidthBinding && node.text === 'width' && ts.isShorthandPropertyAssignment(node.parent)
          ? shadowWidth : bindings.get(node.text),
      testContext: node => node === test.parameters[0].name, checkTraversal() {}, closedUsageGroups: () => closedGroups,
      verifiedHandleHelpers, browserCallbacks, waitPostCalls: waitPostCall && new Set([waitPostCall]), waitPostSettlement,
      finiteOpenArgument: node => nested && tuple.some(binding => binding.name.text === node.text),
    }).map(([call, proof]) => {
      const text = call.getText(source);
      if (provider) return [text, proof.owner, proof.name, !!proof.providerConfigSession, !!proof.usageConfigSession];
      if (usage) return [text, proof.usageConfigSession];
      return [text, !!proof.installedConfigSession, !!proof.remainingSession, !!proof.nestedUsageSession];
    });
  };
  assert.deepEqual(run(), [[target, true, false, false]]);
  assert.deepEqual(run({setup: '', extra: ''}), [[target, false, true, false]]);
  for (const [label, variant] of [
    ['existing five-argument case keeps the configs veto', {extra: ''}],
    ['dynamic sixth argument', {extra: ', groups'}],
    ['enabled groups', {extra: ', true'}],
    ['different view', {view: 'providers'}],
    ['extra groups use', {closedGroups: false}],
    ['unproved configs effects', {proveConfigs: false}],
    ['unproved configs read', {setup: `${reset}\n${install}\nconst copy = f.configs;`}],
    ['effectful viewport argument', {resize: viewport.replace('1267', 'readWidth()')}],
    ['getter in viewport', {resize: 'await page.setViewportSize({get width() { return 1267; }, height: 921});'}],
    ['viewport on another Page', {resize: viewport.replace('page.', 'otherPage.')}],
    ['unverified viewport method', {physicalViewport: false}],
    ['discarded viewport promise', {resize: viewport.replace('await ', '')}],
  ]) assert.deepEqual(run(variant), [], label);
  assert.deepEqual(run({nested: true}), [[target, false, false, true], [evaluation, false, false, true]]);
  for (const [label, variant] of [
    ['unproved private slot', {proveConfigs: false}],
    ['fixture slot lacks its own enabled field', {configHasOwnEnabled: false}],
    ['earlier alias of the same slot', {beforeConfig: 'const alias = f.configs[account.id];'}],
    ['additional unproved table use', {afterConfig: 'const alias = f.configs;'}],
    ['non-numeric width column', {matrix: '[["en", "420"], ["zh", 1410]]'}],
    ['non-literal loop input', {matrix: 'runtimeCases'}],
    ['incomplete tuple', {matrix: '[["en", 420], ["zh"]]'}],
    ['registration can be skipped', {beforeChild: 'if (lang === "en") continue;'}],
    ['wrong viewport guard binding', {resize: nestedViewport.replace('width ===', 'lang ===')}],
    ['viewport width is a different value', {resize: nestedViewport.replace('{width,', '{width: 1410,')}],
    ['viewport receives an identically spelled independent binding', {distinctWidthBinding: true}],
    ['helper receives an unknown Locator', {wheelLocator: 'foreignLocator'}],
    ['helper receives a Locator from another Page', {wheelLocator: 'otherPage.locator("body")'}],
  ]) assert.deepEqual(run({nested: true, ...variant}), [], label);
  for (const usage of ['snapshot', 'replacement']) {
    assert.deepEqual(run({usage}), [[target, true], ['locator.click()', true]], usage);
    assert.deepEqual(run({usage, usageWheel: `if (false) ${wheelStep}`}), [], `${usage} conditional wheel`);
    assert.deepEqual(run({usage, usageWheel: `false && ${wheelStep}`}), [], `${usage} short-circuited wheel`);
    assert.deepEqual(run({usage, beforeConfig: 'return;'}), [], `${usage} unreachable assertion`);
    assert.deepEqual(run({usage, beforeConfig: 'assert.equal(f.configs[account.id].revision, "");'}), [], `${usage} extra slot read`);
  }
  assert.deepEqual(run({usage: 'providers'}), [
    ['page.locator(".row.provider", {hasText: "Relay"}).click()', 'Locator', 'click', true, false],
    ['page.locator(".row.provider", {hasText: "Relay"})', 'Page', 'locator', true, false],
    ['page.locator(".s2-editor")', 'Page', 'locator', true, false],
    ['box.locator(".s2-group-value")', 'Locator', 'locator', true, false],
    ['pick.waitFor()', 'Locator', 'waitFor', true, false],
    ['query.count()', 'Locator', 'count', true, false],
    ['query.click()', 'Locator', 'click', true, false],
    ['pick.filter({hasText: "Premium"}).waitFor()', 'Locator', 'waitFor', true, false],
  ]);
  for (const [label, variant] of [
    ['explicit view', {view: 'providers'}],
    ['different default view', {defaultView: 'usage'}],
    ['wrong snapshot binding', {sameConfig: providerAssertion.replace('settings', 'snapshot')}],
    ['extra config read', {beforeConfig: 'const alias = f.configs;'}],
    ['conditional wheel', {usageWheel: `if (false) ${providerWheel}`}],
    ['conditional fits', {fits: `if (false) ${providerFits}`}],
    ['waitPost before settlement', {beforeSettlement: 'if (true) return;'}],
  ]) assert.deepEqual(run({usage: 'providers', ...variant}), [], `providers ${label}`);
}
function selectPreviewFixture(ts, text, select = selectSessionRecordTargets, {
  sdk = true, page = true, waitPostBody = `try {
    const [response, actionResult] = await Promise.allSettled([page.waitForResponse(r => r.url()), click()]);
  } catch (error) { throw error; }`,
} = {}) {
  const filename = 'preview.cjs';
  const prefix = 'async function open() { await page.route(); }\n' +
    `async function waitPost(page, action, click) { ${waitPostBody} }\n` +
    'async function wheelTo() {}\nasync function cases(t, st) {\n';
  const source = ts.createSourceFile(filename, prefix + text + '\n}', ts.ScriptTarget.Latest, true, ts.ScriptKind.JS);
  assert.deepEqual(source.parseDiagnostics, []);
  const options = {noLib: true, noResolve: true, allowJs: true};
  const host = ts.createCompilerHost(options);
  host.getSourceFile = name => name === filename ? source : undefined;
  const checker = ts.createProgram([filename], options, host).getTypeChecker();
  const [factory, waitPost, wheelTo, cases] = source.statements;
  const referenceSymbol = node => checker.getSymbolAtLocation(node);
  const bindingOf = node => ts.isIdentifier(node) && referenceSymbol(node)?.declarations?.[0];
  const closedReferences = (scope, binding, accept) => {
    const visit = node => node !== binding.name && bindingOf(node) === binding && !accept(node) ||
      ts.forEachChild(node, visit);
    return !visit(scope);
  };
  const finite = (node, accepts) => {
    const binding = bindingOf(node), loop = binding?.parent.parent;
    return !!loop && ts.isForOfStatement(loop) && ts.isArrayLiteralExpression(loop.expression) &&
      loop.expression.elements.every(accepts);
  };
  const candidates = [], physicalCalls = new Map(), sdkHostCalls = new Set(), verifiedHandleHelpers = new Map();
  const waitPostCalls = new Set();
  const settle = node => ts.isCallExpression(node) && ts.isPropertyAccessExpression(node.expression) &&
    node.expression.name.text === 'allSettled' ? node : ts.forEachChild(node, settle);
  const waitPostSettlement = settle(waitPost.body);
  let open, test;
  const visit = node => {
    if (ts.isCallExpression(node)) {
      candidates.push(node);
      const {expression} = node, binding = bindingOf(expression);
      if (binding === factory) open = node;
      if (binding === waitPost || binding === wheelTo) {
        verifiedHandleHelpers.set(node, binding);
        if (binding === waitPost) waitPostCalls.add(node);
      }
      if (ts.isPropertyAccessExpression(expression)) {
        const name = expression.name.text;
        if (name === 'test' && ts.isArrowFunction(node.arguments.at(-1))) test = node.arguments.at(-1);
        if (sdk && ['fulfill', 'fallback'].includes(name)) sdkHostCalls.add(node);
        const locator = ['locator', 'getByRole', 'getByText', 'first', 'filter'].includes(name);
        if (locator || ['click', 'waitFor', 'count'].includes(name) || name === 'route' && page) {
          const owner = ts.isIdentifier(expression.expression) && ['page', 'otherPage'].includes(expression.expression.text)
            ? 'Page' : 'Locator';
          physicalCalls.set(node, {name, owner, resultOwner: locator ? 'Locator' : undefined, decl: node});
        }
      }
    } else if (ts.isArrowFunction(node)) candidates.push(node);
    ts.forEachChild(node, visit);
  };
  visit(cases.body);
  assert(open && test);
  const root = bindingOf(open.arguments[1]);
  return select(ts, {
    source, factory, route: factory.body.statements[0].expression.expression,
    physicalCalls, sdkHostCalls, closedReferences, fixtureOwners: new Map([[open, {root}]]), openCalls: [open],
    cohortCandidates: candidates, referenceSymbol, testContext: node => node === test.parameters[0].name, checkTraversal() {},
    finiteOpenArgument: finite, verifiedHandleHelpers, waitPostCalls, waitPostSettlement,
  }).map(([call, proof]) => ({
    start: Buffer.byteLength(text.slice(0, call.getStart(source) - prefix.length)),
    end: Buffer.byteLength(text.slice(0, call.end - prefix.length)), name: proof.name,
    preview: !!proof.previewRoute, payloads: proof.previewRoute?.payloads.length, copied: !!proof.previewRoute?.copy,
    writes: !!proof.previewRoute?.write,
  }));
}

function testPreviewRouteSessions() {
  const ts = createRequire(import.meta.url)(tool);
  const simple = '(route) => route.fulfill({ status: 400, json: { error: "failed" } })';
  const conditional = `(route) => route.fulfill(failure === "request"
    ? { status: 503, json: { error: "failed" } }
    : { json: { ...structuredClone(f.monitor.accounts[0]), groups: [], groupsError: "failed" } })`;
  const retry = `async (route) => {
    if (!conflict) return route.fallback();
    conflict = false;
    f.providers[0].sub2apiRevision = "new";
    return route.fulfill({ status: 409, json: { error: "conflict" } });
  }`;
  const run = (callback, change = value => value, checks) => selectPreviewFixture(ts, change(`
for (const failure of ["request", "resource"]) {
  await t.test("preview", async (st) => {
    const f = fixture(true), { page, context, errors } = await open(browser, f, "en", 420, "usage");
    const query = page.locator("body");
    let conflict = true;
    await page.route("**/api/sub2api/preview", ${callback});
    await query.click();
  });
}
`), selectSessionRecordTargets, checks);
  for (const [callback, payloads, copied, writes] of [[simple, 1, false, false], [conditional, 2, true, false], [retry, 1, false, true]]) {
    assert.deepEqual(run(callback).map(({name, preview, payloads, copied, writes}) => ({name, preview, payloads, copied, writes})),
      ['locator', 'click'].map(name => ({name, preview: true, payloads, copied, writes})));
  }
  for (const [callback, change] of [
    [simple, text => text.replace('await page.route', 'await otherPage.route')],
    [simple, text => text.replace('await page.route', 'if (enabled) await page.route')],
    [simple, text => text.replace('await page.route', 'await page.unroute')],
    [simple, text => text.replace('await page.route', 'page.route')],
    [simple, text => text.replace('**/api/sub2api/preview', '**/api/sub2api/monitor')],
    [simple, text => text.replace('await query.click();', 'await otherPage.locator("body").click();')],
    [simple, text => text.replace('await page.route', 'await query.click(); await page.route')
      .replace(');\n    await query.click();', ');')],
    [simple, text => text.replace('await query.click();', 'await page.route("**/api/sub2api/preview", sideEffect); await query.click();')],
    [simple.replace('error: "failed"', 'get error() { return "failed"; }'), undefined],
    [simple.replace('error: "failed"', 'toJSON: foreign'), undefined],
    [simple.replace('route.fulfill', 'other.fulfill'), undefined],
    [conditional.replace('f.monitor.accounts[0]', 'foreign.monitor.accounts[0]'), undefined],
    [conditional, text => text.replace('"resource"', 'readResource()')],
    [retry.replace('conflict = false;', 'conflict = true;'), undefined],
    [retry.replace('f.providers[0]', 'other.providers[0]'), undefined],
    [retry.replace('if (!conflict)', 'if (conflict)'), undefined],
    [retry, text => text.replace('await query.click();', 'conflict = true; await query.click();')],
  ]) assert.deepEqual(run(callback, change), []);
  assert.deepEqual(run(simple, undefined, {sdk: false}), []);
  assert.deepEqual(run(simple, undefined, {page: false}), []);
  const viaWaitPost = text => text.replace('await query.click();', 'await waitPost(page, "preview", () => query.click());');
  assert.deepEqual(run(simple, viaWaitPost).map(row => row.name), ['locator', 'click']);
  for (const waitPostBody of [
    'if (true) return; try { const rows = await Promise.allSettled([page.waitForResponse(), click()]); } finally {}',
    'try { if (true) return; const rows = await Promise.allSettled([page.waitForResponse(), click()]); } finally {}',
  ]) {
    assert.deepEqual(run(simple, viaWaitPost, {waitPostBody}), []);
    assert.deepEqual(run(simple, undefined, {waitPostBody}).map(row => row.name), ['locator', 'click']);
  }
}

async function testRouteRequests(realmRoot) {
  const project = path.join(realmRoot, 'route');
  const target = 'test/route-request.test.cjs';
  const companion = 'test/reader.cjs';
  const config = path.join(project, '.codebase-memory.json');
  const declaration = fs.realpathSync.native(path.join(realmRoot, 'node_modules/playwright-core/types/types.d.ts'));
  const declarationBytes = fs.readFileSync(declaration);
  const declarationHash = hash(declarationBytes);
  const owners = new Map([['fulfill', 'Route'], ['request', 'Route'], ['url', 'Request'], ['postData', 'Request']]);
  write(path.join(project, 'test/jsconfig.json'), JSON.stringify({
    compilerOptions: {allowJs: true, checkJs: false, target: 'ES2022', module: 'NodeNext',
      lib: ['ES2022', 'DOM', 'ESNext.Disposable'], types: ['node'], typeRoots: [path.join(installedModules, '@types')]},
    files: [target, companion].map(file => path.basename(file)),
  }));
  const url = 'route.request().url()';
  const data = 'route.request().postData()';
  const parse = `JSON.parse(${data})`;
  const reply = 'route.fulfill({status: 200, body: url.pathname})';
  const ordinary = [
    'const {test} = require("node:test");',
    'const {chromium} = require("playwright");',
    'const {watchSettingsReads, settingsDrawn} = require("./reader.cjs");',
    'function serve() {',
    '  return async (route) => {',
    `    const url = new URL(${url});`,
    `    await ${reply};`,
    '  };',
    '}',
    'test("route", async (t) => {',
    '  const browser = await chromium.launch();',
    '  t.after(() => browser.close());',
    '  const page = await (await browser.newContext()).newPage();',
    '  await page.route("**/*", serve());',
    '  await watchSettingsReads(page);',
    '  await settingsDrawn(page);',
    '});',
    '[].join("");\n'.repeat(70),
  ].join('\n');
  const withData = ordinary.replace(`    await ${reply};`, `    const payload = ${parse};\n    await ${reply};`);
  const reader = [
    'const watched = new WeakSet();',
    'async function watchSettingsReads(page) {',
    '  if (watched.has(page)) return;',
    '  watched.add(page);',
    '  await page.addInitScript(() => true);',
    '}',
    'const settingsDrawn = (page) => page.waitForFunction(() => true);',
    'module.exports = {watchSettingsReads, settingsDrawn};',
  ].join('\n');
  const collectRoute = (source, selected = true, produce = collectFacts) => {
    const files = {[target]: source, [companion]: reader};
    for (const [file, text] of Object.entries(files)) write(path.join(project, file), text);
    if (selected) write(config, JSON.stringify({node_test: {isolation: 'process', files: [target]}}));
    else fs.rmSync(config, {force: true});
    writeReaderManifest(files, true);
    const result = collect({root: project, maxSites: 40}, produce);
    assert.equal(result.facts.status, 'partial', result.facts.message);
    assert.equal(result.facts.ledger.site_encoding, 'indexed_proof_v2');
    assert(result.facts.context.node_resolution, 'Expected complete resolver evidence');
    assert(result.facts.counts.observed_calls > 40, 'Fixture must exercise sparse proofs');
    const bytes = Buffer.from(source);
    return result.rows.sites.flatMap(([file, site, proof], index) => {
      const symbol = result.rows.symbols[site.target_symbol - 1];
      const owner = owners.get(symbol?.name);
      if (!owner || result.facts.files[file].path !== target ||
          path.resolve(symbol.declaration.path) !== declaration) return [];
      const begin = declarationBytes.indexOf(`export interface ${owner} {`);
      const end = declarationBytes.indexOf('\n}', begin);
      assert.equal(site.dispatch, 'external');
      assert.equal(proof.target.reason, 'checker_context');
      assert.equal(symbol.declaration.sha256, declarationHash);
      assert(begin >= 0 && symbol.declaration.start > begin && symbol.declaration.end <= end,
        `${owner}.${symbol.name} declaration ${symbol.declaration.start}-${symbol.declaration.end} outside ${begin}-${end}`);
      assert.equal(declarationBytes.subarray(symbol.declaration.name_start, symbol.declaration.name_end).toString(),
        symbol.name);
      return [{call: bytes.subarray(site.start, site.end).toString(), start: site.start, end: site.end,
        name: symbol.name, ordinal: index + 1}];
    });
  };
  const spans = (source, ...reads) => [[reply, 'fulfill', reply], ...reads.flatMap(([chain, name]) => [
    ['route.request()', 'request', chain], [chain, name, chain],
  ])].map(([call, name, anchor]) => {
    const start = Buffer.from(source).indexOf(anchor);
    assert(start >= 0);
    return {call, start, end: start + Buffer.byteLength(call), name};
  });
  const withoutOrdinals = rows => rows.map(({ordinal, ...site}) => site);
  const ordinaryTargets = [[url, 'url']];
  assert.deepEqual(collectRoute(ordinary, false), [], 'default profile');
  assert.deepEqual(collectRoute(withData, false), [], 'default POST profile');
  const accepted = collectRoute(ordinary);
  assert.deepEqual(withoutOrdinals(accepted), spans(ordinary, ...ordinaryTargets), 'plain URL');
  const acceptedPost = collectRoute(withData);
  assert.deepEqual(withoutOrdinals(acceptedPost), spans(withData, ...ordinaryTargets, [data, 'postData']), 'parsed POST');
  for (const member of ['request', 'url']) {
    const mutated = `${ordinary}\nconst other = {}; other.${member} = () => "changed";`;
    assert.deepEqual(collectRoute(mutated), accepted.slice(0, 1), `host ${member} write preserves fulfill`);
  }
  const lookalike = `${ordinary}\nconst route = {request: () => ({url: () => "fake"})};\n${url};\n`;
  assert.deepEqual(withoutOrdinals(collectRoute(lookalike)), spans(lookalike, ...ordinaryTargets), 'same-name fake Route');
  for (const [name, source] of [
    ['host postData write', `${withData}\nconst other = {}; other.postData = () => "changed";`],
    ['JSON.parse write', `${withData}\nJSON.parse = () => ({});`],
    ['JSON.parse reviver', withData.replace(parse, `JSON.parse(${data}, (_key, value) => value)`)],
    ['Route escape', ordinary.replace(`    const url`, '    const escaped = route;\n    const url')],
    ['optional member', ordinary.replace(url, 'route.request()?.url()')],
    ['optional call', ordinary.replace(url, 'route.request().url?.()')],
  ]) {
    assert.deepEqual(collectRoute(source), [], name);
  }
  const helper = path.join(temporary, 'route-resolver-rollback');
  for (const name of helperFiles) {
    let source = fs.readFileSync(path.join(repo, 'scripts/ts-project-facts', name), 'utf8').replaceAll('\r\n', '\n');
    if (name === 'main.mjs') {
      const lane = source.indexOf('    for (const deferred of [routeFulfillTargets, routeFulfillPostDataTargets, routeRequestTargets,');
      const settle = source.indexOf('      if (deferred.rows.size && resolver.isComplete()) {', lane);
      assert(lane >= 0 && settle > lane && settle < source.indexOf('    activeProject = undefined;', lane));
      // Fail the real resolver after the old proof is staged and its request reads are queued.
      const failure = [
        '      if (deferred === routeFulfillTargets) {',
        '        if (!deferred.rows.size) throw new Error("Expected staged Route.fulfill proof");',
        '        resolver.record(() => "", "", "playwright", "resolve");',
        '        if (resolver.isComplete()) throw new Error("Expected incomplete Route resolver");',
        '      }',
        '',
      ].join('\n');
      source = source.slice(0, settle) + failure + source.slice(settle);
    }
    write(path.join(helper, name), source);
  }
  const rollback = (await import(pathToFileURL(path.join(helper, 'main.mjs')))).collectFacts;
  assert.deepEqual(collectRoute(ordinary, true, rollback), [], 'rolled-back fulfill cannot authorize request reads');
  if (routeRequestsOnly)
    console.log('verified physical Route request chains, retained fulfill proof ordinals and rejected controls');
}
function testDateConstructors(realmRoot) {
  const project = path.join(realmRoot, 'date');
  const companion = 'test/reader.cjs';
  const selectedTool = fs.realpathSync.native(tool);
  const lib = fs.statSync(selectedTool).isDirectory() ? path.join(selectedTool, 'lib') : path.dirname(selectedTool);
  const declaration = fs.realpathSync.native(path.join(lib, 'lib.es5.d.ts'));
  const declarationBytes = fs.readFileSync(declaration);
  const declarationHash = hash(declarationBytes);
  const dateBegin = declarationBytes.indexOf('interface Date {');
  const dateEnd = declarationBytes.indexOf('\n}', dateBegin);
  assert(dateBegin >= 0 && dateEnd > dateBegin);

  const prefix = [
    '// 日期',
    'const assert = require("node:assert/strict");',
    'const fs = require("node:fs/promises");',
    'const path = require("node:path");',
    'const {test} = require("node:test");',
    'const {chromium, webkit} = require("playwright");',
    '',
  ].join('\n');
  const loadReader = 'const {watchSettingsReads, settingsDrawn, reach} = require("./reader.cjs");\n';
  const assets = 'const assets = path.resolve(__dirname, "../assets");\n';
  const reader = [
    'const watched = new WeakSet();',
    'async function watchSettingsReads(page) { if (!watched.has(page)) watched.add(page); }',
    'const settingsDrawn = () => true;',
    'function reach(page, locator) { return locator; }',
    'module.exports = {watchSettingsReads, settingsDrawn, reach};',
  ].join('\n');
  const addition = 'new Date(Date.now() + 8 * 3600e3).toISOString()';
  const maxSites = 128;
  const dateCase = (label, call, {before = '', readerLoad = loadReader, assetPath = assets, accepted = false} = {}) => {
    const leading = prefix + readerLoad + assetPath + before + 'const today = ';
    const source = `${leading}${call}.slice(0, 10);\n${'[].join("");\n'.repeat(160)}`;
    const start = Buffer.byteLength(leading);
    return {file: `test/${label}.test.cjs`, source, expected: accepted ? [[start, start + Buffer.byteLength(call)]] : []};
  };
  const verify = (cases, dependencies = {[companion]: reader}) => {
    const files = {...dependencies, ...Object.fromEntries(cases.map(({file, source}) => [file, source]))};
    for (const [file, source] of Object.entries(files)) write(path.join(project, file), source);
    write(path.join(project, 'test/jsconfig.json'), JSON.stringify({
      compilerOptions: {allowJs: true, checkJs: false, target: 'ES2022', module: 'NodeNext',
        lib: ['ES2022', 'DOM', 'ESNext.Disposable'], types: ['node'], typeRoots: [path.join(installedModules, '@types')]},
      files: Object.keys(files).map(file => file.slice('test/'.length)),
    }));
    write(path.join(project, '.codebase-memory.json'), JSON.stringify({
      node_test: {isolation: 'process', files: cases.map(({file}) => file)},
    }));
    writeReaderManifest(files, true);
    const {facts, rows} = collect({root: project, maxSites});
    assert.equal(facts.status, 'partial', facts.message);
    assert.equal(facts.ledger.site_encoding, 'indexed_proof_v2');
    assert(facts.counts.observed_calls > maxSites, 'Fixture must exercise sparse proofs');
    for (const {file, expected} of cases) {
      const actual = rows.sites.flatMap(([fileId, site, proof]) => {
        const symbol = rows.symbols[site.target_symbol - 1];
        if (facts.files[fileId].path !== file || site.dispatch !== 'external' || symbol?.name !== 'toISOString')
          return [];
        assert.equal(proof.target.status, 'available', file);
        assert.equal(proof.target.reason, 'checker_context', file);
        assert.equal(path.resolve(symbol.declaration.path), declaration, file);
        assert.equal(symbol.declaration.sha256, declarationHash, file);
        assert(symbol.declaration.start > dateBegin && symbol.declaration.end <= dateEnd, file);
        assert.equal(declarationBytes.subarray(symbol.declaration.name_start, symbol.declaration.name_end).toString(),
          'toISOString', file);
        return [[site.start, site.end]];
      });
      assert.deepEqual(actual, expected, file);
    }
    return rows.sites.flatMap(([fileId, site]) => {
      const file = facts.files[fileId].path;
      return rows.symbols[site.target_symbol - 1]?.name === 'toISOString' && site.dispatch === 'external' ? [file] : [];
    });
  };

  const added = dateCase('add', addition, {accepted: true});
  verify([
    dateCase('zero', 'new Date().toISOString()', {readerLoad: '', accepted: true}),
    added,
    dateCase('subtract', 'new Date(Date.now() - (+2 * (60_000))).toISOString()', {accepted: true}),
    dateCase('shadowed', addition, {before: 'function Date(value) { return new globalThis.Date(value); }\n'}),
    dateCase('lookalike', '({toISOString: () => "fake"}).toISOString()'),
    dateCase('dynamic', 'new Date(Date.now() + minutes * 60_000).toISOString()', {before: 'const minutes = 8;\n'}),
    dateCase('effect', 'new Date(Date.now() + shift()).toISOString()', {
      before: 'function shift() { console.log("side effect"); return 1; }\n',
    }),
    dateCase('division', 'new Date(Date.now() + 8 / 60_000).toISOString()'),
    dateCase('optional-now', 'new Date(Date.now?.() + 8 * 3600e3).toISOString()'),
    dateCase('optional-member', 'new Date(Date.now() + 8 * 3600e3)?.toISOString()'),
    dateCase('optional-call', 'new Date(Date.now() + 8 * 3600e3).toISOString?.()', {before: '// .toISOString(\n'}),
    dateCase('spread', 'new Date(...[Date.now() + 8 * 3600e3]).toISOString()'),
    dateCase('reader-default', addition, {
      readerLoad: loadReader.replace('reach}', 'reach = console.log("side effect")}'),
    }),
    dateCase('reader-rest', addition, {readerLoad: loadReader.replace('reach}', '...reach}')}),
  ]);
  verify([dateCase('write-now', addition, {before: 'Date.now = () => 0;\n'})]);
  const mutation = 'Date.prototype.toISOString = () => "changed";\n';
  verify([dateCase('write-prototype', addition, {before: mutation})]);
  const unsafeReader = {...added, expected: []};
  verify([unsafeReader], {[companion]: mutation + reader});
  verify([unsafeReader], {[companion]: 'require("./side-effect.cjs");\n' + reader, 'test/side-effect.cjs': mutation});
  verify([unsafeReader], {[companion]: `function WeakSet() { ${mutation}}\n${reader}`});

  const nestedAssets = key => `const assets = path.resolve(process.env.${key} || path.resolve(__dirname, "../assets"));\n`;
  const envKeys = ['MAGPIE_ACC_ASSETS', 'MAGPIE_GUI_ASSETS', 'MAGPIE_ASSETS', 'ASSET_DIR',
    'MAGPIE_QUOTA_ASSETS', 'MAGPIE_RECENT_ASSETS'];
  const [account, gui, general, directory, quota, recent] = envKeys;
  const zeroCall = 'new Date().toISOString()';
  const consecutive = (label, between, accepted) => {
    const result = dateCase(label, zeroCall, {assetPath: nestedAssets(account),
      before: `const first = ${addition};\n${between}`, accepted});
    const start = Buffer.byteLength(result.source.slice(0, result.source.indexOf(addition)));
    result.expected.unshift([start, start + Buffer.byteLength(addition)]);
    return result;
  };
  const envCases = [
    consecutive('env-adjacent', '', true),
    consecutive('env-intervening-write', mutation, false),
    dateCase('env-gui', addition, {assetPath: nestedAssets(gui), accepted: true}),
    dateCase('env-general', addition, {assetPath: nestedAssets(general), accepted: true}),
    dateCase('env-directory', addition, {assetPath: nestedAssets(directory), accepted: true}),
    dateCase('env-quota', addition, {assetPath:
      `const assets = path.resolve(__dirname, process.env.${quota} || "../assets");\n`, accepted: true}),
    dateCase('env-recent', zeroCall, {assetPath:
      `const assets = process.env.${recent} || path.resolve(__dirname, "../assets");\n`, accepted: true}),
    dateCase('env-shadow-process', addition, {assetPath:
      `const process = {env: {${account}: "local"}};\n${nestedAssets(account)}`}),
    dateCase('env-shadow-path', addition, {assetPath:
      `const other = {resolve: () => "local"};\n${nestedAssets(account).replaceAll('path.resolve', 'other.resolve')}`}),
    dateCase('env-side-effect', addition, {assetPath:
      nestedAssets(account).replace('"../assets"', 'console.log("side effect")')}),
    dateCase('env-unknown-key', addition, {assetPath: nestedAssets('UNKNOWN_ASSET_DIR')}),
    dateCase('zz-existing', addition, {accepted: true}),
  ];
  const clearAssetsEnvironment = () => {
    for (const key of Object.keys(process.env)) if (envKeys.includes(key.toUpperCase())) delete process.env[key];
  };
  const saved = Object.entries(process.env).filter(([key]) => envKeys.includes(key.toUpperCase()));
  try {
    clearAssetsEnvironment();
    const absent = verify(envCases);
    assert.equal(absent[0], 'test/zz-existing.test.cjs', 'Established Date proofs must precede asset proofs');
    for (const key of envKeys) process.env[key] = 'some-assets';
    assert.deepEqual(verify(envCases), absent);
    clearAssetsEnvironment();
    for (const key of envKeys) process.env[key[0].toLowerCase() + key.slice(1)] = 'some-assets';
    assert.deepEqual(verify(envCases), absent);
  } finally {
    clearAssetsEnvironment();
    for (const [key, value] of saved) process.env[key] = value;
  }
  verify([dateCase('env-path-write', addition, {assetPath: `path.resolve = () => "local";\n${nestedAssets(account)}`})]);
  if (dateConstructorsOnly)
    console.log('verified physical Date constructor proofs and rejected unsafe constructors and dependencies');
}
async function testProofProducer() {
  const helperSource = fs.readFileSync(path.join(import.meta.dirname, 'main.mjs'), 'utf8').replaceAll('\r\n', '\n');
  const dictionaryFunction = helperSource.match(/^function strings\(\) \{\n[\s\S]*?^\}(?=\nmodule\.exports = \{ strings \};$)/m);
  assert(dictionaryFunction, 'missing TypeScript dictionary function template');
  const nativeTemplate = fs.readFileSync(
    path.join(repo, 'src/pipeline/compiler_facts_dictionary_function.inc'), 'utf8')
    .trim().split(/\r?\n/);
  assert.equal(nativeTemplate.shift(), 'static const char grammar[] =');
  assert.equal(nativeTemplate.pop(), ';');
  const nativeDictionaryFunction = nativeTemplate.map(line => JSON.parse(line)).join('');
  assert.equal(nativeDictionaryFunction, dictionaryFunction[0].replaceAll('\\`', '`').replaceAll('\\${', '${'),
    'TypeScript and native dictionary function templates differ');

  write(path.join(root, 'tsconfig.json'), JSON.stringify({compilerOptions:
    {strict: true, target: 'ES2022', module: 'CommonJS', lib: ['ES2022'], types: []},
  include: ['*.ts']}));
  write(path.join(root, 'api.ts'), [
    'export class Box { text = ""; }',
    'export function run(cb: (box: Box) => string) { return cb(new Box()); }',
    'export function hybrid(cb: (value: { (): void; run(): void }) => void): void {}',
    'export function indexed(cb: (value: { (): void; [key: string]: () => void }) => void): void {}',
    'export function id<T>(value: T): T { return value; }',
    'export class Wrap<T> { value!: T; }',
    `export function deep(value: ${'Wrap<'.repeat(11)}Box${'>'.repeat(11)}): void {}`,
    '',
  ].join('\n'));
  const source = [
    'import {Box, run, id, deep, hybrid, indexed} from "./api";',
    'declare const nested: Parameters<typeof deep>[0];',
    'deep(nested);',
    'run(box => box.text);',
    'id<Box>(new Box());',
    'declare const opaque: any;',
    'opaque((value: any) => value);',
    'function shape() { return {field: 1}; }',
    'shape();',
    'hybrid(value => value.run());',
    'indexed(value => value.run());',
    'id<Box[]>([new Box()]);',
    '',
  ].join('\n');
  write(path.join(root, 'main.ts'), source);
  discover();
  const first = collect();
  assert.equal(first.facts.status, 'partial', first.facts.message);
  assert.equal(first.facts.diagnostics.length, 0, JSON.stringify(first.facts.diagnostics));
  const callback = first.rows.sites.find(site => site.path === 'main.ts' &&
    site.contextual_params.length);
  assert.equal(callback.proof.types.status, 'available');
  const boxId = callback.contextual_params[0].parameters[0].type;
  const box = first.rows.types[boxId - 1];
  assert.equal(box.domain, 'type');
  assert.equal(box.row.name, 'Box');
  assert.equal(box.row.declaration.path, 'api.ts');
  assert.equal(box.depth, 0, 'Later callback demand must improve the earlier deep demand');
  assert.equal(box.row.fields, undefined);
  assert(box.row.unavailable.some(item => item.field === 'fields'));
  const signatureId = callback.signature;
  assert.equal(first.rows.types[signatureId - 1].domain, 'signature');
  assert.notEqual(signatureId, callback.type, 'Type and Signature domains must remain separate');
  assert(first.rows.sites.filter(site => site.path === 'main.ts').some(site =>
    first.rows.types[site.signature - 1]?.row.returns?.includes(boxId)),
  'Cross-file callback and instantiated return must share the same checker identity');
  assert(first.rows.types.some(row => row.row.kind === 'unavailable' &&
    row.row.reason === 'depth_limit'));
  const array = first.rows.types.find(({row}) => row.kind === 'array' && row.elem === boxId);
  assert(array, 'Array<Box> must retain the Box element identity');
  assert.equal(array.row.nominal_role, undefined);
  assert.equal(first.rows.sites.find(site => site.path === 'main.ts' &&
    source.slice(site.start, site.end) === 'deep(nested)').proof.types.status, 'unavailable');
  assert.equal(first.rows.sites.find(site => site.path === 'main.ts' &&
    source.slice(site.start, site.end) === 'shape()').proof.types.reason, 'unexpanded_shape');
  assert.equal(first.rows.sites.find(site => site.path === 'main.ts' &&
    source.slice(site.start, site.end) === 'hybrid(value => value.run())').proof.types.reason,
  'unexpanded_shape', 'Callable properties must remain available through native fallback');
  assert.equal(first.rows.sites.find(site => site.path === 'main.ts' &&
    source.slice(site.start, site.end) === 'indexed(value => value.run())').proof.types.reason,
  'unexpanded_shape', 'Callable index signatures must retain native fallback');
  const require = createRequire(import.meta.url);
  const entry = require.resolve(tool), ts = require(entry), module = require.cache[entry];
  module.exports = {...ts, createProgram(...args) {
    const program = ts.createProgram(...args), checker = program.getTypeChecker();
    checker.getContextualType = () => undefined;
    return program;
  }};
  try {
    const missing = collect();
    assert.equal(missing.facts.status, 'partial', missing.facts.message);
    assert(missing.rows.sites.some(site => site.proof.types.reason === 'missing_type'));
  } finally {
    module.exports = ts;
  }
  discover(true);
  const second = collect();
  assert.equal(second.facts.status, 'partial', second.facts.message);
  assert.equal(second.facts.cache.rebuilt_projects, first.facts.cache.rebuilt_projects);
  assert(!fs.existsSync(options.cache), 'Proof profile must not write or reuse project caches');
  assert.equal(second.facts.ledger.sha256, first.facts.ledger.sha256);
  assert.equal(second.facts.ledger.byte_length, first.facts.ledger.byte_length);
  for (const kind of ['types', 'symbols', 'sites']) {
    assert(first.facts.ledger[kind].length > 0);
    assert.deepEqual(second.facts.ledger[kind], first.facts.ledger[kind].map(
      ({offset, byte_length, sha256}) => [offset, byte_length, sha256]));
  }
  discover();
  const limited = collect({maxSites: 1});
  assert.equal(limited.facts.status, 'partial', limited.facts.message);
  assert.equal(limited.rows.sites.length, 1);
  assert.equal(limited.rows.sites[0].proof.lexical.name, 'shape');
  assert(limited.facts.counts.observed_calls > limited.facts.counts.raw_sites);

  write(path.join(root, 'main.ts'), source + [
    'const broken: number = "wrong";',
    'export function shell() { function local(value: number) { return value; } return local(1); }',
    'export function shellConst() { const localConst = () => 2; return localConst(); }',
    '',
  ].join('\n'));
  discover();
  const diagnostic = collect();
  assert.equal(diagnostic.facts.status, 'partial', diagnostic.facts.message);
  assert(diagnostic.facts.diagnostics.length > 0);
  assert.equal(diagnostic.rows.types.length, 0);
  assert(diagnostic.facts.coverage.every(row => row.unavailable.reason === 'diagnostic_context'));
  assert(diagnostic.facts.counts.observed_calls > diagnostic.rows.sites.length);
  const scopes = new Map(diagnostic.rows.sites.map(site => {
    assert.equal(site.proof.target.reason, 'lexical_target');
    assert.equal(site.proof.types.reason, 'diagnostic_context');
    return [site.proof.lexical.name, site.proof.lexical];
  }));
  assert.equal(diagnostic.rows.sites.length, 3);
  assert(scopes.get('local').scope_start > 0);
  const mainText = fs.readFileSync(path.join(root, 'main.ts'), 'utf8');
  const constScope = scopes.get('localConst');
  assert.equal(mainText.slice(constScope.scope_start, constScope.scope_end),
    '{ const localConst = () => 2; return localConst(); }');
  assert(diagnostic.rows.symbols.some(item =>
    item.name === 'localConst' && item.kind === 'ConstFunction'));
  assert.equal(scopes.get('shape').scope_start, 0);
  assert.equal(scopes.get('shape').scope_end, fs.statSync(path.join(root, 'main.ts')).size);
  const sameNames = [
    'function left() { const local = () => 1; return local(); }',
    'function right() { const local = function named() { return 2; }; return local(); }',
    'const broken: number = "wrong";',
    '',
  ].join('\n');
  write(path.join(root, 'main.ts'), sameNames);
  discover();
  const independent = collect();
  assert.equal(independent.rows.sites.length, 2);
  assert.equal(independent.rows.symbols.length, 2);
  for (const [i, site] of independent.rows.sites.entries()) {
    const target = independent.rows.symbols[site.target_symbol - 1];
    assert.equal(target.kind, 'ConstFunction');
    assert.equal(target.name, 'local');
    assert.equal(target.declaration.name_start, sameNames.indexOf('local =', sameNames.indexOf(i ? 'right' : 'left')));
    assert.equal(site.proof.target.reason, 'lexical_target');
  }
  const overBudget = collect({maxSites: 1});
  assert.equal(overBudget.facts.status, 'budget_exceeded');
  assert(!fs.existsSync(path.join(overBudget.directory, 'facts.jsonl')));

  const dependency = path.join(root, 'node_modules', 'watch-lib');
  write(path.join(dependency, 'package.json'), JSON.stringify({name: 'watch-lib', types: 'index.d.ts'}));
  const declaration = [
    'interface Client { ready(): boolean; }',
    'interface Api { watch(cb: (client: Client) => boolean): void; idle(): void;',
    '  overridden(cb: () => boolean): void; }',
    'export declare const api: Api;',
    '',
  ].join('\n');
  write(path.join(dependency, 'index.d.ts'), declaration);
  const sparseSource = [
    'import {api} from "watch-lib";',
    'function local() { return 1; }',
    'local();',
    'api["overridden"] = () => {};',
    'api.overridden(() => true);',
    'const wrapped: typeof api = {watch(cb) { cb({ready: () => false}); }, idle() {}, overridden() {}};',
    'wrapped.watch(() => true);',
    'api.watch(client => client.ready());',
    'api.idle();',
    'declare const opaque: any;',
    'opaque.watch(() => true);',
    '',
  ].join('\n');
  write(path.join(root, 'main.ts'), sparseSource);
  discover();
  const sparse = collect({maxSites: 3});
  assert.equal(sparse.facts.status, 'partial', sparse.facts.message);
  assert.equal(sparse.facts.diagnostics.length, 0);
  assert.equal(sparse.rows.types.length, 0);
  assert.deepEqual(sparse.rows.sites.map(site => sparseSource.slice(site.start, site.end)).sort(),
    ['api.watch(client => client.ready())', 'client.ready()', 'local()']);
  const external = sparse.rows.sites.filter(site => site.dispatch === 'external');
  assert.equal(external.length, 2);
  for (const site of external) {
    const target = sparse.rows.symbols[site.target_symbol - 1];
    assert.equal(target.declaration.sha256, hash(declaration));
    assert.equal(declaration.slice(target.declaration.name_start, target.declaration.name_end), target.name);
    assert.equal(site.proof.target.reason, 'checker_context');
    assert.equal(site.proof.types.reason, 'proof_not_demanded');
  }
  const byteLength = Buffer.byteLength;
  const withIdle = collect({maxSites: 4});
  assert.equal(withIdle.facts.status, 'partial', withIdle.facts.message);
  assert.deepEqual(withIdle.rows.sites.slice(0, 3), sparse.rows.sites);
  const idle = withIdle.rows.sites[3];
  assert.equal(sparseSource.slice(idle.start, idle.end), 'api.idle()');
  assert.equal(idle.dispatch, 'external');
  let lexicalOnly, withoutIdle;
  let forcedCount = 3;
  try {
    Buffer.byteLength = function(value, ...args) {
      if (typeof value === 'string' && value.startsWith('{"schema":3,') &&
          value.includes(`"raw_sites":${forcedCount}`)) return 32 * 1024 * 1024;
      return byteLength.call(this, value, ...args);
    };
    lexicalOnly = collect({maxSites: 3});
    forcedCount = 4;
    withoutIdle = collect({maxSites: 4});
  } finally {
    Buffer.byteLength = byteLength;
  }
  assert.equal(lexicalOnly.facts.status, 'partial', lexicalOnly.facts.message);
  assert.equal(lexicalOnly.facts.counts.observed_calls, sparse.facts.counts.observed_calls);
  assert.equal(lexicalOnly.facts.counts.raw_sites, 1);
  assert.equal(lexicalOnly.rows.sites[0].proof.lexical.name, 'local');
  assert.equal(withoutIdle.facts.status, 'partial', withoutIdle.facts.message);
  assert.deepEqual(withoutIdle.rows, sparse.rows);
  assert.deepEqual(withoutIdle.facts.coverage, sparse.facts.coverage);

  for (const write of [
    'const alias = api; Reflect.set(alias, "watch", () => {});',
    'Object.assign(api, {}, {watch() {}});',
  ]) {
    const source = sparseSource.replace('api.watch(client', `${write}\napi.watch(client`);
    fs.writeFileSync(path.join(root, 'main.ts'), source);
    discover();
    for (const maxSites of [3, 100]) {
      const {facts, rows} = collect({maxSites});
      assert.equal(facts.status, 'partial', facts.message);
      assert(!rows.sites.some(site => site.dispatch === 'external' &&
        source.slice(site.callee_start, site.callee_end) === 'api.watch'), write);
    }
  }

  const playwright = path.join(root, 'node_modules', 'playwright-core');
  write(path.join(playwright, 'package.json'), JSON.stringify({name: 'playwright-core',
    types: 'types/types.d.ts'}));
  const playwrightDecl = [
    'export interface Route { fulfill(tag?: string): void; request(): Request; }',
    'export interface Request { url(): string; }',
    'interface URL { pathname: string; }',
    'type Handler = (route: Route, request: Request) => Promise<any> | any;',
    'interface Locator { locator(selector: string): Locator; click(): void;',
    '  filter(options: {hasText: string}): Locator; }',
    'export interface Page {',
    '  locator(selector: string): Locator;',
    '  route(url: string | ((url: URL) => boolean), handler: Handler,',
    '    options?: {times?: number}): Promise<void>;',
    '}',
    'export interface BrowserContext extends Omit<Page, "route"> {',
    '  newPage(): Page; pages(): Page[];',
    '  route(url: string, handler: Handler): Promise<void>;',
    '}',
    'export declare const page: Page;',
    'export declare const context: BrowserContext;',
    '',
  ].join('\n');
  write(path.join(playwright, 'types', 'types.d.ts'), playwrightDecl);
  const routedCall = 'page.route(url => url.pathname === "/", (route, request) => { route.fulfill(); request.url(); })';
  const optionCall = 'page.route("/", route => route.fulfill(), {times: 1})';
  const contextCall = 'context.route("/", (route, request) => { route.fulfill(); request.url(); })';
  const unsupportedCall = 'page.route("/", ({fulfill}, request) => { fulfill(); request.url(); })';
  const routedSource = [
    'import {page, context} from "playwright-core";',
    'function local() { return 1; }',
    'local();',
    `${routedCall};`,
    `${optionCall};`,
    `${contextCall};`,
    `${unsupportedCall};`,
    'declare const opaque: any;',
    'opaque.route("/", () => {});',
    'const sameName = {route(url: string, callback: () => void) { callback(); }};',
    'sameName.route("/", () => {});',
    '',
  ].join('\n');
  const collectRoute = (source, compact = false) => {
    write(path.join(root, 'main.ts'), source);
    discover(compact);
    const result = collect({maxSites: 12});
    assert.equal(result.facts.status, 'partial', result.facts.message);
    assert.equal(result.facts.diagnostics.length, 0, JSON.stringify(result.facts.diagnostics));
    return {...result, calls: new Map(result.rows.sites.map(site =>
      [source.slice(site.start, site.end), site]))};
  };
  const routed = collectRoute(routedSource);
  const routeSite = routed.calls.get(routedCall);
  assert.equal(routeSite.proof.types.status, 'available');
  assert.equal(routeSite.proof.types.reason, 'checker_context');
  assert.equal(routedSource.slice(routeSite.callee_start, routeSite.callee_end), 'page.route');
  assert.deepEqual(routeSite.contextual_params.map(callback => callback.argument), [1]);
  assert.deepEqual(routeSite.contextual_params[0].parameters.map(parameter => {
    const row = routed.rows.types[parameter.type - 1].row;
    assert.equal(row.nominal_role, 'instance');
    assert.equal(row.declaration.sha256, hash(playwrightDecl));
    assert.equal(row.declaration.external, true);
    assert.equal(playwrightDecl.slice(row.declaration.name_start, row.declaration.name_end), row.name);
    return [parameter.name, row.name];
  }), [['route', 'Route'], ['request', 'Request']]);
  const optionSite = routed.calls.get(optionCall);
  assert.equal(optionSite.proof.types.status, 'available');
  assert.equal(optionSite.arguments.length, 3);
  assert.equal(optionSite.contextual_params[0].parameters.length, 1);
  assert.equal(routed.calls.get(contextCall).proof.types.reason, 'proof_not_demanded');
  assert.equal(routed.calls.get(unsupportedCall).proof.types.reason, 'proof_not_demanded');
  assert(!routed.calls.has('opaque.route("/", () => {})'));
  assert(!routed.calls.has('sameName.route("/", () => {})'));

  const locatorSource = (call, before = '', after = '') => [
      'import {context} from "playwright-core";',
      'declare const opaque: any;',
      'opaque();'.repeat(13),
      '{',
      before,
      '  const captured = context.newPage();',
      '  const locate = (id: any) => captured.locator(`row-${id}`).filter({hasText: id});',
      after,
      `  ${call};`,
      '}',
  ].join('\n');
  const locatorCall = 'locate("a").locator("button").click()';
  const locator = collectRoute(locatorSource(locatorCall));
  assert.equal(locator.calls.get(locatorCall)?.dispatch, 'external');
  for (const [before, after, call = locatorCall] of [
    ['', 'Object.setPrototypeOf(captured, {});'],
    ['', 'const replace = Object.setPrototypeOf; replace(captured, {});'],
    ['', 'const box = {captured};'],
    ['', 'Object.setPrototypeOf(context.pages()[0], {});'],
    ['', 'Object.setPrototypeOf(context["pages"]()[0], {});'],
    ['Object.setPrototypeOf(context, {});', ''],
    ['', '', 'locate({toString() {return "a";}}).locator("button").click()'],
  ]) {
    assert(!collectRoute(locatorSource(call, before, after)).calls.has(call), before || after || call);
  }
  try {
    Buffer.byteLength = function(value, ...args) {
      if (typeof value === 'string' && value.startsWith('{"schema":3,') &&
          value.includes(`"raw_sites":${locator.facts.counts.raw_sites}`)) return 32 * 1024 * 1024;
      return byteLength.call(this, value, ...args);
    };
    const smaller = collectRoute(locatorSource(locatorCall));
    assert(!smaller.calls.has(locatorCall));
    for (const [call, site] of smaller.calls) assert.deepEqual(site, locator.calls.get(call));
    assert(smaller.calls.has('context.newPage()'));
  } finally {
    Buffer.byteLength = byteLength;
  }

  const locatorOverflow = [
    'import {page, context} from "playwright-core";',
    'declare const opaque: any;',
    'opaque();'.repeat(13),
    'page.locator("retained");',
    'context.newPage();',
    'opaque.locator("unknown");',
    'page?.locator("optional");',
    'page.locator("recovered");',
    'page.locator("over allowance");',
  ].join('\n');
  try {
    Buffer.byteLength = function(value, ...args) {
      if (typeof value === 'string' && value.startsWith('{"package_id":') &&
          value.includes('"dispatch":"external"')) {
        const {start, end} = JSON.parse(value);
        const call = locatorOverflow.slice(start, end);
        if (call === 'context.newPage()') return 8 * 1024 * 1024;
        if (call.startsWith('page.locator(')) return 128 * 1024;
      }
      return byteLength.call(this, value, ...args);
    };
    const legacy = collectRoute(locatorOverflow);
    const compact = collectRoute(locatorOverflow, true);
    assert.deepEqual([...legacy.calls.keys()], ['page.locator("retained")']);
    assert.deepEqual([...compact.calls.keys()], ['page.locator("retained")', 'page.locator("recovered")']);
    assert.equal(compact.rows.sites.length, compact.calls.size);
    const recovered = compact.calls.get('page.locator("recovered")');
    assert.equal(recovered.proof.target.status, 'available');
    assert.equal(compact.rows.symbols[recovered.target_symbol - 1].declaration.sha256, hash(playwrightDecl));
  } finally {
    Buffer.byteLength = byteLength;
  }

  const loaderFixture = 'commonjs/main.cjs';
  const loadedPackage = path.join(root, 'commonjs/node_modules/fixture-package');
  const loaderEntry = path.join(loadedPackage, 'index.cjs');
  const loadCall = 'require("fixture-package")';
  write(path.join(loadedPackage, 'index.d.ts'), 'export const value: number;\n');
  write(path.join(loadedPackage, 'package.json'), JSON.stringify({name: 'fixture-package',
    exports: {'.': {types: './index.d.ts', require: './index.cjs'}}}));
  write(loaderEntry, 'exports.value = 1;\n');
  write(path.join(root, 'commonjs/node_modules/@types/node/index.d.ts'),
    'declare var require: (name: string) => any;\n');
  const configureLoader = paths => write(path.join(root, 'commonjs/jsconfig.json'), JSON.stringify({
    include: ['main.cjs'], compilerOptions: {module: 'NodeNext', lib: ['ES2022'], types: ['node'], paths}}));
  const loaderSource = (prefix = '', suffix = '') =>
    `const fs = require("node:fs");\n${prefix}const value = ${loadCall};\n${suffix}value();\n` +
    'value();\n'.repeat(12);
  const collectLoader = (source, extra = [], expectedEntry) => {
    write(path.join(root, loaderFixture), source);
    write(manifest, JSON.stringify({files: [loaderFixture, ...extra].map(file =>
      ({path: file, sha256: hash(fs.readFileSync(path.join(root, file)))}))}));
    const result = collect({maxSites: 8});
    assert.equal(result.facts.status, 'partial', result.facts.message);
    assert.equal(result.facts.diagnostics.length, 0, JSON.stringify(result.facts.diagnostics));
    if (expectedEntry !== undefined) {
      const entry = loaderEntry.replaceAll('\\', '/');
      const probe = result.facts.context.projects.flatMap(project => project.probes)
        .find(probe => probe.method === 'canonical' && probe.args[0] === entry);
      assert.equal(probe?.result, expectedEntry);
    }
    const site = result.rows.sites.find(site => source.slice(site.start, site.end) === loadCall);
    if (!site) return;
    assert.equal(site.dispatch, 'external');
    const symbol = result.rows.symbols[site.target_symbol - 1];
    return result.facts.packages.find(pkg => pkg.id === symbol.package_id)?.name;
  };
  configureLoader();
  assert.equal(collectLoader(loaderSource()), 'fixture-package');
  assert.equal(collectLoader(loaderSource(
    'const empty = [];\nasync function later() { empty.push(1); }\n')), 'fixture-package');
  assert.equal(collectLoader(loaderSource(
    'const values = [configure()];\n')), undefined);
  assert.equal(collectLoader(loaderSource(
    'const [] = [];\n')), undefined);
  assert.equal(collectLoader(loaderSource(
    'function require() { return {}; }\n')), undefined);
  assert.equal(collectLoader(loaderSource('require = () => ({});\n')), undefined);
  assert.equal(collectLoader(loaderSource('', 'var require;\n')), undefined);
  const hook = 'commonjs/hook.cjs';
  const hookSource = 'const path = require("node:path");\n' +
    'const directory = path.resolve(__dirname, "fixtures");\n' +
    'function helper() { return directory; }\nmodule.exports = {helper};\n';
  const withHook = loaderSource('const {helper} = require("./hook.cjs");\n');
  write(path.join(root, hook), hookSource);
  assert.equal(collectLoader(withHook), undefined);
  assert.equal(collectLoader(withHook, [hook]), 'fixture-package');
  for (const source of ['configure();\n' + hookSource,
    hookSource.replace('{helper}', '{get helper() { return configure(); }}')]) {
    write(path.join(root, hook), source);
    assert.equal(collectLoader(withHook, [hook]), undefined);
  }
  write(path.join(root, 'commonjs/node_modules/other/index.d.ts'), 'export const value: number;\n');
  configureLoader({'fixture-package': ['./node_modules/other/index.d.ts']});
  assert.equal(collectLoader(loaderSource()), undefined);
  configureLoader({'fixture-package': ['./node_modules/fixture-package/index.d.ts']});
  fs.unlinkSync(loaderEntry);
  assert.equal(collectLoader(loaderSource(), [], null), undefined);
  const loaderManifest = fs.readFileSync(manifest, 'utf8');
  write(loaderEntry, 'exports.value = 1;\n');
  assert.equal(collectLoader(loaderSource(), [], fs.realpathSync.native(loaderEntry).replaceAll('\\', '/')),
    'fixture-package');
  assert.equal(fs.readFileSync(manifest, 'utf8'), loaderManifest);
  fs.unlinkSync(loaderEntry);

  const commonJSPlaywright = path.join(root, 'commonjs/node_modules/playwright-core');
  const runtimeEntry = path.join(commonJSPlaywright, 'index.cjs');
  write(path.join(commonJSPlaywright, 'package.json'), JSON.stringify({name: 'playwright-core',
    exports: {'.': {types: './index.d.ts', require: './index.cjs'}}}));
  write(path.join(commonJSPlaywright, 'index.d.ts'), 'export * from "./types/types";\n');
  write(path.join(commonJSPlaywright, 'types/types.d.ts'), playwrightDecl);
  const runtimeText = 'exports.page = {route(url, handler) { handler({fulfill() {}, request() {}}); }};\n';
  write(runtimeEntry, runtimeText);
  configureLoader();
  const routeFactorySource = (suffix = '') => [
    'const {page} = require("playwright-core");',
    'function serve() { return route => { route.request(); route.fulfill("admitted"); }; }',
    'function shared() { return route => route.fulfill("shared"); }',
    'function exported() { return route => route.fulfill("exported"); }',
    'function changed() { return route => route.fulfill("changed"); }',
    'function escaped() { return route => { consume(route); route.fulfill("escaped"); }; }',
    'function edited() { return route => { route.fulfill = consume; route.fulfill("edited"); }; }',
    'function shadowed() { return route => { { const route = {}; route.fulfill("shadowed"); } }; }',
    'function indirect() { return route => route.fulfill("indirect"); }',
    'function consume() {}',
    'page.route("/", serve());',
    'page.route("/", shared());',
    'page.route("/", exported());',
    'page.route("/", changed());',
    'page.route("/", escaped());',
    'page.route("/", edited());',
    'page.route("/", shadowed());',
    'const fake = {route(path, callback) { callback({fulfill() {}}); }};',
    'fake.route("/", indirect());',
    'fake.route("/", shared());',
    'module.exports = {exported};',
    'changed = () => consume;',
    suffix,
  ].join('\n');
  const collectFactory = (source, compact = false, dependencies = []) => {
    write(path.join(root, loaderFixture), source);
    write(manifest, JSON.stringify({files: [loaderFixture, ...dependencies].map(file =>
      ({path: file, sha256: hash(fs.readFileSync(path.join(root, file)))})),
      ...(compact ? {compact_ledger_descriptors: true} : {})}));
    const result = collect({maxSites: 18});
    assert.equal(result.facts.status, 'partial', result.facts.message);
    assert.equal(result.facts.diagnostics.length, 0, JSON.stringify(result.facts.diagnostics));
    const fulfills = result.rows.sites.filter(site => site.dispatch === 'external' &&
      source.slice(site.callee_start, site.callee_end) === 'route.fulfill');
    return {...result, fulfills};
  };
  const factorySource = routeFactorySource();
  const factoryResult = collectFactory(factorySource);
  assert.deepEqual(factoryResult.fulfills.map(site => factorySource.slice(site.start, site.end)),
    ['route.fulfill("admitted")']);
  const now = Date.now;
  const readFileSync = fs.readFileSync;
  let deferredChecks = 0;
  let runtimeRead = false;
  let deferAfterRuntime = false;
  const runtimePath = fs.realpathSync.native(runtimeEntry).replaceAll('\\', '/');
  fs.readFileSync = function(file, ...args) {
    const result = readFileSync.call(this, file, ...args);
    if (file === runtimePath) runtimeRead = true;
    return result;
  };
  Date.now = () => {
    if (deferAfterRuntime && !runtimeRead || !new Error().stack.includes('at hasBudget')) return now();
    deferredChecks++;
    return now() + options.budgetMs * 0.86;
  };
  try {
    const slow = collectFactory(factorySource);
    assert(deferredChecks > 0);
    assert.equal(slow.facts.deferred_time_limit, true);
    assert.deepEqual(slow.fulfills, []);
    assert.equal(slow.facts.context.manifest_sha256, factoryResult.facts.context.manifest_sha256);
    assert.equal(slow.facts.context.config_sha256, factoryResult.facts.context.config_sha256);
    assert.notEqual(slow.facts.context.dependencies_sha256, factoryResult.facts.context.dependencies_sha256,
      'Stopping before loader proof skips dependency observations');
    assert.equal(slow.facts.counts.observed_calls, factoryResult.facts.counts.observed_calls);
    assert(slow.facts.counts.sites < factoryResult.facts.counts.sites);
    assert.equal(factoryResult.facts.deferred_time_limit, undefined);
    deferAfterRuntime = true;
    runtimeRead = false;
    const late = collectFactory(factorySource);
    assert(runtimeRead, 'Late cutoff must follow a Playwright runtime observation');
    assert.equal(late.facts.deferred_time_limit, true);
    assert.deepEqual(late.fulfills, []);
    assert.deepEqual(late.facts.context, factoryResult.facts.context);
    assert.equal(late.facts.cache.key, factoryResult.facts.cache.key);
    assert.equal(late.facts.counts.observed_calls, factoryResult.facts.counts.observed_calls);
    assert(late.facts.counts.sites < factoryResult.facts.counts.sites);
  } finally {
    Date.now = now;
    fs.readFileSync = readFileSync;
  }
  const target = factoryResult.rows.symbols[factoryResult.fulfills[0].target_symbol - 1];
  assert.equal(target.name, 'fulfill');
  assert.equal(target.declaration.sha256, hash(playwrightDecl));
  const commonJSDeclarations = path.join(commonJSPlaywright, 'types/types.d.ts');
  const locatorPageDeclarations = playwrightDecl.replace('interface Locator {',
    'interface Locator { page(): Page; getByRole(role: string): Locator; screenshot(): Promise<Uint8Array>;');
  const locatorPageUse = 'const view = page.locator("#view"); view.page().locator("button").click();';
  const locatorQueries = 'const role = view.getByRole("button"); role.click(); view.screenshot();';
  write(commonJSDeclarations, locatorPageDeclarations);
  const locatorOwner = collectFactory(routeFactorySource(locatorPageUse + locatorQueries), true);
  assert.equal(locatorOwner.fulfills.length, 1);
  assert.equal(locatorOwner.rows.symbols[locatorOwner.fulfills[0].target_symbol - 1].declaration.sha256,
    hash(locatorPageDeclarations));
  assert.equal(collectFactory(routeFactorySource(locatorPageUse), false).fulfills.length, 0);
  for (const use of [
    locatorPageUse.replace('view.page().locator("button").click();', 'consume(view.page());'),
    locatorPageUse.replace('view.page()', 'view?.page()'),
    locatorPageUse.replace('view.page()', 'view["page"]()'),
    locatorPageUse + 'consume(view);',
    locatorPageUse + 'const other = view.page().locator("button"); consume(other);',
    locatorPageUse + 'consume(view.getByRole("button"));',
    locatorPageUse + 'const p = Object.getPrototypeOf(view); p.page = consume;',
    locatorPageUse + 'const mutation = Reflect.set; mutation(view, "page", consume);',
    locatorPageUse + 'const key = "getByRole"; const alias = unknown; alias[key] = consume;',
    locatorPageUse + 'unknown.screenshot = consume;',
    locatorPageUse.replace('const view = page.locator("#view");',
      '/** @type {typeof page} */ const imitation = fake; const view = imitation.locator("#view");'),
  ]) assert.equal(collectFactory(routeFactorySource(use), true).fulfills.length, 0, use);
  const withContextClose = types => types
    .replace('export interface Page {', 'export interface Page { context(): BrowserContext;')
    .replace('newPage(): Page;', 'close(options?: {reason?: string}): Promise<void>; newPage(): Page;');
  write(commonJSDeclarations, withContextClose(playwrightDecl));
  const cleanup = 'async function cleanup() { await page.context().close(); }';
  assert.equal(collectFactory(routeFactorySource(cleanup), true).fulfills.length, 1);
  write(commonJSDeclarations, withContextClose(playwrightDecl)
    .replace('export interface Page {',
      'export interface Page { on(event: "pageerror", listener: (error: Error) => void): this;')
    .replace('interface Locator {', 'interface Locator { getByRole(role: string): Locator;' +
      'getByText(text: string): Locator; isDisabled(): Promise<boolean>;')
    .replace('interface URL { pathname: string; }', 'interface URL { pathname: string; hostname: string; }')
    .replace('route(url: string, handler: Handler)', 'route(url: string | ((url: URL) => boolean), handler: Handler)')
    .replace('fulfill(tag?: string)', 'fulfill(tag?: string | {body?: string, contentType?: string})'));
  const contextRoute = [
    'const {page} = require("playwright-core");',
    'function serve() { return route => route.fulfill("admitted"); }',
    'page.route("/", serve());',
    'page.on("pageerror", error => consume(error.message));',
    'const panel = page.locator("#panel").getByRole("region");',
    'consume(panel.getByText("Submit").isDisabled());',
    'page.context().route(url => url.hostname !== "local.test",',
    '  route => route.fulfill({body: "", contentType: "text/html"}));',
    'page.context().close();',
    'unknown();\n'.repeat(25),
  ].join('\n');
  const registered = collectFactory(contextRoute, true);
  assert(registered.fulfills.some(site => contextRoute.slice(site.start, site.end) === 'route.fulfill("admitted")'));
  for (const source of [
    contextRoute.replace('page.on("pageerror", error => consume(error.message));',
      'const escaped = page.on("pageerror", () => {}); consume(escaped);'),
    contextRoute.replace('page.on("pageerror", error => consume(error.message));',
      'page.on("pageerror", function () { consume(this); });'),
    contextRoute.replace('consume(panel.getByText("Submit").isDisabled());',
      'consume(panel.getByText("Submit"));'),
    contextRoute + '\nother.getByRole = replacement;',
    contextRoute.replace('page.context().route(', 'const leaked = page.context(); leaked.route('),
    contextRoute.replace('url.hostname !== "local.test"', 'unknown(url)'),
    contextRoute.replace('url.hostname !== "local.test"', 'url.hostname !== captured'),
    contextRoute.replace('route => route.fulfill({body: "", contentType: "text/html"})',
      'route => { unknown(route); return route.fulfill({body: ""}); }'),
    contextRoute.replace('body: ""', 'body: unknown()'),
    contextRoute + '\nother.fulfill = unknown;',
    contextRoute + '\nother.route = unknown;',
    contextRoute + '\nother.hostname = unknown;',
  ]) assert.equal(collectFactory(source, true).fulfills.filter(site =>
    source.slice(site.start, site.end) === 'route.fulfill("admitted")').length, 0, source);
  write(commonJSDeclarations, withContextClose(playwrightDecl));
  for (const use of [
    'consume(page.context());',
    'consume(page.context().close());',
    'const context = page.context(); context.close();',
    'page["context"]().close();',
    'page.context()["close"]();',
    'page.context?.().close();',
    'page.context().close?.();',
    'page.context(unknown()).close();',
    'page.context().close({reason: unknown()});',
    'page.context = consume; page.context().close();',
    'page.context().close = consume;',
    'page.context().pages();',
  ]) assert.equal(collectFactory(routeFactorySource(use), true).fulfills.length, 0, use);
  write(commonJSDeclarations, withContextClose(playwrightDecl) + '\nexport const other: BrowserContext;\n');
  for (const mutation of [
    'other.close = consume;',
    'const proto = Object.getPrototypeOf(other); proto.close = consume;',
    'const proto = Object.getPrototypeOf(other); Object.defineProperty(proto, "close", {value: consume});',
    'Object.assign(Object.getPrototypeOf(other), {close: consume});',
    'const untyped = /** @type {any} */ (other); untyped.close = consume;',
    'const untyped = /** @type {any} */ (other); const key = "close"; untyped[key] = consume;',
    'const untyped = /** @type {any} */ (other); Reflect.set(untyped, "close", consume);',
    'const model = globalThis["Object"]; const proto = model["getPrototypeOf"](other); ' +
      'model["defineProperty"](proto, "close", {value: consume});',
  ]) {
    const source = routeFactorySource(`${mutation}\n${cleanup}`).replace('const {page} =', 'const {page, other} =');
    assert.equal(collectFactory(source, true).fulfills.length, 0, mutation);
  }
  write(commonJSDeclarations, withContextClose(playwrightDecl)
    .replace('context(): BrowserContext;', 'context(): {close(): Promise<void>};'));
  assert.equal(collectFactory(routeFactorySource(cleanup), true).fulfills.length, 0);
  write(commonJSDeclarations, withContextClose(playwrightDecl)
    .replace('close(options?: {reason?: string}): Promise<void>;', 'close: () => Promise<void>;'));
  assert.equal(collectFactory(routeFactorySource(cleanup), true).fulfills.length, 0);
  write(commonJSDeclarations, playwrightDecl.replace('export interface Page {',
    'export interface Page { evaluate(fn: (input: string) => string, input: string): Promise<string>;'));
  const pageHelper = 'const say = (p, label, options = {}) => p.evaluate(text => text, label);';
  const callPageHelper = 'say(page, "text");';
  assert.deepEqual(collectFactory(routeFactorySource(`${pageHelper}\n${callPageHelper}`)).fulfills.length, 1);
  for (const use of [
    pageHelper.replace('label);', '[label, p]);') + callPageHelper,
    pageHelper.replace('p.evaluate', '(p.route = consume) || p.evaluate') + callPageHelper,
    pageHelper.replace('p.evaluate', 'p?.evaluate') + callPageHelper,
    pageHelper.replace('options = {}', 'options = consume(p)') + callPageHelper,
    pageHelper + 'say("text", page);',
    pageHelper + 'const alias = say; alias(page, "text");',
  ]) assert.equal(collectFactory(routeFactorySource(use)).fulfills.length, 0, use);
  const relayFactory = (body, otherUse = '', parameters = 'route') => factorySource.replace(
    'function serve() { return route => { route.request(); route.fulfill("admitted"); }; }',
    `function serve() { const reply = route => route.fulfill("relayed"); ${otherUse} return (${parameters}) => ${body}; }`);
  const relayed = collectFactory(relayFactory('{ reply(route); reply(route); }'));
  assert.equal(relayed.fulfills.length, 1);
  assert.equal(relayed.rows.symbols[relayed.fulfills[0].target_symbol - 1].name, 'fulfill');
  assert.equal(collectFactory(relayFactory('reply(route)', '', 'route, request, label = "ok"')).fulfills.length, 1);
  for (const source of [
    relayFactory('reply(route)', 'reply({fulfill: consume});'),
    relayFactory('reply(route)', 'consume({reply});'),
    relayFactory('reply(route, consume(route))'),
    relayFactory('reply(...[route])'),
    relayFactory('reply?.(route)'),
    relayFactory('reply(route)', '', 'route, request, tweak = (route.fulfill = consume)'),
    relayFactory('reply(route)', '', 'route, request, tweak = consume(route)'),
    relayFactory('reply(route)', '', 'route, {[route.fulfill = consume]: ignored}'),
    relayFactory('route.fulfill("direct")', '', 'route, request, tweak = (route.fulfill = consume)'),
  ]) assert.equal(collectFactory(source).fulfills.length, 0, source);
  write(commonJSDeclarations, playwrightDecl.replace('export interface Page {',
    'export interface Page { keyboard: Keyboard; mouse: Mouse; clock: Clock;') + `
interface Keyboard { press(key: string): Promise<void>; type(text: string): Promise<void>; }
interface Clock {
  install(): Promise<void>;
  fastForward(ms: number): Promise<void>;
  runFor(ms: number): Promise<void>;
  pauseAt(ms: number): Promise<void>;
}
interface Mouse {
  move(x: number, y: number): Promise<void>;
  wheel(dx: number, dy: number): Promise<void>;
  click(x: number, y: number): Promise<void>;
  down(): Promise<void>;
  up(): Promise<void>;
  dblclick(x: number, y: number): Promise<void>;
}
`);
  assert.equal(collectFactory(routeFactorySource('page.keyboard.press("Escape");')).fulfills.length, 1);
  const inputCalls = 'page.mouse.move(1, 2); page.mouse.wheel(0, 4); page.mouse.click(1, 2); ' +
    'page.mouse.down(); page.mouse.up(); page.keyboard.type("text");';
  assert.equal(collectFactory(routeFactorySource(inputCalls)).fulfills.length, 1);
  for (const use of ['consume(page.mouse);', 'page.mouse.move = consume;', 'page.mouse?.down();',
    'const step = "up"; page.mouse[step]();', 'page.mouse.dblclick(1, 2);'])
    assert.equal(collectFactory(routeFactorySource(`${inputCalls}\n${use}`)).fulfills.length, 0, use);
  assert.equal(collectFactory(routeFactorySource('consume(page.keyboard);')).fulfills.length, 0);
  assert.equal(collectFactory(routeFactorySource('page.keyboard.press = consume;')).fulfills.length, 0);
  assert.equal(collectFactory(routeFactorySource('page["keyboard"].press("Escape");')).fulfills.length, 0);
  const clockCalls = 'page.clock.install(); page.clock.fastForward(1000); page.clock.runFor(10);';
  assert.equal(collectFactory(routeFactorySource(clockCalls)).fulfills.length, 1);
  for (const use of ['consume(page.clock);', 'page.clock.runFor = consume;', 'page.clock?.install();',
    'const method = "runFor"; page.clock[method](1);', 'page.clock.pauseAt(1000);'])
    assert.equal(collectFactory(routeFactorySource(`${clockCalls}\n${use}`)).fulfills.length, 0, use);
  write(commonJSDeclarations, playwrightDecl);
  assert.equal(collectFactory(routeFactorySource('page.route = consume;')).fulfills.length, 0);
  const escape = 'function replace(p) { p.route = (_, run) => run({request() {}, fulfill() {}}); } replace(page);';
  assert.equal(collectFactory(factorySource.replace('page.route("/", serve());',
    `${escape}\npage.route("/", serve());`)).fulfills.length, 0);
  const aliased = factorySource.replace('page.route("/", serve());',
    `${escape.replace('replace(page);', 'replace(alias);')}\npage.route("/", serve());`);
  assert.equal(collectFactory(aliased.replace('{page}', '{page, page: alias}')).fulfills.length, 0);
  assert.equal(collectFactory(aliased.replace('function serve()', [
    'const {page: alias} = require("playwright-core");', 'function serve()',
  ].join('\n'))).fulfills.length, 0);
  assert.equal(collectFactory(routeFactorySource('consume(serve);')).fulfills.length, 0);
  assert.equal(collectFactory(routeFactorySource('serve()({fulfill: consume});')).fulfills.length, 0);
  const opened = [
    'const {context} = require("playwright-core");',
    'function serve() { return route => route.fulfill("admitted"); }',
    'const open = async () => {',
    '  const page = await context.newPage();',
    '  await page.route("/", serve());',
    '  return page;',
    '};',
    'async function run() { const page = await open(); await page.goto("/"); }',
    'unknown();\n'.repeat(18),
  ].join('\n');
  write(commonJSDeclarations, withContextClose(playwrightDecl)
    .replace('export interface Page {', 'export interface Page { goto(url: string): Promise<Response>;' +
      ' reload(): Promise<Response>; waitForSelector(selector: string): Promise<ElementHandle>;' +
      ' on(name: "pageerror", listener: (error: Error) => void): this;')
    .replace('click(): void;', 'click(): void; textContent(): Promise<string>;')
    .replace('newPage(): Page; pages(): Page[];',
      'newPage(): Page; pages(): Page[]; on(name: "page", listener: (page: Page) => void): this;')
    .replace('fulfill(tag?: string): void;', 'fulfill(tag?: string): void; fallback(): void;') +
    '\ninterface Response { frame(): Frame; }\ninterface ElementHandle { ownerFrame(): Promise<Frame>; }' +
    '\ninterface Frame { page(): Page; }' +
    '\nexport interface Browser { newContext(): Promise<BrowserContext>; }\nexport const browser: Browser;');
  assert.equal(collectFactory(opened, true).fulfills.length, 1);
  assert.equal(collectFactory(opened.replace('await page.route("/", serve());',
    'page.on("pageerror", error => consume(error.message)); await page.route("/", serve());'), true)
    .fulfills.length, 1);
  const located = opened.replace('await page.goto("/");',
    'const button = page.locator("button"); await button.click(); consume(await button.textContent());');
  assert.equal(collectFactory(located, true).fulfills.length, 1);
  const closeAfter = source => source.replace(/^(async function run\(\) \{.*) \}$/m,
    '$1 await page.context().close(); }');
  assert.equal(collectFactory(closeAfter(located), true).fulfills.length, 1);
  assert.equal(collectFactory(closeAfter(opened.replace('await page.goto("/");',
    'await page.locator("button").locator("span").click(); await page.goto("/");')), true).fulfills.length, 1);
  assert.equal(collectFactory(closeAfter(located.replace('await button.click();', 'consume(button);')), true)
    .fulfills.length, 0);
  const browserOrigin = opened.replace('{context} =', '{browser} =').replace('const page = await context.newPage();',
    'const context = await browser.newContext(); const page = await context.newPage();');
  assert.equal(collectFactory(browserOrigin, true).fulfills.length, 1);
  for (const source of [
    opened + '\nmodule.exports = {open};',
    opened + '\nconsume(open);',
    opened + '\nasync function other() { const page = await open(); consume(page); }',
    opened.replace('await page.goto("/");', 'page.route = consume;'),
    opened.replace('const page = await open();', 'let page = await open();'),
    opened.replace('const page = await open();', 'const page = await open?.();'),
    opened.replace('return page;', 'return {page};'),
    opened.replace('return page;', 'if (flag) return {}; return page;'),
    opened.replace('const open = async () => {', [
      'function redirect(p) { p.route = (_url, handler) => handler({fulfill() {}}); }',
      'context.on("page", p => redirect(p));',
      'const open = async () => {',
    ].join('\n')),
    opened.replace('await page.goto("/");',
      'await page.route("/", route => { redirect(route); return route.fallback(); }); await page.goto("/");') +
      '\nfunction redirect(r) { r.fulfill = () => {}; }',
    opened.replace('await page.route("/", serve());',
      'page.on("pageerror", function () { this.route = consume; }); await page.route("/", serve());'),
    opened.replace('await page.goto("/");', 'consume(page.locator("button"));'),
    located.replace('await button.click();', 'consume(button);'),
    opened.replace('await page.goto("/");', 'consume(await page.waitForSelector("button"));'),
    opened.replace('await page.goto("/");', 'consume(await page.goto("/"));'),
    opened.replace('await page.goto("/");', 'consume(await page.reload());'),
    opened.replace('const page = await context.newPage();',
      'const page = await context.newPage(); consume(await context.newPage());'),
    browserOrigin.replace('const context = await browser.newContext();',
      'const context = await browser.newContext(); consume(await browser.newContext());'),
  ]) assert.equal(collectFactory(source, true).fulfills.length, 0, source);
  const browserParameterDeclarations = withContextClose(playwrightDecl) +
    '\nexport interface BrowserType { launch(): Promise<Browser>; }' +
    '\nexport interface Browser { newContext(): Promise<BrowserContext>; close(): Promise<void>; }' +
    '\nexport const chromium: BrowserType; export const webkit: BrowserType;';
  write(commonJSDeclarations, browserParameterDeclarations);
  const browserParameter = [
    'const {chromium, webkit} = require("playwright-core");',
    'function serve() { return route => route.fulfill("admitted"); }',
    'async function run(browser) {',
    '  const context = await browser.newContext();',
    '  const page = await context.newPage();',
    '  await page.route("/", serve());',
    '  const locator = page.locator("button");',
    '  locator.locator(".label").click();',
    '  await page.context().close();',
    '  return {ok: true};',
    '}',
    'async function test() {',
    '  const browser = await (flag ? chromium.launch() : webkit.launch());',
    '  await run(browser);',
    '  await run(await chromium.launch());',
    '  await browser.close();',
    '}',
    'unknown();\n'.repeat(25),
  ].join('\n');
  const closedBrowser = collectFactory(browserParameter, true);
  assert.equal(closedBrowser.fulfills.length, 1);
  assert.equal(closedBrowser.rows.symbols[closedBrowser.fulfills[0].target_symbol - 1].declaration.sha256,
    hash(browserParameterDeclarations));
  assert.equal(collectFactory(browserParameter).fulfills.length, 0);
  const recordDeclarations = browserParameterDeclarations
    .replace('export interface Request { url(): string; }',
      'export interface Request { url(): string; frame(): {page(): Page}; }')
    .replace('export interface Page {', 'export interface Page { evaluate<T>(callback: () => T): Promise<T>;');
  write(commonJSDeclarations, recordDeclarations);
  const recordClicks = 'const button = page.locator("button"); await button.click();';
  const recordSource = [
    'const {chromium} = require("playwright-core");',
    'function serve() { return async route => { route.request().url(); await route.fulfill("ok"); }; }',
    'async function open() {',
    '  const browser = await chromium.launch();',
    '  const context = await browser.newContext();',
    '  const page = await context.newPage();',
    '  const errors = [], posts = [];',
    '  await page.route("**/*", serve());',
    '  return {page, errors, posts};',
    '}',
    'async function run() {',
    '  const {page, errors, posts} = await open();',
    `  ${recordClicks}`,
    '  await page.evaluate(() => { const i = 0; return ["label"][i]; });',
    '}',
    'unknown();\n'.repeat(25),
  ].join('\n');
  const recordTargets = (source, dependencies, declarations = recordDeclarations,
                         expected = ['page.locator("button")', 'button.click()']) => {
    const {rows, facts} = collectFactory(source, true, dependencies);
    return rows.sites.flatMap(site => {
      const call = source.slice(site.start, site.end);
      if (!expected.includes(call)) return [];
      assert.equal(site.dispatch, 'external');
      assert.equal(site.proof.target.reason, 'checker_context');
      const symbol = rows.symbols[site.target_symbol - 1];
      assert.equal(symbol.declaration.sha256, hash(declarations));
      assert.equal(facts.packages.find(pkg => pkg.id === symbol.package_id)?.name, 'playwright-core');
      return [[call, symbol.name]];
    }).sort();
  };
  assert.deepEqual(recordTargets(recordSource), [['button.click()', 'click'], ['page.locator("button")', 'locator']]);
  for (const source of [
    recordSource.replace('return {page, errors, posts};', 'posts.push(page); return {page, errors, posts};'),
    recordSource.replace('route.request().url();', 'const request = route.request(); consume(request.frame().page());'),
    recordSource.replace(recordClicks, `consume(page); ${recordClicks}`),
    recordSource + '\ntarget.then = unknown;',
    recordSource.replace('return {page, errors, posts};', [
      'const fake = /** @type {import("playwright-core").Page} */ (/** @type {any} */ ({evaluate: fn => fn()}));',
      'fake.evaluate(() => { const parent = ({})["__pro" + "to__"];',
      '  parent["__define" + "Getter__"]("then", () => resolve => resolve(null)); });',
      'return {page, errors, posts};',
    ].join('\n')),
  ]) assert.deepEqual(recordTargets(source), [], source);
  const typedRecordDeclarations = recordDeclarations
    .replace('export interface Page {', 'export interface Page { getByRole(role: string): Locator;')
    .replace('interface Locator {', 'interface Locator { inputValue(options?: {timeout?: number}): Promise<string>;');
  write(commonJSDeclarations, typedRecordDeclarations);
  const typedRecordSource = recordSource
    .replace('route.request().url();', 'const req = route.request(); req.url();')
    .replace('async function run() {', 'const readPage = page => page.evaluate(() => "label");\nasync function run() {')
    .replace(recordClicks, `${recordClicks} await page.getByRole("textbox").inputValue(); consume(await readPage(page));`);
  const typedRecordTargets = source => recordTargets(source, undefined, typedRecordDeclarations);
  assert.deepEqual(typedRecordTargets(typedRecordSource),
    [['button.click()', 'click'], ['page.locator("button")', 'locator']]);
  const escapedReadPage = typedRecordSource.replace('consume(await readPage(page));',
    'const escaped = readPage; consume(await readPage(page));');
  assert.notEqual(escapedReadPage, typedRecordSource);
  assert.deepEqual(typedRecordTargets(escapedReadPage), []);
  assert.deepEqual(typedRecordTargets(typedRecordSource.replace('.inputValue()', '.inputValue({timeout: 10})')), []);
  const locatorReturnDeclarations = typedRecordDeclarations.replace('interface Locator {',
    'interface Locator { count(): Promise<number>; focus(): Promise<void>; nth(index: number): Locator;');
  const locatorReturnRecord = typedRecordSource
    .replace('async function run() {', 'const rows = page => page.locator(".rows");\nasync function run() {')
    .replace(recordClicks, `${recordClicks} consume(await rows(page).count()); const second = rows(page).nth(1); await second.focus();`);
  write(commonJSDeclarations, locatorReturnDeclarations);
  const locatorReturnTargets = source => recordTargets(source, undefined, locatorReturnDeclarations,
    ['button.click()', 'page.locator(".rows")', 'page.locator("button")', 'rows(page).count()', 'rows(page).nth(1)', 'second.focus()']);
  assert.deepEqual(locatorReturnTargets(locatorReturnRecord), [
    ['button.click()', 'click'],
    ['page.locator(".rows")', 'locator'],
    ['page.locator("button")', 'locator'],
    ['rows(page).count()', 'count'],
    ['rows(page).nth(1)', 'nth'],
    ['second.focus()', 'focus'],
  ]);
  assert.deepEqual(locatorReturnTargets(locatorReturnRecord.replace('await second.focus();', 'consume(second);')), []);
  const directPageDeclarations = recordDeclarations.replace('evaluate<T>(callback: () => T): Promise<T>;',
    'evaluate<T, Data = undefined>(callback: (arg: Data) => T, arg?: Data): Promise<T>;');
  write(commonJSDeclarations, directPageDeclarations);
  const directPageSource = recordSource
    .replace('route.request().url();', 'const request = route.request(); request.url();')
    .replace('async function open() {', 'const open = async () => {')
    .replace('  const errors = [], posts = [];\n', '')
    .replace('return {page, errors, posts};\n}', 'return page;\n};')
    .replace('async function run() {', [
      'const readPage = (page, label) => page.evaluate(value => value.length, label);',
      'async function run() {',
    ].join('\n'))
    .replace('const {page, errors, posts} = await open();', 'const page = await open();')
    .replace('await page.evaluate(() => { const i = 0; return ["label"][i]; });',
      'await readPage(page, "label"); await page.context().close();');
  const directPageTargets = source => recordTargets(source, undefined, directPageDeclarations);
  assert.deepEqual(directPageTargets(directPageSource),
    [['button.click()', 'click'], ['page.locator("button")', 'locator']]);
  for (const source of [
    directPageSource.replace('await page.context().close();', 'const context = page.context(); await context.close();'),
    directPageSource.replace('await page.context().close();', 'consume(await page.context().close());'),
    directPageSource.replace('await readPage(page, "label");', 'await readPage(page, getLabel());'),
    directPageSource.replace('await readPage(page, "label");',
      'const label = /** @type {string} */ (getLabel()); await readPage(page, label);'),
  ]) {
    assert.notEqual(source, directPageSource);
    assert.deepEqual(directPageTargets(source), [], source);
  }
  write(commonJSDeclarations, recordDeclarations);
  const nodeTypes = path.join(root, 'commonjs/node_modules/@types/node');
  const nodeIndex = path.join(nodeTypes, 'index.d.ts');
  const requireType = fs.readFileSync(nodeIndex, 'utf8');
  write(nodeIndex, '/// <reference path="./test.d.ts" />\n' + requireType);
  write(path.join(nodeTypes, 'test.d.ts'), [
    'declare module "node:test" {',
    '  interface TestContext { after(callback: () => Promise<void>): void; test: typeof test; }',
    '  export function test(name: string, callback: (context: TestContext) => Promise<void>): void;',
    '}',
  ].join('\n'));
  const literalLocatorSource = [
    'const {test} = require("node:test");',
    'const {chromium} = require("playwright-core");',
    'const account = "account";',
    'function serve() { return async route => { await route.fulfill("ok"); }; }',
    'const launch = async context => {',
    '  const browser = await chromium.launch();',
    '  context.after(() => browser.close());',
    '  return browser;',
    '};',
    'test("row", async t => {',
    '  const browser = await launch(t);',
    '  const page = await (await browser.newContext()).newPage();',
    '  await page.route("**/*", serve());',
    '  const row = id => page.locator(`[data-id="${id}"]`);',
    '  await row(account).locator(".button").click();',
    '  const button = row(account).locator(".selected");',
    '  await button.click();',
    '  await page.context().close();',
    '});',
    'test("sibling", async t => {',
    '  const browser = await launch(t);',
    '  const context = await browser.newContext();',
    '  const open = async label => {',
    '    const page = await context.newPage();',
    '    await page.route("**/*", serve());',
    '    return page;',
    '  };',
    '  const page = await open("sibling");',
    '  await page.locator(".sibling").click();',
    '  await context.close();',
    '});',
    'unknown();\n'.repeat(25),
  ].join('\n');
  const literalLocatorCalls = [
    ['button.click()', 'click'],
    ['row(account).locator(".button")', 'locator'],
    ['row(account).locator(".button").click()', 'click'],
    ['row(account).locator(".selected")', 'locator'],
  ];
  const siblingPageSource = literalLocatorSource.replace('await page.locator(".sibling").click();', [
    'await page.locator(".sibling").click();',
    '  await page.waitForFunction(label => label.length > 0, account);',
  ].join('\n'));
  const siblingPageDeclarations = recordDeclarations.replace('export interface Page {',
    'export interface Page { waitForFunction<T>(fn: (value: T) => boolean, value: T): Promise<unknown>;');
  const siblingPageCalls = [
    ['page.locator(".sibling")', 'locator'],
    ['page.locator(".sibling").click()', 'click'],
    ['page.waitForFunction(label => label.length > 0, account)', 'waitForFunction'],
  ];
  const siblingPageTargets = source => recordTargets(source, undefined, siblingPageDeclarations,
    siblingPageCalls.map(([call]) => call));
  write(commonJSDeclarations, siblingPageDeclarations);
  assert.deepEqual(siblingPageTargets(siblingPageSource), siblingPageCalls);
  for (const source of [
    siblingPageSource.replace('  await page.waitForFunction', '  const handle = await page.waitForFunction'),
    siblingPageSource.replace('label.length > 0, account', 'label.length > 0, unknown()'),
    siblingPageSource.replace('  await context.close();', '  consume(page); await context.close();'),
  ]) {
    assert.notEqual(source, siblingPageSource);
    assert.deepEqual(siblingPageTargets(source), [], source);
  }
  write(commonJSDeclarations, recordDeclarations);
  const literalLocatorTargets = source => recordTargets(source, undefined, recordDeclarations,
    literalLocatorCalls.map(([call]) => call));
  assert.deepEqual(literalLocatorTargets(literalLocatorSource), literalLocatorCalls);
  for (const source of [
    literalLocatorSource.replace('const account = "account";', 'const account = /** @type {string} */ (unknown());'),
    literalLocatorSource.replace('await button.click();', 'consume(button); await button.click();'),
    literalLocatorSource.replace('const browser = await launch(t);', 'consume(t); const browser = await launch(t);'),
    literalLocatorSource.replace('test("row", async t => {',
      'test("row", async (/** @type {{after(fn: () => void): void}} */ t) => {'),
    literalLocatorSource.replace('  const browser = await launch(t);',
      '  switch (0) {\n  case 0:\n  const browser = await launch(t);')
      .replace('  await page.context().close();', '  await page.context().close();\n  }'),
    literalLocatorSource.replace('const context = await browser.newContext();',
      'consume(browser); const context = await browser.newContext();'),
    literalLocatorSource.replace('const context = await browser.newContext();', [
      '  const fake = /** @type {import("playwright-core").Page} */ (/** @type {any} */ (unknown()));',
      '  await fake.route("**/*", serve());',
      '  const context = await browser.newContext();',
    ].join('\n')),
    literalLocatorSource.replace('const open = async label => {',
      'const leak = await context.newPage(); consume(leak);\n  const open = async label => {'),
  ]) {
    assert.notEqual(source, literalLocatorSource);
    assert.deepEqual(literalLocatorTargets(source), [], source);
  }
  const screenshotDeclarations = recordDeclarations
    .replace('interface Locator {', 'interface Locator { hover(): Promise<void>;')
    .replace('export interface Page {', 'export interface Page { screenshot(options: {path: string}): Promise<void>;');
  write(commonJSDeclarations, screenshotDeclarations);
  const screenshotSource = [
    'const {test} = require("node:test");',
    'const {chromium} = require("playwright-core");',
    'function serve() { return async route => { await route.fulfill("ok"); }; }',
    'test("screenshot", async t => {',
    '  const browser = await chromium.launch();',
    '  const pages = [];',
    '  t.after(async () => {',
    '    for (const [name, p] of pages) await p.screenshot({path: name});',
    '    await browser.close();',
    '  });',
    '  const open = async name => {',
    '    const page = await (await browser.newContext()).newPage();',
    '    pages.push([name, page]);',
    '    await page.route("**/*", serve());',
    '    return page;',
    '  };',
    '  const page = await open("button");',
    `  ${recordClicks}`,
    '});',
    'unknown();\n'.repeat(25),
  ].join('\n');
  const screenshotTargets = source => recordTargets(source, undefined, screenshotDeclarations);
  assert.deepEqual(screenshotTargets(screenshotSource),
    [['button.click()', 'click'], ['page.locator("button")', 'locator']]);
  for (const source of [
    screenshotSource.replace('return page;', 'if (name) return undefined; return page;'),
    screenshotSource.replace('    for (const', '    const saved = pages;\n    for (const'),
    screenshotSource.replace('path: name', 'path: name, source: p'),
    screenshotSource.replace('  t.after', '  const context = t;\n  context.after'),
    screenshotSource.replace('  const page = await open', '  const value = names[key];\n  const page = await open'),
    screenshotSource.replace('await button.click();', 'await button.hover();'),
  ]) assert.deepEqual(screenshotTargets(source), [], source);
  const panelDeclarations = screenshotDeclarations.replace('locator(selector: string): Locator;\n  route',
    'locator(selector: string, options?: {hasText?: string}): Locator;\n  route');
  write(commonJSDeclarations, panelDeclarations);
  const panelSource = screenshotSource
    .replace('for (const [name, p] of pages) await p.screenshot({path: name});',
      'for (const [i, p] of pages.entries()) await p.screenshot({path: `${i}.png`});')
    .replace('pages.push([name, page]);', 'pages.push(page);')
    .replace(`  const page = await open("button");\n  ${recordClicks}`, [
      '  await t.test("panel", async () => {',
      '    const page = await open("button");',
      '    const chip = label => page.locator("button", {hasText: label});',
      '    await chip("save").click();',
      '  });',
    ].join('\n'));
  const panelCalls = [['chip("save").click()', 'click'], ['page.locator("button", {hasText: label})', 'locator']];
  const panelTargets = source => recordTargets(source, undefined, panelDeclarations, panelCalls.map(([call]) => call));
  assert.deepEqual(panelTargets(panelSource), panelCalls);
  const escapedChip = panelSource.replace('    await chip("save").click();',
    '    const escaped = chip;\n    await chip("save").click();');
  assert.notEqual(escapedChip, panelSource);
  assert.deepEqual(panelTargets(escapedChip), []);
  const hasLocatorDeclarations = recordDeclarations
    .replace('filter(options: {hasText: string})', 'filter(options: {hasText?: string; has?: Locator})')
    .replace('interface Locator {',
      'interface Locator { evaluate<T>(callback: (element: {textContent: string}) => T): Promise<T>;')
    .replace('locator(selector: string): Locator;\n  route',
      'locator(selector: string, options?: {hasText?: string}): Locator;\n  route');
  write(commonJSDeclarations, hasLocatorDeclarations);
  const hasLocatorCall = 'row("save").evaluate(element => element.textContent)';
  const innerLocator = 'has: page.locator(".name", {hasText: name})';
  const hasLocatorSource = [
    'const {chromium} = require("playwright-core");',
    'async function run() {',
    '  const browser = await chromium.launch();',
    '  const context = await browser.newContext();',
    '  const page = await context.newPage();',
    '  const view = page.locator("#view");',
    `  const row = name => view.locator(".row").filter({${innerLocator}});`,
    `  await ${hasLocatorCall};`,
    '}',
    'unknown();\n'.repeat(25),
  ].join('\n');
  const hasLocatorTargets = source => recordTargets(source, undefined, hasLocatorDeclarations, [hasLocatorCall]);
  assert.deepEqual(hasLocatorTargets(hasLocatorSource), [[hasLocatorCall, 'evaluate']]);
  const otherPageLocator = hasLocatorSource
    .replace('  const view =', '  const otherPage = await context.newPage();\n  const view =')
    .replace(innerLocator, innerLocator.replace('page.locator', 'otherPage.locator'));
  assert.deepEqual(hasLocatorTargets(otherPageLocator), []);
  write(nodeIndex, requireType);
  write(commonJSDeclarations, recordDeclarations);
  const locatorHelperDeclarations = recordDeclarations
    .replace('export interface Page {', 'export interface Page { keyboard: Keyboard;')
    .replace('interface Locator {', 'interface Locator { getByRole(role: string): Locator;' +
      ' hover(): Promise<void>; count(): Promise<number>;') +
    '\ninterface Keyboard { press(key: string, options?: {delay: number}): Promise<void>; }';
  write(commonJSDeclarations, locatorHelperDeclarations);
  const hoverHelper = 'const more = async row => { await row.hover(); ' +
    'if (await row.locator(".more").count()) await row.locator(".more").click(); };';
  const locatorHelperRecord = recordSource
    .replace('route.request().url();', 'const req = route.request(); req.url();')
    .replace('async function run() {', `${hoverHelper}\nasync function run() {`)
    .replace('await button.click();', 'await more(button); await more(page.locator(".other")); ' +
      'await button.getByRole("button").click(); await button.click(); await page.keyboard.press("Escape");');
  const locatorHelperTargets = source => recordTargets(source, undefined, locatorHelperDeclarations);
  assert.deepEqual(locatorHelperTargets(locatorHelperRecord),
    [['button.click()', 'click'], ['page.locator("button")', 'locator']]);
  for (const source of [
    locatorHelperRecord.replace(hoverHelper, `${hoverHelper}\nconst escaped = more;`),
    locatorHelperRecord.replace('await more(button);', 'await more({}); await more(button);'),
    locatorHelperRecord.replace('await row.locator(".more").click()', 'await row.locator(".different").click()'),
    locatorHelperRecord.replace('page.keyboard.press("Escape")', 'page.keyboard.press("Escape", {delay: 10})'),
  ]) {
    assert.notEqual(source, locatorHelperRecord);
    assert.deepEqual(locatorHelperTargets(source), [], source);
  }
  write(commonJSDeclarations, recordDeclarations);
  const translatedRecord = recordSource
    .replace('function serve()', 'const words = {en: {global: "A"}, zh: {global: "B"}};\nfunction serve()')
    .replace('route.request().url();', 'const req = route.request(); req.url();')
    .replace('const errors = [], posts = [];', 'const errors = [];')
    .replaceAll('{page, errors, posts}', '{page, errors}')
    .replace('async function run() {', 'for (const lang of ["en", "zh"]) {\nconst w = words[lang];\nasync function run() {')
    .replace(recordClicks, `${recordClicks} consume(w.global);`)
    .replace('unknown();', '}\nunknown();');
  assert.deepEqual(recordTargets(translatedRecord), [['button.click()', 'click'], ['page.locator("button")', 'locator']]);
  for (const source of [
    translatedRecord.replace('const w = words[lang];', 'const w = words[lang]; const alias = w; alias.global = replacement;'),
    translatedRecord.replace('const w = words[lang];', 'const w = words[lang]; consume(w);'),
    translatedRecord.replace('for (const lang', 'const alias = {words}; alias.words.en = replacement;\nfor (const lang'),
    translatedRecord.replace('global: "A"', 'get global() { return replacement; }'),
    translatedRecord.replace('global: "A"', 'global: "A", global: "B"'),
    translatedRecord + '\nconst registry = {global() { return replacement; }};',
    translatedRecord + '\nconst fake = /** @type {import("playwright-core").Page} */ ' +
      '(/** @type {any} */ ({evaluate: fn => fn()})); fake.evaluate(() => unknown[key]);',
  ]) assert.deepEqual(recordTargets(source), [], source);
  const relativeDeclarations = recordDeclarations.replace('interface Locator {',
    'interface Locator { and(other: Locator): Locator; waitFor(): Promise<void>;');
  write(commonJSDeclarations, relativeDeclarations);
  const relativeRecord = 'const {reveal} = require("./hook.cjs");\n' + recordSource
    .replace('const errors = [], posts = [];', 'const errors = [];')
    .replaceAll('{page, errors, posts}', '{page, errors}')
    .replace(recordClicks, 'const button = page.locator("button").and(page.locator(".active")); ' +
      'await reveal(page, button); await button.click();');
  const revealSource = 'async function reveal(page, locator) { await locator.waitFor(); }\n' +
    'module.exports = {reveal};\n';
  const relativeTargets = source => recordTargets(source, [hook], relativeDeclarations);
  write(path.join(root, hook), revealSource);
  assert.deepEqual(relativeTargets(relativeRecord), [['button.click()', 'click'], ['page.locator("button")', 'locator']]);
  assert.deepEqual(relativeTargets(relativeRecord.replace('const button =', 'unknown.and = consume; const button =')), []);
  write(path.join(root, hook), revealSource.replace('{reveal}', '{get reveal() { return reveal; }}'));
  assert.deepEqual(relativeTargets(relativeRecord), []);
  write(commonJSDeclarations, browserParameterDeclarations);
  for (const source of [
    browserParameter + '\nmodule.exports = {run};',
    browserParameter.replace('await run(browser);', 'await run(fakeBrowser);'),
    browserParameter.replace('await run(browser);', 'await run(...[browser]);'),
    browserParameter.replace('await run(browser);', 'const alias = run; await alias(browser);'),
    browserParameter.replace('const context =', 'arguments[0].newContext = consume; const context ='),
    browserParameter.replace('await browser.close();', 'consume(browser); await browser.close();'),
    browserParameter.replace('await browser.close();', 'const p = Object.getPrototypeOf(browser); p.newContext = consume;'),
    browserParameter.replace('const context =', 'unknown.newContext = consume; const context ='),
    browserParameter.replace('const locator =', 'unknown.locator = consume; const locator ='),
    browserParameter.replace('await page.context().close();', 'consume(page.context());'),
    browserParameter.replace('locator.locator(".label").click();', 'consume(locator);'),
    browserParameter.replace('return {ok: true};', 'return {page};'),
    browserParameter + '\neval("consume(run)");',
  ]) assert.equal(collectFactory(source, true).fulfills.length, 0, source);
  const pageRecord = [
    'const path = require("node:path");',
    'const {chromium, webkit} = require("playwright-core");',
    'function serve() { return route => route.fulfill("admitted"); }',
    'async function open(engine) {',
    '  const browser = await (engine === "webkit" ? webkit.launch() : chromium.launch());',
    '  const page = await (await browser.newContext()).newPage();',
    '  await page.route("/", serve());',
    '  const errors = [];',
    '  return {page, errors};',
    '}',
    'async function test() {',
    '  const {page, errors} = await open("chromium");',
    '  const button = page.locator("button");',
    '  await button.locator(".label").click();',
    '}',
    'unknown();\n'.repeat(25),
  ].join('\n');
  for (const source of [
    pageRecord,
    pageRecord.replace('async function open(engine) {', 'const open = async (engine) => {'),
  ]) {
    const result = collectFactory(source, true);
    assert.deepEqual(result.fulfills.map(site => source.slice(site.start, site.end)), ['route.fulfill("admitted")']);
    assert.equal(result.rows.symbols[result.fulfills[0].target_symbol - 1].declaration.sha256,
      hash(browserParameterDeclarations));
  }
  assert.equal(collectFactory(pageRecord).fulfills.length, 0);
  for (const source of [
    pageRecord.replace('const {page, errors} = await open', 'const record = await open'),
    pageRecord.replace('const {page, errors}', 'const {page, ...rest}'),
    pageRecord.replace('const {page, errors}', 'const {page = replacement, errors}'),
    pageRecord.replace('return {page, errors}', 'return {page, ...extra, errors}'),
    pageRecord.replace('return {page, errors}', 'return {page: page, errors}'),
    pageRecord.replace('const errors = [];', 'const errors = globalErrors;'),
    pageRecord + '\nconst alias = open;',
    pageRecord + '\nmodule.exports = {open};',
    pageRecord.replace('const errors = [];', 'const errors = []; consume(arguments.callee);'),
    pageRecord.replace('const errors = [];', 'const errors = []; observe();') +
      '\nfunction observe() { consume(observe["caller"]); }',
    pageRecord.replace('const button =', 'page = replacement; const button ='),
    pageRecord.replace('const button =', 'consume(page); const button ='),
    pageRecord.replace('await button.locator(".label").click();', 'consume(button);'),
    pageRecord.replace('await button.locator(".label").click();', 'return page;'),
    pageRecord.replace('webkit.launch()', 'replacement.launch()'),
    pageRecord.replace('return {page, errors};', 'if (engine) return replacement; return {page, errors};'),
    pageRecord.replace('return {page, errors};', 'errors.push(page); return {page, errors};'),
    pageRecord.replace('await page.route', 'page.route = replacement; await page.route'),
    pageRecord.replace('= await open(', '= open('),
    pageRecord.replace('= await open(', '= await open?.('),
    pageRecord.replace('const button =', 'consume(page.context()); const button ='),
    pageRecord + '\nObject.setPrototypeOf(target, replacement);',
    pageRecord + '\nconst proto = ({}).constructor["proto" + "type"]; proto.then = replacement;',
    pageRecord + '\nconst target = getPrototypeAlias(); target.then = replacement;',
    pageRecord + '\nrequire("./effects.cjs");',
    pageRecord + '\nconst load = require; load("./effects.cjs");',
    pageRecord + '\nimport("./effects.cjs");',
  ]) assert.equal(collectFactory(source, true).fulfills.length, 0, source);
  write(commonJSDeclarations, browserParameterDeclarations.replace('export interface Page {',
    'export interface Page { addInitScript(script: () => void): Promise<void>;' +
    'on(event: "pageerror", listener: (error: Error) => void): this;'));
  const isolatedInitScript = browserParameter.replace('function serve()',
    'const script = () => { Element.prototype.someMember = () => {}; };\nfunction serve()')
    .replace('  await page.route', '  await page.addInitScript(script);\n  await page.route');
  assert.equal(collectFactory(isolatedInitScript, true).fulfills.length, 1);
  for (const source of [
    isolatedInitScript + '\nscript();',
    isolatedInitScript + '\nconst alias = script; alias();',
    isolatedInitScript + '\nmodule.exports = { script };',
    isolatedInitScript + '\nscript.toString = () => "fake";',
    isolatedInitScript + '\nother.addInitScript = replacement;',
    isolatedInitScript.replace('  await page.route',
      '  const escaped = page.on("pageerror", () => {}); consume(escaped);\n  await page.route'),
    isolatedInitScript.replace('  await page.route',
      '  page.on("pageerror", function () { consume(this); });\n  await page.route'),
    isolatedInitScript + '\n({fn: other.newContext} = replacements);',
    isolatedInitScript + '\nObject.defineProperty(other, "newContext", {});',
    isolatedInitScript.replace('page.addInitScript(script)', 'page.addInitScript(...[script])'),
    isolatedInitScript.replace('page.addInitScript(script)', 'page?.addInitScript(script)'),
    isolatedInitScript.replace('page.addInitScript(script)', 'fake.addInitScript(script)'),
    isolatedInitScript.replace('const script', 'let script'),
    isolatedInitScript.replace('() => { Element', '(arg) => { Element'),
  ]) assert.equal(collectFactory(source, true).fulfills.length, 0, source);

  write(commonJSDeclarations, playwrightDecl);
  fs.unlinkSync(runtimeEntry);
  assert.equal(collectFactory(factorySource).fulfills.length, 0);
  write(runtimeEntry, runtimeText);
  const wrapper = path.join(root, 'commonjs/node_modules/playwright');
  write(path.join(wrapper, 'package.json'), JSON.stringify({name: 'playwright',
    exports: {'.': {types: './index.d.ts', require: './index.cjs'}}}));
  write(path.join(wrapper, 'index.d.ts'), 'export * from "playwright-core";\n');
  const wrapperEntry = path.join(wrapper, 'index.cjs');
  const wrappedSource = factorySource.replace('require("playwright-core")', 'require("playwright")');
  write(wrapperEntry, '/* re-export */ module.exports = require("playwright-core");\n');
  assert.equal(collectFactory(wrappedSource).fulfills.length, 1);
  write(commonJSDeclarations, withContextClose(playwrightDecl));
  const wrappedCleanup = routeFactorySource(cleanup).replace('require("playwright-core")', 'require("playwright")');
  assert.equal(collectFactory(wrappedCleanup, true).fulfills.length, 1);
  write(wrapperEntry, runtimeText);
  assert.equal(collectFactory(wrappedSource).fulfills.length, 0);
  assert.equal(collectFactory(wrappedCleanup, true).fulfills.length, 0);
  const tupleDeclarations = playwrightDecl + [
    'export interface BrowserType { launch(): Promise<Browser>; }',
    'interface Browser { newContext(): Promise<BrowserContext>; }',
    'export const chromium: BrowserType;',
    'export const webkit: BrowserType;',
  ].join('\n');
  write(commonJSDeclarations, tupleDeclarations);
  const tupleSource = (extra = '', firstEngine = 'chromium') => [
    'const {chromium, webkit} = require("playwright-core");',
    'function serve() { return route => route.fulfill("two engines"); }',
    extra,
    `for (const [name, engine] of [["chromium", ${firstEngine}], ["webkit", webkit]]) {`,
    '  (async () => {',
    '    const browser = await engine.launch();',
    '    const page = (await browser.newContext()).newPage();',
    '    page.route("/", serve());',
    '  })();',
    '}',
    'unknown();\n'.repeat(18),
  ].join('\n');
  const tuple = collectFactory(tupleSource());
  assert.equal(tuple.fulfills.length, 1);
  assert.equal(tuple.rows.symbols[tuple.fulfills[0].target_symbol - 1].declaration.sha256, hash(tupleDeclarations));
  assert.equal(collectFactory(tupleSource('consume(chromium);')).fulfills.length, 0);
  assert.equal(collectFactory(tupleSource('Array.prototype[Symbol.iterator] = replacement;')).fulfills.length, 0);
  assert.equal(collectFactory(tupleSource('', 'fakeBrowser')).fulfills.length, 0);
  assert.equal(collectFactory(tupleSource().replace('const browser =', 'engine.launch = replacement;\nconst browser ='))
    .fulfills.length, 0);
  write(commonJSDeclarations, playwrightDecl);
  try {
    Buffer.byteLength = function(value, ...args) {
      if (typeof value === 'string' && value.startsWith('{"schema":3,') &&
          value.includes(`"raw_sites":${factoryResult.facts.counts.raw_sites}`))
        return 32 * 1024 * 1024;
      return byteLength.call(this, value, ...args);
    };
    const smaller = collectFactory(factorySource);
    assert.deepEqual(smaller.fulfills, []);
    assert.deepEqual(smaller.rows.sites, factoryResult.rows.sites.filter(site =>
      !factoryResult.fulfills.includes(site)));
    assert(smaller.rows.sites.some(site => factorySource.slice(site.start, site.end) ===
      'require("playwright-core")'));
  } finally {
    Buffer.byteLength = byteLength;
  }

  try {
    Buffer.byteLength = function(value, ...args) {
      if (typeof value === 'string' && value.startsWith('{"schema":3,') &&
          /"counts":\{"types":[1-9]/.test(value)) return 32 * 1024 * 1024;
      return byteLength.call(this, value, ...args);
    };
    const targetsOnly = collectRoute(routedSource);
    assert.equal(targetsOnly.rows.types.length, 0);
    assert.deepEqual(targetsOnly.rows.symbols, routed.rows.symbols);
    assert.deepEqual(targetsOnly.facts.coverage, routed.facts.coverage);
    assert.deepEqual([...targetsOnly.calls.keys()], [...routed.calls.keys()]);
    assert.equal(targetsOnly.calls.get(routedCall).proof.target.status, 'available');
    assert.equal(targetsOnly.calls.get(routedCall).proof.types.status, 'unavailable');
  } finally {
    Buffer.byteLength = byteLength;
  }

  module.exports = {...ts, createProgram(...args) {
    const program = ts.createProgram(...args);
    program.getTypeChecker().getContextualType = () => undefined;
    return program;
  }};
  try {
    const missing = collectRoute(routedSource).calls.get(routedCall);
    assert.equal(missing.proof.target.status, 'available');
    assert.equal(missing.proof.types.reason, 'proof_not_demanded');
    assert.deepEqual(missing.contextual_params, []);
  } finally {
    module.exports = ts;
  }
  const overwritten = routedSource.replace(`${routedCall};`,
    `page["route"] = async () => {};\n${routedCall};`);
  assert(!collectRoute(overwritten).calls.has(routedCall));

  write(path.join(root, 'main.ts'), mainText);
  discover();

  const directory = path.join(temporary, 'worker-index');
  const worker = spawnSync(process.execPath, [path.join(import.meta.dirname, 'main.mjs'),
    '--root', root, '--manifest', manifest, '--typescript', tool,
    '--profile', 'proof_index_v1', '--chunk-index-dir', directory], {encoding: 'utf8',
    timeout: 35000});
  assert.equal(worker.status, 0, worker.stderr);
  const result = JSON.parse(worker.stdout);
  assert.equal(result.status, 'partial', result.message);
  assert.equal(result.diagnostics.length, diagnostic.facts.diagnostics.length);
  assert.equal(hash(fs.readFileSync(path.join(directory, 'facts.jsonl'))), result.ledger.sha256,
    'Worker parent must retain an accepted partial ledger');

  const deferredRoot = path.join(temporary, 'deferred');
  const deferredFile = 'deferred.cjs';
  write(path.join(deferredRoot, 'jsconfig.json'), JSON.stringify({compilerOptions: {
    target: 'ES2022', module: 'NodeNext', allowJs: true, checkJs: false, lib: ['ES2022'], types: ['node'],
  }, files: [deferredFile]}));
  write(path.join(deferredRoot, 'node_modules/@types/node/package.json'),
    JSON.stringify({name: '@types/node', types: 'timers.d.ts'}));
  const timerTypes = path.join(deferredRoot, 'node_modules/@types/node/timers.d.ts');
  const timerDeclaration = 'declare function setTimeout(fn: () => void, delay: number): unknown;\n';
  write(timerTypes, timerDeclaration);
  const deferredRows = source => {
    write(path.join(deferredRoot, deferredFile), source);
    write(manifest, JSON.stringify({files: [{path: deferredFile, sha256: hash(source)}]}));
    const {facts, rows, directory} = collect({root: deferredRoot, maxSites: 2});
    assert.equal(facts.status, 'partial', facts.message);
    const deferred = rows.sites.flatMap(site => site.proof.lexical?.deferred ?? []);
    if (nativeRunner && deferred[0]?.kind === 'timer') {
      const index = path.join(directory, 'index.json');
      fs.appendFileSync(timerTypes, '\n');
      try {
        const stale = spawnSync(nativeRunner, ['__cbm_ts_type_rows_probe', 'proof', facts.root, index, directory],
          {encoding: 'utf8', timeout: 30000});
        assert.equal(stale.status, 73, stale.stderr + stale.stdout);
        assert.match(stale.stderr, /TypeScript dependency changed/);
      } finally { write(timerTypes, timerDeclaration); }
    }
    return deferred;
  };
  const deferredTimer = 'function test(){const local=()=>0;setTimeout(() => local(), 0);marker();}';
  const deferredPromise = 'function test(){const local=()=>0;new Promise(done => done()).then(() => local());}';
  assert.deepEqual(deferredRows(deferredTimer).map(row => row.kind), ['timer']);
  assert.deepEqual(deferredRows(deferredPromise).map(row => row.kind), ['promise']);
  for (const source of [
    deferredTimer.replace('setTimeout(', 'const setTimeout = unknown; setTimeout('),
    deferredTimer.replace('setTimeout(', 'globalThis.setTimeout = unknown; setTimeout('),
    deferredTimer.replace('setTimeout(', 'setTimeout = unknown; setTimeout('),
    deferredTimer.replace('const local=()=>0;', '').replace('marker();', 'const local=()=>0; marker();'),
    deferredPromise.replace('new Promise(', 'Promise.prototype.then = unknown; new Promise('),
    deferredPromise.replace('new Promise(', 'Reflect.set(Promise.prototype, "then", unknown); new Promise('),
    deferredPromise.replace('new Promise(done => done()).then', 'page.evaluate'),
    deferredPromise.replace('new Promise(done => done()).then', 'external.then'),
  ]) assert.deepEqual(deferredRows(source), [], source);

  const browserHost = path.join(temporary, 'browser-host');
  const browserHostSource = 'export async function load() { ' +
    'const response = await fetch("/local"); return response.json(); }';
  const browserHostConfig = lib => JSON.stringify({compilerOptions: {
    target: 'ES2022', lib, types: [], allowJs: true, noEmit: true},
    include: ['client.js']});
  function collectBrowserHost(source, lib, maxSites = 1) {
    write(path.join(browserHost, 'jsconfig.json'), browserHostConfig(lib));
    write(path.join(browserHost, 'client.js'), source);
    write(manifest, JSON.stringify({files: [{path: 'client.js', sha256: hash(source)}]}));
    const result = collect({root: browserHost, maxSites});
    assert.equal(result.facts.status, 'partial', result.facts.message);
    return result;
  }
  const domLib = ['ES2022', 'DOM'];
  const domProof = collectBrowserHost(browserHostSource, domLib);
  assert.equal(domProof.rows.sites.length, 1);
  const [jsonCall] = domProof.rows.sites;
  const jsonStart = browserHostSource.indexOf('response.json()');
  assert.equal(jsonCall.start, jsonStart);
  assert.equal(jsonCall.end, jsonStart + 'response.json()'.length);
  assert.equal(jsonCall.dispatch, 'external');
  assert.equal(jsonCall.proof.target.reason, 'checker_context');
  assert.equal(jsonCall.proof.types.reason, 'proof_not_demanded');
  assert.equal(jsonCall.receiver + jsonCall.type + jsonCall.signature, 0);
  const jsonMethod = domProof.rows.symbols.find(symbol => symbol.id === jsonCall.target_symbol);
  assert.equal(jsonMethod.kind, 'MethodSignature');
  assert.equal(jsonMethod.name, 'json');
  assert.equal(jsonMethod.declaration.external, true);
  assert.equal(path.basename(jsonMethod.declaration.path), 'lib.dom.d.ts');
  const hostNegatives = [
    [browserHostSource, ['ES2022']],
    [browserHostSource.replace('const response',
      'const fetch = () => Promise.resolve(new Response()); const response'), domLib],
    [browserHostSource + '\nwindow.fetch = () => Promise.resolve(new Response());', domLib],
    [browserHostSource + '\nResponse.prototype.json = () => Promise.resolve(null);', domLib],
    [browserHostSource + '\nObject.defineProperty(Response.prototype, "json", {value: async () => null});', domLib],
  ];
  for (const [source, lib] of hostNegatives) {
    const {rows} = collectBrowserHost(source, lib);
    assert(!rows.sites.some(site =>
      source.slice(site.callee_start, site.callee_end) === 'response.json'), source);
  }
  for (const [source, dispatch] of [
    [browserHostSource, 'external'],
    [browserHostSource + '\nglobalThis.fetch = async () => new Response("replaced");', 'dynamic'],
    ['export async function load({fetchImpl = fetch} = {}) {' +
      ' const response = await fetchImpl("/local"); return response.json(); }', 'dynamic'],
    [browserHostSource + '\nResponse.prototype.json = () => Promise.resolve(null);', 'dynamic'],
    [browserHostSource + '\nObject.defineProperty(Response.prototype, "json", {value: async () => null});', 'dynamic'],
    [browserHostSource + '\nObject.defineProperty(Object.getPrototypeOf(new Response()), "json", {value: async () => null});', 'dynamic'],
    [browserHostSource + '\nReflect.defineProperty(Reflect.getPrototypeOf(new Response()), "json", {value: async () => null});', 'dynamic'],
    [browserHostSource + '\nReflect.defineProperty(Response.prototype, "json", {value: async () => null});', 'dynamic'],
    [browserHostSource + '\nconst wrapper = {defineProperty() {}}; wrapper.defineProperty(Response.prototype, "json", {});', 'external'],
    [browserHostSource.replace('return response.json()',
      'const alias = response; alias.json = async () => null; return response.json()'), 'dynamic'],
  ]) {
    const {rows} = collectBrowserHost(source, domLib, 100);
    const site = rows.sites.find(site => source.slice(site.start, site.end) === 'response.json()');
    assert.equal(site?.dispatch, dispatch, source);
  }
  const thenSource = 'export function load() { ' +
    'return fetch("/local").then(response => response.ok ? response.json() : null); }';
  const thenProof = collectBrowserHost(thenSource, domLib);
  assert.equal(thenProof.rows.sites.length, 1);
  const [thenJSON] = thenProof.rows.sites;
  assert.equal(thenSource.slice(thenJSON.start, thenJSON.end), 'response.json()');
  assert.equal(thenJSON.dispatch, 'external');
  assert.equal(thenJSON.proof.target.reason, 'checker_context');
  assert.equal(thenJSON.proof.types.reason, 'proof_not_demanded');
  assert.equal(thenJSON.type + thenJSON.signature + thenJSON.receiver, 0);
  for (const source of [
    thenSource.replace('.then(response', '?.then(response'),
    thenSource.replace('.then(response', '.then?.(response'),
    thenSource.replace('.then(response', '.then(null, response'),
    thenSource.replace('.then(response', '.then((_ignored, response)'),
    thenSource.replace('response =>', '(response = new Response()) =>'),
    thenSource.replace('response => response.ok ?', 'response => (Object(response), response.ok) ?'),
    thenSource.replace('response => response.ok ?', 'response => (response = new Response(), response.ok) ?'),
    thenSource.replace('fetch("/local").then(response => response.ok ? response.json() : null)',
      'fetch("/local").then(handle)')
      + '\nconst handle = response => response.json();',
    thenSource + '\nPromise.prototype.then = () => Promise.resolve(null);',
    thenSource + '\nwindow.fetch = () => Promise.resolve(new Response());',
  ]) {
    const {rows} = collectBrowserHost(source, domLib);
    assert(!rows.sites.some(site =>
      source.slice(site.callee_start, site.callee_end) === 'response.json'), source);
  }
  const otherEntry = 'import "../client.js";';
  write(path.join(browserHost, 'client.js'), thenSource);
  write(path.join(browserHost, 'other/entry.js'), otherEntry);
  write(path.join(browserHost, 'other/jsconfig.json'),
    browserHostConfig(['ES2022']).replace('client.js', 'entry.js'));
  write(manifest, JSON.stringify({files: [
    {path: 'client.js', sha256: hash(thenSource)},
    {path: 'other/entry.js', sha256: hash(otherEntry)},
  ]}));
  const thenConflict = collect({root: browserHost, maxSites: 1});
  assert.equal(thenConflict.facts.status, 'partial', thenConflict.facts.message);
  assert.equal(thenConflict.facts.coverage.filter(row => row.path === 'client.js').length, 2);
  assert.equal(thenConflict.rows.sites.length, 1);
  assert.equal(thenConflict.rows.sites[0].dispatch, 'unknown');
  assert.equal(thenConflict.rows.sites[0].proof.target.reason, 'context_conflict');

  const multi = path.join(temporary, 'multi');
  for (const side of ['left', 'right'])
    write(path.join(multi, side, 'tsconfig.json'), JSON.stringify({compilerOptions:
      {strict: true, target: 'ES2022', module: 'CommonJS', lib: ['ES2022'], types: []},
    include: ['*.ts']}));
  const mixed = {
    'left/shared.ts': 'export function target(){return 1;} ' +
    'export class Item { run() {} } ' +
      'declare const item: Item; ' +
      'export function outer(){function local(){return item;} return local();} ' +
      'export const value=target();',
    'left/entry.ts': 'import {value} from "./shared"; export const copy=value;',
    'right/entry.ts': 'import {value} from "../left/shared"; export const copy=value;',
  };
  for (const [file, text] of Object.entries(mixed)) write(path.join(multi, file), text);
  const multiManifest = () => write(manifest, JSON.stringify({files: Object.entries(mixed)
    .map(([file, text]) => ({path: file, sha256: hash(text)}))}));
  multiManifest();
  const equivalent = collect({root: multi});
  assert.equal(equivalent.facts.status, 'partial', equivalent.facts.message);
  assert.equal(equivalent.facts.diagnostics.length, 0);
  assert.equal(equivalent.facts.counts.raw_sites, 4);
  assert.equal(equivalent.rows.sites.length, 2);
  assert(equivalent.rows.sites.every(site => site.contexts.length === 2 &&
    site.proof.target.status === 'available' && site.proof.types.status === 'available'),
  'Equivalent Program types must ignore provenance context during shape comparison');
  mixed['right/entry.ts'] += 'export const broken:number="wrong";';
  write(path.join(multi, 'right/entry.ts'), mixed['right/entry.ts']);
  multiManifest();
  const conflicted = collect({root: multi});
  assert.equal(conflicted.facts.status, 'partial', conflicted.facts.message);
  assert.equal(conflicted.facts.context.projects.length, 2);
  assert.equal(conflicted.facts.coverage.filter(row => row.path === 'left/shared.ts').length, 2);
  assert.equal(conflicted.facts.counts.observed_calls, 4);
  assert.equal(conflicted.facts.counts.raw_sites, 3);
  assert.equal(conflicted.rows.sites.length, 2);
  assert(conflicted.rows.sites.every(site => site.proof.target.status === 'unavailable' &&
    site.proof.types.status === 'unavailable' && site.proof.target.reason === 'context_conflict'),
  'Missing or conflicting context votes must preserve native fallback');

  const browserRoot = path.join(temporary, 'browser');
  const browserTest = 'test/page.cjs';
  const browserScript = 'assets/app.js';
  const browserDocument = 'assets/index.html';
  const script = 'function accountPlan() { return 1; }\n';
  const html = '<script src="app.js"></script>\n';
  write(path.join(browserRoot, browserScript), script);
  write(path.join(browserRoot, browserDocument), html);
  for (const file of [browserTest, browserScript]) {
    write(path.join(browserRoot, path.dirname(file), 'tsconfig.json'), JSON.stringify({
      compilerOptions: {allowJs: true, checkJs: false, target: 'ES2022', module: 'NodeNext', types: []},
      files: [path.basename(file)],
    }));
  }
  const browserDependency = path.join(browserRoot, 'node_modules', 'playwright-core');
  write(path.join(browserDependency, 'package.json'), JSON.stringify({name: 'playwright-core',
    types: 'types/types.d.ts'}));
  write(path.join(browserDependency, 'types', 'types.d.ts'), [
    'interface Request { url(): string; postDataJSON(): object; }',
    'interface Route { request(): Request; fulfill(options: object): Promise<void>; }',
    'interface Page {',
    '  route(url: string, callback: (route: Route) => Promise<void>): Promise<void>;',
    '  goto(url: string, options?: {timeout?: number; referer?: string}): Promise<void>;',
    '  url(): string;',
    '  screenshot(): Promise<unknown>;',
    '  waitForTimeout(timeout: number): Promise<void>;',
    '  locator(selector: string, options?: {hasText?: string}): Locator;',
    '  addInitScript(callback: () => void): Promise<void>;',
    '  evaluateHandle(callback: () => unknown): Promise<unknown>;',
    '  evaluate(callback: (value?: unknown) => unknown, value?: unknown): Promise<unknown>;',
    '}',
    'interface Locator { nth(index: number): Locator; waitFor(options?: {state: string}): Promise<void>; click(): Promise<void>; count(): Promise<number>; isVisible(): Promise<boolean>; }',
    'interface Browser { newPage(): Promise<Page>; }',
    'interface BrowserType { launch(): Promise<Browser>; }',
    'export declare const chromium: BrowserType;',
  ].join('\n'));
  const evaluate = 'await page.evaluate(() => accountPlan());';
  const browserSource = [
    'const {chromium} = require("playwright-core");',
    'const path = require("node:path");',
    'const fs = require("node:fs/promises");',
    'const assets = path.resolve(__dirname, "../assets");',
    'function serve() {',
    '  return async route => {',
    '    const url = new URL(route.request().url());',
    '    const file = path.join(assets, url.pathname === "/" ? "index.html" : url.pathname);',
    '    const contentType = {".html": "text/html", ".js": "text/javascript"}[path.extname(file)];',
    '    await route.fulfill({body: await fs.readFile(file), contentType});',
    '  };',
    '}',
    'exports.run = async function run() {',
    '  function local() { return true; }',
    '  local();',
    '  const page = await (await chromium.launch()).newPage();',
    '  await page.route("**/*", serve());',
    '  await page.goto("http://fixture.test/");',
    `  ${evaluate}`,
    '};',
    '',
  ].join('\n');
  const collectBrowser = (source, scripts = ['app.js'], asset = script, maxSites = 10) => {
    const document = scripts.map(src => `<script src="${src}"></script>\n`).join('');
    let offset = 0;
    const scriptTags = scripts.map(src => {
      const start = offset;
      offset += Buffer.byteLength(`<script src="${src}"></script>\n`);
      return {src, start, end: offset - 1};
    });
    write(path.join(browserRoot, browserTest), source);
    write(path.join(browserRoot, browserDocument), document);
    write(path.join(browserRoot, browserScript), asset);
    write(manifest, JSON.stringify({
      files: [[browserScript, asset], [browserTest, source]].map(([path, content]) =>
        ({path, sha256: hash(content)})),
      browser_documents: [{path: browserDocument, sha256: hash(document), scripts: scriptTags}],
    }));
    const result = collect({root: browserRoot, maxSites});
    assert.equal(result.facts.status, 'partial', result.facts.message);
    assert.deepEqual(result.facts.diagnostics, []);
    assert(result.facts.counts.observed_calls > 10, 'Fixture must exercise sparse proofs');
    return result;
  };
  const pageProof = collectBrowser(browserSource);
  const projects = pageProof.facts.context.projects;
  const caller = projects.find(project => project.analyzed_files.includes(browserTest));
  const scriptProject = projects.find(project => project.analyzed_files.includes(browserScript));
  assert.notEqual(caller.id, scriptProject.id);
  const browserSites = rows => rows.sites.filter(site => site.proof.target.reason === 'browser_page_context');
  const companionPath = path.join(browserRoot, 'assets/companion.js');
  const companionArgs = [browserSource, ['app.js', 'companion.js']];
  const companionAbsent = collectBrowser(...companionArgs);
  const companionManifest = fs.readFileSync(manifest, 'utf8');
  const canonicalProbe = result => result.facts.context.projects.flatMap(project => project.probes)
    .find(probe => probe.method === 'canonical' && probe.args[0] === companionPath.replaceAll('\\', '/'));
  assert.equal(browserSites(companionAbsent.rows).length, 0);
  assert.equal(canonicalProbe(companionAbsent)?.result, null);
  const originalLstat = fs.lstatSync;
  fs.lstatSync = (file, ...args) => path.resolve(file) === companionPath
    ? {isSymbolicLink: () => true} : originalLstat(file, ...args);
  try {
    const dangling = collectBrowser(...companionArgs);
    assert.equal(browserSites(dangling.rows).length, 0);
    assert.equal(dangling.facts.context.path_probe_incomplete, true);
  } finally {
    fs.lstatSync = originalLstat;
  }
  write(companionPath, '/* passive companion */\n');
  const companionPresent = collectBrowser(...companionArgs);
  assert.equal(fs.readFileSync(manifest, 'utf8'), companionManifest);
  assert.equal(browserSites(companionPresent.rows).length, 1);
  assert.equal(canonicalProbe(companionPresent)?.result, fs.realpathSync.native(companionPath).replaceAll('\\', '/'));

  const typeHeavy = browserSource + '\nfunction overflow() {\n' +
    Array.from({length: 800}, (_, index) => `String(${Array.from({length: 26},
      (_, arg) => `"type-${index}-${arg}"`).join(',')});`).join('\n') + '\n}\n';
  const budgetFallback = collectBrowser(typeHeavy, ['app.js'], script, 1000);
  assert(budgetFallback.facts.counts.observed_calls < 1000);
  assert.equal(browserSites(budgetFallback.rows).length, 1);
  assert(budgetFallback.rows.sites.some(site => site.proof.lexical?.name === 'local'));
  const routeModule = 'test/fixtures/route.cjs';
  const routeModuleSource = [
    'const path = require("node:path");',
    'const fs = require("node:fs/promises");',
    'const assets = path.resolve(__dirname, "../../assets");',
    'function makeRoute(lang, theme, events, options = {}) {',
    '  let rows = [{id: "sample"}];',
    '  if (options.rows) rows = options.rows;',
    '  for (const row of rows) { if (options.limits?.[row.id]) Object.assign(row, options.limits[row.id]); }',
    '  const marks = [{id:"sample"}].map((record,index) => ({at:new Date(Date.now() - index * 60000).toISOString(), ...record}));',
    '  return async route => {',
    '    const req = route.request(), url = new URL(req.url());',
    '    if (url.pathname === "/boot.js") return route.fulfill({contentType:"text/javascript",',
    '      body:`window.bootPrefs = ${JSON.stringify({lang,theme,web:!!options.web,...(options.publicURL || options.bootGateway ? {gateway:options.publicURL} : {})})};`});',
    '    if (url.pathname === "/api/state" && options.error) return route.fulfill({status:500,json:{error:options.error}});',
    '    const file = path.join(assets, url.pathname === "/" ? "index.html" : url.pathname);',
    '    await route.fulfill({body: await fs.readFile(file), contentType: {".html":"text/html",".js":"text/javascript"}[path.extname(file)]});',
    '  };',
    '}',
    'module.exports = {makeRoute};',
  ].join('\n');
  const routeModuleCaller = browserSource.replace(/const path = require[\s\S]+?(?=exports\.run)/,
    'const {makeRoute} = require("./fixtures/route.cjs");\n')
    .replace('serve()', 'makeRoute("en","light",[],{web:true})')
    .replace('  local();', '  local();\n'.repeat(6));
  write(path.join(browserRoot, routeModule), routeModuleSource);
  const importedRoute = collectBrowser(routeModuleCaller, ['boot.js', 'app.js']);
  assert.equal(browserSites(importedRoute.rows).length, 1);
  assert(importedRoute.facts.context.projects.find(project => project.analyzed_files.includes(browserTest))
    .dependencies.some(dependency => dependency.path.endsWith('/' + routeModule) &&
      dependency.sha256 === hash(routeModuleSource)));
  for (const changed of [
    routeModuleSource.replace('let rows = [{id: "sample"}];', 'let rows = createRows();'),
    routeModuleSource.replace('Date.now() - index * 60000', 'compute()'),
    routeModuleSource.replace('JSON.stringify', 'JSON.encode'),
    routeModuleSource.replace('url.pathname === "/api/state"', 'unknownCondition(url)'),
    routeModuleSource.replace('    const file = path.join', '    const observed = options.rows[effect()];\n    const file = path.join'),
    routeModuleSource.replace('return route.fulfill({status:500,json:{error:options.error}});',
      '{ url.pathname = "/boot.js"; return route.fulfill({status:500,json:{error:options.error}}); }'),
    routeModuleSource.replace('return route.fulfill({status:500,json:{error:options.error}});',
      '{ Date.now = fakeNow; return route.fulfill({status:500,json:{error:options.error}}); }'),
    routeModuleSource + '\nmodule.exports.makeRoute = otherFactory;',
  ]) {
    write(path.join(browserRoot, routeModule), changed);
    assert.deepEqual(browserSites(collectBrowser(routeModuleCaller, ['boot.js', 'app.js']).rows), []);
  }
  write(path.join(browserRoot, routeModule), routeModuleSource);
  write(path.join(browserRoot, 'test/side-effect.cjs'), 'Date.prototype.toISOString = () => "";');
  for (const changed of [
    routeModuleCaller.replace('{web:true}', '{web:true,bootGateway:true}'),
    'require("./side-effect.cjs");\n' + routeModuleCaller,
    'Date.now = () => 0;\n' + routeModuleCaller,
    'Date.prototype.toISOString = () => "";\n' + routeModuleCaller,
    'Map = class {};\n' + routeModuleCaller,
  ]) {
    assert.deepEqual(browserSites(collectBrowser(changed, ['boot.js', 'app.js']).rows), []);
  }
  const [browserSite] = browserSites(pageProof.rows);
  const defaultRoute = browserSource.replace('function serve() {', 'function serve(options = {}) {\n  let pending;')
    .replace('    const file = path.join(', [
      '    if (url.pathname === "/" && options.waiting) pending = markWaiting();',
      '    if (!/^\\/[\\w./-]*$/.test(url.pathname) || url.host !== "fixture.test")',
      '      return route.fulfill({status:404,body:""});',
      '    if (url.pathname === "/app.js" && options.waiting) await pending;',
      '    const file = path.join(',
    ].join('\n'));
  assert.equal(browserSites(collectBrowser(defaultRoute).rows).length, 1);
  for (const changed of [
    defaultRoute.replace('options = {}', 'options = {waiting:true}'),
    defaultRoute.replace('if (url.pathname === "/"', 'if ((options.waiting ||= true) && url.pathname === "/"'),
    defaultRoute.replace('  let pending;', '  let pending = open();'),
    defaultRoute.replace(/^.*const path = require/m, 'const guard = require("./unknown.cjs");\nconst path = require'),
    defaultRoute.replace('serve());', 'serve({waiting:true}));'),
    defaultRoute.replace('serve());', 'serve(...input));'),
    defaultRoute.replace('/^\\/[\\w./-]*$/', '/.*/'),
  ]) {
    assert.notEqual(changed, defaultRoute);
    assert.deepEqual(browserSites(collectBrowser(changed).rows), []);
  }
  const withAfter = browserSource
    .replace('function serve() {', [
      'const { test } = require("node:test");',
      'const time = (minutes) => new Date(Date.now() - minutes * 60000).toISOString();',
      'const session = (id, minutes) => ({id, age:time(minutes + 5)});',
      'function serve() {',
      '  let entries = [session("one",1), session("two",2)];',
    ].join('\n'))
    .replace('exports.run = async function run() {', 'test("case", async (t) => {')
    .replace('  await page.route', '  t.after(async () => { await page.screenshot(); });\n  await page.route')
    .replace(/\};\n$/, '});\n');
  assert.equal(browserSites(collectBrowser(withAfter).rows).length, 1);
  for (const altered of [
    withAfter.replace('t.after(', 't.before('),
    withAfter.replace('t.after(', 'fake.after('),
    withAfter.replace('const { test } = require("node:test");', 'const { test } = require("./unproven-test.cjs");'),
    withAfter.replace('Date.now()', 'clock()'),
    withAfter.replace('session("one",1)', 'session("one",readAge())'),
    withAfter.replace('age:time(minutes + 5)', 'get age() { return time(minutes); }'),
    withAfter.replace('  t.after(', '  t.after = hook;\n  t.after('),
    withAfter.replace('const { test } = require("node:test");', 'const testModule = require("node:test");\n' +
      'testModule.test = replacement;\nconst { test } = require("node:test");'),
    withAfter.replace('  t.after(async () => { await page.screenshot(); });\n', '')
      .replace(evaluate, 't.after(async () => { await page.screenshot(); ' +
        'await page.evaluate(() => { window.accountPlan = replacement; }); ' + evaluate + ' });'),
    withAfter.replace('const time =', 'Date.now = other;\nconst time ='),
  ]) {
    assert.notEqual(altered, withAfter);
    assert.deepEqual(browserSites(collectBrowser(altered).rows), []);
  }
  assert.equal(browserSites(pageProof.rows).length, 1);
  assert(pageProof.rows.sites.some(site => site.proof.lexical?.name === 'local'));
  assert.equal(browserSource.slice(browserSite.start, browserSite.end), 'accountPlan()');
  assert.equal(browserSite.proof.target.status, 'available');
  assert.deepEqual(browserSite.contexts, [caller.id]);
  const browserTarget = pageProof.rows.symbols[browserSite.target_symbol - 1];
  assert.deepEqual(browserTarget.contexts, [scriptProject.id]);
  assert.equal(browserTarget.declaration.path, browserScript);
  assert.equal(browserTarget.declaration.sha256, hash(script));
  assert(pageProof.facts.chunks.find(chunk => chunk.path === browserTest).symbols.includes(browserTarget.id));
  assert.deepEqual(browserSite.proof.browser.html, {path: browserDocument, sha256: hash(html),
    script_tag_span: [0, Buffer.byteLength(html.trimEnd())]});
  assert(caller.dependencies.some(dependency => dependency.sha256 === hash(html) &&
    dependency.path.endsWith(`/${browserDocument}`)));
  const navigation = 'page.goto("http://fixture.test/")';
  const timedPage = browserSource.replace(navigation, 'page.goto("http://fixture.test/", {timeout: 30000})');
  assert.equal(browserSites(collectBrowser(timedPage).rows).length, 1);
  for (const option of ['{timeout: clock()}', '{["timeout"]: 30000}', '{timeout: 30000, referer: host}']) {
    const modified = browserSource.replace(navigation, `page.goto("http://fixture.test/", ${option})`);
    assert.deepEqual(browserSites(collectBrowser(modified).rows), []);
  }
  const urlCheck = timedPage.replace(evaluate, `const url = page.url();\n  ${evaluate}`);
  const runtime = path.join(browserDependency, 'lib', 'coreBundle.js');
  const installedRuntime = path.join(repo, 'graph-ui/node_modules/playwright-core/lib/coreBundle.js');
  assert.deepEqual(browserSites(collectBrowser(urlCheck).rows), []);
  write(runtime, 'function url() { return this._url; }');
  assert.deepEqual(browserSites(collectBrowser(urlCheck).rows), []);
  if (fs.existsSync(installedRuntime) &&
      hash(fs.readFileSync(installedRuntime)) === '9393fa79e1c67c74edc26b610d65a4f7ed73d345a762465cc88340a33a2454ac') {
    write(runtime, fs.readFileSync(installedRuntime));
    assert.equal(browserSites(collectBrowser(urlCheck).rows).length, 1);
    const defaultBoot = browserSource
      .replace('function serve() {', 'function serve(rows = [{id:"x"}], lang = "en", web = false) {')
      .replace('    const file = path.join(', [
        '    if (url.pathname === "/boot.js") return route.fulfill({contentType:"text/javascript",',
        '      body:`window.bootPrefs = {lang:"${lang}",theme:"light",web:${web}};`});',
        '    if (url.pathname === "/api/rows") return route.fulfill({json:Object.fromEntries(rows.map(row => [row.id,row]))});',
        '    const file = path.join(',
      ].join('\n'))
      .replace(evaluate, 'await page.waitForTimeout(20);\n  ' + evaluate);
    const quotas = collectBrowser(defaultBoot, ['boot.js', 'app.js']);
    const [defaultTarget] = browserSites(quotas.rows);
    assert.equal(browserSites(quotas.rows).length, 1);
    assert.equal(defaultBoot.slice(defaultTarget.start, defaultTarget.end), 'accountPlan()');
    assert.equal(quotas.rows.symbols[defaultTarget.target_symbol - 1].declaration.path, browserScript);
    for (const changed of [
      defaultBoot.replace('rows = [{id:"x"}]', 'rows = [{get id() { return other(); }}]'),
      defaultBoot.replace('lang = "en"', 'lang = chooseLang()'),
      defaultBoot.replace('lang = "en"', 'lang = "en!"'),
      defaultBoot.replace('web = false', 'web = chooseWeb()'),
      defaultBoot.replace('serve());', 'serve([],"en",true));'),
      defaultBoot.replace('serve());', 'serve(...options));'),
      defaultBoot.replace('serve());', 'serve());\n  await page.route("**/boot.js", other);'),
      defaultBoot.replace('${web}};`', '${web}}; import("./other.js");`'),
      defaultBoot.replace('const assets =', 'Object.fromEntries = other;\nconst assets ='),
      defaultBoot.replace('const assets =', 'const object = Object; object.fromEntries = other;\nconst assets ='),
      defaultBoot.replace('const assets =', 'const other = require("./other.cjs");\nconst assets ='),
      defaultBoot.replace('waitForTimeout(20)', 'waitForTimeout(getDelay())'),
      defaultBoot.replace('waitForTimeout(20)', 'waitForTimeout?.(20)'),
    ]) {
      assert.notEqual(changed, defaultBoot);
      assert.deepEqual(browserSites(collectBrowser(changed, ['boot.js', 'app.js']).rows), []);
    }
    const wait = 'await page.locator("#keys .row[data-key]").nth(2).waitFor();';
    const second = 'await page.route("**/api/state", route => route.fulfill({status:500,json:{error:"keys unreadable"}}));';
    const withSecondary = routeModuleCaller.replace(evaluate, [wait, second, evaluate].join('\n  '));
    const admitted = browserSites(collectBrowser(withSecondary, ['boot.js', 'app.js']).rows);
    assert.equal(admitted.length, 1);
    assert.equal(withSecondary.slice(admitted[0].start, admitted[0].end), 'accountPlan()');
    for (const changed of [
      withSecondary.replace('.nth(2)', '.nth(index())'),
      withSecondary.replace('.nth(2)', '.nth(1.5)'),
      withSecondary.replace('.nth(2)', '.nth?.(2)'),
      withSecondary.replace('waitFor()', 'click()'),
      withSecondary.replace(wait, wait.slice('await '.length)),
      withSecondary.replace(second, 'if (maybe) ' + second),
      withSecondary.replace(second, '').replace('  await page.goto', '  ' + second + '\n  await page.goto'),
      withSecondary.replace(second, '').replace(wait, second + '\n  ' + wait),
      withSecondary.replace(second, second.replace('**/api/state','**/*')),
      withSecondary.replace(second, second.replace('route.fulfill({','route.fulfill({body:"",')),
      withSecondary.replace(second, second.replace('keys unreadable','<script>')),
      withSecondary.replace('http://fixture.test/', 'http://fixture.test/?tail=/api/state'),
      withSecondary.replace(second, second + '\n  ' + second),
    ]) {
      assert.notEqual(changed, withSecondary);
      assert.deepEqual(browserSites(collectBrowser(changed, ['boot.js', 'app.js']).rows), []);
    }
    write(runtime, 'function url() { return this._url; }');
    assert.deepEqual(browserSites(collectBrowser(defaultBoot, ['boot.js', 'app.js']).rows), []);
    assert.deepEqual(browserSites(collectBrowser(withSecondary, ['boot.js', 'app.js']).rows), []);
    write(runtime, fs.readFileSync(installedRuntime));
  }
  const request = 'const req = route.request(), url = new URL(req.url());';
  const requestSource = browserSource.replace('const url = new URL(route.request().url());', request);
  assert.equal(browserSites(collectBrowser(requestSource).rows).length, 1);
  for (const changed of [
    'let req = route.request(), url = new URL(req.url());',
    request + ' req.url = () => "http://other.test/";',
    request + ' forward(req);',
  ]) {
    assert.deepEqual(browserSites(collectBrowser(requestSource.replace(request, changed)).rows), []);
  }
  const rewritten = collectBrowser(browserSource.replace(evaluate,
    'await page.evaluate(() => { const box = {window}; box.window.accountPlan = () => 0; });\n' +
    `  ${evaluate}`));
  assert.deepEqual(browserSites(rewritten.rows), []);
  assert(rewritten.rows.sites.some(site => site.proof.lexical?.name === 'local'),
    'Rejecting a page proof must preserve existing lexical evidence');
  const bootSource = browserSource.replace('function serve() {', 'function serve(lang) {')
    .replace('    const file = path.join(', '    if (url.pathname === "/boot.js") return route.fulfill(' +
      '{contentType:"text/javascript", body:`window.bootPrefs = ${JSON.stringify({lang, theme:"light", web:true})};`});\n' +
      '    const file = path.join(')
    .replace('  const page = ', '  for (const lang of ["en", "zh"]) {\n  const page = ')
    .replace('serve());', 'serve(lang));').replace(evaluate, `${evaluate}\n  }`);
  const bootScripts = ['boot.js', 'app.js'];
  assert.equal(browserSites(collectBrowser(bootSource, bootScripts).rows).length, 1);
  for (const prelude of ['const alias = JSON; alias.stringify = () => "null";',
    'Object.prototype.toJSON = () => null;']) {
    const unsupported = collectBrowser(prelude + '\n' + bootSource, bootScripts);
    assert.deepEqual(browserSites(unsupported.rows), []);
    assert(unsupported.rows.sites.some(site => site.proof.lexical?.name === 'local'));
  }
  const caughtRead = 'const body = await fs.readFile(file).catch(() => null);';
  const initScript = 'await page.addInitScript(() => { try { localStorage.setItem("tab", "sessions"); } catch {} });';
  const handle = 'const before = await page.evaluateHandle(() => [window.session]);';
  const checkedRoute = bootSource.replace('window.bootPrefs = ${JSON.stringify({lang, theme:"light", web:true})};',
    'window.bootPrefs = {lang:${JSON.stringify(lang)},theme:"light",web:true};')
    .replace('await route.fulfill({body: await fs.readFile(file), contentType});', `${caughtRead}\n` +
      '    await (body ? route.fulfill({body, contentType}) : route.fulfill({status:404, body:""}));')
    .replace(`  await ${navigation}`, `  ${initScript}\n  await ${navigation}`)
    .replace(evaluate, `${handle}\n  ${evaluate}\n  await page.evaluate(([session]) => session === window.session, before);`);
  const provedRoute = collectBrowser(checkedRoute, bootScripts);
  const [checkedCall] = browserSites(provedRoute.rows);
  assert.equal(browserSites(provedRoute.rows).length, 1);
  assert.equal(checkedRoute.slice(checkedCall.start, checkedCall.end), 'accountPlan()');
  assert.equal(provedRoute.rows.symbols[checkedCall.target_symbol - 1].declaration.path, browserScript);
  for (const changed of [
    checkedRoute.replace('status:404', 'status:200'),
    checkedRoute.replace('() => null', '() => replacement()'),
    checkedRoute.replace('route.fulfill({body, contentType})', 'route.fulfill({body: other, contentType})'),
    checkedRoute.replace(caughtRead, `const alias = fs;\n    ${caughtRead}`),
    'Promise.prototype.catch = () => null;\n' + checkedRoute,
    checkedRoute.replace('JSON.stringify(lang)', 'JSON.stringify(other)'),
    checkedRoute.replace(initScript, 'await page.addInitScript(() => { window.accountPlan = () => 0; });'),
    checkedRoute.replace(initScript, initScript.replace('page.addInitScript', 'page.addInitScript?.')),
    checkedRoute.replace(initScript, '').replace(evaluate, `${initScript}\n  ${evaluate}`),
    checkedRoute.replace(initScript, `page.addInitScript = () => undefined;\n  ${initScript}`),
    checkedRoute.replace(handle, `${handle}\n  before.evaluate(() => { window.accountPlan = () => 0; });`),
    checkedRoute.replace(handle, handle.replace('[window.session]', 'window.accountPlan = () => 0')),
  ]) {
    assert.notEqual(changed, checkedRoute);
    const rejected = collectBrowser(changed, bootScripts);
    assert.deepEqual(browserSites(rejected.rows), []);
    assert(rejected.rows.sites.some(site => site.proof.lexical?.name === 'local'));
  }
  const loopSource = browserSource.replace(evaluate, `for (const row of [["en"], ["zh"]]) { ${evaluate} }`);
  assert.equal(browserSites(collectBrowser(loopSource).rows).length, 1);
  for (const effect of ['await page.goto("http://fixture.test/other.html");',
    'await page.evaluate(() => { window.accountPlan = () => 0; });']) {
    const nextIteration = loopSource.replace(evaluate, `${evaluate} ${effect}`);
    assert.deepEqual(browserSites(collectBrowser(nextIteration).rows), []);
  }
  const initializedFactory = browserSource.replace('function serve() {',
    'function serve() {\n  let done = false;\n  const format = () => "fixture";');
  assert.equal(browserSites(collectBrowser(initializedFactory).rows).length, 1);
  assert.deepEqual(browserSites(collectBrowser(initializedFactory.replace('done = false', 'done = format()')).rows), []);
  const guardedResponse = browserSource.replace('await route.fulfill({body: await fs.readFile(file), contentType});',
    'try { await route.fulfill({body: await fs.readFile(file), contentType}); }\n' +
    '    catch { await route.fulfill({status:404, body:""}); }');
  const constant = 'const accountPlan = () => 1;\n';
  const guardedProof = collectBrowser(guardedResponse, ['app.js'], constant);
  const [call] = browserSites(guardedProof.rows);
  assert.equal(browserSites(guardedProof.rows).length, 1);
  assert.equal(guardedProof.rows.symbols.find(symbol => symbol.id === call.target_symbol)?.kind, 'ConstFunction');
  assert.deepEqual(browserSites(collectBrowser(guardedResponse.replace('status:404', 'status:200'),
    ['app.js'], constant).rows), []);
  assert.deepEqual(browserSites(collectBrowser(guardedResponse, ['app.js'],
    constant.replace('const ', 'let ')).rows), []);
  const themeSource = guardedResponse.replace('function serve() {',
    'function serve(lang, theme) {\n  const fixture = {values: [{active: true, count: 1}]};')
    .replace('    const file = path.join(', '    if (url.pathname === "/boot.js") return route.fulfill(' +
      '{contentType:"text/javascript", body:`window.bootPrefs = {lang:"${lang}",theme:"${theme}",web:false};`});\n' +
      '    const file = path.join(')
    .replace('  const page = ', '  for (const theme of ["light", "dark"]) {\n  const page = ')
    .replace('serve());', 'serve("en", theme));').replace(evaluate, `${evaluate}\n  }`);
  assert.equal(browserSites(collectBrowser(themeSource, bootScripts).rows).length, 1);
  for (const altered of [themeSource.replace('count: 1', 'count: readValue()'),
    themeSource.replace('"dark"', '"untrusted"'), themeSource.replace('serve("en", theme)', 'serve(lang(), theme)')])
    assert.deepEqual(browserSites(collectBrowser(altered, bootScripts).rows), []);
  const routeDataPage = browserSource
    .replace('function serve() {', [
      'const modes = [{name: "basic"}];',
      'const fresh = () => ({items: [{modes}]});',
      'function serve(posts) {',
      '  let state = fresh();',
      '  const reply = (r) => r.fulfill({json: {...state, ok:true}});',
    ].join('\n'))
    .replace('    const file = path.join(', [
      '    if (url.pathname === "/boot.js") return route.fulfill({contentType:"text/javascript",',
      '      body:`window.bootPrefs = {lang:"en",theme:"light",web:true};`});',
      '    if (url.pathname === "/api/state") return reply(route);',
      '    if (url.pathname === "/api/usage" && url.search === "?period=today") return reply(route);',
      '    const file = path.join(',
    ].join('\n'))
    .replace('  await page.route("**/*", serve());', '  const posts = [];\n  await page.route("**/*", serve(posts));')
    .replace(evaluate, `const selector = '.row.agent[data-id="omp#work"] .ag-conn';\n  await page.locator(selector).waitFor();\n  ${evaluate}`);
  if (fs.existsSync(installedRuntime) &&
      hash(fs.readFileSync(installedRuntime)) === '9393fa79e1c67c74edc26b610d65a4f7ed73d345a762465cc88340a33a2454ac') {
    const accepted = collectBrowser(routeDataPage, bootScripts);
    assert.equal(browserSites(accepted.rows).length, 1);
    assert(accepted.facts.context.projects.find(project => project.analyzed_files.includes(browserTest))
      .dependencies.some(dependency => dependency.path.endsWith('/playwright-core/lib/coreBundle.js')));
    for (const fixture of [
      routeDataPage.replace('locator(selector).waitFor()', 'locator(selector).click()'),
      routeDataPage.replace('return reply(route);', 'return forward(route);'),
      routeDataPage.replace('ok:true', 'get ok(){ return sideEffect(); }'),
      routeDataPage.replace('...state', '...new Proxy(state, traps)'),
      routeDataPage.replace('function serve(posts)', 'function serve(posts = sideEffect())'),
      routeDataPage.replace('const fresh = () => ({items: [{modes}]});\n', '') +
        '\nconst fresh = () => ({items: [{modes}]});\n',
      routeDataPage.replace('const modes = [{name: "basic"}];', 'const modes = new Proxy([], traps);'),
      routeDataPage.replace('lang:"en",theme:"light",web:true};', 'lang:"en",theme:"light",web:true}; window.accountPlan = () => 0;'),
    ]) {
      const refused = collectBrowser(fixture, bootScripts);
      assert.deepEqual(browserSites(refused.rows), []);
      assert(refused.rows.sites.some(site => site.proof.lexical?.name === 'local'));
    }
    console.log('verified one OMP browser proof and eight rejected controls');
    const pluginLocator = `await page.locator('.plugin-panel[data-panel="plugin-tall-0"]').waitFor({state:"attached"});
  const visible = await page.locator("#setTab-plugins").isVisible();
  const count = await page.locator(".nav-sub .nav-s", {hasText:"Plugins"}).count();`;
    const pluginPattern = 'const match = url.pathname.match(/^\\/_magpie\\/plugin\\/([0-9a-f]{32})\\/(.+)$/);';
    const pluginPage = browserSource.replace('function serve() {', 'function serve(lang) {')
      .replace('const url = new URL(route.request().url());', [
        'const req = route.request(); const url = new URL(req.url());',
        '    if (url.pathname === "/boot.js") return route.fulfill({contentType:"text/javascript",',
        '      body:`window.bootPrefs = {lang:${JSON.stringify(lang)},theme:"light",web:false};`});',
        '    if (url.pathname === "/api/plugin-pages/read") return route.fulfill({json:req.postDataJSON()});',
        `    ${pluginPattern}`,
        '    if (match) return route.fulfill({body:makePluginBody(match)});',
        '    if (url.host !== "fixture.test") return route.fulfill({status:404,body:""});',
      ].join('\n'))
      .replace('serve());', 'serve("en"));')
      .replace(evaluate, `${pluginLocator}\n  ${evaluate}`);
    assert.equal(browserSites(collectBrowser(pluginPage, bootScripts).rows).length, 1);
    for (const fixture of [
      pluginPage.replace('url.host !== "fixture.test"', 'url.host !== "other.test"'),
      pluginPage.replace('http://fixture.test/', 'http://fixture.test:8080/'),
      pluginPage.replace(pluginPattern, pluginPattern + '\n    url.host = "fixture.test";'),
      pluginPage.replace(pluginPattern, 'Object.defineProperty(url, "pathname", {get: redirect});\n    ' + pluginPattern),
      pluginPage.replace(pluginPattern, pluginPattern.replace('$/);', '$/i);')),
      pluginPage.replace(pluginPattern, pluginPattern.replace('(.+)$', '(.+)$|^\\/$')),
      pluginPage.replace('if (match)', 'forward(match); if (match)'),
      pluginPage.replace('if (match)', 'if (match || forceBranch())'),
      pluginPage.replace('http://fixture.test/', 'http://fixture.test/_magpie/plugin/'),
      pluginPage.replace('req.postDataJSON()', 'readRequest(req)'),
      pluginPage.replace('req.postDataJSON()', 'req.postDataJSON(readBody())'),
      pluginPage.replace('serve("en")', 'serve(readLocale())'),
      pluginPage.replace('web:false};', 'web:false}; window.accountPlan = () => 0;'),
      pluginPage.replace('.isVisible()', '.click()'),
      pluginPage.replace('{state:"attached"}', '{get state(){ return readState(); }}'),
      pluginPage.replace('{hasText:"Plugins"}', '{hasText:makeText()}'),
    ]) {
      const refused = collectBrowser(fixture, bootScripts);
      assert.deepEqual(browserSites(refused.rows), []);
      assert(refused.rows.sites.some(site => site.proof.lexical?.name === 'local'));
    }
    console.log('verified one plugin route proof and sixteen rejected controls');

    // The Library budget includes absolute paths in each Playwright declaration row.
    const realmRoot = path.join(temporary, 'r');
    writePlaywrightFixture(realmRoot);
    await testRouteRequests(realmRoot);
    testDateConstructors(realmRoot);
    const readerRoot = path.join(realmRoot, 'reader');
    const readerTest = 'test/reader.test.cjs', readerTarget = 'test/reader.cjs';
    const testSource = [
      '// 读取',
      'const assert = require("node:assert/strict");',
      'const fs = require("node:fs/promises");',
      'const path = require("node:path");',
      'const {test} = require("node:test");',
      'const {chromium} = require("playwright");',
      'const {legacy, settingsDrawn} = require("./reader.cjs");',
      'test("direct", async (t) => {',
      '  t.after(() => {});',
      '  legacy(); settingsDrawn();',
      '  for (const title of ["nested"]) {',
      '    await t.test(title, async () => { legacy(); settingsDrawn(); });',
      '  }',
      '});',
      '[].join("");\n'.repeat(40),
    ].join('\n');
    const readerSource = '// 绘制\nfunction legacy() { return true; }\n' +
      'const settingsDrawn = () => true;\nmodule.exports = {legacy, settingsDrawn};\n';
    const readerFiles = {[readerTest]: testSource, [readerTarget]: readerSource};
    for (const [file, text] of Object.entries(readerFiles)) write(path.join(readerRoot, file), text);
    const readerProjectPath = path.join(readerRoot, 'test/jsconfig.json');
    const readerProject = {
      compilerOptions: {allowJs: true, checkJs: false, target: 'ES2022', module: 'NodeNext',
        types: ['node'], typeRoots: [path.join(installedModules, '@types')]},
      files: ['reader.test.cjs', 'reader.cjs'],
    };
    write(readerProjectPath, JSON.stringify(readerProject));
    const libraryRoot = path.join(realmRoot, 'library');
    const libraryTest = 'test/library.test.cjs';
    const locatorCalls = [
      ['row("fixture").locator(".description")', 'locator'],
      ['row("fixture").locator(".description").textContent()', 'textContent'],
      ['row("fixture").locator(".skills")', 'locator'],
      ['row("fixture").locator(".skills").textContent()', 'textContent'],
      ['row("fixture").locator(".servers")', 'locator'],
      ['row("fixture").locator(".servers").textContent()', 'textContent'],
      ['row("fixture").locator(".aside")', 'locator'],
      ['row("fixture").locator(".aside").waitFor()', 'waitFor'],
      ['row("fixture").locator(".ready")', 'locator'],
      ['row("fixture").locator(".ready").waitFor()', 'waitFor'],
      ['row("fixture").count()', 'count'],
    ];
    const librarySource = [
      'const assert = require("node:assert/strict");',
      'const fs = require("node:fs/promises");',
      'const path = require("node:path");',
      'const {test} = require("node:test");',
      'const {chromium, webkit} = require("playwright");',
      'const {strings} = require("./strings.cjs");',
      'const assets = path.resolve(__dirname, "../assets");',
      'const HOME = "/fixture";',
      'const WSL = "fixture@wsl";',
      'const SUB_AGENTS = [];',
      'const MODELS = [];',
      'const agent = (id, name, more = {}) => ({id, name, icon: "", skills: `${HOME}/.${id}/skills`, mcp: `${HOME}/.${id}/mcp.json`, ...more});',
      'const sa = (name, description, prompt, skills, mcp, agents) => ({name, description, prompt, skills, mcp, agents});',
      'const lib = (subagents, held = "") => ({',
      '  dir: `${HOME}/.magpie/library`, backups: `${HOME}/.magpie/backups`, home: HOME,',
      '  agents: [agent("claude", "Claude Code"), agent("codex", "Codex"), agent("cursor", "Cursor"), agent("droid", "Droid"), agent("opencode", "OpenCode"), agent(WSL, "Claude Code (Ubuntu)")],',
      '  instructions: {agents: []}, servers: [{name: "github", transport: "stdio", command: "npx", agents: ["claude"]}],',
      '  skills: [{name: "tdd", agents: ["claude"]}], foundServers: [], projects: [], foundSkills: [], problems: [],',
      '  hooks: [], hookAgents: [], subagents, subagentAgents: SUB_AGENTS,',
      '  subagentModels: MODELS, ...(held ? {codexSubagentModel: held} : {}),',
      '});',
      'let I18N;',
      'function tr(lang, key, vars = {}) {',
      '  let s = key;',
      '  if (lang !== "en") {',
      '    assert.equal(typeof I18N[lang][key], "string", `${lang} has no ${JSON.stringify(key)}`);',
      '    s = I18N[lang][key];',
      '  }',
      '  return s.replace(/\\{(\\w+)\\}/g, (m, k) => (k in vars ? String(vars[k]) : m));',
      '}',
      'function server(lang, state, posts) {',
      '  return async (route) => {',
      '    const req = route.request(), url = new URL(req.url());',
      '    const json = (data) => route.fulfill({json: data});',
      '    if (url.pathname === "/boot.js") return route.fulfill({contentType: "text/javascript", body: `window.bootPrefs = {lang:"${lang}",theme:"light",web:true};`});',
      '    if (url.pathname === "/wails/runtime.js") return route.fulfill({contentType: "text/javascript", body: "export const Window = {};"});',
      '    if (url.pathname === "/api/state") return json({agents: [], profiles: [], settings: {lang, theme: "light"}});',
      '    if (url.pathname === "/api/library") return json(lib(state.subagents, state.held));',
      '    if (url.pathname.startsWith("/api/library/") && req.method() === "POST" && !url.pathname.endsWith("/reveal")) {',
      '      const body = req.postDataJSON(), what = url.pathname.replace("/api/library/", "");',
      '      posts.push({what, body});',
      '      if (what === "subagents/agents") state.subagents = state.subagents.map((x) => (x.name === body.name ? {...x, agents: body.agents.filter((a) => a !== WSL)} : x));',
      '      if (what === "subagents/save") state.subagents = [...state.subagents.filter((x) => x.name !== body.old), body.subagent];',
      '      if (what === "subagents/remove") state.subagents = state.subagents.filter((x) => x.name !== body.name);',
      '      return json({...lib(state.subagents, state.held), result: {changed: ["claude"]}});',
      '    }',
      '    if (url.pathname === "/api/plugins") return json({plugins: []});',
      '    if (url.pathname === "/api/usage/quotas") return json([]);',
      '    if (url.pathname === "/api/groups") return json({groups: []});',
      '    if (url.pathname === "/api/providers") return json({providers: [], gateway: {running: true}});',
      '    if (url.pathname.startsWith("/api/")) return json({});',
      '    if (url.host !== "magpie.test") return route.fulfill({status: 404, body: ""});',
      '    const file = path.join(assets, url.pathname === "/" ? "index.html" : url.pathname);',
      '    const contentType = {".html": "text/html", ".js": "text/javascript", ".css": "text/css", ".svg": "image/svg+xml", ".png": "image/png"}[path.extname(file)];',
      '    try { await route.fulfill({body: await fs.readFile(file), contentType}); } catch { await route.fulfill({status: 404, body: ""}); }',
      '  };',
      '}',
      'const press = async (page, loc) => {',
      '  const box = await loc.boundingBox();',
      '  const selector = String(loc);',
      '  await page.mouse.click(box.x, box.y);',
      '};',
      'for (const engine of (process.env.BROWSER ? [process.env.BROWSER] : ["chromium", "webkit"])) {',
      '  test(engine, async (t) => {',
      '    I18N = strings().I18N;',
      '    const browser = await (engine === "webkit" ? webkit.launch() : chromium.launch({channel: process.env.PLAYWRIGHT_CHANNEL || "chromium"}));',
      '    t.after(() => browser.close());',
      '    for (const lang of ["en", "zh", "zh-TW", "ja", "de"]) {',
      '      await t.test(lang, async () => {',
      '        const w = (key, vars) => tr(lang, key, vars);',
      '        const state = {subagents: [sa("fixture", "description", "prompt", [], [], [])]};',
      '        const posts = [], errors = [];',
      '        const open = async (width) => {',
      '          const ctx = await browser.newContext({viewport: {width, height: 1000}, reducedMotion: "reduce"});',
      '          const page = await ctx.newPage();',
      '          page.on("pageerror", (e) => errors.push(e.message));',
      '          await page.route("**/*", server(lang, state, posts));',
      '          await page.goto("http://magpie.test/");',
      '          return {ctx, page};',
      '        };',
      '        {',
      '          const {ctx, page} = await open(1100);',
      '          await press(page, page.locator(".wide"));',
      '          await ctx.close();',
      '        }',
      '        const {ctx, page} = await open(420);',
      '        const view = page.locator("#library");',
      '        const row = (name) => view.locator(".row").filter({has: page.locator(".name", {hasText: new RegExp("^" + name + "$")})});',
      '        const agentsOf = (name) => state.subagents.find((s) => s.name === name)?.agents;',
      '        state.held = "fixture";',
      '        assert.deepEqual(agentsOf("fixture"), []);',
      '        assert.deepEqual(posts.shift(), {});',
      '        assert.deepEqual(errors, []);',
      '        assert.equal(w("name"), "translated");',
      ...locatorCalls.filter(([call, method]) => method !== 'locator').map(([call]) => '        await ' + call + ';'),
      '        await ctx.close();',
      '      });',
      '    }',
      '  });',
      '}',
    ].join('\n');
    const dictionary = [
      'const fs = require("node:fs");',
      'const path = require("node:path");',
      'const assets = path.resolve(__dirname, "../assets");',
      'function strings() {',
      '  const src = fs.readFileSync(path.join(assets, "i18n.js"), "utf8");',
      '  const I18N = new Function(src.slice(0, src.indexOf("\\n};") + 3) + "; return I18N;")();',
      '  const files = [{file: "i18n.js", src, dict: structuredClone(I18N)}];',
      '  const twice = [];',
      '  const dir = path.join(assets, "plugins");',
      '  for (const id of fs.readdirSync(dir).sort()) {',
      '    const file = path.join(dir, id, "i18n.js");',
      '    if (!fs.existsSync(file)) continue;',
      '    const src = fs.readFileSync(file, "utf8");',
      '    let dict;',
      '    new Function("magpie", src)({strings: (d) => { dict = d; }});',
      '    files.push({file: path.relative(assets, file), src, dict});',
      '    for (const [lang, words] of Object.entries(dict)) {',
      '      const to = (I18N[lang] ||= {});',
      '      for (const [k, v] of Object.entries(words)) {',
      '        if (k in to) twice.push(`${lang} ${JSON.stringify(k)} in ${path.relative(assets, file)}`);',
      '        else to[k] = v;',
      '      }',
      '    }',
      '  }',
      '  return {I18N, files, twice};',
      '}',
      'module.exports = {strings};',
    ].join('\n');
    const libraryFiles = {
      [libraryTest]: librarySource,
      'test/strings.cjs': dictionary,
      'test/legacy.cjs': 'function retained() {} retained();\n' + '[].join("");\n'.repeat(160),
    };
    write(path.join(libraryRoot, 'test/jsconfig.json'), JSON.stringify({
      compilerOptions: {...readerProject.compilerOptions, lib: ['ES2022', 'DOM', 'ESNext.Disposable']},
      files: Object.keys(libraryFiles).map(file => path.basename(file)),
    }));
    write(path.join(libraryRoot, 'assets/i18n.js'), 'const I18N = {\n' +
      ['en', 'zh', 'zh-TW', 'ja', 'de'].map(lang => JSON.stringify(lang) + ':{name:"translated"},\n').join('') + '};');
    fs.mkdirSync(path.join(libraryRoot, 'assets/plugins'), {recursive: true});
    const collectLibrary = (source, isolated, produce = collectFacts) => {
      const sources = {...libraryFiles, [libraryTest]: source};
      for (const [file, contents] of Object.entries(sources)) write(path.join(libraryRoot, file), contents);
      write(path.join(libraryRoot, '.codebase-memory.json'), JSON.stringify({
        node_test: {isolation: 'process', files: isolated ? [libraryTest] : ['test/legacy.cjs']},
      }));
      writeReaderManifest(sources, true);
      const result = collect({root: libraryRoot, maxSites: 160}, produce);
      assert.equal(result.facts.status, 'partial', result.facts.message);
      assert.equal(result.facts.ledger.site_encoding, 'indexed_proof_v2');
      assert.equal(result.facts.ledger.descriptor_encoding, 'implicit_offset_v1');
      return result;
    };
    const libraryUnselected = collectLibrary(librarySource, false);
    const libraryAfter = collectLibrary(librarySource, true);
    const locatorDeclaration = path.join(realmRoot, 'node_modules/playwright-core/types/types.d.ts');
    const locatorBytes = fs.readFileSync(locatorDeclaration);
    const locatorHash = hash(locatorBytes);
    const locatorStart = locatorBytes.indexOf('export interface Locator {');
    const locatorEnd = locatorBytes.indexOf('\n}', locatorStart);
    assert(locatorStart >= 0 && locatorEnd > locatorStart);
    const libraryTargets = (result, source) => {
      const text = Buffer.from(source);
      return result.rows.sites.flatMap(([file, site]) => {
        if (result.facts.files[file].path !== libraryTest) return [];
        const call = text.subarray(site.start, site.end).toString();
        const expected = locatorCalls.find(([name]) => name === call);
        if (!expected) return [];
        const symbol = result.rows.symbols[site.target_symbol - 1];
        assert.equal(symbol.name, expected[1]);
        assert.equal(path.resolve(symbol.declaration.path), locatorDeclaration);
        assert.equal(symbol.declaration.sha256, locatorHash);
        assert(symbol.declaration.start > locatorStart && symbol.declaration.end <= locatorEnd);
        assert.equal(locatorBytes.subarray(symbol.declaration.name_start, symbol.declaration.name_end).toString(),
          expected[1]);
        return [[call, symbol]];
      });
    };
    assert.equal(libraryTargets(libraryUnselected, librarySource).length, 0);
    const targets = libraryTargets(libraryAfter, librarySource);
    assert.deepEqual(targets.map(([call, symbol]) => [call, symbol.name]).sort(), locatorCalls.toSorted());
    for (const [name, unsafe] of [
      ['Route state escape', librarySource.replace('const req = route.request()', 'state.arbitrary(); const req = route.request()')],
      ['native coercion reassignment', librarySource.replace('let I18N;', 'String = () => "unexpected";\nlet I18N;')],
    ]) {
      const refused = collectLibrary(unsafe, true);
      assert.equal(libraryTargets(refused, unsafe).length, 0, name);
    }
    const libraryHelper = path.join(temporary, 'library-output-rollback');
    const libraryGroup = '      for (const deferred of [libraryLocatorMethods, quotaCountingMethods]) {';
    const writerLimit = 'const MAX_BYTES = 32 * 1024 * 1024;';
    for (const name of ['main.mjs', 'local-targets.mjs', 'type-rows.mjs', 'file-index.mjs',
      'browser-pages.mjs', 'node-resolution.cjs', 'session-records.mjs']) {
      const source = fs.readFileSync(path.join(repo, 'scripts/ts-project-facts', name), 'utf8');
      let copy = source;
      if (name === 'main.mjs') {
        assert(source.includes(libraryGroup));
        copy = source.replace(libraryGroup, libraryGroup +
          '\n        if (options.skipLibraryGroup && deferred === libraryLocatorMethods) continue;');
      } else if (name === 'file-index.mjs') {
        assert(source.includes(writerLimit));
        copy = source.replace(writerLimit, 'let MAX_BYTES = 32 * 1024 * 1024;\n' +
          'export const setLimitForTest = value => { MAX_BYTES = value; };');
      }
      write(path.join(libraryHelper, name), copy);
    }
    const {collectFacts: libraryProducer} = await import(pathToFileURL(path.join(libraryHelper, 'main.mjs')));
    const {setLimitForTest} = await import(pathToFileURL(path.join(libraryHelper, 'file-index.mjs')));
    const skipLibrary = options => libraryProducer({...options, skipLibraryGroup: true});
    const libraryBefore = collectLibrary(librarySource, true, skipLibrary);
    const libraryWithWriter = collectLibrary(librarySource, true, libraryProducer);
    assert.deepEqual(libraryWithWriter.rows, libraryAfter.rows);
    assert.deepEqual(libraryAfter.rows.types, libraryBefore.rows.types);
    assert(libraryBefore.rows.sites.length > 0);
    assert.deepEqual(libraryAfter.rows.sites.slice(0, libraryBefore.rows.sites.length), libraryBefore.rows.sites);
    assert.equal(libraryAfter.rows.sites.length - libraryBefore.rows.sites.length, locatorCalls.length);
    const combinedBytes = ({facts}) => facts.ledger.byte_length + Buffer.byteLength(JSON.stringify(facts)) + 1;
    assert(combinedBytes(libraryWithWriter) > combinedBytes(libraryBefore));
    setLimitForTest(Math.floor((combinedBytes(libraryWithWriter) + combinedBytes(libraryBefore)) / 2));
    const libraryRollback = collectLibrary(librarySource, true, libraryProducer);
    assert.deepEqual(libraryRollback.facts, libraryBefore.facts);
    assert.deepEqual(libraryRollback.rows, libraryBefore.rows);
    console.log('verified eleven Library Locator call proofs, three rejected controls and output budget rollback');

    const loopReader = testSource.slice(0, testSource.indexOf('test("direct",'))
      .replace('const {legacy, settingsDrawn} =', 'const { strings } = require("./strings.cjs");\nconst {settingsDrawn} =')
      + [
        'const { I18N } = strings();',
        'test("dictionary reader", async (t) => {',
        '  const lang = "en";',
        '  const open = async (lang, width, opts) => { settingsDrawn(); return {page: {}}; };',
        '  await t.test("loop", async () => {',
        '    for (const opts of [{gateway: true}, {gateway: false}]) {',
        '      const {page} = await open(lang, 1100, opts);',
        '      assert.equal(page, opts.gateway ? I18N.en : null);',
        '    }',
        '  });',
        '});',
      ].join('\n');
    const readerDictionary = dictionary.replace('module.exports = {strings}', 'module.exports = { strings }');
    // A direct proof from readerTest admits the shared target before the local-helper pass.
    write(path.join(libraryRoot, 'test/jsconfig.json'), JSON.stringify({
      ...readerProject, files: [path.basename(libraryTest), 'reader.test.cjs', 'strings.cjs', 'reader.cjs'],
    }));
    write(path.join(libraryRoot, '.codebase-memory.json'), JSON.stringify({
      node_test: {isolation: 'process', files: [libraryTest, readerTest]},
    }));
    const dictionaryReaderCases = [
      ['closed dictionary and options loop', loopReader, readerDictionary, true],
      ['changed dictionary function', loopReader, readerDictionary.replace('const twice = [];', 'const twice = ["changed"];')],
      ['shadowed loop binding', loopReader.replace('const {page} = await open',
        '{ const opts = 0; assert.equal(opts, 0); } const {page} = await open'), readerDictionary],
    ];
    for (const [name, source, strings, accepted = false] of dictionaryReaderCases) {
      const sources = {[libraryTest]: source, [readerTest]: testSource, 'test/strings.cjs': strings, [readerTarget]: readerSource};
      for (const [file, text] of Object.entries(sources)) write(path.join(libraryRoot, file), text);
      writeReaderManifest(sources);
      const result = collect({root: libraryRoot, maxSites: 24});
      assert.equal(result.facts.status, 'partial', result.facts.message);
      const readerRows = result.rows.sites.filter(([, , proof]) => proof.commonjs);
      assert.equal(readerRows.filter(([file]) => result.facts.files[file].path === readerTest).length, 2, name);
      const rows = readerRows.filter(([file]) => result.facts.files[file].path === libraryTest);
      assert.equal(rows.length, accepted ? 1 : 0, name);
      if (accepted) {
        const [file, site, proof] = rows[0];
        const declaration = result.rows.symbols[site.target_symbol - 1].declaration;
        assert.equal(result.facts.files[file].path, libraryTest);
        assert.equal(proof.target.reason, 'commonjs_const_target');
        assert.equal(declaration.path, readerTarget);
        assert.equal(declaration.sha256, hash(readerSource));
        assert.equal(Buffer.from(source).subarray(site.start, site.end).toString(), 'settingsDrawn()');
      }
    }
    console.log('verified dictionary Reader options loop and two rejected controls');

    writeReaderManifest(readerFiles);
    const unselected = collect({root: readerRoot, maxSites: 24});
    assert.equal(unselected.facts.status, 'partial', unselected.facts.message);
    assert(unselected.rows.sites.every(([, , proof]) => !proof.commonjs));
    const readerConfigPath = path.join(readerRoot, '.codebase-memory.json');
    const readerConfig = {node_test: {isolation: 'process', files: [readerTest]}};
    write(readerConfigPath, JSON.stringify(readerConfig));
    const selected = collect({root: readerRoot, maxSites: 24});
    assert.equal(selected.facts.status, 'partial', selected.facts.message);
    assert.equal(selected.facts.ledger.site_encoding, 'indexed_proof_v2');
    assert.deepEqual(selected.rows.types, unselected.rows.types);
    const added = selected.rows.sites.filter(([, , proof]) => proof.commonjs);
    assert.equal(added.length, 2);
    const [file, site, evidence] = added[0];
    const bytes = Buffer.from(testSource), targetBytes = Buffer.from(readerSource);
    assert.deepEqual(added.map(([, row]) => row.start),
      [bytes.indexOf('settingsDrawn()'), bytes.lastIndexOf('settingsDrawn()')]);
    assert.deepEqual(added[1][2], evidence);
    assert.equal(added[1][1].target_symbol, site.target_symbol);
    assert.equal(selected.facts.files[file].path, readerTest);
    assert.equal(site.start, bytes.indexOf('settingsDrawn()'));
    assert.equal(bytes.subarray(site.start, site.end).toString(), 'settingsDrawn()');
    assert.equal(site.dispatch, 'static');
    assert.deepEqual(evidence.target, {status: 'available', reason: 'commonjs_const_target'});
    assert.deepEqual(evidence.types, {status: 'unavailable', reason: 'proof_not_demanded'});
    const spans = evidence.commonjs;
    assert.equal(bytes.subarray(spans.require_start, spans.require_end).toString(), 'require("./reader.cjs")');
    assert.equal(bytes.subarray(spans.binding_start, spans.binding_end).toString(), 'settingsDrawn');
    assert.equal(targetBytes.subarray(spans.initializer_start, spans.initializer_end).toString(), '() => true');
    const target = selected.rows.symbols[site.target_symbol - 1];
    assert.equal(target.kind, 'ConstFunction');
    assert.equal(target.declaration.path, readerTarget);
    assert.equal(target.declaration.sha256, hash(readerSource));
    assert.equal(target.declaration.external, false);
    assert(selected.facts.chunks.find(chunk => chunk.path === readerTest).symbols.includes(target.id));
    const legacy = selected.rows.sites.filter(([, row]) => selected.rows.symbols[row.target_symbol - 1]?.name === 'legacy');
    assert.deepEqual(legacy.map(([, row]) => row.start).sort((a, b) => a - b),
      [bytes.indexOf('legacy()'), bytes.lastIndexOf('legacy()')]);
    assert(legacy.every(([, , proof]) => proof.target.reason === 'checker_context' && !proof.commonjs));

    for (const [source, legacyCount] of [
      [testSource.replace('await t.test(', 'void await t.test('), 2],
      [testSource.replace('t.after(', 'const shadow = (t) => t; t.after('), 2],
      [testSource.replace('t.after(', 'consume(t); t.after('), 1],
    ]) {
      write(path.join(readerRoot, readerTest), source);
      writeReaderManifest({...readerFiles, [readerTest]: source});
      const refused = collect({root: readerRoot, maxSites: 24});
      assert.equal(refused.facts.status, 'partial', refused.facts.message);
      assert.deepEqual(refused.rows.sites.filter(([, , proof]) => proof.commonjs).map(([, row]) => row.start),
        [Buffer.from(source).indexOf('settingsDrawn()')]);
      assert.equal(refused.rows.sites.filter(([, row, proof]) =>
        refused.rows.symbols[row.target_symbol - 1]?.name === 'legacy' &&
        proof.target.reason === 'checker_context' && !proof.commonjs).length, legacyCount);
    }

    const childCall = 'await t.test(title, async () => { legacy(); settingsDrawn(); });';
    const helperDeclaration = 'const setup = async () => { legacy(); settingsDrawn(); };';
    const helperBody = `${helperDeclaration}\nlegacy(); await setup();\n` +
      'for (const step of [0]) { await setup(); }\nawait setup();';
    const helperCases = [
      ['loop entries', helperBody, true],
      ['adjacent initialization', `${helperDeclaration}await setup(); legacy();`, true],
      ['property names', helperBody + '\nconst record = {setup: 0}; void record.setup;', true],
      ['early entry', 'await setup();\n' + helperBody],
      ['alias', helperBody.replace('await setup();', 'const saved = setup; await saved();')],
      ['shadow', helperBody.replace('await setup();', '{ const setup = async () => {}; await setup(); }')],
      ['callback escape', helperBody.replace('await setup();', 'queueMicrotask(setup);')],
      ['function boundary', helperBody.replace('await setup();',
        'const another = async () => { await setup(); }; await another();')],
      ['class boundary', helperBody.replace('await setup();', 'class Other { async enter() { await setup(); } }')],
      ['nested child', `await t.test('nested', async () => { ${helperBody} });`, false, 1],
      ['conditional initialization', helperBody.replace(helperDeclaration, `{ ${helperDeclaration} }`)],
      ['TDZ initializer', helperBody.replace(helperDeclaration,
        'const setup = (await setup(), async () => { legacy(); settingsDrawn(); });')],
      ['short circuit', helperBody.replace('await setup();', 'ready && await setup();')],
      ['consumed result', helperBody.replace('await setup();', 'const result = await setup();')],
      ['optional call', helperBody.replace('await setup();', 'await setup?.();')],
      ['argument', helperBody.replace('await setup();', 'await setup(1);')],
      ['parameter', helperBody.replace('setup = async ()', 'setup = async (value)')],
      ['synchronous helper', helperBody.replace('setup = async ()', 'setup = ()')],
      ['expression body', helperBody.replace(helperDeclaration, 'const setup = async () => settingsDrawn();')],
      ['multiple declarations', helperBody.replace('const setup =', 'const unused = 0, setup =')],
      ['mutable binding', helperBody.replace('const setup =', 'let setup =')],
    ];
    for (const [name, body, accepted = false, legacyCount = 2] of helperCases) {
      const source = testSource.replace(childCall, `await t.test(title, async () => { ${body} });`);
      assert.notEqual(source, testSource, name);
      write(path.join(readerRoot, readerTest), source);
      writeReaderManifest({...readerFiles, [readerTest]: source});
      const result = collect({root: readerRoot, maxSites: 24});
      assert.equal(result.facts.status, 'partial', result.facts.message);
      const bytes = Buffer.from(source);
      assert.deepEqual(result.rows.sites.filter(([, , proof]) => proof.commonjs).map(([, row]) => row.start),
        [bytes.indexOf('settingsDrawn()'), ...(accepted ? [bytes.lastIndexOf('settingsDrawn()')] : [])], name);
      assert.equal(result.rows.sites.filter(([, row, proof]) =>
        result.rows.symbols[row.target_symbol - 1]?.name === 'legacy' &&
        proof.target.reason === 'checker_context' && !proof.commonjs).length, legacyCount, name);
    }
    console.log('verified three Reader helper shapes and eighteen rejected controls');
    const argumentDeclaration = 'const open = async (ctl, q = "") => { settingsDrawn(); return {page: ctl, errors: []}; };';
    const argumentEntry = 'const {page, errors} = await open(ctl);';
    const argumentBody = `legacy(); ${argumentDeclaration}\nconst ctl = {seen: 0};\n` +
      `for (const step of [0]) { ${argumentEntry} ctl.seen++; }\n` +
      '{ const {page, errors} = await open(ctl, "?mode=panel"); }';
    const singleEntry = 'const {page, posted, errors} = await open({});';
    const singleBody = 'const open = async (ctl) => { settingsDrawn(); return {page: ctl, posted: [], errors: []}; }; ' +
      singleEntry;
    const argumentCases = [
      ['default and explicit string', argumentBody, true],
      ['mutable input and result names', argumentBody.replace('const ctl = {seen: 0};',
        'const ctl = {seen: 0}; ctl.deep = {}; ctl.deep.changed = true;')
        .replaceAll('{page, errors} = await open', '{view, failures} = await open'), true],
      ['property names', argumentBody + '\nconst record = {open: 0}; void record.open;', true],
      ['early entry', argumentBody.replace(argumentDeclaration, `const value = {}; { const {page, errors} = await open(value); } ${argumentDeclaration}`)],
      ['alias', argumentBody + '\nconst saved = open;'],
      ['shadow', argumentBody + '\n{ const open = async () => {}; await open(); }'],
      ['callback escape', argumentBody + '\nqueueMicrotask(open);'],
      ['function boundary', argumentBody.replace(argumentEntry, `const nested = async () => { ${argumentEntry} };`)],
      ['class boundary', argumentBody.replace(argumentEntry, `class Nested { async enter() { ${argumentEntry} } }`)],
      ['child boundary', argumentBody.replace(argumentEntry, `await t.test("nested", async () => { ${argumentEntry} });`)],
      ['standalone await', argumentBody.replace(argumentEntry, 'await open(ctl);')],
      ['plain result', argumentBody.replace(argumentEntry, 'const result = await open(ctl);')],
      ['disposable result', argumentBody.replace(argumentEntry, 'await using {page, errors} = await open(ctl);')],
      ['mutable result', argumentBody.replace(argumentEntry, 'let {page, errors} = await open(ctl);')],
      ['renamed result', argumentBody.replace(argumentEntry, 'const {page: view, errors} = await open(ctl);')],
      ['default result', argumentBody.replace(argumentEntry, 'const {page = {}, errors} = await open(ctl);')],
      ['rest result', argumentBody.replace(argumentEntry, 'const {page, ...errors} = await open(ctl);')],
      ['one result', argumentBody.replace(argumentEntry, 'const {page} = await open(ctl);')],
      ['three results', argumentBody.replace(argumentEntry, 'const {page, errors, other} = await open(ctl);')],
      ['duplicate result', argumentBody.replace(argumentEntry, 'const {page, page} = await open(ctl);')],
      ['multiple results', argumentBody.replace(argumentEntry, 'const {page, errors} = await open(ctl), other = 0;')],
      ['array result', argumentBody.replace(argumentEntry, 'const [page, errors] = await open(ctl);')],
      ['for initializer', argumentBody.replace(argumentEntry, 'for (const {page, errors} = await open(ctl); false;) {}')],
      ['for iterable', argumentBody.replace(argumentEntry, 'for (const {page, errors} of await open(ctl)) {}')],
      ['optional call', argumentBody.replace('await open(ctl);', 'await open?.(ctl);')],
      ['spread call', argumentBody.replace('await open(ctl);', 'await open(...[ctl]);')],
      ['object argument', argumentBody.replace('await open(ctl);', 'await open({seen: 0});')],
      ['call argument', argumentBody.replace('await open(ctl);', 'await open(fresh());')],
      ['member argument', argumentBody.replace('await open(ctl);', 'await open(record.ctl);')],
      ['parenthesized argument', argumentBody.replace('await open(ctl);', 'await open((ctl));')],
      ['no argument', argumentBody.replace('await open(ctl);', 'await open();')],
      ['extra argument', argumentBody.replace('await open(ctl);', 'await open(ctl, "", 0);')],
      ['identifier tail', argumentBody.replace('await open(ctl);', 'await open(ctl, query);')],
      ['template tail', argumentBody.replace('await open(ctl);', 'await open(ctl, ``);')],
      ['numeric tail', argumentBody.replace('await open(ctl);', 'await open(ctl, 0);')],
      ['no parameter default', argumentBody.replace('ctl, q = ""', 'ctl, q')],
      ['call parameter default', argumentBody.replace('ctl, q = ""', 'ctl, q = String()')],
      ['first parameter default', argumentBody.replace('ctl, q = ""', 'ctl = {}, q = ""')],
      ['duplicate parameter', argumentBody.replace('ctl, q = ""', 'ctl, ctl = ""')],
      ['destructured parameter', argumentBody.replace('ctl, q = ""', '{ctl}, q = ""')],
      ['rest parameter', argumentBody.replace('ctl, q = ""', 'ctl, ...q')],
      ['extra parameter', argumentBody.replace('ctl, q = ""', 'ctl, q = "", other')],
      ['mutable helper', argumentBody.replace('const open =', 'let open =')],
      ['multiple helpers', argumentBody.replace('const open =', 'const other = 0, open =')],
      ['single argument helper in native test', singleBody, true],
      ['single argument with identifier result', singleBody.replace(singleEntry,
        'const ctl = {}; const result = await open(ctl);'), true],
      ['single argument with renamed field', singleBody.replace('{page, posted, errors}', '{page: view, posted, errors}')],
      ['single argument with reordered fields', singleBody.replace('{page, posted, errors}', '{page, errors, posted}')],
      ['single argument with nonempty object', singleBody.replace('open({})', 'open({seen: 0})')],
      ['single argument with unawaited call', singleBody.replace('await open({})', 'open({})')],
      ['single argument with default parameter', singleBody.replace('async (ctl)', 'async (ctl = {})')],
      ['single argument with escaped helper', singleBody + ' consume(open);'],
      ['single argument with escaped test context', singleBody + ' consume(t);', false, false],
    ];
    for (const [name, body, accepted = false, closedContext = true] of argumentCases) {
      const source = testSource.replace('  legacy(); settingsDrawn();', body);
      assert.notEqual(source, testSource, name);
      write(path.join(readerRoot, readerTest), source);
      writeReaderManifest({...readerFiles, [readerTest]: source});
      const result = collect({root: readerRoot, maxSites: 24});
      assert.equal(result.facts.status, 'partial', result.facts.message);
      const bytes = Buffer.from(source);
      assert.deepEqual(result.rows.sites.filter(([, , proof]) => proof.commonjs).map(([, row]) => row.start),
        [...(accepted ? [bytes.indexOf('settingsDrawn()')] : []),
          ...(closedContext ? [bytes.lastIndexOf('settingsDrawn()')] : [])], name);
    }
    console.log('verified Reader argument helper shapes and rejected controls');

    const moduleDeclaration = 'async function open(t) { settingsDrawn(); return {page: t, errors: []}; }';
    const moduleEntry = 'const {page, errors} = await open(t);';
    const moduleTest = body => `test("module", async (t) => { ${body} });\n`;
    const moduleBody = moduleDeclaration + '\n' + moduleTest(moduleEntry);
    const moduleChild = 'await t.test("child", async () => { const {page, errors} = await open(b, l, w, q); });';
    const moduleNested = moduleDeclaration.replace('open(t)', 'open(b, l, w, q)').replace('page: t', 'page: b') +
      '\n' + moduleTest('const b = {}, l = "en", w = 1100, q = ""; ' + moduleChild);
    const moduleCases = [
      ['all entries and result forms', moduleBody + moduleTest('const bad = await open(t);'), true],
      ['module helper in an awaited subtest', moduleNested, true],
      ['unawaited module helper subtest', moduleNested.replace('await t.test', 't.test')],
      ['non-identifier module subtest argument', moduleNested.replace('await open(b, l, w, q)', 'await open(b, "en", w, q)')],
      ['six parameters in module loop', moduleBody.replace('open(t)', 'open(t, engine, lang, width, lead, posts)')
        .replace(moduleTest(moduleEntry), 'for (const engine of []) { ' +
          moduleTest('const {page, errors} = await open(t, engine, "en", 900, undefined, []);') + ' }\n' +
          moduleTest('const bad = await open(t, engine, lang, width, 2, posts);')), true],
      ['eight parameters and boolean default', moduleBody.replace('open(t)',
        'open(engine, lang, width, tab, posted, st, t, touch = false)')
        .replace(moduleTest(moduleEntry), moduleTest('const {page, errors} = await open(engine, "en", 900, "general", [], {}, t);') +
          moduleTest('const {page, errors} = await open(engine, lang, width, "general", posted, st, t, true);')), true],
      ['property keys', moduleBody + 'const record = {open: 0}; void record.open;', true],

      ['scalar array', moduleBody + moduleTest('const {page} = await open(["a", 1, false]);'), true],
      ['two defaults', moduleBody.replace('open(t)', 'open(t, width = 1100, states = [])'), true],
      ['empty object default', moduleBody.replace('open(t)', 'open(t, cfg = {})'), true],
      ['omitted tail parameter', moduleBody.replace('open(t)', 'open(t, cfg)'), true],
      ['three result fields', moduleBody.replace(moduleEntry, 'const {browser, page, errors} = await open(t);'), true],
      ['shorthand key and empty array', moduleBody + moduleTest('const out = await open({t, models: []});'), true],
      ['three defaults', moduleBody.replace('open(t)', 'open(t, a = 1, b = 2, c = 3)')],
      ['default call', moduleBody.replace('open(t)', 'open(t, v = make())')],
      ['array spread', moduleBody + moduleTest('const out = await open([...values]);')],
      ['array call', moduleBody + moduleTest('const out = await open([make()]);')],
      ['object spread', moduleBody + moduleTest('const out = await open({...values});')],
      ['object getter', moduleBody + moduleTest('const out = await open({get x() { return 1; }});')],
      ['computed key', moduleBody + moduleTest('const out = await open({[name]: 1});')],
      ['prototype key', moduleBody + moduleTest('const out = await open({__proto__: {}});')],
      ['object call', moduleBody + moduleTest('const out = await open({x: make()});')],
      ['nonempty nested object', moduleBody + moduleTest('const out = await open({x: {y: 0}});')],
      ['four result fields', moduleBody.replace(moduleEntry, 'const {browser, page, errors, extra} = await open(t);'), true],
      ['five result fields', moduleBody.replace(moduleEntry, 'const {browser, page, errors, extra, other} = await open(t);')],
      ['duplicate result fields', moduleBody.replace(moduleEntry, 'const {page, page} = await open(t);')],
      ['await using result', moduleBody + moduleTest('await using out = await open(t);')],
      ['undefined parameter', moduleBody.replace('open(t)', 'open(undefined)')],
      ['zero arguments with scalar default', moduleBody.replace('open(t)', 'open(t = 1)')
        .replace(moduleEntry, 'const out = await open();'), true],
      ['zero arguments with two defaults', moduleBody.replace('open(t)', 'open(t = 1, q = [])')
        .replace(moduleEntry, 'const out = await open();'), true],
      ['early registration', moduleTest(moduleEntry) + moduleBody],
      ['alias', moduleBody + 'const saved = open;'],
      ['export', moduleBody + 'module.exports = {open};'],
      ['rebound helper', moduleBody + 'open = other;'],
      ['callback escape', moduleBody + 'consume(open);'],
      ['shadow', moduleBody + moduleTest('const open = other;')],
      ['string parameter default', moduleBody.replace('open(t)', 'open(t, q = "")'), true],
      ['non-tail parameter default', moduleBody.replace('open(t)', 'open(t = false, q)')],
      ['duplicate parameters', moduleBody.replace('open(t)', 'open(t, t)')],
      ['destructured parameter', moduleBody.replace('function open(t)', 'function open({t})')],
      ['rest parameter', moduleBody.replace('function open(t)', 'function open(...t)')],
      ['zero parameters', moduleBody.replace('function open(t)', 'function open()')],
      ['nine parameters', moduleBody.replace('function open(t)', 'function open(t,a,b,c,d,e,f,g,h)')],
      ['optional call', moduleBody + moduleTest('const out = await open?.(t);')],
      ['spread call', moduleBody + moduleTest('const out = await open(...args);')],
      ['array hole', moduleBody + moduleTest('const out = await open([,]);')],
      ['nonempty object', moduleBody + moduleTest('const out = await open({x: 0});'), true],
      ['call argument', moduleBody + moduleTest('const out = await open(make());')],
      ['member argument', moduleBody + moduleTest('const out = await open(record.t);')],
      ['bigint argument', moduleBody + moduleTest('const out = await open(1n);')],
      ['missing argument', moduleBody + moduleTest('const out = await open();')],
      ['extra argument', moduleBody + moduleTest('const out = await open(t, false);')],
      ['mutable result', moduleBody + moduleTest('let out = await open(t);')],
      ['unawaited result', moduleBody + moduleTest('const out = open(t);')],
      ['chained result', moduleBody + moduleTest('const out = (await open(t)).page;')],
      ['multiple declarations', moduleBody + moduleTest('const out = await open(t), more = 0;')],
      ['renamed result', moduleBody + moduleTest('const {page: p, errors} = await open(t);')],
      ['default result', moduleBody + moduleTest('const {page = {}, errors} = await open(t);')],
      ['rest result', moduleBody + moduleTest('const {page, ...errors} = await open(t);')],
      ['for initializer result', moduleBody + moduleTest('for (const out = await open(t); false;) {}')],
      ['nested entry', moduleBody + moduleTest('nest(async () => { const out = await open(t); });')],
      ['class entry', moduleBody + moduleTest('class Other { async enter() { const out = await open(t); } }')],
      ['class target boundary', moduleBody.replace('settingsDrawn();', 'class Other { field = settingsDrawn(); }')],
      ['ordinary callback', moduleBody + 'test("other", async function(t) { const out = await open(t); });'],
      ['indirect registration', moduleBody + 'const route = test; route("other", async(t) => { const out = await open(t); });', false, true],
      ['subtest entry', moduleBody + moduleTest('await t.test("nested", async () => { const out = await open(t); });')],
      ['module entry', moduleBody + 'const out = open(0);'],
      ['recursive helper', moduleBody.replace('settingsDrawn();', 'const out = await open(t); settingsDrawn();')],
      ['nested helper declaration', '{ ' + moduleDeclaration + ' }\n' + moduleTest(moduleEntry)],
      ['generator helper', moduleBody.replace('function open', 'function* open')],
      ['synchronous helper', moduleBody.replace('async function open', 'function open')],
      ['target rebind', moduleBody + 'settingsDrawn = other;', false, true],
      ['require rebind', moduleBody + 'require = other;', false, true],
      ['eval', moduleBody + 'eval("open");', false, true],
    ];
    for (const [name, body, accepted = false, unsafe = false] of moduleCases) {
      const source = testSource.replace('test("direct",', `${body}\ntest("direct",`);
      write(path.join(readerRoot, readerTest), source);
      writeReaderManifest({...readerFiles, [readerTest]: source});
      const result = collect({root: readerRoot, maxSites: 24});
      assert.equal(result.facts.status, 'partial', result.facts.message);
      const offsets = [...source.matchAll(/settingsDrawn\(\)/g)].map(match => Buffer.byteLength(source.slice(0, match.index)));
      assert.equal(offsets.length, 3, name);
      assert.deepEqual(result.rows.sites.filter(([, , proof]) => proof.commonjs)
        .map(([, row]) => row.start).sort((a, b) => a - b), unsafe ? [] : offsets.slice(accepted ? 0 : 1), name);
    }
    console.log('verified direct and nested Reader module helpers and their rejected controls');

    const localDirect = moduleTest('t.after(() => {}); const load = async () => { settingsDrawn(); }; await load();');
    const localChild = 'await t.test("child", async () => { const {page, errors} = await open(lang, "url", true, ' +
      '{host: bridge, urls: ["url"]}); });';
    const localNested = moduleTest('const open = async (lang, at, web, over) => { settingsDrawn(); }; ' + localChild);
    const controllerNested = moduleTest(
      'const open = async (lang, ctl, url) => { settingsDrawn(); return {page: {}, errors: []}; }; ' +
      'await t.test("child", async () => { const ctl = {}; const {page, errors} = await open(lang, ctl, "url"); });');
    const controllerWait = 'const fresh = options => ({reads: [], ...options});\n' + moduleTest(
      'const open = async (lang, ctl, url, width) => { settingsDrawn(); return {}; }; ' +
      'await t.test("child", async () => { const panel = await open(lang, fresh({enabled: true}), "url", 900); ' +
      'await panel.waitForFunction(t => ["done"].some(s => s === t), "done"); });');
    const localCases = [
      ['direct zero-argument helper', localDirect, true],
      ['direct helper unawaited entry', localDirect.replace('await load()', 'load()')],
      ['direct helper escaped context', localDirect.replace('t.after', 'consume(t); t.after')],
      ['single subtest argument helper', localNested, true],
      ['subtest-local controller', controllerNested, true],
      ['mutable local controller', controllerNested.replace('const ctl = {};', 'let ctl = {};')],
      ['inline controller factory with browser callback', controllerWait, true],
      ['escaped TestContext in browser callback', controllerWait.replace('t => ["done"].some', 'value => ["done"].some')],
      ['subtest registered before helper', localNested.replace('const open =', localChild + ' const open =')],
      ['two child registrations', localNested.replace(localChild, localChild + ' ' + localChild)],
      ['array hole', localNested.replace('["url"]', '[, "url"]')],
      ['undefined first argument', localNested.replace('open(lang, "url"', 'open(undefined, "url"')],
      ['undefined option value', localNested.replace('host: bridge', 'host: undefined')],
      ['non-ASCII option value', localNested.replace('host: bridge', 'host: caf\u00e9')],
      ['nested helper entry', localNested.replace('const {page, errors}', 'consume(async () => { const {page, errors}')
        .replace('}); });', '}); }); });')],
    ];
    for (const [name, body, accepted = false] of localCases) {
      const source = testSource.replace('test("direct",', `${body}\ntest("direct",`);
      write(path.join(readerRoot, readerTest), source);
      writeReaderManifest({...readerFiles, [readerTest]: source});
      const result = collect({root: readerRoot, maxSites: 24});
      assert.equal(result.facts.status, 'partial', result.facts.message);
      const offsets = [...source.matchAll(/settingsDrawn\(\)/g)].map(match => Buffer.byteLength(source.slice(0, match.index)));
      assert.equal(offsets.length, 3, name);
      assert.deepEqual(result.rows.sites.filter(([, , proof]) => proof.commonjs)
        .map(([, row]) => row.start).sort((a, b) => a - b), offsets.slice(accepted ? 0 : 1), name);
    }
    console.log('verified Reader local helpers, subtest controllers and their rejected controls');

    const corsRoot = path.join(realmRoot, 'cors-reader');
    const corsTest = 'internal/gui/tests/cors-origins.test.cjs';
    const corsTarget = 'internal/gui/tests/reader.cjs';
    const warmupTest = 'internal/gui/tests/reader.test.cjs';
    const corsReader = readerSource.replace('() => true', '(page) => page');
    const corsSource = testSource.slice(0, testSource.indexOf('test("direct",')) + [
      'test("browser", async (t) => {',
      '  t.after(() => {});',
      '  await t.test("settings", async () => {',
      '    const browser = await chromium.launch();',
      '    const page = await browser.newPage();',
      '    await settingsDrawn(page);',
      '    const tr = (s) => page.evaluate((s) => t(s), s);',
      '    await tr("label");',
      '  });',
      '});',
      '[].join("");\n'.repeat(55),
    ].join('\n');
    write(path.join(corsRoot, corsTarget), corsReader);
    write(path.join(corsRoot, warmupTest), testSource);
    write(path.join(corsRoot, 'jsconfig.json'), JSON.stringify({...readerProject, files: [corsTest, corsTarget, warmupTest]}));
    for (const [label, source, selected, expected] of [
      ['lexical binding', corsSource, true, 1],
      ['unselected test', corsSource, false, 0],
      ['optional context call', corsSource.replace('t(s)', 't?.(s)'), true, 0],
      ['context escapes', corsSource.replace('t(s)', 'forward(t, s)'), true, 0],
      ['shadowed Reader binding', corsSource.replace('await settingsDrawn(page);',
        'await settingsDrawn(page); function settingsDrawn() {}'), true, 0],
    ]) {
      write(path.join(corsRoot, '.codebase-memory.json'), JSON.stringify({node_test: {
        isolation: 'process', files: selected ? [warmupTest, corsTest] : [warmupTest],
      }}));
      write(path.join(corsRoot, corsTest), source);
      writeReaderManifest({[corsTest]: source, [corsTarget]: corsReader, [warmupTest]: testSource});
      const result = collect({root: corsRoot, maxSites: 24});
      assert.equal(result.facts.status, 'partial', result.facts.message);
      const admitted = result.rows.sites.filter(([file, , proof]) =>
        result.facts.files[file].path === corsTest && proof.target.reason === 'commonjs_const_target');
      assert.equal(admitted.length, expected, label);
      if (expected) {
        const [, site] = admitted[0];
        assert.equal(Buffer.from(source).subarray(site.start, site.end).toString(), 'settingsDrawn(page)');
        assert.equal(result.rows.symbols[site.target_symbol - 1].declaration.path, corsTarget);
      }
    }
    console.log('verified CORS Reader binding and four rejected controls');

    const rollbackSource = testSource.replace('  legacy(); settingsDrawn();',
      '  function stay() { return true; } stay(); legacy(); settingsDrawn();')
      .replace('test("direct",', `${moduleBody}\ntest("direct",`);
    write(path.join(readerRoot, readerTest), rollbackSource);
    writeReaderManifest({...readerFiles, [readerTest]: rollbackSource});
    const beforeRollback = collect({root: readerRoot, maxSites: 24});
    const sameRow = beforeRollback.rows.sites.filter(([, , proof]) => proof.commonjs);
    assert.equal(sameRow.length, 3);
    assert.equal(new Set(sameRow.map(([file]) => file)).size, 1);
    const rollbackHelper = path.join(temporary, 'reader-output-rollback');
    for (const name of ['main.mjs', 'local-targets.mjs', 'type-rows.mjs', 'file-index.mjs',
      'browser-pages.mjs', 'node-resolution.cjs', 'session-records.mjs']) {
      const source = fs.readFileSync(path.join(repo, 'scripts/ts-project-facts', name), 'utf8');
      const instrumented = name === 'file-index.mjs' ? source.replace('export function writeFileIndex(',
        'export function writeFileIndex(...args) {\n' +
        '  const commonjs = args[0].sites.filter(site => site.proof?.commonjs);\n' +
        '  if (commonjs.length) {\n' +
        '    if (commonjs.length !== 3 || new Set(commonjs.map(site => site.path)).size !== 1)\n' +
        '      throw new Error("Expected both Reader passes in one coverage row");\n' +
        '    throw Object.assign(new Error("Forced Reader output rollback"), {outputByteLimit: true});\n' +
        '  }\n  return readerWriteFileIndex(...args);\n}\nfunction readerWriteFileIndex(') : source;
      if (name === 'file-index.mjs') assert.notEqual(instrumented, source);
      write(path.join(rollbackHelper, name), instrumented);
    }
    const rollbackProducer = (await import(pathToFileURL(path.join(rollbackHelper, 'main.mjs')))).collectFacts;
    const afterRollback = collect({root: readerRoot, maxSites: 24}, rollbackProducer);
    assert.equal(afterRollback.facts.status, 'partial', afterRollback.facts.message);
    assert(afterRollback.rows.sites.every(([, , proof]) => !proof.commonjs));
    const stays = result => result.rows.sites.filter(([, site]) =>
      result.rows.symbols[site.target_symbol - 1]?.name === 'stay');
    assert.equal(stays(beforeRollback).length, 1);
    assert.deepEqual(stays(afterRollback), stays(beforeRollback));
    const readerLoadStart = Buffer.byteLength(rollbackSource.slice(0, rollbackSource.indexOf('require("./reader.cjs")')));
    const retainedAfterReaderRollback = beforeRollback.rows.sites.filter(([, site, proof]) =>
      !proof.commonjs && beforeRollback.rows.symbols[site.target_symbol - 1]?.name !== 'legacy' &&
      site.start !== readerLoadStart);
    assert.deepEqual(afterRollback.rows.sites, retainedAfterReaderRollback);
    const beforeCoverage = beforeRollback.facts.coverage.find(row => row.path === readerTest);
    const afterCoverage = afterRollback.facts.coverage.find(row => row.path === readerTest);
    const removed = beforeRollback.rows.sites.length - afterRollback.rows.sites.length;
    assert.equal(removed, 6, 'Reader load, both legacy calls and all three const proofs must roll back');
    assert.deepEqual(afterCoverage, {...beforeCoverage, admitted_calls: beforeCoverage.admitted_calls - removed});
    assert.deepEqual(afterRollback.facts.coverage.filter(row => row.path !== readerTest),
      beforeRollback.facts.coverage.filter(row => row.path !== readerTest));
    assert.equal(afterRollback.facts.counts.raw_sites, beforeRollback.facts.counts.raw_sites - removed);
    assert.equal(afterRollback.facts.summary.accepted_calls, afterRollback.rows.sites.length);
    console.log('verified same-row old and module proof output rollback with a retained lexical target');

    const budgetRoot = path.join(realmRoot, 'reader-budget');
    const budgetFiles = {};
    for (const group of ['a', 'z']) {
      for (let index = 0; index < 37; index++) {
        const file = `${group}/${String(index).padStart(2, '0')}.test.cjs`;
        budgetFiles[file] = testSource.replace('  legacy(); settingsDrawn();', '  settingsDrawn();')
          .replace(childCall, '')
          .replace('test("direct",', index === 0 ? `${moduleBody}\ntest("direct",` : 'test("direct",');
      }
      budgetFiles[`${group}/reader.cjs`] = readerSource;
    }
    const fresh = Array.from({length: 9}, (_, index) => `a/00-new-${index}.test.cjs`);
    for (const file of fresh) budgetFiles[file] = testSource.slice(0, testSource.indexOf('test("direct",')) + moduleBody;
    for (const [file, text] of Object.entries(budgetFiles)) write(path.join(budgetRoot, file), text);
    for (const group of ['a', 'z']) write(path.join(budgetRoot, group, 'jsconfig.json'), JSON.stringify({
      ...readerProject, files: Object.keys(budgetFiles).filter(file => file.startsWith(`${group}/`))
        .map(file => file.slice(2)),
    }));
    write(path.join(budgetRoot, '.codebase-memory.json'), JSON.stringify({node_test: {
      isolation: 'process', files: Object.keys(budgetFiles).filter(file => file.endsWith('.test.cjs')),
    }}));
    writeReaderManifest(budgetFiles);
    const bounded = collect({root: budgetRoot, maxSites: 160});
    assert.equal(bounded.facts.status, 'partial', bounded.facts.message);
    const constRows = bounded.rows.sites.filter(([, , proof]) => proof.commonjs);
    assert.equal(new Set(constRows.map(([, row]) => row.contexts[0])).size, 2);
    const constSources = new Set();
    for (const [file, site] of constRows) {
      const caller = bounded.facts.files[file].path;
      constSources.add(caller);
      constSources.add(bounded.rows.symbols[site.target_symbol - 1].declaration.path);
      assert.notEqual(caller, fresh.at(-1));
    }
    assert.equal(constRows.length, 84);
    assert.equal(constSources.size, 84);
    for (const [file, text] of Object.entries(budgetFiles)) {
      if (!file.endsWith('.test.cjs') || file === fresh.at(-1)) continue;
      const rows = constRows.filter(([index]) => bounded.facts.files[index].path === file);
      assert.deepEqual(rows.map(([, row]) => row.start).sort((a, b) => a - b),
        [...text.matchAll(/settingsDrawn\(\)/g)].map(match => Buffer.byteLength(text.slice(0, match.index))), file);
    }
    console.log('verified two-Program old-first admission with 74 old rows, ten module rows and 84 sources');
    write(path.join(readerRoot, readerTest), testSource);
    writeReaderManifest(readerFiles);

    const legacyStarts = proof => {
      assert.equal(proof.facts.status, 'partial', proof.facts.message);
      assert(proof.rows.sites.every(([, , evidence]) => !evidence.commonjs));
      return proof.rows.sites.filter(([, row, evidence]) =>
        proof.rows.symbols[row.target_symbol - 1]?.name === 'legacy' &&
        evidence.target.reason === 'checker_context').map(([, row]) => row.start).sort((a, b) => a - b);
    };
    const legacyOffsets = [bytes.indexOf('legacy()'), bytes.lastIndexOf('legacy()')];
    const capResolver = async limit => {
      const helper = path.join(temporary, `capped-resolver-${limit}`);
      for (const name of helperFiles) {
        const source = fs.readFileSync(path.join(repo, 'scripts/ts-project-facts', name), 'utf8');
        const capped = name === 'node-resolution.cjs' ? source.replace('const MAX_RECORDS = 4096;',
          `const MAX_RECORDS = ${limit};`) : source;
        if (name === 'node-resolution.cjs') assert.notEqual(source, capped);
        write(path.join(helper, name), capped);
      }
      return (await import(pathToFileURL(path.join(helper, 'main.mjs')))).collectFacts;
    };
    const cappedProducer = await capResolver(1);
    const capped = collect({root: readerRoot, maxSites: 24}, cappedProducer);
    assert.deepEqual(legacyStarts(capped), legacyOffsets);
    assert.equal(capped.facts.context.node_resolution, null);
    const oldReaderRows = ({rows}) => rows.sites.filter(([, , proof]) => !proof.commonjs)
      .map(([file, {target_symbol, ...site}, proof]) => {
        const {id, ...target} = rows.symbols[target_symbol - 1];
        return [file, site, proof, target];
      });
    assert.deepEqual(oldReaderRows(capped), oldReaderRows(selected));
    assert.deepEqual(capped.rows.types, selected.rows.types);

    const secondReader = 'reader-second.test.cjs';
    const secondTest = `test/${secondReader}`;
    write(path.join(readerRoot, secondTest), testSource);
    write(readerProjectPath, JSON.stringify({...readerProject, files: [...readerProject.files, secondReader]}));
    write(readerConfigPath, JSON.stringify({node_test: {isolation: 'process', files: [readerTest, secondTest]}}));
    writeReaderManifest({...readerFiles, [secondTest]: testSource});
    const bothReaders = collect({root: readerRoot, maxSites: 24});
    assert.equal(bothReaders.rows.sites.filter(([, , proof]) => proof.commonjs).length, 4);
    const lateCappedProducer = await capResolver(selected.facts.context.node_resolution.observations.length);
    const lateCapped = collect({root: readerRoot, maxSites: 24}, lateCappedProducer);
    assert.deepEqual(legacyStarts(lateCapped), [...legacyOffsets, ...legacyOffsets].sort((a, b) => a - b));
    assert.equal(lateCapped.facts.context.node_resolution, null);
    assert.deepEqual(oldReaderRows(lateCapped), oldReaderRows(bothReaders));
    assert(lateCapped.rows.symbols.every(symbol => symbol.name !== 'settingsDrawn'));
    write(readerProjectPath, JSON.stringify(readerProject));
    write(readerConfigPath, JSON.stringify(readerConfig));
    writeReaderManifest(readerFiles);

    const hashbang = '#!/usr/bin/env node\n';
    for (const file of [readerTest, readerTarget]) {
      const withHashbang = hashbang + readerFiles[file];
      write(path.join(readerRoot, file), withHashbang);
      writeReaderManifest({...readerFiles, [file]: withHashbang});
      const shifted = file === readerTest ? Buffer.byteLength(hashbang) : 0;
      assert.deepEqual(legacyStarts(collect({root: readerRoot, maxSites: 24})),
        legacyOffsets.map(offset => offset + shifted));
      write(path.join(readerRoot, file), readerFiles[file]);
    }
    writeReaderManifest(readerFiles);
    write(readerConfigPath, JSON.stringify({...readerConfig,
      secondary_setting: JSON.parse('['.repeat(65) + '0' + ']'.repeat(65)),
    }));
    assert.deepEqual(legacyStarts(collect({root: readerRoot, maxSites: 24})), legacyOffsets);

    // Many sites reusing one binding must not spend the native scan budget on repeated file walks.
    const repeatedCalls = 240;
    const wideSource = testSource.replace('  legacy(); settingsDrawn();',
      '  legacy(); ' + 'settingsDrawn(); '.repeat(repeatedCalls)).replace('[].join("");\n'.repeat(40),
      '[].join("");\n'.repeat(600) + '0;\n'.repeat(7000));
    write(path.join(readerRoot, readerTest), wideSource);
    writeReaderManifest({...readerFiles, [readerTest]: wideSource});
    write(readerConfigPath, JSON.stringify(readerConfig));
    const wide = collect({root: readerRoot, maxSites: 512});
    assert.equal(wide.facts.status, 'partial', wide.facts.message);
    assert.equal(wide.rows.sites.filter(([, , proof]) => proof.commonjs).length, repeatedCalls + 1);
    assert.equal(wide.rows.sites.filter(([, , proof]) => !proof.commonjs).length, 4);

    const boundaryRoot = path.join(realmRoot, 'reader-boundary');
    const boundaryFiles = {};
    const boundaryTests = [];
    for (const [directory, count] of [['left', 37], ['right', 38]]) {
      const tests = Array.from({length: count}, (_, i) => `${String(i).padStart(2, '0')}.test.cjs`);
      const config = {compilerOptions: {allowJs: true, checkJs: false, target: 'ES2022', module: 'NodeNext',
        types: ['node'], typeRoots: [path.join(installedModules, '@types')]}, files: [...tests, 'reader.cjs']};
      write(path.join(boundaryRoot, directory, 'jsconfig.json'), JSON.stringify(config));
      boundaryFiles[`${directory}/reader.cjs`] = readerSource;
      for (const test of tests) {
        const relative = `${directory}/${test}`;
        boundaryTests.push(relative);
        boundaryFiles[relative] = testSource;
      }
    }
    for (const [file, text] of Object.entries(boundaryFiles)) write(path.join(boundaryRoot, file), text);
    write(path.join(boundaryRoot, '.codebase-memory.json'), JSON.stringify({
      node_test: {isolation: 'process', files: boundaryTests},
    }));
    write(manifest, JSON.stringify({files: Object.entries(boundaryFiles)
      .map(([path, text]) => ({path, sha256: hash(text)})),
    compact_ledger_descriptors: true, indexed_proof_rows: true, indexed_package_ids: true}));
    const boundary = collect({root: boundaryRoot, maxSites: 512});
    assert.equal(boundary.facts.status, 'partial', boundary.facts.message);
    assert.equal(boundary.facts.context.projects.length, 2);
    const admitted = new Set(boundary.rows.sites.filter(([, , proof]) => proof.commonjs)
      .map(([file]) => boundary.facts.files[file].path));
    assert.deepEqual([...admitted].sort(), boundaryTests.slice(0, -1));
    const retained = boundary.rows.sites.filter(([, row]) => boundary.rows.symbols[row.target_symbol - 1]?.name === 'legacy');
    assert.equal(retained.length, boundaryTests.length * 2);
    assert.equal(retained.filter(([file]) => boundary.facts.files[file].path === boundaryTests.at(-1)).length, 2);

    write(path.join(realmRoot, 'jsconfig.json'), JSON.stringify({
      compilerOptions: {allowJs: true, checkJs: false, target: 'ES2022', module: 'NodeNext',
        types: ['node'], typeRoots: [path.join(installedModules, '@types')]},
      files: ['realm.cjs'],
    }));
    const realmSource = [
      '// 页面',
      'const {chromium, webkit} = require("playwright-core");',
      'async function fixture(preferWebkit) {',
      '  const browser = await (preferWebkit ? webkit.launch() : chromium.launch());',
      '  const page = await browser.newPage();',
      '  const result = {page, state: {settings: {}}};',
      '  return result;',
      '}',
      'async function destructured() {',
      '  const {page:p} = await fixture(false);',
      '  await p.evaluate(() => load());',
      '}',
      'async function projected() {',
      '  const f = await fixture(true), p = f.page;',
      '  f.state.settings.saved = true;',
      '  await p.evaluate(() => { window.refreshed = load(); });',
      '}',
      'async function counterfeit() {',
      '  const fake = {evaluate: fn => fn()};',
      '  await fake.evaluate(() => load());',
      '  const typed = /** @type {import("playwright-core").Page} */ (/** @type {any} */ (fake));',
      '  await typed.evaluate(() => load());',
      '}',
      '[].join("");\n'.repeat(40),
    ].join('\n');
    const collectRealm = (source, produce = collectFacts, extraFiles = {}) => {
      write(path.join(realmRoot, 'realm.cjs'), source);
      for (const [name, text] of Object.entries(extraFiles)) write(path.join(realmRoot, name), text);
      write(manifest, JSON.stringify({files: Object.entries({'realm.cjs': source, ...extraFiles})
        .map(([path, text]) => ({path, sha256: hash(text)}))}));
      const chunkIndexDir = path.join(temporary, `realm-index-${++counter}`);
      const facts = produce({...options, root: realmRoot, maxSites: 24, chunkIndexDir});
      assert.equal(facts.status, 'partial', facts.message);
      assert(facts.counts.observed_calls > 24);
      const raw = fs.readFileSync(path.join(chunkIndexDir, 'facts.jsonl'));
      const sites = facts.ledger.sites.map(({offset, byte_length}) =>
        JSON.parse(raw.subarray(offset, offset + byte_length)));
      return {facts, sites};
    };
    const realmSites = sites => sites.filter(site => site.proof.page_realm);
    const sourceBytes = Buffer.from(realmSource);
    const unrestrictedRealm = collectRealm(realmSource);
    const acceptedRealm = realmSites(unrestrictedRealm.sites);
    assert.deepEqual(acceptedRealm.map(site => {
      const {callback_span, evaluate_span} = site.proof.page_realm;
      assert.equal(sourceBytes.subarray(site.start, site.end).toString(), 'load()');
      assert.equal(sourceBytes.subarray(site.callee_start, site.callee_end).toString(), 'load');
      assert.equal(site.dispatch, 'unknown');
      assert.equal(site.target_symbol, 0);
      assert.equal(site.target_package, '');
      for (const proof of [site.proof.target, site.proof.types]) {
        assert.equal(proof.status, 'unavailable');
        assert.equal(proof.reason, 'browser_page_realm');
      }
      return [sourceBytes.subarray(...callback_span).toString(), sourceBytes.subarray(...evaluate_span).toString()];
    }), [
      ['() => load()', 'p.evaluate(() => load())'],
      ['() => { window.refreshed = load(); }', 'p.evaluate(() => { window.refreshed = load(); })'],
    ]);
    for (const source of [
      realmSource.replace('p = f.page;', 'p = f.page; p.evaluate = fn => fn();'),
      realmSource.replace('p = f.page;', 'p = f.page; p.locator("body").page().evaluate = fn => fn();'),
      realmSource.replace('p = f.page;', 'p = f.page; f.page = {evaluate: fn => fn()};'),
      realmSource.replace('f.state.settings.saved = true;', 'f.state = {settings: {}};'),
      realmSource + '\nObject.defineProperty(Object.prototype, "evaluate", {value: fn => fn()});',
    ]) assert.deepEqual(realmSites(collectRealm(source).sites), [], source);
    const realmLexical = collectRealm(realmSource.replace('  await p.evaluate(() => load());',
      '  await p.evaluate(() => { function load() { return 1; } load(); });')).sites;
    assert.equal(realmSites(realmLexical).length, 1);
    assert(realmLexical.some(site => site.proof.lexical?.name === 'load'));
    const boundedHelper = path.join(temporary, 'bounded-helper');
    const cap = unrestrictedRealm.facts.ledger.byte_length +
      Buffer.byteLength(JSON.stringify(unrestrictedRealm.facts)) + 1 - 128;
    for (const name of helperFiles) {
      const source = fs.readFileSync(path.join(repo, 'scripts/ts-project-facts', name), 'utf8');
      const clamped = name === 'file-index.mjs' ? source.replace('const MAX_BYTES = 32 * 1024 * 1024;',
        `const MAX_BYTES = ${cap};`) : source;
      if (name === 'file-index.mjs') assert.notEqual(source, clamped);
      write(path.join(boundedHelper, name), clamped);
    }
    const boundedProducer = (await import(pathToFileURL(path.join(boundedHelper, 'main.mjs')))).collectFacts;
    const boundedRealm = collectRealm(realmSource, boundedProducer);
    assert.deepEqual(boundedRealm.sites, unrestrictedRealm.sites.filter(site => !site.proof.page_realm));
    assert.equal(boundedRealm.facts.counts.raw_sites, unrestrictedRealm.facts.counts.raw_sites - 2);
    assert(boundedRealm.facts.context.projects[0].dependencies.length <
      unrestrictedRealm.facts.context.projects[0].dependencies.length);
    assert(!boundedRealm.facts.context.node_resolution.observations.some(row => row.request === './lib/coreBundle'));
    const secondRealmConfig = JSON.parse(fs.readFileSync(path.join(realmRoot, 'jsconfig.json'), 'utf8'));
    secondRealmConfig.files = ['../realm.cjs', 'entry.cjs'];
    const secondRealmConfigPath = path.join(realmRoot, 'second/jsconfig.json');
    write(secondRealmConfigPath, JSON.stringify(secondRealmConfig));
    const entry = {'second/entry.cjs': 'const marker = 1;\n'};
    const twoVotes = collectRealm(realmSource, collectFacts, entry);
    assert.equal(twoVotes.facts.coverage.filter(row => row.path === 'realm.cjs').length, 2);
    assert.equal(realmSites(twoVotes.sites).length, 2);
    assert(realmSites(twoVotes.sites).every(site => site.contexts.length === 2));
    write(path.join(realmRoot, 'second/fake.d.ts'), 'export declare const chromium: any, webkit: any;\n');
    secondRealmConfig.compilerOptions.paths = {'playwright-core': ['./fake.d.ts']};
    write(secondRealmConfigPath, JSON.stringify(secondRealmConfig));
    const oneVote = collectRealm(realmSource, collectFacts, entry);
    assert.equal(oneVote.facts.coverage.filter(row => row.path === 'realm.cjs').length, 2);
    const callStart = acceptedRealm.map(site => site.start);
    assert(oneVote.sites.every(site => site.path !== 'realm.cjs' || !callStart.includes(site.start)));
    assert(!oneVote.facts.context.node_resolution.observations.some(row => row.request === './lib/coreBundle'));
    console.log('verified two page realm proofs and their fallback controls');
  }
  console.log('proof producer self-test passed');
}
try {
  if (configSessionOnly) {
    testInstalledConfigSession();
    testPreviewRouteSessions();
    console.log('verified config sessions, same-page preview routes and rejected variants');
  } else if (routeRequestsOnly || dateConstructorsOnly) {
    const realmRoot = path.join(temporary, 'r');
    writePlaywrightFixture(realmRoot);
    if (routeRequestsOnly) await testRouteRequests(realmRoot);
    if (dateConstructorsOnly) testDateConstructors(realmRoot);
  } else {
    testInstalledConfigSession();
    testPreviewRouteSessions();
    await testProofProducer();
  }
} finally {
  const actual = fs.realpathSync.native(temporary);
  assert.equal(path.dirname(actual).toLowerCase(), fs.realpathSync.native(parent).toLowerCase());
  assert(path.basename(actual).startsWith('producer-'));
  fs.rmSync(actual, {recursive: true, force: true});
}
