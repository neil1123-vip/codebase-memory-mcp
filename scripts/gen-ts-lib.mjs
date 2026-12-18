#!/usr/bin/env node
// Generate the bounded native declaration snapshot from installed, pinned packages.
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import {createRequire} from 'node:module';

const require = createRequire(import.meta.url);
const root = path.resolve(import.meta.dirname, '..');
const args = process.argv.slice(2).filter(arg => arg !== '--check');
const modules = path.resolve(args[0] || path.join(root, 'graph-ui/node_modules'));
const output = path.resolve(args[1] ||
  path.join(root, 'internal/cbm/lsp/generated/ts_library_data.h'));
const versions = {'typescript': '5.9.3', '@types/node': '20.19.43',
  'playwright-core': '1.62.1', 'playwright': '1.62.1'};
for (const [name, version] of Object.entries(versions)) {
  const actual = JSON.parse(fs.readFileSync(path.join(modules, name, 'package.json'))).version;
  assert.equal(actual, version, `${name}: unsupported declaration version`);
}
const ts = require(path.join(modules, 'typescript/lib/typescript.js'));
const roots = ['typescript/lib/lib.es2022.d.ts', 'typescript/lib/lib.dom.d.ts',
  '@types/node/index.d.ts', 'playwright-core/types/types.d.ts', 'playwright/types/test.d.ts']
  .map(p => path.join(modules, p));
const program = ts.createProgram(roots, {target: ts.ScriptTarget.ES2022,
  module: ts.ModuleKind.NodeNext, moduleResolution: ts.ModuleResolutionKind.NodeNext,
  strict: true, skipLibCheck: true, types: [], noEmit: true});
assert.equal(program.getSyntacticDiagnostics().length, 0, 'invalid declaration input');
const checker = program.getTypeChecker();
const source = program.getSourceFile(roots[0]);
const globals = new Map(checker.getSymbolsInScope(source, ts.SymbolFlags.Type | ts.SymbolFlags.Value)
  .map(s => [s.name, s]));
const exportsOf = file => new Map(checker.getExportsOfModule(
  checker.getSymbolAtLocation(program.getSourceFile(file))).map(s => [s.name, s]));
const playwright = exportsOf(roots[3]);
const testExports = exportsOf(roots[4]);
const seeds = [
  ['ecma', 'String', 'startsWith,endsWith,includes,trim,toLowerCase,toUpperCase,split,slice,substring,charAt,indexOf,replace'],
  ['web', 'URL', 'pathname,href,host,hostname,search,searchParams,origin,toString,toJSON'],
  ['web', 'URLSearchParams', 'get,getAll,set,has,append,delete,toString'],
  ['dom', 'Document', 'documentElement,querySelector,querySelectorAll,getElementById,createElement'],
  ['dom', 'Element', 'classList,querySelector,querySelectorAll,getAttribute,setAttribute,click,remove'],
  ['dom', 'HTMLElement', 'classList,querySelector,querySelectorAll,getAttribute,setAttribute,click,focus'],
  ['dom', 'DOMTokenList', 'toggle,add'],
  ['dom', 'Window', 'document,location'],
  ['dom', 'Location', 'pathname,href,search'],
  ['node', 'Buffer', 'toString,subarray,slice,readUInt32LE,writeUInt32LE'],
  ['playwright', 'Page', 'route,unroute,evaluate,evaluateHandle,goto,url,locator,context'],
  ['playwright', 'Route', 'request,fulfill,continue,abort,fallback,fetch'],
  ['playwright', 'Request', 'url,method,headers,postData,postDataJSON,response'],
  ['playwright', 'Browser', 'newPage,newContext,close,contexts'],
  ['playwright', 'BrowserContext', 'newPage,route,unroute,pages,close'],
  ['playwright', 'BrowserType', 'launch,launchPersistentContext,connect'],
  ['playwright', 'Locator', 'click,fill,count,textContent,allTextContents,locator'],
];
const selected = new Map();
const canonical = new Map();
for (const [env, name, members] of seeds) {
  const symbol = (env === 'playwright' ? playwright : globals).get(name);
  assert(symbol, `missing ${env}.${name}`);
  const qn = `__cbm_lib.${env}.${name}`;
  selected.set(qn, {symbol, members: members.split(',')});
  canonical.set(symbol, qn);
}
for (const [global, name, members] of [
  ['Buffer', 'BufferConstructor', 'from,alloc,allocUnsafe,isBuffer,concat,byteLength'],
  ['process', 'Process', 'cwd,nextTick,exit'],
]) {
  const value = globals.get(global);
  assert(value, `missing node global ${global}`);
  const type = checker.getTypeOfSymbolAtLocation(value, value.valueDeclaration);
  const symbol = type.getSymbol();
  const qn = `__cbm_lib.node.${name}`;
  selected.set(qn, {symbol, members: members.split(','), valueType: type});
  canonical.set(symbol, qn);
}
// ECMA primitives keep their existing native wrapper types.
const types = [];
const interned = new Map();
function intern(kind, name = '', children = [], keys = []) {
  const key = JSON.stringify([kind, name, children, keys]);
  if (interned.has(key)) return interned.get(key);
  const id = types.length;
  types.push({kind, name, children, keys});
  interned.set(key, id);
  return id;
}
const unknown = intern('UNKNOWN');
function encode(type, depth = 0) {
  if (!type || depth > 8) return unknown;
  const flags = type.flags;
  if (flags & (ts.TypeFlags.Any | ts.TypeFlags.Unknown | ts.TypeFlags.Conditional |
    ts.TypeFlags.IndexedAccess | ts.TypeFlags.Index)) return unknown;
  for (const [flag, name] of [[ts.TypeFlags.StringLike, 'string'], [ts.TypeFlags.NumberLike, 'number'],
    [ts.TypeFlags.BooleanLike, 'boolean'], [ts.TypeFlags.Void, 'void'],
    [ts.TypeFlags.Null, 'null'], [ts.TypeFlags.Undefined, 'undefined'],
    [ts.TypeFlags.Never, 'never']]) {
    if (flags & flag) return intern('BUILTIN', name);
  }
  if (flags & ts.TypeFlags.TypeParameter) {
    const constraint = checker.getBaseConstraintOfType(type);
    if (constraint && canonical.has(constraint.getSymbol())) return encode(constraint, depth + 1);
    return intern('TYPE_PARAM', type.symbol?.name || '');
  }
  if (type.isUnion()) {
    return type.types.length <= 12
      ? intern('UNION', '', type.types.map(t => encode(t, depth + 1))) : unknown;
  }
  const symbol = type.getSymbol();
  if (canonical.has(symbol)) return intern('NAMED', canonical.get(symbol));
  const name = symbol?.name;
  if (['Array', 'ReadonlyArray', 'Promise'].includes(name)) {
    const args = checker.getTypeArguments(type);
    return intern('TEMPLATE', name === 'ReadonlyArray' ? 'Array' : name,
      args.map(t => encode(t, depth + 1)));
  }
  const calls = checker.getSignaturesOfType(type, ts.SignatureKind.Call);
  if (calls.length === 1) return signature(calls[0], depth + 1);
  // TestType's callable overloads share the title/body shape; retain just that
  // signature. Method members (beforeEach etc.) remain a future surface.
  if (name === 'TestType') {
    const call = calls.find(s => s.parameters.length === 2);
    if (call) return signature(call, depth + 1);
  }
  if (type.isIntersection() || !name || name === '__type') {
    const props = checker.getPropertiesOfType(type);
    // Only fixture object shapes are projected in this pilot. Arbitrary options
    // and recursive structural types remain unknown instead of guessed names.
    const fields = props.filter(p => ['page', 'browser', 'context', 'request'].includes(p.name));
    if (fields.length) {
      return intern('STRUCT', '', fields.map(p =>
        encode(checker.getTypeOfSymbolAtLocation(p, p.valueDeclaration || p.declarations[0]),
          depth + 1)), fields.map(p => p.name));
    }
  }
  return unknown;
}
function signature(sig, depth = 0) {
  if (sig.parameters.length > 15 || depth > 8) return unknown;
  const params = sig.parameters.map(p => encode(checker.getTypeOfSymbolAtLocation(p,
    p.valueDeclaration || p.declarations[0]), depth + 1));
  return intern('FUNC', '', [...params, encode(sig.getReturnType(), depth + 1)]);
}
const members = [];
for (const [owner, {symbol, members: names, valueType}] of selected) {
  const type = valueType || checker.getDeclaredTypeOfSymbol(symbol);
  for (const name of names) {
    const member = checker.getPropertyOfType(type, name);
    if (!member) continue;
    const mt = checker.getTypeOfSymbolAtLocation(member,
      member.valueDeclaration || member.declarations[0]);
    const calls = checker.getSignaturesOfType(mt, ts.SignatureKind.Call);
    if (calls.length) {
      for (const sig of calls) {
        const browser = ['evaluate', 'evaluateHandle'].includes(name) ? 1 : 0;
        members.push({owner, name, type: signature(sig), method: 1,
          min: sig.minArgumentCount, browser});
      }
    } else members.push({owner, name, type: encode(mt), method: 0, min: 0, browser: 0});
  }
}
const bindings = [];
const constructorInstances = new Map();
for (const name of ['URL', 'URLSearchParams']) {
  const symbol = globals.get(name);
  const value = checker.getTypeOfSymbolAtLocation(symbol, symbol.valueDeclaration);
  const signatures = checker.getSignaturesOfType(value, ts.SignatureKind.Construct);
  assert(signatures.length, `missing ${name} constructor`);
  const instances = new Set(signatures.map(sig => encode(sig.getReturnType())));
  assert.equal(instances.size, 1, `ambiguous ${name} constructor instance`);
  const type = [...instances][0];
  assert.equal(types[type].kind, 'NAMED', `unknown ${name} constructor instance`);
  assert.equal(types[type].name, `__cbm_lib.web.${name}`);
  constructorInstances.set(name, type);
}
for (const [name, env] of [['document', 2], ['window', 2], ['URL', 3], ['URLSearchParams', 3]]) {
  const typeName = name === 'document' ? 'Document' : name === 'window' ? 'Window' : name;
  const type = [...selected].find(([qn]) => qn.endsWith(`.${typeName}`));
  bindings.push({owner: '', name, type: constructorInstances.get(name) ??
    intern('NAMED', type[0]), env});
}
for (const [name, type] of [['Buffer', 'BufferConstructor'], ['process', 'Process']]) {
  bindings.push({owner: '', name, type: intern('NAMED', `__cbm_lib.node.${type}`), env: 1});
}
for (const name of ['URL', 'URLSearchParams']) {
  bindings.push({owner: '__cbm_lib.node.UrlModule', name,
    type: constructorInstances.get(name), env: 1});
}
bindings.push({owner: '__cbm_lib.node.BufferModule', name: 'Buffer',
  type: intern('NAMED', '__cbm_lib.node.BufferConstructor'), env: 1});
for (const name of ['chromium', 'firefox', 'webkit']) {
  const symbol = playwright.get(name);
  assert(symbol, `missing export ${name}`);
  bindings.push({owner: '__cbm_lib.playwright.Module', name,
    type: encode(checker.getTypeOfSymbolAtLocation(symbol,
      symbol.valueDeclaration || symbol.declarations[0])), env: 1});
}
const test = testExports.get('test');
assert(test, 'missing playwright test export');
bindings.push({owner: '__cbm_lib.playwright.TestModule', name: 'test',
  type: encode(checker.getTypeOfSymbolAtLocation(test, test.valueDeclaration)), env: 1});
assert(types.some(t => t.kind === 'STRUCT' && t.keys.includes('page')),
  'fixture callback page type was not generated');
assert(members.some(m => m.owner.endsWith('.Route') && m.name === 'request' &&
  types[m.type].kind === 'FUNC'), 'Route.request missing');
for (const [owner, name, target] of [
  ['Document', 'documentElement', 'HTMLElement'],
  ['Element', 'classList', 'DOMTokenList'],
  ['HTMLElement', 'classList', 'DOMTokenList'],
]) {
  const field = members.find(m => m.owner === `__cbm_lib.dom.${owner}` && m.name === name);
  assert(field && !field.method && types[field.type].kind === 'NAMED' &&
    types[field.type].name === `__cbm_lib.dom.${target}`, `missing ${owner}.${name} type`);
}
for (const name of ['toggle', 'add']) {
  assert(members.some(m => m.owner === '__cbm_lib.dom.DOMTokenList' && m.name === name &&
    m.method && types[m.type].kind === 'FUNC'), `DOMTokenList.${name} missing`);
}
const inputs = program.getSourceFiles().filter(s => s.fileName.endsWith('.d.ts'))
  .map(s => [path.relative(modules, s.fileName).replaceAll('\\', '/'),
    crypto.createHash('sha256').update(s.text).digest('hex')])
  .sort(([a], [b]) => a < b ? -1 : a > b ? 1 : 0);
const fingerprint = crypto.createHash('sha256').update(JSON.stringify(inputs)).digest('hex');
const q = v => JSON.stringify(v);
let children = [], keys = [];
const rows = types.map(t => {
  const first = children.length;
  children.push(...t.children);
  keys.push(...t.children.map((_, i) => t.keys[i] || ''));
  return `    {CBM_TYPE_${t.kind}, ${q(t.name)}, ${first}, ${t.children.length}},`;
});
const text = [
  '// AUTO-GENERATED by scripts/gen-ts-lib.mjs. Do not edit.',
  `// Schema 1; packages ${JSON.stringify(versions)}`,
  `// Declaration closure SHA-256: ${fingerprint}`,
  '// A bounded declaration surface; unsupported type forms remain UNKNOWN.',
  '#ifndef CBM_TS_LIBRARY_DATA_H', '#define CBM_TS_LIBRARY_DATA_H',
  'typedef struct { CBMTypeKind kind; const char *name; int first, count; } TSLibType;',
  'typedef struct { const char *owner, *name; int type, method, min, browser; } TSLibMember;',
  'typedef struct { const char *owner, *name; int type, env; } TSLibBinding;',
  'static const TSLibType ts_lib_types[] = {', ...rows, '};',
  `static const int ts_lib_children[] = {${children.join(', ')}};`,
  `static const char *const ts_lib_keys[] = {${keys.map(q).join(', ')}};`,
  'static const char *const ts_lib_owners[] = {',
  ...[...selected.keys(), '__cbm_lib.playwright.Module', '__cbm_lib.playwright.TestModule',
    '__cbm_lib.node.UrlModule', '__cbm_lib.node.BufferModule']
    .map(v => `    ${q(v)},`), '    NULL,', '};',
  'static const TSLibMember ts_lib_members[] = {',
  ...members.map(m => `    {${q(m.owner)}, ${q(m.name)}, ${m.type}, ${m.method}, ${m.min}, ${m.browser}},`),
  '};', 'static const TSLibBinding ts_lib_bindings[] = {',
  ...bindings.map(b => `    {${q(b.owner)}, ${q(b.name)}, ${b.type}, ${b.env}},`),
  '};', '#endif', '',
].join('\n');
if (process.argv.includes('--check')) {
  assert.equal(fs.readFileSync(output, 'utf8'), text, 'generated snapshot differs');
} else fs.writeFileSync(output, text);
console.log(`TS declaration snapshot: ${types.length} types, ${members.length} members; ${fingerprint}`);
