#!/usr/bin/env node
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import {createTypeRows, removeTypeRowsDirectory, typeRowsDirectory} from './type-rows.mjs';

const temporary = path.resolve(import.meta.dirname, '../..',
  `.tmp-type-rows-test-${crypto.randomUUID()}`);
fs.mkdirSync(temporary);
let passed = 0;
const test = (name, action) => {
  try { action(); passed++; }
  catch (error) { error.message = `${name}: ${error.message}`; throw error; }
};
const withRows = (action, slots = [], check = () => {}) => {
  const directory = path.join(temporary, path.basename(typeRowsDirectory()));
  const rows = createTypeRows(slots, check, directory);
  try { action({rows, slots, directory, file: path.join(directory, 'rows.jsonl')}); }
  finally {
    rows.close();
    rows.close();
    assert.equal(fs.existsSync(directory), false, 'Closing must remove the private directory');
  }
};
const patch = (name, replacement, action) => {
  const original = fs[name];
  fs[name] = replacement(original);
  try { return action(); }
  finally { fs[name] = original; }
};
const append = (rows, slots, row, depth) => {
  assert.equal(row.id, slots.length + 1);
  slots.push(row);
  rows.pin(row.id, row);
  rows.complete(row.id, depth);
};

try {
  test('Private directory allocation and cleanup', () => {
    const first = typeRowsDirectory(), second = typeRowsDirectory();
    assert(path.isAbsolute(first));
    assert.notEqual(first, second);
    assert.equal(fs.existsSync(first), false);
    removeTypeRowsDirectory(first);
    removeTypeRowsDirectory(first);
    const directory = path.join(temporary, path.basename(first));
    const foreign = path.join(directory, 'keep.txt');
    fs.mkdirSync(directory);
    try {
      fs.writeFileSync(path.join(directory, 'rows.jsonl'), 'owned');
      fs.writeFileSync(foreign, 'preserve');
      assert.throws(() => removeTypeRowsDirectory(directory),
        error => error.code === 'ENOTEMPTY' || error.code === 'EEXIST');
      assert.equal(fs.readFileSync(foreign, 'utf8'), 'preserve');
      assert.equal(fs.existsSync(path.join(directory, 'rows.jsonl')), false);
    } finally {
      fs.unlinkSync(foreign);
      removeTypeRowsDirectory(directory);
    }
  });

  test('Active reentry publishes only after the last pin', () => withRows(({rows, slots, file}) => {
    const row = {id: 1, context: 'first', kind: 'object', fields: []};
    slots.push(row);
    assert.throws(() => rows.pin(1, {...row}));
    assert.equal(rows.pin(1, row), row);
    assert.equal(rows.acquire(1), row);
    rows.complete(1, 5);
    assert.equal(slots[0], row);
    assert.equal(fs.statSync(file).size, 0);
    assert.throws(() => rows.restore(0), /finish/);
    row.fields.push({name: 'self', type: 1});
    rows.complete(1, 4);
    assert.equal(slots[0], null);
    assert(fs.statSync(file).size > 0);
    rows.restore(0);
    assert.deepEqual(slots, [row]);
  }));

  test('A shallower revision reloads and preserves the latest row', () => withRows(({rows, slots}) => {
    const row = {id: 1, context: 'first', kind: 'object', fields_omitted: 1};
    append(rows, slots, row, 6);
    const restored = rows.acquire(1);
    assert.notEqual(restored, row);
    assert.deepEqual(restored, row);
    delete restored.fields_omitted;
    restored.fields = [{name: 'value', type: 0}];
    rows.complete(1, 2);
    assert.equal(slots[0], null);
    rows.restore(0);
    assert.deepEqual(slots[0], {id: 1, context: 'first', kind: 'object',
      fields: [{name: 'value', type: 0}]});
  }));

  test('Equal-depth revisions are rejected before another write', () => withRows(({rows, slots, file}) => {
    append(rows, slots, {id: 1, kind: 'primitive', name: 'string'}, 2);
    const bytes = fs.statSync(file).size;
    rows.acquire(1);
    assert.throws(() => rows.complete(1, 2), /improve/);
    assert.equal(fs.statSync(file).size, bytes);
  }));

  test('Restore keeps cached and previous Program rows resident', () => {
    const previous = {id: 1, context: 'previous', kind: 'primitive', name: 'number'};
    const cached = {id: 2, context: 'cached', kind: 'array', elem: 1};
    withRows(({rows, slots}) => {
      append(rows, slots, {id: 3, context: 'current', kind: 'object', args: [2]}, 0);
      rows.restore(2);
      const current = slots[2];
      assert.equal(slots[0], previous);
      assert.equal(slots[1], cached);
      assert.deepEqual(current, {id: 3, context: 'current', kind: 'object', args: [2]});
      append(rows, slots, {id: 4, context: 'next', kind: 'tuple', args: [1, 3]}, 0);
      rows.restore(3);
      assert.equal(slots[0], previous);
      assert.equal(slots[1], cached);
      assert.equal(slots[2], current);
      assert.deepEqual(slots[3], {id: 4, context: 'next', kind: 'tuple', args: [1, 3]});
    }, [previous, cached]);
  });

  test('Historical byte limit survives restore', () => withRows(({rows, slots, file}) => {
    const name = 'x'.repeat(17 * 1024 * 1024);
    append(rows, slots, {id: 1, kind: 'object', name}, 0);
    const bytes = fs.statSync(file).size;
    rows.restore(0);
    assert.equal(slots[0].name, name);
    assert.throws(() => append(rows, slots, {id: 2, kind: 'object', name}, 0),
      {status: 'budget_exceeded'});
    assert.equal(fs.statSync(file).size, bytes, 'Over-budget rows must not be written');
  }));

  test('Truncated latest rows fail closed', () => withRows(({rows, slots, file}) => {
    append(rows, slots, {id: 1, kind: 'primitive', name: 'original'}, 1);
    fs.truncateSync(file, fs.statSync(file).size - 1);
    assert.throws(() => rows.acquire(1), /truncated/);
    assert.equal(slots[0], null);
  }));

  test('Same-length valid JSON damage is detected by its hash', () => withRows(({rows, slots, file}) => {
    append(rows, slots, {id: 1, kind: 'primitive', name: 'original'}, 1);
    const raw = fs.readFileSync(file), offset = raw.indexOf('original');
    assert(offset >= 0);
    raw[offset] = 'O'.charCodeAt(0);
    JSON.parse(raw.toString('utf8'));
    fs.writeFileSync(file, raw);
    assert.throws(() => rows.acquire(1), /changed/);
    assert.equal(slots[0], null);
  }));

  test('Short reads and writes finish without losing bytes', () => {
    let writes = 0, reads = 0, checks = 0;
    withRows(({rows, slots}) => {
      const row = {id: 1, context: 'short-io', kind: 'object', fields: [{name: 'self', type: 1}]};
      patch('writeSync', original => (fd, buffer, offset, length, position) => {
        writes++;
        return original(fd, buffer, offset, Math.min(length, 7), position);
      }, () => append(rows, slots, row, 0));
      patch('readSync', original => (fd, buffer, offset, length, position) => {
        reads++;
        return original(fd, buffer, offset, Math.min(length, 5), position);
      }, () => rows.restore(0));
      assert(writes > 1 && reads > 1);
      assert(checks >= writes + reads, 'Each I/O attempt must check the analysis budget');
      assert.deepEqual(slots[0], row);
    }, [], () => { checks++; });
  });

  test('A zero-progress write cleans its partial file', () => withRows(({rows, slots, file}) => {
    let attempts = 0;
    patch('writeSync', original => (fd, buffer, offset, length, position) =>
      ++attempts === 1 ? original(fd, buffer, offset, Math.min(length, 7), position) : 0,
    () => assert.throws(() => append(rows, slots, {id: 1, kind: 'object'}, 0), /progress/));
    assert.equal(attempts, 2);
    assert.equal(fs.statSync(file).size, 7);
  }));

  test('A zero-progress read is rejected and cleaned', () => withRows(({rows, slots}) => {
    append(rows, slots, {id: 1, kind: 'object'}, 0);
    let attempts = 0;
    patch('readSync', original => (fd, buffer, offset, length, position) =>
      ++attempts === 1 ? original(fd, buffer, offset, Math.min(length, 7), position) : 0,
    () => assert.throws(() => rows.acquire(1), /truncated/));
    assert.equal(attempts, 2);
    assert.equal(slots[0], null);
  }));

  test('Budget callback failure stops before any write and cleans up', () => {
    const failure = Object.assign(new Error('Test budget exhausted'), {status: 'budget_exceeded'});
    let stop = false, writes = 0;
    withRows(({rows, slots, file}) => {
      stop = true;
      patch('writeSync', original => (...args) => { writes++; return original(...args); },
        () => assert.throws(() => append(rows, slots, {id: 1, kind: 'object'}, 0),
          error => error === failure));
      assert.equal(writes, 0);
      assert.equal(fs.statSync(file).size, 0);
    }, [], () => { if (stop) throw failure; });
  });
} finally {
  fs.rmdirSync(temporary);
}
console.log(`type-rows: ${passed} PASS`);
