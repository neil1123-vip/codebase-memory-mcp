#!/usr/bin/env node
import assert from 'node:assert/strict';
import path from 'node:path';
import {createRequire} from 'node:module';
import {collectLocalTargets} from './local-targets.mjs';

const require = createRequire(import.meta.url);
const ts = require(path.resolve(import.meta.dirname, '../../graph-ui/node_modules/typescript'));
assert.equal(ts.version, '5.9.3');
let cases = 0;
function collect(text, {name = 'main.ts', extra = {}, options = {}, allowModuleScope = false,
  closureScan = false, inventoryPasses = closureScan ? 3 : 2} = {}) {
  const root = path.resolve(import.meta.dirname, '../../.tmp-local-target-tests');
  const files = new Map(Object.entries({[name]: text, ...extra})
    .map(([file, content]) => [path.join(root, file).replaceAll('\\', '/'), content]));
  const compilerOptions = {target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS,
    noLib: true, noResolve: true, allowJs: true, checkJs: true, noEmit: true, ...options};
  const host = ts.createCompilerHost(compilerOptions, true);
  const exists = host.fileExists, read = host.readFile;
  const typescriptLib = path.dirname(ts.getDefaultLibFilePath(compilerOptions));
  const defaultLibrary = file => !compilerOptions.noLib && path.dirname(file) === typescriptLib;
  host.fileExists = file => files.has(file.replaceAll('\\', '/')) || defaultLibrary(file) && exists(file);
  host.readFile = file => files.get(file.replaceAll('\\', '/')) ?? (defaultLibrary(file) ? read(file) : undefined);
  host.getSourceFile = (file, languageVersion) => {
    const text = host.readFile(file);
    return text === undefined ? undefined : ts.createSourceFile(file, text, languageVersion, true);
  };
  host.writeFile = () => assert.fail('Tests must never emit or execute target code');
  const program = ts.createProgram({rootNames: [...files.keys()], options: compilerOptions, host});
  const source = program.getSourceFile(path.join(root, name).replaceAll('\\', '/'));
  let checks = 0, nodes = 0, declarations = 0;
  const count = node => {
    nodes++;
    if (ts.isFunctionDeclaration(node) || ts.isVariableDeclaration(node)) declarations++;
    ts.forEachChild(node, count);
  };
  count(source);
  const facts = collectLocalTargets(ts, program, [{source}], () => checks++, allowModuleScope);
  assert(checks >= nodes, 'check must run on every visited AST node');
  assert(checks <= inventoryPasses * nodes + declarations + facts.callCount + 3,
    'collector must keep candidate and closure validation bounded');
  assert.equal(facts.callCount, facts.sources[0].calls);
  cases++;
  return {program, source, facts: facts.sources[0],
    targets: facts.sources[0].targets.map(({call, decl}) =>
      ({call: call.getText(source), declaration: decl.name.text}))};
}
const accepted = (text, expected = ['local()'], options) => {
  const result = collect(text, options);
  assert.deepEqual(result.targets.map(item => item.call), expected, text);
  assert(result.targets.every(item => item.declaration === 'local'));
  return result;
};
const refused = (text, options) => accepted(text, [], options);
const body = statements => `export {}; function outer() { function local() {} ${statements} }`;

const normal = accepted(body('local(); function nested() { local(); }'),
  ['local()', 'local()'], {extra: {'broken.ts': 'export const broken: Missing = 1;'}});
assert(normal.program.getSemanticDiagnostics().some(item => item.code === 2304));
assert.equal(normal.facts.calls, 2);
accepted(body('unrelatedMissingName; local();'));
accepted('export {}; function outer() { function local(value: Missing) {} local(1); }',
  ['local(1)']);
accepted('export {}; const outer = () => { function local() {} return local(); };');
accepted('export {}; class Container { run() { function local() {} return local(); } }');
refused(body('function nested(value = local()) {}'));
refused(body('function nested(value = () => local()) {}'));
accepted(body('const identity = <T>(value: T) => value; local();'), ['local()'],
  {name: 'main.mts'});
accepted(body('local();'), ['local()'], {name: 'main.cts'});
accepted('export {}; function outer() { function local() {} return local(); }',
  ['local()'], {name: 'main.tsx'});
refused('export {}; function outer() { function local() {} return <local />; }',
  {name: 'main.tsx'});
accepted('exports.result = function outer() { function local() {} return local(); };',
  ['local()'], {name: 'main.cjs'});
accepted('export function outer() { function local() {} return local(); }',
  ['local()'], {name: 'main.mjs'});
accepted('exports.result = function outer() { function local() {} return local(); };',
  ['local()'], {name: 'main.js'});
refused('function outer() { function local() {} local(); }');
refused('export {}; function local() {} local();');
const moduleScope = {allowModuleScope: true};
accepted('function local() {} export {}; local()', ['local()'], moduleScope);
accepted('import "./other"; function local() {} export const value = local();',
  ['local()'], {...moduleScope, extra: {'other.ts': 'export {}'}});
refused('function local() {} local()', {...moduleScope,
  options: {moduleDetection: ts.ModuleDetectionKind.Force}});
refused('exports.value = 1; function local() {} local()', {...moduleScope, name: 'main.cjs'});
refused('export {}; function local() {} function change() { local = () => {}; } local()',
  moduleScope);
refused('export {}; function local() {} function other(local) { local(); }', moduleScope);
refused('export function local() {} local()', moduleScope);
refused('export {}; const \\u0061 = 1; function local() {} local()', moduleScope);
refused('export {}; class A { #\\u0061 = 1; } function local() {} local()', moduleScope);
refused('export as namespace Foo; function local() {} local()', moduleScope);
const constBody = statements => `function outer() { ${statements} }`;
const classicScript = {...moduleScope, name: 'main.js'};
const direct = 'const local = () => 1; local();';
accepted(constBody(direct), ['local()'], classicScript);
const checkClosure = {...classicScript, closureScan: true};
const captured = statements => collect(constBody(statements), checkClosure).targets
  .filter(item => item.declaration === 'local').map(item => item.call);
const closure = 'const local = () => 1; { const run = () => local(); return run(); }';
assert.deepEqual(captured(closure), ['local()']);
assert.deepEqual(captured('const local = () => 1; const run = function () { return local(); }; run();'), ['local()']);
assert.deepEqual(captured(
  'const local = () => 1; const run = () => local(); const later = () => run(); later();'), ['local()']);
assert.deepEqual(captured('const local = () => 1; ((async () => { await ((() => local())()); }))();'),
  ['local()']);
accepted('(() => { const local = () => 1; local(); })();', ['local()'], classicScript);
for (const statements of [
  'const local = () => 1; (() => { const run = () => local(); run(); })();',
  'const local = () => 1; const run = () => (() => local())(); run();',
  'const local = () => 1; page.evaluate(() => (() => local())());',
  'const local = () => 1; (async () => { await (() => local())().then(other); })();',
  'const local = () => 1; (async () => { await (() => local())()`tag`; })();',
  'const local = () => 1; (() => local())?.();',
  'const local = () => 1; (() => local())`tag`;',
  'const local = () => 1; ((value = local()) => value)();',
  'const local = () => 1; ((local) => local())(other);',
  'const run = () => local(); const local = () => 1; run();',
  'const local = () => 1; run(); const run = () => local();',
  'const local = () => 1; function run() { return local(); } run();',
  'const local = () => 1; const run = () => local(); page.evaluate(run); run();',
  'const local = () => 1; const run = () => local(); run(); return run;',
  'const local = () => 1; const run = () => local(); run(); obj.value = run;',
  'const local = () => 1; const run = () => local(); run(); return {run};',
  'const local = () => 1; const run = () => local(); const later = () => page.evaluate(run); later();',
  'const local = () => 1; const run = () => local(); const later = (run) => run(); later(other);',
  'const local = () => 1; const run = () => local(); function later(value = run()) { return value; } later();',
  'const local = () => 1; const run = (local) => local(); run(other);',
  'const local = () => 1; const run = (value = local()) => value; run();',
  'const local = () => 1; const run = () => local(); run(); run = other;',
  'const local = () => 1; const run = function inner() { local(); return inner; }; run();',
  'const local = () => 1; const run = function () { local(); return arguments.callee; }; run();',
  'const local = () => 1; const run = () => local(); run?.();',
]) assert.deepEqual(captured(statements), [], statements);
const siblingConsts = 'function a() { const local = () => 1; local(1); } ' +
  'function b() { const local = function named() {}; local(2); }';
const siblingProof = accepted(siblingConsts, ['local(1)', 'local(2)'], classicScript);
assert.notEqual(siblingProof.facts.targets[0].decl, siblingProof.facts.targets[1].decl);
accepted('const c = local => local(); ' + siblingConsts + ' function d(local) { local(); }',
  ['local(1)', 'local(2)'], classicScript);
for (const prefix of ['with ({}) {} ', 'eval(\"\"); '])
  refused(prefix + siblingConsts, classicScript);
for (const indirect of ['(0, eval)("local = other")', '(0 /* zero */, /* eval */ eval) /* call */ ("")'])
  accepted(`const other = () => ${indirect}; ` + siblingConsts, ['local(1)', 'local(2)'], classicScript);
for (const evalReference of ['(eval)("")', '(0, eval)?.("")', '(0, 0, eval)("")',
  '(0, eval)', '(0x0, eval)("")', '(0, \\u0065val)("")', '((0, eval))("")', '(0, eval)<any>("")'])
  refused(`const other = () => ${evalReference}; ` + siblingConsts, moduleScope);
refused(body('(0, eval)(""); local();'));
refused(constBody('(0, eval)(""); const local = () => 0; local = other; local();'), classicScript);
for (const addition of ['local = 0; ', 'function c(){ const local = () => 3; local(3); } '])
  refused(siblingConsts.replace('local(1);', 'local(1); ' + addition), classicScript);
accepted(siblingConsts.replace('local(1);', 'local(1); function c(){local(3);}'),
  ['local(1)', 'local(2)'], classicScript);
refused(constBody(direct), {name: 'main.js'});
accepted(constBody('local(0); const local = function named() {}; if (true) local(1);'),
  ['local(1)'], moduleScope);
for (const statement of [
  'let local = () => {}; local();',
  'var local = () => {}; local();',
  'const local = external; local();',
  'const local = function* () {}; local();',
  'const local = () => {}, another = local();',
  'const local = () => { local(); };',
  'const local = () => {}; function nested() { local(); } nested();',
  'const local = () => {}; class Nested { field = local(); }',
  'const local = () => {}; local(); local = other;',
  'const local = () => {}; { const local = other; local(); } local();',
  '{ const local = () => {}; local(); }',
]) refused(constBody(statement), moduleScope);
refused('export {}; const local = () => {}; local();', moduleScope);
refused('export {}; function outer() { { function local() {} local(); } }');
refused('export {}; function outer() { switch (1) { case 1: function local() {} local(); } }');
refused('export {}; namespace Hidden { function outer() { function local() {} local(); } }');
refused('export {}; declare function outer() { function local() {} local(); }');
refused('export {}; declare namespace Hidden { function outer() { function local() {} local(); } }');
refused('export {}; declare class Hidden { run() { function local() {} local(); } }');
refused('export {}; abstract class Hidden { abstract value = (() => {' +
  'function local() {} return local(); })(); }');
refused(body('namespace Hidden { export const value = local(); }'));
refused(body('declare namespace Hidden { export const value = local(); }'));
refused(body('declare const value = local();'));
refused(body('interface Hidden { [local()]: unknown }'));
refused(body('type Hidden = { [local()]: unknown };'));
refused(body('const enum Hidden { value = local() }'));
refused(body('enum Hidden { value = local() }'));
refused('export {}; function outer() { interface Hidden { [(() => {' +
  'function local() {} return local(); })()]: unknown } }');
refused(body('local();'), {name: 'main.d.ts'});
refused(body('local();'), {name: 'main.jsx'});
refused('export {}; function outer(value = local()) { function local() {} return value; }');
refused('export {}; function outer(value = () => local()) { function local() {} return value; }');

for (const statement of [
  'local = () => {}; local();',
  'local += 1; local();',
  'local ||= () => {}; local();',
  'function nested() { local = () => {}; } local();',
  '({value: local} = object); local();',
  '({local} = object); local();',
  '[local] = values; local();',
  '[local = other] = values; local();',
  '({value: local = other} = object); local();',
  'for (local of values) {} local();',
  'for (local in object) {} local();',
  'for ([local] of values) {} local();',
  'local++; local();',
  '--local; local();',
  '(local as any) = other; local();',
  'var local = other; local();',
  'function nested(local) { local(); } local();',
  'function nested() { var local; } local();',
  'const {value: local} = object; local();',
  'try {} catch (local) { local(); } local();',
  'const named = function local() {}; local();',
  'const named = class local {}; local();',
  'class local {} local();',
  'interface local {} local();',
  'type local = number; local();',
  'function nested<local>() {} local();',
  'function local() {} local();',
]) refused(body(statement));
for (const name of ['main.js', 'main.cjs', 'main.mjs']) {
  refused('export {}; function outer(local) { function local() {} local(); }', {name});
  refused(body('var local = function other() {}; local();'), {name});
}
refused('import local from "elsewhere"; export {}; ' +
  'function outer() { function local() {} local(); }');
refused('import * as local from "elsewhere"; export {}; ' +
  'function outer() { function local() {} local(); }');
refused('import {other as local} from "elsewhere"; export {}; ' +
  'function outer() { function local() {} local(); }');
refused('import local = require("elsewhere"); export {}; ' +
  'function outer() { function local() {} local(); }');
refused('import {other} from "elsewhere"; ' +
  'function outer() { function local() {} return local(); } local = other;');
refused('export {}; function outer() { function local(): void; function local() {} local(); }');
refused('export {}; function outer() { function local() {} local(); const = ; }');
refused('export {}; function outer() { function local() {} local(); let duplicate; let duplicate; }');
for (const expression of ['eval("local = other")', '(eval)("local = other")',
  '((eval))("local = other")', '(eval as any)("local = other")',
  'eval!("local = other")', '(eval satisfies any)("local = other")',
  '(eval<any>)("local = other")']) refused(body(`${expression}; local();`));
refused(body('with (object) { local(); }'));
refused('export {}; function outer() { function arguments() {} arguments(); }');
refused('export {}; function outer() { function eval() {} eval(); }');
const excluded = accepted(body('new local(); local?.(); object.local(); local();'),
  ['local?.()', 'local()']);
assert.equal(excluded.facts.calls, 4);
const many = collect('export {}; function outer() { ' +
  Array.from({length: 20}, (_, index) => `function local${index}() {} local${index}();`).join('') +
  ' }');
assert.equal(many.targets.length, 20);

const forwarded = `
const {test} = require('node:test');
/** @type {import('playwright-core').Page} */
const page = {};
function serve(answer) {
  return async (route) => {
    const json = () => route.fulfill();
    return answer(json);
  };
}
test('route', async () => {
  await page.route('**/*', serve((json) => { return json(); }));
});
`;
const forwardingOptions = {name: 'forwarding.cjs', allowModuleScope: true, closureScan: true, extra: {
  'node_modules/@types/node/test.d.ts':
    'declare module "node:test" { export function test(name: string, callback: () => unknown): void; }',
  'node_modules/playwright-core/types/types.d.ts': `declare module "playwright-core" {
    export interface Page { route(pattern: string, callback: (value: any) => unknown): Promise<void>; }
  }`,
}};
const forwardingRows = source => collect(source, forwardingOptions).facts.targets.filter(target => target.forwarding);
assert.equal(forwardingRows(forwarded).length, 1);
assert.equal(forwardingRows(forwarded.replace('{test}', '{ /* import */ test }')
  .replace("require('node:test')", "require(/* module */ 'node:test')")
  .replace('(answer)', '(/* slot */ answer)').replace('answer(json)', 'answer(/* value */ json)')
  .replace('serve((json)', 'serve((/* param */ json)')).length, 1);
for (const source of [
  forwarded.replace('return json();', String.raw`{ const jso\u006e = alternate; return json(); }`),
  forwarded.replace('return json();', String.raw`jso\u006e = alternate; return json();`),
  forwarded.replace('return answer(json);', String.raw`const answe\u0072 = alternate; return answer(json);`),
  forwarded.replace('return answer(json);', String.raw`answe\u0072 = alternate; return answer(json);`),
  String.raw`requi\u0072e = alternate;` + '\n' + forwarded,
]) assert.equal(forwardingRows(source).length, 0, source);

const promiseFactory = `
const {test} = require('node:test');
/** @type {import('playwright-core').Page} */
const page = {};
function serve(pending) {
  return async (route) => {
    const json = () => route.fulfill();
    return pending.then(() => json());
  };
}
test('fresh', async () => {
  await page.route('**/*', serve(new Promise(done => done())));
});
test('resolved', async () => {
  await page.route('**/*', serve(Promise.resolve()));
});
`;
const promises = source => collect(source, {...forwardingOptions, inventoryPasses: 4, options: {
  noLib: false, noResolve: false, lib: ['lib.es5.d.ts', 'lib.es2015.promise.d.ts'],
}}).facts.targets.filter(target => target.deferred?.kind === 'promise_parameter');
assert.deepEqual(promises(promiseFactory).map(row => row.deferred.factorySlot), [0]);
for (const source of [
  promiseFactory + '\nmodule.exports = {serve};',
  promiseFactory + '\nserve(process.argv[2]);',
  promiseFactory.replace('Promise.resolve()', '{then: page.evaluate}'),
  promiseFactory.replace('serve(Promise.resolve())', 'serve(...[], Promise.resolve())'),
  promiseFactory.replace("page.route('**/*', serve(Promise.resolve()))", "page.evaluate('**/*', serve(Promise.resolve()))"),
  promiseFactory.replace('return pending.then', 'const alias = pending; return pending.then'),
  promiseFactory + '\nPromise.prototype.then = other;',
]) assert.deepEqual(promises(source), [], source);

const both = collectLocalTargets(ts, normal.program,
  normal.program.getSourceFiles().map(source => ({source})), () => {});
assert.equal(both.sources.length, 2);
assert.equal(both.callCount, 2);
assert.deepEqual(both.sources.map(item => item.targets.length), [2, 0]);

const checker = normal.program.getTypeChecker();
const bindingOnly = new Proxy(checker, {get(object, key) {
  if (/^(getType|getResolvedSignature|getSignature|getReturnType)/.test(String(key)))
    throw new Error(`Type API must not be used: ${String(key)}`);
  return object[key];
}});
const programBindingOnly = new Proxy(normal.program, {get(object, key) {
  return key === 'getTypeChecker' ? () => bindingOnly : object[key];
}});
assert.equal(collectLocalTargets(ts, programBindingOnly, [{source: normal.source}],
  () => {}).sources[0].targets.length, 2);

const sentinel = new Error('stop');
assert.throws(() => collectLocalTargets(ts, normal.program, [{source: normal.source}],
  () => { throw sentinel; }), error => error === sentinel);
assert.throws(() => collectLocalTargets(ts, normal.program,
  [{source: {...normal.source}}], () => {}), /unique Program source/);
assert.throws(() => collectLocalTargets(ts, normal.program,
  [{source: normal.source}, {source: normal.source}], () => {}), /unique Program source/);
console.log(`local targets: ${cases} real TypeScript cases passed`);
