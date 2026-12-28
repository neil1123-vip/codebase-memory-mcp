#!/usr/bin/env node
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import {createRequire} from 'node:module';
import {spawnSync} from 'node:child_process';
import {pathToFileURL} from 'node:url';
import {collectFacts, utf8Offsets} from './main.mjs';

const repo = path.resolve(import.meta.dirname, '../..');
const temporaryRoot = path.join(repo, '.tmp-compiler-rollout/ts/context-probes');
fs.mkdirSync(temporaryRoot, {recursive: true});
const temporary = fs.mkdtempSync(path.join(temporaryRoot, 'ts-facts-'));
const root = path.join(temporary, 'project');
const tool = process.argv[2] || path.join(repo, 'graph-ui/node_modules/typescript');
const hash = value => crypto.createHash('sha256').update(value).digest('hex');
const write = (file, text) => {
  fs.mkdirSync(path.dirname(file), {recursive: true});
  fs.writeFileSync(file, text);
};
const manifest = path.join(temporary, 'manifest.json');
const config = {extends: './base.json', compilerOptions: {plugins: [{name: './never-run.cjs'}]},
  include: ['*.ts']};
const base = {compilerOptions: {strict: true, target: 'ES2022', lib: ['ES2022'], types: [],
  module: 'CommonJS', moduleResolution: 'Node'}};
const api = "export function target(value: number): number { return value; }\r\n";
const source = '\uFEFF// \u4E2D\u6587\uD83D\uDE00\r\n' + [
  "import {target} from './api';",
  "import {external} from 'dep';",
  'interface Service { run(value: number): number; }',
  'declare const service: Service;',
  'declare const opaque: any;',
  'function withCallback(callback: (value: string) => void): void {}',
  'function withUnknown(callback: (value: unknown) => void): void {}',
  'export function probe() {',
  '  target(1);',
  '  Math.max(1, 2);',
  '  const callback: (value: number) => number = target;',
  '  callback(2);',
  '  service.run(3);',
  '  opaque(4);',
  '  external(5);',
  '  withCallback(value => value.trim());',
  '  withUnknown(value => {});',
  '}',
  'let mutable: typeof target = target;',
  'mutable = target;',
  'mutable(6);',
  '',
].join('\r\n');
const dep = path.join(root, 'node_modules/dep/index.d.ts');
const options = {root, manifest, typescript: tool, cache: path.join(temporary, 'cache'),
  budgetMs: 30000};
const setManifest = (names = ['api.ts', 'main.ts']) => write(manifest, JSON.stringify({files:
  names.map(name => ({path: name, sha256: hash(fs.readFileSync(path.join(root, name)))}))}));
const site = (facts, text) => {
  const start = Buffer.byteLength(source.slice(0, source.indexOf(text)), 'utf8');
  return facts.sites.find(item => item.path === 'main.ts' && item.start === start &&
    item.end === start + Buffer.byteLength(text, 'utf8'));
};
function complete(facts) {
  assert.equal(facts.status, 'ok', JSON.stringify(facts.diagnostics || facts.message));
  assert.equal(facts.complete, true);
  return facts;
}
function indexedFacts(index, directory) {
  assert.equal(index.schema, 3);
  assert.equal(index.kind, 'typescript_chunk_index');
  assert.equal(index.profile, 'file_index_v1');
  assert.deepEqual([index.types, index.symbols, index.sites], [[], [], []]);
  const raw = fs.readFileSync(path.join(directory, index.ledger.file));
  assert.equal(raw.length, index.ledger.byte_length);
  assert.equal(hash(raw), index.ledger.sha256);
  let offset = 0;
  const result = {};
  for (const kind of ['types', 'symbols', 'sites']) {
    result[kind] = index.ledger[kind].map((entry, position) => {
      assert.equal(entry.offset, offset);
      const line = raw.subarray(offset, offset + entry.byte_length);
      offset += entry.byte_length;
      assert.equal(line.at(-1), 10);
      assert.equal(hash(line), entry.sha256);
      const value = JSON.parse(line.toString('utf8'));
      if (kind === 'types') {
        assert(['type', 'signature'].includes(value.domain));
        assert(Number.isInteger(value.depth) && value.depth >= 0 && value.depth <= 10);
        assert.equal(value.row.id, position + 1);
        return value.row;
      }
      if (kind === 'symbols') assert.equal(value.id, position + 1);
      return value;
    });
  }
  assert.equal(offset, raw.length);
  assert.equal(raw.length + Buffer.byteLength(JSON.stringify(index)) <= 32 * 1024 * 1024, true);
  return result;
}
function comparableRows(facts) {
  // Separate checker runs can change only the counter suffix of computed display names.
  return JSON.parse(JSON.stringify({types: facts.types, symbols: facts.symbols, sites: facts.sites},
    (key, value) => key === 'name' && typeof value === 'string' && value.startsWith('__@')
      ? value.replace(/@\d+$/, '@checker') : value));
}
try {
  write(path.join(root, 'tsconfig.json'), JSON.stringify(config));
  write(path.join(root, 'base.json'), JSON.stringify(base));
  write(path.join(root, 'never-run.cjs'), "throw new Error('Project code must not run');\n");
  write(path.join(root, 'api.ts'), api);
  write(path.join(root, 'main.ts'), source);
  write(dep, 'export declare function external(value: number): number;\n');
  write(path.join(root, 'node_modules/dep/package.json'), JSON.stringify(
    {name: 'dep', version: '1.0.0', types: 'index.d.ts'}));
  setManifest();
  const first = complete(collectFacts(options));
  assert.equal(first.helper_version, '1.1.0');
  assert.equal(first.cache.hit, false);
  assert.equal(first.context.project.mode, 'configured');
  assert.deepEqual(first.context.discovery, {mode: 'default',
    probes: [{path: `${first.root}/tsconfig.json`, exists: true}]});
  assert.equal(first.context.helper_sha256, hash(JSON.stringify(
    ['main.mjs', 'local-targets.mjs', 'type-rows.mjs', 'file-index.mjs', 'browser-pages.mjs',
      'node-resolution.cjs', 'session-records.mjs'].map(name =>
      [name, hash(fs.readFileSync(new URL(name, import.meta.url)))]))));
  for (const project of first.context.projects) {
    assert(Array.isArray(project.probes));
    for (const probe of project.probes) {
      assert.deepEqual(Object.keys(probe).sort(), ['args', 'method', 'result']);
      assert.equal(probe.args.length, 1);
      assert.equal(typeof probe.args[0], 'string');
      assert(!['readDirectory', 'getDirectories'].includes(probe.method));
      if (probe.method !== 'getEnvironmentVariable') {
        assert(path.isAbsolute(probe.args[0]));
        assert.equal(probe.args[0], path.resolve(probe.args[0]).replaceAll('\\', '/'));
      }
      if (probe.method === 'entries' && probe.result) {
        for (const names of [probe.result.files, probe.result.directories]) {
          assert.deepEqual(names, [...names].sort());
          assert(names.every(name => name !== '.' && name !== '..' && !name.includes('/')));
        }
      }
    }
    assert(project.probes.some(probe => probe.method === 'entries'));
  }
  const direct = site(first, 'target(1)');
  assert.equal(direct.dispatch, 'static');
  const target = first.symbols.find(symbol => symbol.id === direct.target_symbol);
  assert.equal(target.declaration.path, 'api.ts');
  assert.equal(target.declaration.sha256, hash(api));
  assert.equal(Buffer.from(api).subarray(target.declaration.name_start,
    target.declaration.name_end).toString(), 'target');
  assert.equal(Buffer.from(source).subarray(direct.callee_start,
    direct.callee_end).toString(), 'target');
  assert.equal(site(first, 'callback(2)').dispatch, 'function_value');
  assert.equal(site(first, 'service.run(3)').dispatch, 'interface');
  assert.equal(site(first, 'opaque(4)').dispatch, 'unknown');
  assert.equal(site(first, 'opaque(4)').type_flags.any, true);
  assert.equal(site(first, 'external(5)').dispatch, 'external');
  assert.equal(site(first, 'Math.max(1, 2)').dispatch, 'external');
  assert.equal(site(first, 'mutable(6)').dispatch, 'function_value');
  const contextual = site(first, 'withCallback(value => value.trim())').contextual_params[0];
  assert.equal(contextual.argument, 0);
  const parameter = first.types.find(type => type.id === contextual.parameters[0].type);
  assert.equal(parameter.name, 'string');
  assert.equal(contextual.parameters[0].type_flags.any, false);
  assert.equal(site(first, 'withUnknown(value => {})').contextual_params[0]
    .parameters[0].type_flags.unknown, true);
  const firstWarm = complete(collectFacts(options));
  assert.equal(firstWarm.cache.hit, true);
  assert.equal(firstWarm.cache.rebuilt_projects, 0);
  assert.equal(firstWarm.cache.reused_projects, 1);
  assert.equal(firstWarm.cache.key, first.cache.key);
  assert.deepEqual(firstWarm.context, first.context);
  const indexDirectory = path.join(temporary, 'single-index');
  const indexed = complete(collectFacts({...options, chunkIndexDir: indexDirectory}));
  assert.equal(indexed.cache.hit, false, 'The new rich transport must skip resident project caches');
  assert.equal(indexed.cache.reused_projects, 0);
  assert.deepEqual(comparableRows(indexedFacts(indexed, indexDirectory)), comparableRows(first));
  assert.deepEqual(indexed.context, first.context);
  const lateIndexDirectory = path.join(temporary, 'late-index');
  const indexOpen = fs.openSync, indexWrite = fs.writeSync;
  let indexFd, indexChanged = false;
  fs.openSync = function(file, ...args) {
    const fd = Reflect.apply(indexOpen, this, [file, ...args]);
    if (file === path.join(lateIndexDirectory, 'facts.jsonl')) indexFd = fd;
    return fd;
  };
  fs.writeSync = function(fd, ...args) {
    const result = Reflect.apply(indexWrite, this, [fd, ...args]);
    if (fd === indexFd && !indexChanged) {
      indexChanged = true;
      write(path.join(root, 'api.ts'), `${api}// changed after ledger write\n`);
    }
    return result;
  };
  try {
    const lateIndex = collectFacts({...options, chunkIndexDir: lateIndexDirectory});
    assert.equal(indexChanged, true);
    assert.equal(lateIndex.status, 'context_changed');
    assert.equal(lateIndex.complete, false);
    assert.deepEqual(lateIndex.sites, []);
    assert.equal(fs.existsSync(path.join(lateIndexDirectory, 'facts.jsonl')), false);
  } finally {
    fs.openSync = indexOpen;
    fs.writeSync = indexWrite;
    write(path.join(root, 'api.ts'), api);
  }
  const failedRowCache = path.join(temporary, 'failed-row-cache');
  const rowOpen = fs.openSync, rowWrite = fs.writeSync;
  let rowFd, rowDirectory;
  fs.openSync = function(file, ...args) {
    const fd = Reflect.apply(rowOpen, this, [file, ...args]);
    if (typeof file === 'string' && path.basename(file) === 'rows.jsonl') {
      rowFd = fd;
      rowDirectory = path.dirname(file);
    }
    return fd;
  };
  fs.writeSync = function(fd, ...args) {
    if (fd === rowFd) throw new Error('Injected type row write failure');
    return Reflect.apply(rowWrite, this, [fd, ...args]);
  };
  try {
    const failedRows = collectFacts({...options, cache: failedRowCache});
    assert(rowDirectory, 'The rich encoder must reach the row store');
    assert.equal(failedRows.complete, false);
    assert.match(failedRows.message, /Injected type row write failure/);
    assert.deepEqual(failedRows.types, []);
    assert.deepEqual(failedRows.sites, []);
    assert.equal(fs.existsSync(rowDirectory), false);
    assert.equal(fs.existsSync(failedRowCache), false, 'Failed rows must not publish a cache');
  } finally {
    fs.openSync = rowOpen;
    fs.writeSync = rowWrite;
  }
  const originalExecPath = process.execPath, originalExecArgv = [...process.execArgv];
  const originalNodeOptions = process.env.NODE_OPTIONS;
  const runtimeA = path.join(temporary, 'runtime-a.exe');
  const runtimeB = path.join(temporary, 'runtime-b.exe');
  // These files stub runtime identity only; neither file is executed.
  write(runtimeA, 'same runtime bytes\n');
  write(runtimeB, 'same runtime bytes\n');
  try {
    process.execPath = runtimeA;
    const runtimeCold = complete(collectFacts(options));
    assert.equal(runtimeCold.cache.hit, false, 'The same Node version at another path cannot reuse facts');
    assert.equal(runtimeCold.context.runtime.executable,
      fs.realpathSync.native(runtimeA).replaceAll('\\', '/'));
    assert.equal(runtimeCold.context.runtime.executable_sha256, hash(fs.readFileSync(runtimeA)));
    assert.equal(complete(collectFacts(options)).cache.hit, true);
    process.execPath = runtimeB;
    const movedRuntime = complete(collectFacts(options));
    assert.equal(movedRuntime.cache.hit, false, 'Equal runtime bytes at another path change identity');
    assert.notEqual(movedRuntime.cache.key, runtimeCold.cache.key);
    write(runtimeB, 'changed runtime bytes\n');
    const changedRuntime = complete(collectFacts(options));
    assert.equal(changedRuntime.cache.hit, false, 'Runtime bytes change identity at the same path');
    assert.notEqual(changedRuntime.cache.key, movedRuntime.cache.key);
    process.execArgv.push('--no-warnings');
    const changedArgv = complete(collectFacts(options));
    assert.equal(changedArgv.cache.hit, false, 'Node arguments participate in the cache identity');
    assert.deepEqual(changedArgv.context.runtime.exec_argv, process.execArgv);
    process.env.NODE_OPTIONS = originalNodeOptions === '--trace-warnings' ?
      '--no-warnings' : '--trace-warnings';
    const changedNodeOptions = complete(collectFacts(options));
    assert.equal(changedNodeOptions.cache.hit, false, 'NODE_OPTIONS participates in the cache identity');
    assert.equal(changedNodeOptions.context.runtime.node_options, process.env.NODE_OPTIONS);
    const runtimeRead = fs.readFileSync;
    const runtimeSource = fs.realpathSync.native(path.join(root, 'main.ts')).replaceAll('\\', '/');
    for (const mutate of [
      () => write(runtimeB, 'runtime changed during collection\n'),
      () => { process.execPath = runtimeA; },
      () => process.execArgv.push('--trace-warnings'),
      () => { process.env.NODE_OPTIONS += ' --no-warnings'; },
    ]) {
      let runtimeChanged = false;
      fs.readFileSync = function(file, ...args) {
        const result = Reflect.apply(runtimeRead, this, [file, ...args]);
        if (!runtimeChanged && file === runtimeSource) {
          mutate();
          runtimeChanged = true;
        }
        return result;
      };
      try {
        const racedRuntime = collectFacts({...options, cache: undefined});
        assert.equal(runtimeChanged, true);
        assert.equal(racedRuntime.status, 'context_changed');
        assert.equal(racedRuntime.complete, false);
        assert.deepEqual(racedRuntime.sites, []);
      } finally {
        fs.readFileSync = runtimeRead;
      }
    }
  } finally {
    process.execPath = originalExecPath;
    process.execArgv.splice(0, process.execArgv.length, ...originalExecArgv);
    if (originalNodeOptions === undefined) delete process.env.NODE_OPTIONS;
    else process.env.NODE_OPTIONS = originalNodeOptions;
  }
  assert.equal(complete(collectFacts(options)).cache.hit, true,
    'Restoring the original runtime retains its verified cache');
  const offsets = utf8Offsets(source);
  for (const text of ['//', 'import', 'probe', 'target(1)', 'mutable(6)']) {
    const position = source.indexOf(text);
    assert.equal(offsets[position], Buffer.byteLength(source.slice(0, position), 'utf8'));
  }
  assert.equal(offsets[source.length], Buffer.byteLength(source));

  const declarationRoot = path.join(temporary, 'declarations');
  const leftDeclarations = '\uFEFF// \u4E2D\u6587\uD83D\uDE00\r\n' + [
    'export interface Shared<T> { value: T; next?: Shared<T>; }',
    'export type Alias<T> = Shared<T>;',
    'export type Recursive<T> = { value: T; next?: Recursive<T> };',
    'export type Opaque = unknown;',
    'export interface Merged { value: string; }',
    'export declare var Merged: { new(): Merged; readonly category: number; };',
    'export class Box<T> {',
    "  static category: string = 'left';",
    '  constructor(public value: T) {}',
    '  read(): T { return this.value; }',
    '}',
    '',
  ].join('\r\n');
  const rightDeclarations = [
    'export interface Shared { other: number; }',
    'export type Alias = Shared;',
    'export interface Merged { other: boolean; }',
    'export declare var Merged: { new(): Merged; readonly otherCategory: string; };',
    'export class Box { static other: boolean = true; instance: number = 1; }',
    '',
  ].join('\n');
  write(path.join(declarationRoot, 'left.ts'), leftDeclarations);
  write(path.join(declarationRoot, 'right.ts'), rightDeclarations);
  write(path.join(declarationRoot, 'tsconfig.json'), JSON.stringify(base));
  write(manifest, JSON.stringify({files: [
    {path: 'left.ts', sha256: hash(leftDeclarations)},
    {path: 'right.ts', sha256: hash(rightDeclarations)},
  ]}));
  const declarations = complete(collectFacts({...options, root: declarationRoot}));
  assert.equal(declarations.sites.length, 0);
  const declaredSymbol = (name, file) => {
    const symbol = declarations.symbols.find(item =>
      item.name === name && item.declaration.path === file);
    assert(symbol, `Missing declared symbol ${file}:${name}`);
    assert(symbol.declared_type > 0, `Missing declared type ${file}:${name}`);
    return symbol;
  };
  const declaredType = symbol => declarations.types.find(type => type.id === symbol.declared_type);
  const typeById = id => declarations.types.find(type => type.id === id);
  const field = (type, name) => type.fields?.find(item => item.name === name);
  const shared = declaredSymbol('Shared', 'left.ts');
  const otherShared = declaredSymbol('Shared', 'right.ts');
  assert.notEqual(shared.id, otherShared.id);
  assert.notEqual(shared.declared_type, otherShared.declared_type);
  assert.equal(shared.kind, 'InterfaceDeclaration');
  assert.equal(field(declaredType(otherShared), 'other')?.type > 0, true);
  assert.equal(field(declaredType(otherShared), 'value'), undefined);
  const generic = typeById(field(declaredType(shared), 'value').type);
  assert.equal(generic.kind, 'type_parameter');
  assert.equal(generic.name, 'T');
  const next = typeById(field(declaredType(shared), 'next').type);
  assert(next.args.includes(shared.declared_type));
  const alias = declaredSymbol('Alias', 'left.ts');
  const otherAlias = declaredSymbol('Alias', 'right.ts');
  assert.equal(alias.kind, 'TypeAliasDeclaration');
  assert.notEqual(alias.declared_type, otherAlias.declared_type);
  assert.equal(typeById(field(declaredType(alias), 'value').type).kind, 'type_parameter');
  const recursive = declaredType(declaredSymbol('Recursive', 'left.ts'));
  assert(typeById(field(recursive, 'next').type).args.includes(recursive.id));
  assert.equal(declaredType(declaredSymbol('Opaque', 'left.ts')).kind, 'unknown');
  const box = declaredSymbol('Box', 'left.ts');
  const staticBox = typeById(box.type);
  const instanceBox = declaredType(box);
  assert.notEqual(box.type, box.declared_type);
  assert(field(staticBox, 'category'));
  assert.equal(field(staticBox, 'value'), undefined);
  assert(field(instanceBox, 'value'));
  assert(field(instanceBox, 'read'));
  assert.equal(field(instanceBox, 'category'), undefined);
  assert.notEqual(box.declared_type, declaredSymbol('Box', 'right.ts').declared_type);
  const mergedSymbols = declarations.symbols.filter(symbol =>
    symbol.name === 'Merged' && symbol.declaration.path === 'left.ts');
  const mergedValue = mergedSymbols.find(symbol => symbol.kind === 'VariableDeclaration');
  const mergedType = mergedSymbols.find(symbol => symbol.kind === 'InterfaceDeclaration');
  const otherMergedType = declarations.symbols.find(symbol => symbol.name === 'Merged' &&
    symbol.kind === 'InterfaceDeclaration' && symbol.declaration.path === 'right.ts');
  assert.equal(mergedSymbols.length, 2);
  assert(mergedValue && mergedType && otherMergedType);
  assert.equal(mergedValue.declared_type, undefined);
  assert.notEqual(mergedValue.id, mergedType.id);
  assert.notEqual(mergedValue.declaration.name_start, mergedType.declaration.name_start);
  assert.notEqual(mergedValue.type, mergedType.declared_type);
  assert.deepEqual(typeById(mergedType.declared_type).declaration, mergedType.declaration);
  assert(field(typeById(mergedValue.type), 'category'));
  assert.equal(field(typeById(mergedValue.type), 'value'), undefined);
  assert(field(declaredType(mergedType), 'value'));
  assert.equal(field(declaredType(mergedType), 'category'), undefined);
  assert(field(declaredType(otherMergedType), 'other'));
  assert.equal(field(declaredType(otherMergedType), 'value'), undefined);
  for (const symbol of [mergedValue, mergedType]) {
    assert.equal(Buffer.from(leftDeclarations).subarray(symbol.declaration.name_start,
      symbol.declaration.name_end).toString(), 'Merged');
  }
  for (const symbol of [shared, alias, box, declaredSymbol('Recursive', 'left.ts')]) {
    const location = symbol.declaration;
    assert.equal(location.sha256, hash(leftDeclarations));
    assert.equal(Buffer.from(leftDeclarations).subarray(location.name_start,
      location.name_end).toString(), symbol.name);
    assert.equal(typeById(symbol.declared_type).declaration.path, 'left.ts');
  }
  assert(declarations.types.length < 200, 'Recursive declarations must remain bounded');
  assert.equal(complete(collectFacts({...options, root: declarationRoot})).cache.hit, true);

  const orderRoot = path.join(temporary, 'type-order');
  const orderSources = {
    'a.ts': 'export declare const deep: {a: {b: {c: {d: Date}}}};\n',
    'b.ts': 'export const current = new Date();\nexport const stamp = current.getTime();\n',
  };
  for (const [name, text] of Object.entries(orderSources))
    write(path.join(orderRoot, name), text);
  write(manifest, JSON.stringify({files: Object.entries(orderSources).map(([name, text]) =>
    ({path: name, sha256: hash(text)}))}));
  const orderGraphs = [];
  for (const files of [Object.keys(orderSources), Object.keys(orderSources).reverse()]) {
    write(path.join(orderRoot, 'tsconfig.json'), JSON.stringify({
      compilerOptions: base.compilerOptions, files,
    }));
    const facts = complete(collectFacts({...options, root: orderRoot, cache: undefined}));
    const call = facts.sites.find(item => item.path === 'b.ts' &&
      item.start === orderSources['b.ts'].indexOf('new Date()'));
    assert(call, 'The constructor must retain its signature');
    const returned = facts.types[facts.types[call.signature - 1].returns[0] - 1];
    assert(returned.fields?.some(field => field.name === 'getTime'),
      'A shallower Date demand must reopen members omitted during the deep root');
    assert.equal(returned.fields_omitted, undefined);
    const ids = new Map(), nodes = [];
    // Computed property display names contain TypeScript's process-global symbol IDs.
    const stableName = (name, declaration) =>
      name.startsWith('__@') && declaration ? {declaration} : name;
    const visit = id => {
      if (!id) return 0;
      if (ids.has(id)) return ids.get(id);
      const type = facts.types[id - 1], local = nodes.length + 1, row = {};
      assert.equal(type.id, id);
      ids.set(id, local);
      nodes.push(row);
      for (const key of Object.keys(type).sort()) {
        if (key === 'id' || key === 'context') continue;
        if (key === 'elem') row[key] = visit(type[key]);
        else if (['params', 'returns', 'args', 'embeds', 'signatures'].includes(key))
          row[key] = type[key].map(visit);
        else if (key === 'fields')
          row[key] = type[key].map(field => ({name: stableName(field.name,
            facts.types[field.type - 1]?.declaration), type: visit(field.type)}));
        else if (key === 'name') row[key] = stableName(type[key], type.declaration);
        else row[key] = type[key];
      }
      return local;
    };
    visit(call.signature);
    orderGraphs.push(nodes);
  }
  assert.deepEqual(orderGraphs[0], orderGraphs[1],
    'Reordering these Date roots must preserve the signature graph, cycles and sharing');
  setManifest();

  base.compilerOptions.strict = false;
  write(path.join(root, 'base.json'), JSON.stringify(base));
  const changedConfig = complete(collectFacts(options));
  assert.notEqual(changedConfig.context.config_sha256, first.context.config_sha256);
  assert.notEqual(changedConfig.cache.key, first.cache.key);
  assert.equal(changedConfig.cache.hit, false);
  write(dep, 'export declare function external(value: number): string;\n');
  const changedDeclaration = complete(collectFacts(options));
  assert.notEqual(changedDeclaration.cache.key, changedConfig.cache.key);
  assert.notEqual(changedDeclaration.context.dependencies_sha256,
    changedConfig.context.dependencies_sha256);
  write(path.join(root, 'node_modules/dep/package.json'), JSON.stringify(
    {name: 'dep', version: '1.0.1', types: 'index.d.ts'}));
  const changedPackage = complete(collectFacts(options));
  assert.notEqual(changedPackage.cache.key, changedDeclaration.cache.key);
  write(path.join(root, 'package-lock.json'), '{"lockfileVersion":3}\n');
  assert.notEqual(complete(collectFacts(options)).cache.key, changedPackage.cache.key);

  setManifest(['main.ts']);
  const excluded = complete(collectFacts(options));
  assert.equal(site(excluded, 'target(1)').dispatch, 'unknown');
  assert.equal(site(excluded, 'target(1)').target_symbol, 0);
  write(path.join(root, 'api.ts'), `${api}// changed\n`);
  setManifest();
  const changedSource = complete(collectFacts(options));
  assert.notEqual(changedSource.context.source_sha256, first.context.source_sha256);
  write(path.join(root, 'api.ts'), `${api}// stale manifest\n`);
  const stale = collectFacts(options);
  assert.equal(stale.status, 'manifest_error');
  assert.equal(stale.complete, false);
  assert.equal(stale.sites.length, 0);
  setManifest();
  write(path.join(root, 'base.json'), '{ invalid json }');
  const projectError = collectFacts(options);
  assert.equal(projectError.status, 'project_error');
  assert.equal(projectError.sites.length, 0);
  write(path.join(root, 'base.json'), JSON.stringify(base));
  write(path.join(root, 'bad.ts'), "const invalid: number = 'wrong';\n");
  assert.equal(collectFacts(options).status, 'project_error');
  fs.unlinkSync(path.join(root, 'bad.ts'));
  const partialSource = '\uFEFF// \u4e2d\u6587\r\nexport {}; function outer() {\r\n' +
    '  function local() { return 1; }\r\n  return local();\r\n}\r\n';
  write(path.join(root, 'partial.ts'), partialSource);
  write(path.join(root, 'bad.ts'), Array.from({length: 22}, (_, index) =>
    `const broken${index}: number = 'wrong';`).join('\n'));
  setManifest(['api.ts', 'main.ts', 'partial.ts', 'bad.ts']);
  const projectCachesBeforePartial = fs.readdirSync(options.cache).sort();
  const partial = collectFacts(options);
  assert.equal(partial.schema, 2);
  assert.equal(partial.status, 'partial');
  assert.equal(partial.complete, false);
  assert.equal(partial.profile, 'lexical_target_v1');
  assert.equal(partial.diagnostics.length, 22, 'All actual errors must remain visible');
  assert.equal(partial.summary.diagnostic_count, 22);
  assert(partial.summary.observed_calls > partial.summary.accepted_calls);
  assert.equal(partial.summary.accepted_calls, partial.sites.length);
  assert.deepEqual(partial.types, []);
  const local = partial.sites.find(item => item.path === 'partial.ts');
  assert(local && partial.symbols[local.target_symbol - 1].name === 'local');
  const partialBytes = Buffer.from(partialSource);
  assert.equal(partialBytes.subarray(local.callee_start, local.callee_end).toString(), 'local');
  assert.equal(partialBytes.subarray(local.proof.scope_start, local.proof.scope_start + 1)
    .toString(), '{');
  assert(partial.diagnostics.every(item => item.category === 'Error' &&
    Number.isInteger(item.start) && Number.isInteger(item.end) && item.context));
  assert(partial.sites.every(item => item.dispatch === 'static' &&
    item.type === 0 && item.signature === 0 && item.receiver === 0 &&
    item.type_flags.unknown && !item.type_flags.any && item.contextual_params.length === 0));
  const repeatedPartial = collectFacts(options);
  assert.equal(repeatedPartial.status, 'partial');
  assert.equal(repeatedPartial.cache.hit, true);
  assert.equal(repeatedPartial.cache.rebuilt_projects, 0);
  for (const key of ['schema', 'kind', 'profile', 'status', 'complete', 'files', 'context',
    'packages', 'types', 'symbols', 'sites', 'diagnostics', 'summary'])
    assert.deepEqual(repeatedPartial[key], partial[key], key);
  const partialIndexDirectory = path.join(temporary, 'partial-index');
  const partialCli = spawnSync(process.execPath, [path.join(import.meta.dirname, 'main.mjs'),
    '--root', root, '--manifest', manifest, '--typescript', tool,
    '--chunk-index-dir', partialIndexDirectory], {encoding: 'utf8', timeout: 35000});
  assert.equal(partialCli.status, 0, partialCli.stderr);
  const partialIndex = JSON.parse(partialCli.stdout);
  assert.equal(partialIndex.schema, 2);
  assert.equal(partialIndex.status, 'partial');
  assert.equal(partialIndex.diagnostics.length, 22);
  assert.equal(fs.existsSync(path.join(partialIndexDirectory, 'facts.jsonl')), false);
  assert.deepEqual(fs.readdirSync(options.cache).filter(name =>
    !name.startsWith('lexical-project-')).sort(), projectCachesBeforePartial,
    'Partial profiles must not publish a successful project certificate');
  const partialCacheName = fs.readdirSync(options.cache).find(name =>
    name.startsWith('lexical-project-'));
  const partialCachePath = path.join(options.cache, partialCacheName);
  const partialCache = JSON.parse(fs.readFileSync(partialCachePath, 'utf8'));
  assert.equal(partialCache.snapshot.profile, 'lexical_target_v1');
  assert.deepEqual(partialCache.snapshot.context.diagnostics, partial.diagnostics);
  assert.deepEqual(partialCache.snapshot.facts.types, []);
  partialCache.snapshot.context.diagnostics = [];
  const stablePartialCache = value => Array.isArray(value) ? value.map(stablePartialCache) :
    value && typeof value === 'object' ? Object.fromEntries(Object.keys(value).sort()
      .map(key => [key, stablePartialCache(value[key])])) : value;
  partialCache.sha256 = hash(JSON.stringify(stablePartialCache(partialCache.snapshot)));
  write(partialCachePath, JSON.stringify(partialCache));
  const rejectedPartialCache = collectFacts(options);
  assert.equal(rejectedPartialCache.status, 'partial');
  assert.equal(rejectedPartialCache.cache.hit, false,
    'A checksum-valid lexical cache without errors must not become a complete project');
  assert.deepEqual(rejectedPartialCache.diagnostics, partial.diagnostics);
  const changedPartialSource = partialSource.replaceAll('local', 'replacement');
  write(path.join(root, 'partial.ts'), changedPartialSource);
  setManifest(['api.ts', 'main.ts', 'partial.ts', 'bad.ts']);
  const changedPartial = collectFacts(options);
  assert.equal(changedPartial.status, 'partial');
  assert.equal(changedPartial.cache.hit, false);
  assert.equal(changedPartial.symbols[0].name, 'replacement');
  assert.notEqual(changedPartial.cache.key, partial.cache.key);
  assert.equal(collectFacts(options).cache.hit, true);
  const partialDep = fs.readFileSync(dep, 'utf8');
  write(dep, `${partialDep}// declaration input changed\n`);
  const partialDependency = collectFacts(options);
  assert.equal(partialDependency.status, 'partial');
  assert.equal(partialDependency.cache.hit, false);
  assert.notEqual(partialDependency.context.dependencies_sha256,
    changedPartial.context.dependencies_sha256);
  assert.deepEqual(partialDependency.sites, changedPartial.sites);
  assert.equal(collectFacts(options).cache.hit, true);
  write(dep, partialDep);
  const partialMain = fs.readFileSync(path.join(root, 'main.ts'), 'utf8');
  write(path.join(root, 'main.ts'), `${partialMain}\nimport {arrived} from 'partial-arrival';\n`);
  setManifest(['api.ts', 'main.ts', 'partial.ts', 'bad.ts']);
  const missingPartialDependency = collectFacts(options);
  assert.equal(missingPartialDependency.status, 'partial');
  assert(missingPartialDependency.diagnostics.some(item =>
    item.code === 2307 && item.message.includes('partial-arrival')));
  assert.equal(collectFacts(options).cache.hit, true);
  write(path.join(root, 'node_modules/partial-arrival/package.json'),
    '{"name":"partial-arrival","version":"1.0.0","types":"index.d.ts"}');
  write(path.join(root, 'node_modules/partial-arrival/index.d.ts'),
    'export declare const arrived: number;\n');
  const arrivedPartialDependency = collectFacts(options);
  assert.equal(arrivedPartialDependency.status, 'partial');
  assert.equal(arrivedPartialDependency.cache.hit, false,
    'A newly resolved dependency must invalidate the cached missing-module diagnostic');
  assert(!arrivedPartialDependency.diagnostics.some(item =>
    item.code === 2307 && item.message.includes('partial-arrival')));
  assert.equal(collectFacts(options).cache.hit, true);
  write(path.join(root, 'main.ts'), partialMain);
  write(path.join(root, 'bad.ts'), 'const repaired: number = 1;\n');
  setManifest(['api.ts', 'main.ts', 'partial.ts', 'bad.ts']);
  const repairedPartial = complete(collectFacts(options));
  assert.equal(repairedPartial.cache.hit, false);
  assert.equal(complete(collectFacts(options)).cache.hit, true,
    'A repaired project must return to rich caching');
  const lexicalBudgetRoot = path.join(temporary, 'lexical-budget');
  const lexicalBudgetManifest = path.join(temporary, 'lexical-budget-manifest.json');
  const lexicalBudgetFiles = ['left/main.ts', 'right/main.ts'];
  for (const name of lexicalBudgetFiles) {
    write(path.join(lexicalBudgetRoot, name),
      "export {}; const invalid: number = 'bad';\n" +
      'function outer() { function local() {} return local(); }\n');
    write(path.join(lexicalBudgetRoot, path.dirname(name), 'tsconfig.json'),
      JSON.stringify({compilerOptions: base.compilerOptions, files: ['main.ts']}));
  }
  write(lexicalBudgetManifest, JSON.stringify({files: lexicalBudgetFiles.map(name =>
    ({path: name, sha256: hash(fs.readFileSync(path.join(lexicalBudgetRoot, name)))}))}));
  const lexicalBudgetOptions = {...options, root: lexicalBudgetRoot,
    manifest: lexicalBudgetManifest, maxSites: 1};
  for (const directory of ['left', 'right']) {
    const selected = {...lexicalBudgetOptions, config: `${directory}/tsconfig.json`};
    assert.equal(collectFacts(selected).status, 'partial');
    assert.equal(collectFacts(selected).cache.hit, true);
  }
  const combinedLexicalBudget = collectFacts(lexicalBudgetOptions);
  assert.equal(combinedLexicalBudget.status, 'budget_exceeded');
  assert.equal(combinedLexicalBudget.message, 'Combined cached local targets exceed their budget');
  assert.deepEqual(combinedLexicalBudget.sites, []);
  fs.unlinkSync(path.join(root, 'partial.ts'));
  fs.unlinkSync(path.join(root, 'bad.ts'));
  setManifest();
  const budget = collectFacts({...options, maxSites: 1});
  assert.equal(budget.status, 'budget_exceeded');
  assert.equal(budget.sites.length, 0);
  assert.equal(collectFacts({...options, typescript: path.join(temporary, 'missing')}).status,
    'tool_unavailable');
  write(path.join(temporary, 'wrong-tool/package.json'), '{"name":"typescript","version":"0.0.0"}');
  write(path.join(temporary, 'wrong-tool/lib/typescript.js'), "throw new Error('Must not load');\n");
  assert.equal(collectFacts({...options, typescript: path.join(temporary, 'wrong-tool')}).status,
    'unsupported_tool_version');
  write(path.join(temporary, 'outside.ts'), 'export function outside() {}\n');
  write(manifest, JSON.stringify({files: [{path: '../outside.ts',
    sha256: hash(fs.readFileSync(path.join(temporary, 'outside.ts')))}]}));
  assert.equal(collectFacts(options).status, 'manifest_error');
  const outsideDirectory = path.join(temporary, 'outside-directory');
  write(path.join(outsideDirectory, 'target.ts'), 'export function target() {}\n');
  fs.symlinkSync(outsideDirectory, path.join(root, 'linked'),
    process.platform === 'win32' ? 'junction' : 'dir');
  write(manifest, JSON.stringify({files: [{path: 'linked/target.ts',
    sha256: hash(fs.readFileSync(path.join(outsideDirectory, 'target.ts')))}]}));
  assert.equal(collectFacts(options).status, 'manifest_error');
  write(path.join(root, '.tmp-rebase-shadow/evil.ts'), 'export function evil() {}\n');
  write(manifest, JSON.stringify({files: [{path: '.tmp-rebase-shadow/evil.ts',
    sha256: hash(fs.readFileSync(path.join(root, '.tmp-rebase-shadow/evil.ts')))}]}));
  assert.equal(collectFacts(options).status, 'manifest_error');

  const inferredRoot = path.join(temporary, 'inferred');
  write(path.join(inferredRoot, 'entry.ts'), 'export function local() {}\nlocal();\n');
  write(manifest, JSON.stringify({files: [{path: 'entry.ts',
    sha256: hash(fs.readFileSync(path.join(inferredRoot, 'entry.ts')))}]}));
  const inferredOptions = {...options, root: inferredRoot};
  const inferred = complete(collectFacts(inferredOptions));
  assert.equal(inferred.context.project.mode, 'inferred');
  assert.deepEqual(inferred.context.project.environment.types, []);
  assert.deepEqual(inferred.context.project.files, ['entry.ts']);
  assert.equal(inferred.context.discovery.mode, 'default');
  assert(inferred.context.discovery.probes.some(probe =>
    probe.path === `${inferred.root}/tsconfig.json` && probe.exists === false));
  assert(inferred.context.discovery.probes.some(probe =>
    probe.path === `${inferred.root}/jsconfig.json` && probe.exists === false));
  assert(inferred.context.discovery.probes.every(probe =>
    path.isAbsolute(probe.path) && typeof probe.exists === 'boolean' &&
    probe.exists === fs.existsSync(probe.path)));
  assert.equal(inferred.sites[0].dispatch, 'static');
  write(path.join(temporary, 'pnpm-lock.yaml'), 'lockfileVersion: 9.0\n');
  assert.notEqual(complete(collectFacts(inferredOptions)).cache.key, inferred.cache.key);
  const normal = spawnSync(process.execPath, [path.join(import.meta.dirname, 'main.mjs'),
    '--root', inferredRoot, '--manifest', manifest, '--typescript', tool],
  {encoding: 'utf8', timeout: 35000});
  assert.equal(normal.status, 0, normal.stderr);
  complete(JSON.parse(normal.stdout));

  const testRoot = path.join(temporary, 'isolated [workspace]');
  const selectedMarker = path.join(testRoot, 'selected-ran');
  write(path.join(testRoot, 'selected.test.cjs'),
    `require('node:test').test('selected test', () => require('node:fs').writeFileSync(${JSON.stringify(selectedMarker)}, 'ok'));\n`);
  write(path.join(testRoot, 'unselected.test.cjs'), "throw Error('unselected test ran');\n");
  const testProfile = path.join(testRoot, '.codebase-memory.json');
  write(testProfile, JSON.stringify({node_test: {isolation: 'process', files: ['selected.test.cjs']}}));
  const env = {...process.env};
  for (const name of Object.keys(env)) {
    if (['NODE_OPTIONS', 'NODE_PATH', 'NODE_COMPILE_CACHE', 'NODE_V8_COVERAGE',
      'PW_INSTRUMENT_MODULES'].includes(name.toUpperCase())) delete env[name];
  }
  const launch = startup => spawnSync(process.execPath, [path.join(import.meta.dirname, 'main.mjs'),
    '--run-isolated-node-tests', testRoot, path.resolve(tool)], {env: startup, encoding: 'utf8', timeout: 10000});
  const isolated = launch(env);
  assert.equal(isolated.status, 0, isolated.stderr || isolated.stdout);
  assert.equal(fs.readFileSync(selectedMarker, 'utf8'), 'ok');
  const relativeNodePath = launch({...env, NODE_PATH: 'relative-modules'});
  assert.equal(relativeNodePath.status, 2, relativeNodePath.stdout);
  assert.match(relativeNodePath.stderr, /No eligible isolated Node test profile/);

  const pauseRows = path.join(temporary, 'pause-rows.mjs');
  const pausedDirectory = path.join(temporary, 'paused-directory.txt');
  const terminatedCache = path.join(temporary, 'terminated-cache');
  const terminatedIndex = path.join(temporary, 'terminated-index');
  write(pauseRows, [
    "import fs from 'node:fs';",
    "import {isMainThread, workerData} from 'node:worker_threads';",
    "if (!isMainThread && workerData?.task === 'ts-project-facts') {",
    '  const original = fs.writeSync;',
    '  let paused = false;',
    '  fs.writeSync = function(...args) {',
    '    if (!paused) {',
    '      paused = true;',
    `      fs.writeFileSync(${JSON.stringify(pausedDirectory)}, workerData.typeRowsDirectory);`,
    '      Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 10000);',
    '    }',
    '    return Reflect.apply(original, this, args);',
    '  };',
    '}',
  ].join('\n'));
  const cli = spawnSync(process.execPath, ['--import', pathToFileURL(pauseRows).href,
    path.join(import.meta.dirname, 'main.mjs'), '--root', inferredRoot,
    '--manifest', manifest, '--typescript', tool, '--cache', terminatedCache,
    '--chunk-index-dir', terminatedIndex, '--budget-ms', '5000'],
  {encoding: 'utf8', timeout: 15000});
  assert.equal(cli.status, 0, cli.stderr);
  assert.equal(JSON.parse(cli.stdout).status, 'budget_exceeded');
  assert.equal(fs.existsSync(fs.readFileSync(pausedDirectory, 'utf8')), false,
    'The parent must clean an allocated row store after terminating its Worker');
  assert.equal(fs.existsSync(terminatedCache), false);
  assert.equal(fs.existsSync(path.join(terminatedIndex, 'facts.jsonl')), false,
    'The parent must close and remove its ledger after terminating its Worker');
  const discoveredConfig = path.join(inferredRoot, 'tsconfig.json');
  const inferredPackage = path.join(inferredRoot, 'package.json');
  write(inferredPackage, '{}');
  const discoveryOptions = {...inferredOptions, cache: path.join(temporary, 'discovery-cache')};
  const packagePath = fs.realpathSync.native(inferredPackage);
  const discoveredConfigText = JSON.stringify({compilerOptions: {lib: ['ES2022'], types: []},
    files: ['entry.ts']});
  let discoverySeed;
  for (const warm of [false, true]) {
    if (warm) {
      discoverySeed = complete(collectFacts(discoveryOptions));
      assert.equal(discoverySeed.cache.hit, false);
    }
    const originalRead = fs.readFileSync;
    let injected = false, readCache = false;
    fs.readFileSync = function(file, ...args) {
      if (typeof file === 'string' && file.startsWith(discoveryOptions.cache))
        readCache = true;
      // Package locks are read after default config discovery and before cache lookup.
      if (!injected && typeof file === 'string' && path.normalize(file) === packagePath) {
        write(discoveredConfig, discoveredConfigText);
        injected = true;
      }
      return Reflect.apply(originalRead, this, [file, ...args]);
    };
    try {
      const changed = collectFacts(discoveryOptions);
      assert.equal(injected, true);
      assert.equal(readCache, warm);
      assert.equal(changed.status, 'context_changed',
        `A default config created after ${warm ? 'warm' : 'cold'} discovery must revoke facts`);
      assert.equal(changed.complete, false);
      assert.deepEqual([changed.files, changed.packages, changed.types, changed.symbols,
        changed.sites], [[], [], [], [], []]);
    } finally {
      fs.readFileSync = originalRead;
      if (injected) fs.unlinkSync(discoveredConfig);
    }
  }
  assert.equal(complete(collectFacts(discoveryOptions)).cache.hit, true,
    'A failed discovery race must preserve the previously verified cache');
  try {
    write(discoveredConfig, discoveredConfigText);
    const configuredAfterDiscovery = complete(collectFacts(discoveryOptions));
    assert.equal(configuredAfterDiscovery.context.project.mode, 'configured');
    assert.notEqual(configuredAfterDiscovery.cache.key, discoverySeed.cache.key);
  } finally {
    fs.unlinkSync(discoveredConfig);
  }
  const jsRoot = path.join(temporary, 'js-project');
  const js = "function local(value) { return value; }\nlocal(1);\n";
  write(path.join(jsRoot, 'entry.js'), js);
  write(path.join(jsRoot, 'jsconfig.json'), JSON.stringify({compilerOptions:
    {checkJs: true, lib: ['ES2022'], types: []}, include: ['*.js']}));
  write(manifest, JSON.stringify({files: [{path: 'entry.js', sha256: hash(js)}]}));
  const jsFacts = complete(collectFacts({...options, root: jsRoot}));
  assert.equal(jsFacts.context.project.mode, 'configured');
  assert(jsFacts.context.project.config.endsWith('/jsconfig.json'));
  assert.equal(jsFacts.context.options.checkJs, true);
  assert.equal(jsFacts.sites[0].dispatch, 'static');
  const loopJs = js + [
    'function replacement(value) { return value; }',
    'function iterated(value) { return value; }',
    'for (iterated of [replacement]) {}',
    'iterated(2);',
    'function destructured(value) { return value; }',
    'for ([destructured] of [[replacement]]) {}',
    'destructured(3);',
    'function keyed(value) { return value; }',
    'for (keyed in {key: true}) {}',
    'keyed(4);',
    'function redeclared(value) { return value; }',
    'for (var redeclared of [replacement]) {}',
    'redeclared(5);',
    'function shadowed(value) { return value; }',
    'for (let shadowed of [replacement]) {}',
    'shadowed(6);',
    'function objectWritten(value) { return value; }',
    'for ({item: objectWritten} of [{item: replacement}]) {}',
    'objectWritten(7);',
    'function propertyOnly(value) { return value; }',
    'function defaultOnly(value) { return value; }',
    'for (let {propertyOnly: local, fallback = defaultOnly} of [{propertyOnly: replacement}]) {}',
    'propertyOnly(8);',
    'defaultOnly(9);',
    '',
  ].join('\n');
  write(path.join(jsRoot, 'entry.js'), loopJs);
  write(path.join(jsRoot, 'jsconfig.json'), JSON.stringify({compilerOptions:
    {checkJs: false, lib: ['ES2022'], types: []}, include: ['*.js']}));
  write(manifest, JSON.stringify({files: [{path: 'entry.js', sha256: hash(loopJs)}]}));
  const loops = complete(collectFacts({...options, root: jsRoot}));
  const loopSite = call => loops.sites.find(site => site.path === 'entry.js' &&
    site.start === Buffer.byteLength(loopJs.slice(0, loopJs.indexOf(call))));
  for (const call of ['iterated(2)', 'destructured(3)', 'keyed(4)', 'redeclared(5)', 'objectWritten(7)'])
    assert.equal(loopSite(call).dispatch, 'function_value', call);
  for (const call of ['shadowed(6)', 'propertyOnly(8)', 'defaultOnly(9)'])
    assert.equal(loopSite(call).dispatch, 'static', call);

  const multiRoot = path.join(temporary, 'multi-project');
  const stableSource = [
    'export interface Stable { value: string; next?: Stable; }',
    'export function stable(value: string): string { return value; }',
    "stable('same');",
    '',
  ].join('\n');
  const sharedSource = [
    "import {flavor} from 'flavor';",
    'export type Flavor = ReturnType<typeof flavor>;',
    'export interface Shared { value: Flavor; }',
    'export function shared() { return flavor(); }',
    'shared();',
    '',
  ].join('\n');
  const multiSources = {
    'browser/main.ts': "import '../stable';\nimport '../shared';\n" +
      "import {common} from '../library/api';\ncommon(1);\nexport const title = document.title;\n" +
      "export const url = new URL('https://example.test/');\n",
    'server/main.ts': "import '../stable';\nimport '../shared';\n" +
      "import {common} from '../library/api';\ncommon(2);\nexport const pid = process.pid;\n",
    'server/env.d.ts': 'declare const process: { pid: number };\n',
    'library/api.ts': 'export function common(value: number): number { return value; }\ncommon(3);\n',
    'impl/browser.ts': "export function flavor(): string { return 'browser'; }\n",
    'impl/server.ts': 'export function flavor(): number { return 1; }\n',
    'stable.ts': stableSource,
    'shared.ts': sharedSource,
    'unloaded.ts': 'export function notIncluded() {}\nnotIncluded();\n',
  };
  for (const [name, text] of Object.entries(multiSources)) write(path.join(multiRoot, name), text);
  const childConfig = (environment, lib, extra = []) => ({
    compilerOptions: {...base.compilerOptions, strict: true, composite: true, rootDir: '..',
      baseUrl: '.', paths: {flavor: [`../impl/${environment}`]}, lib},
    files: ['main.ts', '../stable.ts', '../shared.ts', `../impl/${environment}.ts`, ...extra],
    references: [{path: '../library/tsconfig.build.json'}],
  });
  write(path.join(multiRoot, 'library/tsconfig.build.json'), JSON.stringify({
    compilerOptions: {...base.compilerOptions, composite: true}, files: ['api.ts']}));
  write(path.join(multiRoot, 'browser/tsconfig.json'),
    JSON.stringify(childConfig('browser', ['ES2022', 'DOM'])));
  const serverConfig = childConfig('server', ['ES2022'], ['env.d.ts']);
  write(path.join(multiRoot, 'server/tsconfig.server.json'), JSON.stringify(serverConfig));
  write(path.join(multiRoot, 'tsconfig.json'), JSON.stringify({files: [], references:
    [{path: './browser'}, {path: './server/tsconfig.server.json'}]}));
  const setMultiManifest = () => write(manifest, JSON.stringify({files:
    Object.keys(multiSources).map(name => ({path: name,
      sha256: hash(fs.readFileSync(path.join(multiRoot, name)))}))}));
  setMultiManifest();
  const multiOptions = {...options, root: multiRoot};
  const multi = complete(collectFacts(multiOptions));
  assert.equal(multi.files.length, Object.keys(multiSources).length);
  assert.equal(multi.context.project.mode, 'multi');
  assert.equal(multi.context.projects.length, 4);
  assert.deepEqual(multi.context.options, {});
  const browserContext = multi.context.projects.find(project =>
    project.config.endsWith('/browser/tsconfig.json'));
  const serverContext = multi.context.projects.find(project =>
    project.config.endsWith('/server/tsconfig.server.json'));
  const solutionContext = multi.context.projects.find(project =>
    project.config === `${multi.root}/tsconfig.json`);
  assert(browserContext.options.lib.includes('lib.dom.d.ts'));
  assert(!serverContext.options.lib.includes('lib.dom.d.ts'));
  const domValues = multi.symbols.filter(symbol => symbol.name === 'URL' &&
    symbol.declaration.external && symbol.declaration.path.endsWith('/lib.dom.d.ts'));
  const domValue = domValues.find(symbol => symbol.kind === 'VariableDeclaration');
  const domType = domValues.find(symbol => symbol.kind === 'InterfaceDeclaration');
  assert(domValue && domType, 'DOM merged URL must retain independent value and type bindings');
  assert.equal(domValue.declared_type, undefined);
  assert.notEqual(domValue.type, domType.declared_type);
  const domStatic = multi.types.find(type => type.id === domValue.type);
  const domInstance = multi.types.find(type => type.id === domType.declared_type);
  assert.deepEqual(domInstance.declaration, domType.declaration);
  assert(domStatic.fields.some(field => field.name === 'prototype'));
  assert.equal(domStatic.fields.some(field => field.name === 'href'), false);
  assert(domInstance.fields.some(field => field.name === 'href'));
  assert.equal(domInstance.fields.some(field => field.name === 'prototype'), false);
  assert.equal(solutionContext.references.length, 2);
  assert(browserContext.analyzed_files.includes('browser/main.ts'));
  assert(serverContext.analyzed_files.includes('server/main.ts'));
  assert(browserContext.analyzed_files.includes('library/api.ts'));
  assert.deepEqual(multi.context.project.unloaded_files, ['unloaded.ts']);
  assert.equal(multi.sites.filter(site => site.path === 'unloaded.ts').length, 0);
  for (const [index, type] of multi.types.entries()) assert.equal(type.id, index + 1);
  for (const [index, symbol] of multi.symbols.entries()) assert.equal(symbol.id, index + 1);
  const stableSites = multi.sites.filter(site => site.path === 'stable.ts');
  assert.equal(stableSites.length, 1, 'Identical shared sites must merge across Programs');
  assert.equal(stableSites[0].dispatch, 'static');
  assert.equal(stableSites[0].contexts.length, 2);
  assert.equal(multi.symbols[stableSites[0].target_symbol - 1].name, 'stable');
  const referencedSites = multi.sites.filter(site => site.path === 'library/api.ts');
  assert.equal(referencedSites.length, 1);
  assert.equal(referencedSites[0].dispatch, 'static');
  assert.equal(referencedSites[0].contexts.length, 3);
  for (const entry of ['browser/main.ts', 'server/main.ts']) {
    const referencedCall = multi.sites.find(site => site.path === entry);
    assert.equal(referencedCall.dispatch, 'static');
    assert.equal(multi.symbols[referencedCall.target_symbol - 1].declaration.path, 'library/api.ts');
  }
  const conflictSites = multi.sites.filter(site => site.path === 'shared.ts');
  assert.equal(conflictSites.length, 2);
  for (const site of conflictSites) {
    assert.equal(site.dispatch, 'unknown');
    assert.equal(site.target_symbol, 0);
    assert.equal(site.type, 0);
    assert.equal(site.ambiguous, true);
    assert.equal(site.contexts.length, 2);
    assert.equal(Buffer.from(sharedSource).subarray(site.start, site.end).toString(),
      site.start < sharedSource.indexOf('shared();') ? 'flavor()' : 'shared()');
  }
  const sharedDeclarations = multi.symbols.filter(symbol =>
    symbol.name === 'Shared' && symbol.declaration.path === 'shared.ts');
  assert.equal(sharedDeclarations.length, 2);
  for (const symbol of sharedDeclarations) {
    assert.equal(symbol.ambiguous, true);
    assert.equal(symbol.declared_type, 0);
  }
  const stableDeclarations = multi.symbols.filter(symbol =>
    symbol.name === 'Stable' && symbol.declaration.path === 'stable.ts');
  assert.equal(stableDeclarations.length, 2);
  assert(stableDeclarations.every(symbol => symbol.declared_type > 0 && !symbol.ambiguous));
  const multiIndexDirectory = path.join(temporary, 'multi-index');
  const multiIndex = complete(collectFacts({...multiOptions, chunkIndexDir: multiIndexDirectory}));
  assert.equal(multiIndex.cache.reused_projects, 0);
  assert.deepEqual(comparableRows(indexedFacts(multiIndex, multiIndexDirectory)), comparableRows(multi));
  assert.deepEqual(multiIndex.context, multi.context);
  assert.deepEqual(multiIndex.chunks.find(chunk => chunk.path === 'unloaded.ts'),
    {path: 'unloaded.ts', contexts: [], types: [], symbols: [], sites: []});
  assert(multiIndex.counts.raw_sites > multiIndex.counts.sites,
    'Cumulative site accounting must precede cross-context consensus');
  const multiWarm = complete(collectFacts(multiOptions));
  assert.equal(multiWarm.cache.hit, true);
  assert.equal(multiWarm.cache.rebuilt_projects, 0);
  assert.equal(multiWarm.cache.reused_projects, 4);
  assert.equal(multiWarm.cache.key, multi.cache.key);
  assert.deepEqual(multiWarm.context, multi.context);
  assert.deepEqual(multiWarm.types, multi.types);
  assert.deepEqual(multiWarm.symbols, multi.symbols);
  assert.deepEqual(multiWarm.sites, multi.sites);
  serverConfig.compilerOptions.noUnusedLocals = true;
  write(path.join(multiRoot, 'server/tsconfig.server.json'), JSON.stringify(serverConfig));
  const multiChanged = complete(collectFacts(multiOptions));
  assert.notEqual(multiChanged.cache.key, multi.cache.key);
  assert.notEqual(multiChanged.context.config_sha256, multi.context.config_sha256);
  assert(multiChanged.cache.reused_projects >= 2,
    'A server config change must keep independent browser/library contexts reusable');
  assert.equal(multiChanged.context.projects.find(project => project.id === browserContext.id)
    .config_sha256, browserContext.config_sha256);
  write(path.join(multiRoot, 'server/package-lock.json'), '{"lockfileVersion":3}\n');
  const multiDependency = complete(collectFacts(multiOptions));
  assert.notEqual(multiDependency.cache.key, multiChanged.cache.key);
  assert.notEqual(multiDependency.context.projects.find(project => project.id === serverContext.id)
    .dependencies_sha256, multiChanged.context.projects.find(project =>
    project.id === serverContext.id).dependencies_sha256);
  write(path.join(multiRoot, 'library/api.ts'),
    'export function common(value: number): number { return value + 1; }\ncommon(3);\n');
  setMultiManifest();
  const referencedChange = complete(collectFacts(multiOptions));
  for (const name of ['/browser/tsconfig.json', '/server/tsconfig.server.json',
    '/library/tsconfig.build.json']) {
    const id = referencedChange.context.projects.find(project => project.config.endsWith(name)).id;
    assert.equal(referencedChange.cache.projects.find(project => project.id === id).hit, false,
      `Referenced source must invalidate ${name}`);
  }
  assert.equal(referencedChange.cache.reused_projects, 1);
  const explicitBrowser = complete(collectFacts({...multiOptions, config: 'browser/tsconfig.json'}));
  assert.deepEqual(explicitBrowser.context.discovery, {mode: 'explicit', probes: []});
  assert.equal(explicitBrowser.context.projects.length, 2);
  assert(explicitBrowser.context.project.unloaded_files.includes('server/main.ts'));
  assert.equal(explicitBrowser.sites.find(site => site.path === 'shared.ts').dispatch, 'static');
  assert.equal(collectFacts({...multiOptions, maxFiles: 2}).status, 'budget_exceeded');
  assert.equal(fs.existsSync(path.join(multiRoot, 'shared.js')), false);
  assert.equal(fs.existsSync(path.join(multiRoot, 'library/api.d.ts')), false);
  write(path.join(multiRoot, 'shared.ts'), sharedSource +
    '\nexport function owner() { function localProof() {} return localProof(); }\n');
  setMultiManifest();
  complete(collectFacts(multiOptions));
  assert.equal(complete(collectFacts(multiOptions)).cache.hit, true);
  const mixedCacheBefore = fs.readdirSync(options.cache).filter(name =>
    !name.startsWith('lexical-project-')).sort().map(name =>
    [name, hash(fs.readFileSync(path.join(options.cache, name)))]);
  write(path.join(multiRoot, 'server/env.d.ts'),
    "declare const process: { pid: number };\ndeclare const invalid: MissingType;\n");
  setMultiManifest();
  const invalidProject = collectFacts(multiOptions);
  assert.equal(invalidProject.status, 'partial');
  assert.equal(invalidProject.complete, false);
  assert(invalidProject.files.length > 0 && invalidProject.diagnostics.length > 0);
  assert.deepEqual(invalidProject.types, []);
  assert.equal(invalidProject.sites.length, 1,
    'A cached healthy context must still prove its shared local target in a partial batch');
  assert.equal(invalidProject.sites[0].contexts.length, 2);
  assert.equal(invalidProject.cache.reused_projects, 0);
  assert.equal(invalidProject.cache.rebuilt_projects, 4);
  const uncachedPartial = collectFacts({...multiOptions, cache: undefined});
  for (const key of ['sites', 'symbols', 'diagnostics', 'context', 'summary'])
    assert.deepEqual(invalidProject[key], uncachedPartial[key], key);
  assert.deepEqual(fs.readdirSync(options.cache).filter(name =>
    !name.startsWith('lexical-project-')).sort().map(name =>
    [name, hash(fs.readFileSync(path.join(options.cache, name)))]), mixedCacheBefore);
  const sharedPartial = collectFacts(multiOptions);
  assert.equal(sharedPartial.status, 'partial');
  assert.equal(sharedPartial.cache.hit, false);
  assert.equal(sharedPartial.cache.reused_projects, 1);
  assert.equal(sharedPartial.cache.rebuilt_projects, 3);
  for (const key of ['sites', 'symbols', 'diagnostics', 'context', 'summary'])
    assert.deepEqual(sharedPartial[key], invalidProject[key], key);
  const sharedLocal = sharedPartial.sites.find(item => item.path === 'shared.ts');
  assert(sharedLocal && sharedLocal.contexts.length === 2);
  assert.equal(sharedPartial.symbols.length, 1,
    'Shared Program declarations must merge without leaving unreferenced duplicate symbols');
  assert.equal(sharedLocal.target_symbol, 1);
  assert.equal(sharedPartial.symbols[0].id, 1);
  assert(sharedPartial.context.projects.every(project => Array.isArray(project.diagnostics)));
  write(path.join(multiRoot, 'shared.ts'), sharedSource);
  write(path.join(multiRoot, 'server/env.d.ts'), multiSources['server/env.d.ts']);
  setMultiManifest();
  write(path.join(multiRoot, 'tsconfig.json'), JSON.stringify({files: [], references:
    [{path: './missing'}]}));
  const missingProject = collectFacts(multiOptions);
  assert.equal(missingProject.status, 'project_error');
  assert.equal(missingProject.sites.length, 0);

  const siblingsRoot = path.join(temporary, 'sibling-projects');
  write(path.join(siblingsRoot, 'client/main.ts'), 'export const title = document.title;\n');
  write(path.join(siblingsRoot, 'client/tsconfig.json'), JSON.stringify({compilerOptions:
    {...base.compilerOptions, lib: ['ES2022', 'DOM']}, files: ['main.ts']}));
  write(path.join(siblingsRoot, 'server/main.js'), 'function local() {}\nlocal();\n');
  write(path.join(siblingsRoot, 'server/jsconfig.json'), JSON.stringify({compilerOptions:
    {checkJs: true, lib: ['ES2022'], types: []}, files: ['main.js']}));
  write(path.join(siblingsRoot, 'loose.ts'), 'export function loose() {}\nloose();\n');
  const siblingFiles = ['client/main.ts', 'server/main.js', 'loose.ts'];
  write(manifest, JSON.stringify({files: siblingFiles.map(name => ({path: name,
    sha256: hash(fs.readFileSync(path.join(siblingsRoot, name)))}))}));
  const siblings = complete(collectFacts({...options, root: siblingsRoot}));
  assert.equal(siblings.context.projects.length, 3);
  assert.equal(siblings.context.projects.filter(project => project.mode === 'inferred').length, 1);
  assert.deepEqual(siblings.context.project.unloaded_files, []);
  assert.equal(siblings.sites.find(site => site.path === 'loose.ts').dispatch, 'static');
  assert.equal(siblings.sites.find(site => site.path === 'server/main.js').dispatch, 'static');

  const cacheRoot = path.join(temporary, 'cache-projects');
  const cacheSources = {
    'left/main.ts': "import {select} from './candidate';\nexport const result = select();\n",
    'right/main.ts': 'export function right() { return 1; }\nright();\n',
  };
  for (const [name, text] of Object.entries(cacheSources)) write(path.join(cacheRoot, name), text);
  const isolatedConfig = {compilerOptions: {...base.compilerOptions, strict: true,
    allowJs: true, checkJs: false}, files: ['main.ts']};
  for (const name of ['left', 'right'])
    write(path.join(cacheRoot, `${name}/tsconfig.json`), JSON.stringify(isolatedConfig));
  write(path.join(cacheRoot, 'left/candidate.js'), 'export function select() { return 1; }\n');
  const setCacheManifest = (extra = []) => write(manifest, JSON.stringify({files:
    [...Object.keys(cacheSources), ...extra].map(name => ({path: name,
      sha256: hash(fs.readFileSync(path.join(cacheRoot, name)))}))}));
  setCacheManifest();
  const cacheOptions = {...options, root: cacheRoot};
  const cacheColdStart = performance.now();
  const cacheCold = complete(collectFacts(cacheOptions));
  const coldMs = performance.now() - cacheColdStart;
  const cacheWarmStart = performance.now();
  const cacheWarm = complete(collectFacts(cacheOptions));
  const warmMs = performance.now() - cacheWarmStart;
  assert.equal(cacheCold.cache.rebuilt_projects, 2);
  assert.equal(cacheWarm.cache.rebuilt_projects, 0);
  assert.equal(cacheWarm.cache.reused_projects, 2);
  assert.deepEqual(cacheWarm.types, cacheCold.types);
  assert.deepEqual(cacheWarm.sites, cacheCold.sites);
  const resultName = facts => {
    const symbol = facts.symbols.find(symbol => symbol.name === 'result');
    return facts.types[symbol.type - 1].name;
  };
  assert.equal(resultName(cacheWarm), 'number');
  write(path.join(cacheRoot, 'left/candidate.ts'), "export function select() { return 'new'; }\n");
  const shadow = complete(collectFacts(cacheOptions));
  assert.equal(shadow.cache.rebuilt_projects, 1, 'New higher-priority module must invalidate left');
  assert.equal(shadow.cache.reused_projects, 1);
  assert.equal(resultName(shadow), 'string');
  assert.notEqual(shadow.cache.key, cacheWarm.cache.key);
  setCacheManifest(['left/candidate.ts']);
  const admitted = complete(collectFacts(cacheOptions));
  assert.equal(admitted.cache.rebuilt_projects, 1, 'New discovery admission must refresh target provenance');
  assert.equal(admitted.sites.find(site => site.path === 'left/main.ts').dispatch, 'static');
  write(path.join(cacheRoot, 'left/package-lock.json'), '{"lockfileVersion":3}\n');
  const lockAdded = complete(collectFacts(cacheOptions));
  assert.equal(lockAdded.cache.rebuilt_projects, 1);
  assert.equal(lockAdded.cache.reused_projects, 1);
  fs.unlinkSync(path.join(cacheRoot, 'left/package-lock.json'));
  const lockRemoved = complete(collectFacts(cacheOptions));
  assert.equal(lockRemoved.cache.key, admitted.cache.key,
    'An exact restored context may reuse its previously verified certificate');
  write(path.join(cacheRoot, 'left/candidate.ts'), 'export function select() { return 7; }\n');
  setCacheManifest(['left/candidate.ts']);
  const edited = complete(collectFacts(cacheOptions));
  assert.equal(edited.cache.rebuilt_projects, 1);
  assert.equal(edited.cache.reused_projects, 1);
  assert.equal(resultName(edited), 'number');
  fs.unlinkSync(path.join(cacheRoot, 'left/candidate.ts'));
  setCacheManifest();
  const removed = complete(collectFacts(cacheOptions));
  assert.equal(removed.cache.rebuilt_projects, 1);
  assert.equal(resultName(removed), 'number');
  fs.unlinkSync(path.join(cacheRoot, 'left/candidate.js'));
  const absentDependency = collectFacts(cacheOptions);
  assert.equal(absentDependency.status, 'partial');
  assert.equal(absentDependency.schema, 2);
  assert.equal(absentDependency.kind, 'typescript_local_target_index');
  assert.equal(absentDependency.complete, false);
  assert.equal(absentDependency.diagnostics.length, absentDependency.summary.diagnostic_count);
  assert.equal(absentDependency.cache.reused_projects, 0);
  assert.equal(absentDependency.cache.rebuilt_projects, 2);
  assert.equal(absentDependency.types.length, 0);
  assert.equal(absentDependency.sites.length, 0);
  write(path.join(cacheRoot, 'left/candidate.js'), 'export function select() { return 1; }\n');
  assert.equal(complete(collectFacts(cacheOptions)).cache.reused_projects, 2,
    'A failed analysis must not overwrite the last valid project certificate');
  write(path.join(cacheRoot, 'left/main.ts'),
    "// @ts-ignore Optional dependency is intentionally absent at first.\n" +
    "import {optional} from 'newdep';\nexport const installed = optional();\n");
  setCacheManifest();
  const missingPackage = complete(collectFacts(cacheOptions));
  assert.equal(missingPackage.sites.find(site => site.path === 'left/main.ts').dispatch, 'unknown');
  assert.equal(complete(collectFacts(cacheOptions)).cache.reused_projects, 2);
  write(path.join(cacheRoot, 'left/node_modules/newdep/package.json'),
    '{"name":"newdep","version":"1.0.0","types":"index.d.ts"}\n');
  write(path.join(cacheRoot, 'left/node_modules/newdep/index.d.ts'),
    'export declare function optional(): string;\n');
  const installedPackage = complete(collectFacts(cacheOptions));
  assert.equal(installedPackage.cache.rebuilt_projects, 1,
    'New package directories must invalidate previously unresolved candidates');
  assert.equal(installedPackage.cache.reused_projects, 1);
  assert.equal(installedPackage.sites.find(site => site.path === 'left/main.ts').dispatch, 'external');
  assert.notEqual(installedPackage.cache.key, missingPackage.cache.key);
  fs.unlinkSync(path.join(cacheRoot, 'left/node_modules/newdep/index.d.ts'));
  const deletedPackage = complete(collectFacts(cacheOptions));
  assert.equal(deletedPackage.cache.rebuilt_projects, 1);
  assert.equal(deletedPackage.sites.find(site => site.path === 'left/main.ts').dispatch, 'unknown');
  write(path.join(cacheRoot, 'right/tsconfig.json'), JSON.stringify({
    compilerOptions: isolatedConfig.compilerOptions, include: ['*.ts']}));
  complete(collectFacts(cacheOptions));
  write(path.join(cacheRoot, 'right/extra.ts'), 'declare const invalid: MissingType;\n');
  const includedError = collectFacts(cacheOptions);
  assert.equal(includedError.status, 'project_error',
    'New included files must be diagnosed before a project cache can be reused');
  fs.unlinkSync(path.join(cacheRoot, 'right/extra.ts'));
  const repaired = complete(collectFacts(cacheOptions));
  assert.equal(repaired.cache.rebuilt_projects, 0);
  const projectCaches = fs.readdirSync(options.cache).filter(name => name.startsWith('project-'));
  const cachedRight = projectCaches.find(name => {
    const cached = JSON.parse(fs.readFileSync(path.join(options.cache, name), 'utf8'));
    return cached.snapshot.context.config === `${repaired.root}/right/tsconfig.json` &&
      cached.snapshot.context.config_sha256 === repaired.context.projects.find(project =>
        project.config.endsWith('/right/tsconfig.json')).config_sha256 &&
      cached.key === name.slice('project-'.length, -'.json'.length);
  });
  assert(cachedRight);
  write(path.join(options.cache, cachedRight), '{ broken cache }');
  const repairedCache = complete(collectFacts(cacheOptions));
  assert.equal(repairedCache.cache.rebuilt_projects, 1);
  assert.equal(repairedCache.cache.reused_projects, 1);
  const cachedCli = spawnSync(process.execPath, [path.join(import.meta.dirname, 'main.mjs'),
    '--root', cacheRoot, '--manifest', manifest, '--typescript', tool, '--cache', options.cache],
  {encoding: 'utf8', timeout: 35000});
  assert.equal(cachedCli.status, 0, cachedCli.stderr);
  const freshProcessCache = complete(JSON.parse(cachedCli.stdout));
  assert.equal(freshProcessCache.cache.rebuilt_projects, 0);
  assert.equal(freshProcessCache.cache.reused_projects, 2);

  const probeRoot = path.join(temporary, 'context-probes'), probeAlias = path.join(probeRoot, 'linked');
  const aliasTargets = ['alias-a', 'alias-b'].map(name => path.join(temporary, name));
  for (const directory of aliasTargets) write(path.join(directory, 'same.d.ts'), 'export {};\n');
  fs.mkdirSync(probeRoot, {recursive: true});
  fs.symlinkSync(aliasTargets[0], probeAlias, process.platform === 'win32' ? 'junction' : 'dir');
  const probeSources = {
    'src/entry.ts': "import {pick} from './candidate';\nexport const selected = pick();\n",
    'src/nested/member.ts': 'export function member() { return 1; }\n',
  };
  for (const [name, text] of Object.entries(probeSources)) write(path.join(probeRoot, name), text);
  write(path.join(probeRoot, 'src/candidate.js'), 'export function pick() { return 1; }\n');
  write(path.join(probeRoot, 'src/excluded/invalid.ts'), 'declare const broken: Missing;\n');
  write(path.join(probeRoot, 'src/nested/invalid.skip.ts'), 'declare const broken: Missing;\n');
  const probeConfig = {compilerOptions: {...base.compilerOptions, allowJs: true, checkJs: false},
    include: ['src/**/*.ts'], exclude: ['src/excluded/**', '**/*.skip.ts']};
  write(path.join(probeRoot, 'tsconfig.json'), JSON.stringify(probeConfig));
  write(manifest, JSON.stringify({files: Object.entries(probeSources).map(([name, text]) =>
    ({path: name, sha256: hash(text)}))}));
  const require = createRequire(import.meta.url);
  const toolEntry = fs.statSync(tool).isDirectory() ? path.join(tool, 'lib/typescript.js') : tool;
  const ts = require(path.resolve(toolEntry));
  const expectedFiles = ts.parseJsonConfigFileContent(probeConfig, ts.sys, probeRoot).fileNames;
  assert.deepEqual(expectedFiles.map(file => path.relative(probeRoot, file).replaceAll('\\', '/')).sort(),
    Object.keys(probeSources).sort());
  const probeTool = path.join(temporary, 'probe-tool');
  const environmentName = 'CC_TS_CONTEXT_PROBE';
  write(path.join(probeTool, 'package.json'), '{"name":"typescript","version":"5.9.3"}\n');
  write(path.join(probeTool, 'lib/typescript.js'), `
const assert = require('node:assert/strict');
const ts = require(${JSON.stringify(path.resolve(toolEntry))});
const root = ${JSON.stringify(probeRoot)};
module.exports = {...ts, createProgram(input) {
  input.host.getEnvironmentVariable(${JSON.stringify(environmentName)});
  assert.deepStrictEqual(input.host.getDirectories(root), ts.sys.getDirectories(root));
  for (const [extensions, excludes, includes, depth] of [
    [['.ts'], ['**/*.skip.ts', '**/excluded/**'], ['src/**/*.ts'], undefined],
    [['.ts'], [], ['**/*'], 1],
    [undefined, [], ['src/*'], 2],
  ]) assert.deepStrictEqual(input.host.readDirectory(root, extensions, excludes, includes, depth),
    ts.sys.readDirectory(root, extensions, excludes, includes, depth));
  input.host.realpath(root + '/missing-directory');
  return ts.createProgram(input);
}};
`);
  const probeOptions = {...options, root: probeRoot, typescript: probeTool,
    cache: path.join(temporary, 'probe-cache')};
  const originalEnvironment = process.env[environmentName];
  const slash = file => file.replaceAll('\\', '/');
  const findProbe = (facts, method, file) => facts.context.project.probes.find(probe =>
    probe.method === method && probe.args[0] === file);
  try {
    process.env[environmentName] = 'initial-\u4E2D\u6587';
    const probeCold = complete(collectFacts(probeOptions));
    assert.deepEqual(probeCold.context.project.analyzed_files, Object.keys(probeSources).sort());
    assert.equal(findProbe(probeCold, 'getEnvironmentVariable', environmentName).result,
      process.env[environmentName]);
    assert.equal(findProbe(probeCold, 'realpath', `${probeCold.root}/missing-directory`).result,
      `${probeCold.root}/missing-directory`);
    assert.equal(findProbe(probeCold, 'fileExists', `${probeCold.root}/src/candidate.ts`).result, false);
    assert.equal(findProbe(probeCold, 'canonical', `${probeCold.root}/linked`).result,
      slash(fs.realpathSync.native(aliasTargets[0])));
    assert.equal(complete(collectFacts(probeOptions)).cache.hit, true);
    process.env[environmentName] = 'changed-\u4E2D\u6587';
    const changedEnvironment = complete(collectFacts(probeOptions));
    assert.equal(changedEnvironment.cache.hit, false);
    assert.notEqual(changedEnvironment.cache.key, probeCold.cache.key);
    write(path.join(probeRoot, 'src/candidate.ts'), "export function pick() { return 'new'; }\n");
    const appearedCandidate = complete(collectFacts(probeOptions));
    assert.equal(appearedCandidate.cache.hit, false);
    assert.equal(findProbe(appearedCandidate, 'fileExists',
      `${probeCold.root}/src/candidate.ts`).result, true);
    fs.unlinkSync(path.join(probeRoot, 'src/candidate.ts'));
    fs.unlinkSync(probeAlias);
    fs.symlinkSync(aliasTargets[1], probeAlias, process.platform === 'win32' ? 'junction' : 'dir');
    const retargeted = complete(collectFacts(probeOptions));
    assert.equal(retargeted.cache.hit, false);
    assert.notEqual(retargeted.cache.key, changedEnvironment.cache.key);
    assert.equal(findProbe(retargeted, 'canonical', `${probeCold.root}/linked`).result,
      slash(fs.realpathSync.native(aliasTargets[1])));

    const originalRead = fs.readFileSync;
    const contextCache = path.join(probeOptions.cache,
      fs.readdirSync(probeOptions.cache).find(name => name.startsWith('project-') &&
        JSON.parse(fs.readFileSync(path.join(probeOptions.cache, name), 'utf8'))
          .snapshot.context.resolution_sha256 === retargeted.context.project.resolution_sha256));
    const contextCacheRaw = fs.readFileSync(contextCache, 'utf8');
    const contextCacheDocument = JSON.parse(contextCacheRaw);
    const sourceDirectory = `${probeCold.root}/src`, warmLate = path.join(probeRoot, 'src/late.txt');
    const originalProbeCount = contextCacheDocument.snapshot.probes.length;
    contextCacheDocument.snapshot.probes = contextCacheDocument.snapshot.probes.filter(probe =>
      probe.method !== 'entries' || probe.args[0] !== sourceDirectory);
    assert.equal(contextCacheDocument.snapshot.probes.length, originalProbeCount - 1);
    const stable = value => Array.isArray(value) ? value.map(stable) :
      value && typeof value === 'object' ? Object.fromEntries(Object.keys(value).sort()
        .map(key => [key, stable(value[key])])) : value;
    contextCacheDocument.sha256 = hash(JSON.stringify(stable(contextCacheDocument.snapshot)));
    write(contextCache, JSON.stringify(contextCacheDocument));
    let cacheRead = false;
    fs.readFileSync = function(file, ...args) {
      const result = Reflect.apply(originalRead, this, [file, ...args]);
      if (!cacheRead && file === contextCache) {
        write(warmLate, 'late\n');
        cacheRead = true;
      }
      return result;
    };
    try {
      const raced = collectFacts(probeOptions);
      assert.equal(cacheRead, true);
      assert.equal(raced.status, 'context_changed',
        'Fresh configuration probes merged with a cache hit must be rechecked');
      assert.equal(raced.complete, false);
    } finally {
      fs.readFileSync = originalRead;
      if (cacheRead) fs.unlinkSync(warmLate);
      write(contextCache, contextCacheRaw);
    }
    const originalGetEnvironment = ts.sys.getEnvironmentVariable;
    const entryPath = slash(fs.realpathSync.native(path.join(probeRoot, 'src/entry.ts')));
    let environmentChanged = false, environmentObserved = false;
    ts.sys.getEnvironmentVariable = function(name) {
      if (name === environmentName) environmentObserved = true;
      return Reflect.apply(originalGetEnvironment, this, [name]);
    };
    fs.readFileSync = function(file, ...args) {
      if (environmentObserved && !environmentChanged && file === entryPath) {
        process.env[environmentName] = 'raced';
        environmentChanged = true;
      }
      return Reflect.apply(originalRead, this, [file, ...args]);
    };
    try {
      const raced = collectFacts({...probeOptions, cache: undefined});
      assert.equal(environmentChanged, true);
      assert.equal(raced.status, 'context_changed');
      assert.equal(raced.complete, false);
      assert.deepEqual(raced.sites, []);
    } finally {
      fs.readFileSync = originalRead;
      ts.sys.getEnvironmentVariable = originalGetEnvironment;
      process.env[environmentName] = 'changed-\u4E2D\u6587';
    }
    const originalEntries = fs.readdirSync;
    const rootPath = slash(path.resolve(probeRoot)), late = path.join(probeRoot, 'late.txt');
    let entryAdded = false;
    fs.readdirSync = function(file, ...args) {
      const result = Reflect.apply(originalEntries, this, [file, ...args]);
      if (!entryAdded && file === rootPath) {
        write(late, 'late\n');
        entryAdded = true;
      }
      return result;
    };
    try {
      const raced = collectFacts({...probeOptions, cache: undefined});
      assert.equal(entryAdded, true);
      assert.equal(raced.status, 'context_changed');
      assert.equal(raced.complete, false);
    } finally {
      fs.readdirSync = originalEntries;
      if (entryAdded) fs.unlinkSync(late);
    }
    fs.readdirSync = function(file, ...args) {
      if (file === rootPath) throw Object.assign(new Error('Denied test enumeration'), {code: 'EACCES'});
      return Reflect.apply(originalEntries, this, [file, ...args]);
    };
    try {
      const denied = collectFacts({...probeOptions, cache: undefined});
      assert.equal(denied.status, 'context_changed');
      assert.equal(denied.complete, false);
      assert.deepEqual(denied.types, []);
    } finally {
      fs.readdirSync = originalEntries;
    }
    fs.readdirSync = function(file, ...args) {
      if (file === rootPath) return Array.from({length: 200001}, (_, index) => ({
        name: Buffer.from(`special-${index}`), isSymbolicLink: () => false,
        isFile: () => false, isDirectory: () => false,
      }));
      return Reflect.apply(originalEntries, this, [file, ...args]);
    };
    try {
      const excessive = collectFacts({...probeOptions, cache: undefined});
      assert.equal(excessive.status, 'budget_exceeded',
        'Ignored special entries must count toward the enumeration budget');
      assert.equal(excessive.complete, false);
    } finally {
      fs.readdirSync = originalEntries;
    }
    const originalStat = fs.statSync, originalLstat = fs.lstatSync;
    const danglingLock = `${probeCold.root}/package-lock.json`;
    fs.statSync = function(file, ...args) {
      if (slash(path.resolve(file)) === danglingLock)
        throw Object.assign(new Error('Missing symbolic-link target'), {code: 'ENOENT'});
      return Reflect.apply(originalStat, this, [file, ...args]);
    };
    fs.lstatSync = function(file, ...args) {
      if (slash(path.resolve(file)) === danglingLock) return {isSymbolicLink: () => true};
      return Reflect.apply(originalLstat, this, [file, ...args]);
    };
    try {
      const dangling = collectFacts({...probeOptions, cache: undefined});
      assert.equal(dangling.status, 'context_changed',
        'A dangling lockfile link must not be certified as absent');
      assert.equal(dangling.complete, false);
      assert.deepEqual(dangling.sites, []);
    } finally {
      fs.statSync = originalStat;
      fs.lstatSync = originalLstat;
    }
    assert.equal(complete(collectFacts(probeOptions)).cache.hit, true);
  } finally {
    if (originalEnvironment === undefined) delete process.env[environmentName];
    else process.env[environmentName] = originalEnvironment;
  }

  const cacheInputRoot = path.join(temporary, 'cache-input');
  const cacheInputSource = 'export function local() { return 1; }\nlocal();\n';
  write(path.join(cacheInputRoot, 'entry.ts'), cacheInputSource);
  write(path.join(cacheInputRoot, 'tsconfig.json'), JSON.stringify({
    compilerOptions: base.compilerOptions, include: ['**/*.ts'],
  }));
  write(manifest, JSON.stringify({files: [{path: 'entry.ts', sha256: hash(cacheInputSource)}]}));
  const insideCache = path.join(cacheInputRoot, 'cache');
  const inputCacheOptions = {...options, root: cacheInputRoot, cache: insideCache};
  const checkEntries = facts => {
    for (const probe of facts.context.project.probes) {
      if (probe.method !== 'entries' || !probe.result) continue;
      const actual = fs.readdirSync(probe.args[0], {withFileTypes: true});
      assert.deepEqual(probe.result, {
        files: actual.filter(entry => entry.isFile()).map(entry => entry.name).sort(),
        directories: actual.filter(entry => entry.isDirectory()).map(entry => entry.name).sort(),
      }, 'Cache publication must not invalidate returned directory evidence');
    }
  };
  for (let run = 0; run < 2; run++) {
    const skipped = complete(collectFacts(inputCacheOptions));
    assert.equal(skipped.cache.hit, false);
    assert.equal(fs.existsSync(insideCache), false,
      'An unsafe optional cache must not create an observed directory entry');
    checkEntries(skipped);
  }
  fs.mkdirSync(insideCache);
  const skippedExisting = complete(collectFacts(inputCacheOptions));
  assert.equal(skippedExisting.cache.hit, false);
  assert.deepEqual(fs.readdirSync(insideCache), []);
  checkEntries(skippedExisting);
  const outsideCache = path.join(temporary, 'outside-cache');
  const outsideCacheOptions = {...inputCacheOptions, cache: outsideCache};
  const outsideCold = complete(collectFacts(outsideCacheOptions));
  assert.equal(outsideCold.cache.hit, false);
  checkEntries(outsideCold);
  const outsideWarm = complete(collectFacts(outsideCacheOptions));
  assert.equal(outsideWarm.cache.hit, true, 'Safe external cache must retain genuine reuse');
  checkEntries(outsideWarm);
  const cacheAlias = path.join(temporary, 'cache-alias');
  fs.symlinkSync(cacheInputRoot, cacheAlias, process.platform === 'win32' ? 'junction' : 'dir');
  const aliasCache = path.join(cacheAlias, 'alias-cache');
  const skippedAlias = complete(collectFacts({...inputCacheOptions, cache: aliasCache}));
  assert.equal(skippedAlias.cache.hit, false);
  assert.equal(fs.existsSync(aliasCache), false,
    'An external alias into an observed tree must not bypass the cache boundary');
  checkEntries(skippedAlias);
  const raceCache = path.join(temporary, 'publication-race-cache');
  const publishedLate = path.join(cacheInputRoot, 'late.txt'), originalRename = fs.renameSync;
  let cachePublished = false;
  fs.renameSync = function(from, to) {
    const result = Reflect.apply(originalRename, this, [from, to]);
    if (!cachePublished && path.dirname(to) === raceCache) {
      write(publishedLate, 'late\n');
      cachePublished = true;
    }
    return result;
  };
  try {
    const publishedRace = collectFacts({...outsideCacheOptions, cache: raceCache});
    assert.equal(cachePublished, true);
    assert.equal(publishedRace.status, 'context_changed',
      'Inputs must be checked after optional cache publication');
    assert.equal(publishedRace.complete, false);
    assert.deepEqual(publishedRace.sites, []);
  } finally {
    fs.renameSync = originalRename;
    if (cachePublished) fs.unlinkSync(publishedLate);
  }
  assert(fs.readdirSync(raceCache).every(name => !name.endsWith('.new')));
  console.log(`TS cache: cold rebuilt 2 in ${coldMs.toFixed(1)} ms; ` +
    `warm rebuilt 0/reused 2 in ${warmMs.toFixed(1)} ms; local edits rebuilt 1/reused 1.`);
  console.log('TS project facts: declarations, multi-project isolation/conflicts, UTF-8, cache, context probes and boundaries passed.');
} finally {
  const actual = fs.realpathSync.native(temporary);
  assert.equal(path.dirname(actual).toLowerCase(),
    fs.realpathSync.native(temporaryRoot).toLowerCase());
  assert(path.basename(actual).startsWith('ts-facts-'));
  fs.rmSync(actual, {recursive: true, force: true});
}
