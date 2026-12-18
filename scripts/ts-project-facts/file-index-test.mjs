#!/usr/bin/env node
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import {writeFileIndex} from './file-index.mjs';
import {createTypeRows} from './type-rows.mjs';

const MAX_BYTES = 32 * 1024 * 1024;
const hash = value => crypto.createHash('sha256').update(value).digest('hex');
const temporary = path.resolve(import.meta.dirname, '../..',
  `.tmp-file-index-test-${crypto.randomUUID()}`);
fs.mkdirSync(temporary);
let passed = 0, sequence = 0;
const test = (name, action) => {
  try { action(); passed++; }
  catch (error) { error.message = `${name}: ${error.message}`; throw error; }
};
const withDirectory = action => {
  const directory = path.join(temporary, `case-${++sequence}`);
  fs.mkdirSync(directory);
  try { action(directory); }
  finally {
    for (const entry of fs.readdirSync(directory, {withFileTypes: true})) {
      assert(entry.isFile(), 'Test cleanup accepts only direct fixture files');
      fs.unlinkSync(path.join(directory, entry.name));
    }
    fs.rmdirSync(directory);
  }
};
const makeFacts = (names = ['empty.ts'], projects) => ({
  schema: 1, helper_version: '1.1.0', language: 'typescript', status: 'ok', complete: true,
  root: temporary.replaceAll('\\', '/'),
  context: {tool_version: '5.9.3', helper_sha256: hash('helper'), options: {strict: true},
    runtime: {node: 'fixture', executable_sha256: hash('runtime')},
    project: {mode: 'multi'}, projects: projects || [{id: 'a', analyzed_files: names}]},
  cache: {key: hash('batch'), hit: false, rebuilt_projects: 2, reused_projects: 0},
  files: names.map(name => ({path: name, sha256: hash(`source:${name}`)})),
  packages: [{id: 'project', path: temporary.replaceAll('\\', '/'), name: 'fixture',
    external: false}],
  types: [], symbols: [], sites: [], diagnostics: [], message: '',
});
const location = (facts, name) => ({
  path: name, sha256: facts.files.find(file => file.path === name).sha256,
  start: 0, end: 12, name_start: 0, name_end: 6, external: false, excluded: false,
});
const fromRecords = records => ({
  length: records.length,
  read(id) {
    assert(Number.isSafeInteger(id) && id > 0 && id <= records.length);
    return structuredClone(records[id - 1]);
  },
});
const fixture = () => {
  const facts = makeFacts(['use.ts', 'unloaded.ts', 'shape.ts', 'empty.ts', 'defs.ts'], [
    {id: 'a', analyzed_files: ['defs.ts', 'empty.ts', 'shape.ts', 'use.ts']},
    {id: 'b', analyzed_files: ['defs.ts', 'use.ts']},
  ]);
  const type = (id, row, context = 'a', depth = 0) =>
    ({domain: 'type', depth, row: {id, context, ...row}});
  const signature = (id, params, returns, context = 'a') => ({
    domain: 'signature', depth: 0,
    row: {id, context, kind: 'function', params, returns, param_names: ['value']},
  });
  const records = [
    type(1, {kind: 'primitive', name: 'string'}),
    type(2, {kind: 'object', name: 'Same', fields: [{name: '\u503c', type: 1}]}),
    type(3, {kind: 'object', name: 'Same', fields: [{name: '\u503c', type: 1}]}),
    signature(4, [2], [3]),
    type(5, {kind: 'object', signatures: [4], fields: [{name: 'nested', type: 2}]}),
    type(6, {kind: 'array', elem: 1, args: [1]}),
    type(7, {kind: 'object', name: 'Owned', declaration: location(facts, 'defs.ts'),
      fields: [{name: 'child', type: 6}]}),
    type(8, {kind: 'primitive', name: 'number'}),
    type(9, {kind: 'object', embeds: [7], args: [6], signatures: [4]}),
    type(10, {kind: 'tuple', args: [1, 3]}),
    type(11, {kind: 'primitive', name: 'boolean'}, 'b'),
    signature(12, [11], [11], 'b'),
    type(13, {kind: 'object', declaration: location(facts, 'defs.ts'),
      fields: [{name: 'flag', type: 11}]}, 'b'),
    type(14, {kind: 'object', name: 'Unreferenced'}, 'b'),
    type(15, {kind: 'object', declaration: location(facts, 'shape.ts'),
      fields: [{name: 'ownedWithoutSymbol', type: 6}]}),
  ];
  facts.symbols = [
    {id: 1, package_id: 'project', kind: 'FunctionDeclaration', name: 'target',
      type: 4, receiver: 9, declaration: location(facts, 'defs.ts'), contexts: ['a', 'b']},
    {id: 2, package_id: 'project', kind: 'TypeAliasDeclaration', name: 'Owned',
      type: 2, declared_type: 7, declaration: location(facts, 'defs.ts'), contexts: ['a']},
    {id: 3, package_id: 'project', kind: 'FunctionDeclaration', name: 'other',
      type: 12, declaration: {...location(facts, 'defs.ts'), name_start: 6, name_end: 11},
      contexts: ['b']},
  ];
  facts.sites = [{
    package_id: 'project', path: 'use.ts', sha256: facts.files[0].sha256,
    contexts: ['a', 'b'], start: 0, end: 12, callee_start: 0, callee_end: 6,
    dispatch: 'static', target_symbol: 1, target_package: 'project',
    receiver: 9, type: 10, signature: 4, args: [2], arguments: [5],
    type_flags: {any: false, unknown: false},
    contextual_params: [{argument: 0, type: 5, type_flags: {any: false, unknown: false},
      parameters: [{name: 'value', type: 3, type_flags: {any: false, unknown: false}}]}],
  }];
  return {facts, records, rows: fromRecords(records), rawSiteCount: 2};
};
const verifyLedger = (index, directory, records, symbols, sites) => {
  assert.equal(index.schema, 3);
  assert.equal(index.kind, 'typescript_chunk_index');
  assert.equal(index.language, 'typescript');
  assert.equal(index.profile, 'file_index_v1');
  assert.equal(index.helper_version, '1.1.0');
  assert.equal(index.status, 'ok');
  assert.equal(index.complete, true);
  for (const collection of ['types', 'symbols', 'sites', 'diagnostics'])
    assert.deepEqual(index[collection], []);
  assert.equal(index.ledger.file, 'facts.jsonl');
  const raw = fs.readFileSync(path.join(directory, index.ledger.file));
  assert.equal(index.ledger.byte_length, raw.length);
  assert.equal(index.ledger.sha256, hash(raw));
  let offset = 0;
  for (const [kind, expected] of [['types', records], ['symbols', symbols], ['sites', sites]]) {
    const descriptors = index.ledger[kind];
    assert.equal(descriptors.length, expected.length);
    for (const [position, descriptor] of descriptors.entries()) {
      assert.deepEqual(Object.keys(descriptor).sort(), ['byte_length', 'offset', 'sha256']);
      assert.equal(descriptor.offset, offset);
      assert(Number.isSafeInteger(descriptor.byte_length) && descriptor.byte_length > 0);
      const line = raw.subarray(offset, offset + descriptor.byte_length);
      assert.equal(line.length, descriptor.byte_length);
      assert.equal(line.at(-1), 10, 'Each descriptor includes exactly its terminal LF');
      assert.equal(descriptor.sha256, hash(line));
      assert.deepEqual(JSON.parse(line.toString('utf8')), expected[position]);
      offset += descriptor.byte_length;
    }
  }
  assert.equal(offset, raw.length, 'The descriptors cover every byte without a gap or suffix');
  assert(raw.length + Buffer.byteLength(JSON.stringify(index)) + 1 <= MAX_BYTES);
};
const expectBudget = (facts, rows, rawSiteCount, directory) => {
  assert.throws(() => writeFileIndex(facts, rows, rawSiteCount, directory, () => {}),
    {status: 'budget_exceeded'});
  assert.equal(fs.existsSync(path.join(directory, 'facts.jsonl')), false);
};
const keepFile = directory => {
  const file = path.join(directory, 'keep.txt');
  fs.writeFileSync(file, 'foreign fixture file');
  return () => {
    assert.equal(fs.readFileSync(file, 'utf8'), 'foreign fixture file');
    assert.deepEqual(fs.readdirSync(directory), ['keep.txt']);
  };
};

try {
  test('Final global rows retain identities, orphans and exact file support closures',
    () => withDirectory(directory => {
      const {facts, records, rows, rawSiteCount} = fixture();
      const before = structuredClone(records);
      const index = writeFileIndex(facts, rows, rawSiteCount, directory, () => {});
      verifyLedger(index, directory, records, facts.symbols, facts.sites);
      assert.deepEqual(index.context, facts.context);
      assert.deepEqual(index.cache, facts.cache);
      assert.deepEqual(index.files, facts.files);
      assert.deepEqual(index.packages, facts.packages);
      assert.deepEqual(index.counts, {types: 15, symbols: 3, raw_sites: 2, sites: 1});
      assert.deepEqual(index.chunks, [
        {path: 'defs.ts', contexts: ['a', 'b'],
          types: [1, 2, 3, 4, 6, 7, 9, 11, 12, 13], symbols: [1, 2, 3], sites: []},
        {path: 'empty.ts', contexts: ['a'], types: [], symbols: [], sites: []},
        {path: 'shape.ts', contexts: ['a'], types: [1, 6, 15], symbols: [], sites: []},
        {path: 'unloaded.ts', contexts: [], types: [], symbols: [], sites: []},
        {path: 'use.ts', contexts: ['a', 'b'],
          types: [1, 2, 3, 4, 5, 6, 7, 9, 10], symbols: [1, 2], sites: [1]},
      ]);
      const use = index.chunks.find(chunk => chunk.path === 'use.ts'), nominal = facts.symbols[1];
      assert.equal(nominal.kind, 'TypeAliasDeclaration');
      assert.deepEqual(records[6].row.declaration, nominal.declaration);
      assert.notEqual(nominal.declaration.path, use.path);
      assert(use.symbols.includes(nominal.id),
        'A referenced cross-file type must carry its exact nominal declaration symbol');
      assert.deepEqual(records, before, 'Transport remapping must not mutate global identities');
      assert.deepEqual(records[1].row.fields, records[2].row.fields);
      assert.notEqual(records[1].row.id, records[2].row.id);
      for (const id of [8, 14]) {
        assert(index.ledger.types[id - 1], 'Unreferenced allocated rows stay in the ledger');
        assert(index.chunks.every(chunk => !chunk.types.includes(id)));
      }
    }));

  test('A real frozen store exports only the latest shallower revision without restoring slots',
    () => withDirectory(directory => {
      const facts = makeFacts(['owner.ts']);
      const storageDirectory = path.join(temporary, `rows-${++sequence}`);
      const slots = [], store = createTypeRows(slots, () => {}, storageDirectory);
      const append = (row, depth, domain = 'type') => {
        slots.push(row);
        store.pin(row.id, row, domain);
        store.complete(row.id, depth);
      };
      try {
        append({id: 1, context: 'a', kind: 'object', name: 'Leaf',
          declaration: location(facts, 'owner.ts'), fields_omitted: 1}, 6);
        append({id: 2, context: 'a', kind: 'primitive', name: 'string'}, 0);
        append({id: 3, context: 'a', kind: 'function', params: [1], returns: [2],
          param_names: ['value']}, 0, 'signature');
        const shallow = store.acquire(1);
        delete shallow.fields_omitted;
        shallow.fields = [{name: 'value', type: 2}];
        store.complete(1, 2);
        assert.deepEqual(slots, [null, null, null]);
        const rows = store.freeze();
        assert.throws(() => store.acquire(1), /frozen/);
        facts.symbols = [{id: 1, package_id: 'project', kind: 'FunctionDeclaration',
          name: 'target', type: 3, contexts: ['a'], declaration: location(facts, 'owner.ts')}];
        const records = [rows.read(1), rows.read(2), rows.read(3)];
        const index = writeFileIndex(facts, rows, 0, directory, () => {});
        verifyLedger(index, directory, records, facts.symbols, []);
        assert.equal(records[0].depth, 2);
        assert.equal(records[0].row.fields_omitted, undefined);
        assert.deepEqual(records[0].row.fields, [{name: 'value', type: 2}]);
        assert.equal(records[2].domain, 'signature');
        assert.deepEqual(index.chunks, [{path: 'owner.ts', contexts: ['a'],
          types: [1, 2, 3], symbols: [1], sites: []}]);
        assert.deepEqual(slots, [null, null, null]);
      } finally {
        store.close();
        assert.equal(fs.existsSync(storageDirectory), false);
      }
    }));

  test('The identity cap applies before any context or file can reset it',
    () => withDirectory(directory => {
      let reads = 0;
      expectBudget(makeFacts(), {length: 20001, read() { reads++; throw new Error('Unexpected read'); }},
        0, directory);
      assert.equal(reads, 0);
    }));

  test('The symbol cap is cumulative across contexts', () => withDirectory(directory => {
    const facts = makeFacts(['empty.ts'], [
      {id: 'a', analyzed_files: ['empty.ts']}, {id: 'b', analyzed_files: ['empty.ts']},
    ]);
    facts.symbols = Array.from({length: 20001}, (_, index) =>
      ({id: index + 1, contexts: [index < 10000 ? 'a' : 'b']}));
    expectBudget(facts, fromRecords([]), 0, directory);
  }));

  test('Raw sites remain charged after consensus merges them', () => withDirectory(directory => {
    const {facts, rows} = fixture();
    expectBudget(facts, rows, 100001, directory);
    expectBudget(facts, rows, 0, directory);
  }));

  test('Root and ledger share one final byte allowance', () => withDirectory(directory => {
    const facts = makeFacts();
    facts.message = '';
    const record = {domain: 'type', depth: 0,
      row: {id: 1, context: 'a', kind: 'object', name: 'Object'}};
    const rows = fromRecords([record]);
    const index = writeFileIndex(facts, rows, 0, directory, () => {});
    fs.unlinkSync(path.join(directory, 'facts.jsonl'));
    const combined = index.ledger.byte_length + Buffer.byteLength(JSON.stringify(index));
    facts.message = 'x'.repeat(MAX_BYTES - combined);
    expectBudget(facts, rows, 0, directory);
  }));

  test('Bad rows and even unreachable dangling references fail without leaving a ledger',
    () => withDirectory(directory => {
      const preserved = keepFile(directory);
      for (const mutate of [
        records => { records[0].row.id = 2; },
        records => { records[0].domain = 'shape'; },
        records => { records[0].depth = 11; },
        records => { records[7].row.elem = 16; },
        records => { records[14].row.declaration.path = 'missing.ts'; },
      ]) {
        const {facts, records} = fixture();
        mutate(records);
        assert.throws(() => writeFileIndex(facts, fromRecords(records), 2, directory, () => {}));
        preserved();
      }
    }));

  test('Out-of-discovery sites and invalid target symbols cannot publish',
    () => withDirectory(directory => {
      const preserved = keepFile(directory);
      for (const mutate of [
        facts => { facts.sites[0].path = 'missing.ts'; },
        facts => { facts.sites[0].target_symbol = 4; },
        facts => { facts.sites[0].contextual_params[0].parameters[0].type = 16; },
      ]) {
        const {facts, rows} = fixture();
        mutate(facts);
        assert.throws(() => writeFileIndex(facts, rows, 2, directory, () => {}));
        preserved();
      }
    }));

  test('Existing destination and foreign files survive exclusive-open failure',
    () => withDirectory(directory => {
      const file = path.join(directory, 'facts.jsonl');
      fs.writeFileSync(file, 'foreign ledger');
      fs.writeFileSync(path.join(directory, 'keep.txt'), 'foreign fixture file');
      assert.throws(() => writeFileIndex(makeFacts(), fromRecords([]), 0, directory, () => {}),
        error => error.code === 'EEXIST');
      assert.equal(fs.readFileSync(file, 'utf8'), 'foreign ledger');
      assert.equal(fs.readFileSync(path.join(directory, 'keep.txt'), 'utf8'), 'foreign fixture file');
    }));

  test('The parent retains its reserved descriptor after successful or failed serialization',
    () => {
      for (const fail of [false, true]) withDirectory(directory => {
        const file = path.join(directory, 'facts.jsonl'), fd = fs.openSync(file, 'wx+');
        const {facts, records, rows} = fixture(), failure = new Error('Reserved descriptor cancellation');
        let wrote = false;
        try {
          const check = () => {
            if (fs.fstatSync(fd).size > 0) {
              wrote = true;
              if (fail) throw failure;
            }
          };
          if (fail)
            assert.throws(() => writeFileIndex(facts, rows, 2, directory, check, fd),
              error => error === failure);
          else {
            const index = writeFileIndex(facts, rows, 2, directory, check, fd);
            verifyLedger(index, directory, records, facts.symbols, facts.sites);
          }
          assert.equal(wrote, true);
          assert(fs.fstatSync(fd).size > 0, 'The writer must leave the parent descriptor open');
          assert.equal(fs.existsSync(file), true, 'Only the parent may remove its reserved ledger');
        } finally { fs.closeSync(fd); }
      });
    });

  test('A cancellation after writing removes only the newly owned ledger',
    () => withDirectory(directory => {
      const preserved = keepFile(directory), failure = new Error('Injected analysis cancellation');
      const {facts, rows} = fixture(), file = path.join(directory, 'facts.jsonl');
      let observedWrite = false;
      assert.throws(() => writeFileIndex(facts, rows, 2, directory, () => {
        if (fs.existsSync(file) && fs.statSync(file).size > 0) {
          observedWrite = true;
          throw failure;
        }
      }), error => error === failure);
      assert.equal(observedWrite, true);
      preserved();
    }));

  test('Short writes preserve descriptor bytes and hashes', () => withDirectory(directory => {
    const {facts, records, rows} = fixture(), original = fs.writeSync;
    let writes = 0;
    try {
      fs.writeSync = (fd, buffer, offset, length, position) => {
        writes++;
        return original(fd, buffer, offset, Math.min(length, 7), position);
      };
      const index = writeFileIndex(facts, rows, 2, directory, () => {});
      verifyLedger(index, directory, records, facts.symbols, facts.sites);
      assert(writes > records.length + facts.symbols.length + facts.sites.length);
    } finally { fs.writeSync = original; }
  }));

  test('A row larger than the write buffer preserves neighboring rows', () => withDirectory(directory => {
    const {facts, records, rows, rawSiteCount} = fixture();
    records[1].row.fields[0].name = '値'.repeat(24 * 1024);
    const index = writeFileIndex(facts, rows, rawSiteCount, directory, () => {});
    verifyLedger(index, directory, records, facts.symbols, facts.sites);
  }));

  test('A stalled partial write fails and removes its incomplete owned ledger',
    () => withDirectory(directory => {
      const preserved = keepFile(directory), original = fs.writeSync;
      const {facts, rows} = fixture();
      let writes = 0;
      try {
        fs.writeSync = (fd, buffer, offset, length, position) =>
          ++writes === 1 ? original(fd, buffer, offset, Math.min(length, 7), position) : 0;
        assert.throws(() => writeFileIndex(facts, rows, 2, directory, () => {}), /progress/);
        assert.equal(writes, 2);
        preserved();
      } finally { fs.writeSync = original; }
    }));

  test('Diagnostics and incomplete roots never become rich indexes',
    () => withDirectory(directory => {
      for (const mutate of [
        facts => { facts.complete = false; },
        facts => { facts.status = 'partial'; },
        facts => { facts.diagnostics = [{code: 2307, message: 'Missing module'}]; },
      ]) {
        const facts = makeFacts();
        mutate(facts);
        assert.throws(() => writeFileIndex(facts, fromRecords([]), 0, directory, () => {}));
        assert.equal(fs.existsSync(path.join(directory, 'facts.jsonl')), false);
      }
    }));
} finally {
  fs.rmdirSync(temporary);
}
console.log(`file-index: ${passed} PASS`);
