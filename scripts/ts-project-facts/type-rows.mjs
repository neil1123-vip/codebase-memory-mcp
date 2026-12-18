import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';

export const typeRowsDirectory = () =>
  path.join(os.tmpdir(), `cbm-ts-types-${crypto.randomUUID()}`);

export function removeTypeRowsDirectory(directory) {
  for (const remove of [
    () => fs.unlinkSync(path.join(directory, 'rows.jsonl')),
    () => fs.rmdirSync(directory),
  ]) {
    try { remove(); }
    catch (error) { if (error.code !== 'ENOENT') throw error; }
  }
}

export function createTypeRows(slots, check, directory = typeRowsDirectory()) {
  fs.mkdirSync(directory);
  let fd;
  const close = () => {
    try {
      if (fd !== undefined) {
        fs.closeSync(fd);
        fd = undefined;
      }
    } finally {
      removeTypeRowsDirectory(directory);
    }
  };
  try { fd = fs.openSync(path.join(directory, 'rows.jsonl'), 'wx+'); }
  catch (error) { close(); throw error; }
  const latest = new Map(), active = new Map();
  let bytes = 0, frozen = false;
  const hash = raw => crypto.createHash('sha256').update(raw).digest('hex');
  const pin = (id, row, domain) => {
    assert(!frozen, 'Type rows are frozen');
    assert.equal(slots[id - 1], row);
    const entry = active.get(id) || {row, pins: 0, domain: domain || 'type'};
    assert.equal(entry.row, row);
    assert(!domain || domain === entry.domain, 'Type identity domain changed');
    assert(entry.domain === 'type' || entry.domain === 'signature');
    entry.pins++;
    active.set(id, entry);
    return row;
  };
  const readRecord = id => {
    check();
    const record = latest.get(id);
    assert(record, 'Missing latest type row');
    const raw = Buffer.alloc(record.length);
    for (let offset = 0; offset < raw.length;) {
      check();
      const count = fs.readSync(fd, raw, offset, raw.length - offset, record.offset + offset);
      if (!count) throw new Error('Latest type row is truncated');
      offset += count;
    }
    if (hash(raw) !== record.sha256) throw new Error('Latest type row changed');
    const value = JSON.parse(raw.toString('utf8'));
    assert.equal(value.row.id, id);
    assert.equal(value.depth, record.depth);
    assert.equal(value.domain, record.domain);
    return value;
  };
  return {
    pin,
    read(id) {
      assert(!active.has(id), 'Type encoders must finish before reading rows');
      return readRecord(id).row;
    },
    acquire(id) {
      assert(!frozen, 'Type rows are frozen');
      if (active.has(id)) return pin(id, slots[id - 1]);
      assert.equal(slots[id - 1], null);
      const record = readRecord(id);
      slots[id - 1] = record.row;
      return pin(id, slots[id - 1], record.domain);
    },
    complete(id, depth) {
      assert(!frozen, 'Type rows are frozen');
      const entry = active.get(id);
      assert(entry && entry.pins > 0 && entry.row === slots[id - 1]);
      assert(Number.isInteger(depth) && depth >= 0 && depth <= 10);
      // A recursive shallower demand can still be updating this same row.
      if (--entry.pins) return;
      const previous = latest.get(id);
      assert(!previous || depth < previous.depth, 'Type revision must improve minimum depth');
      assert(!previous || previous.domain === entry.domain, 'Type identity domain changed');
      check();
      const raw = Buffer.from(JSON.stringify({domain: entry.domain, depth, row: entry.row}) + '\n');
      if (bytes + raw.length > 32 * 1024 * 1024)
        throw Object.assign(new Error('Type revision byte budget exceeded'),
          {status: 'budget_exceeded'});
      for (let offset = 0; offset < raw.length;) {
        check();
        const count = fs.writeSync(fd, raw, offset, raw.length - offset, bytes + offset);
        if (!count) throw new Error('Type row write made no progress');
        offset += count;
      }
      latest.set(id, {offset: bytes, length: raw.length, depth, domain: entry.domain,
        sha256: hash(raw)});
      bytes += raw.length;
      slots[id - 1] = null;
      active.delete(id);
    },
    restore(start) {
      assert(!frozen, 'Type rows are frozen');
      assert.equal(active.size, 0, 'Type encoders must finish before restoring rows');
      assert.equal(latest.size, slots.length - start);
      for (let index = start; index < slots.length; index++) {
        assert.equal(slots[index], null);
        slots[index] = readRecord(index + 1).row;
      }
      latest.clear();
    },
    freeze() {
      assert.equal(active.size, 0, 'Type encoders must finish before freezing rows');
      assert.equal(latest.size, slots.length, 'Every allocated identity needs a latest row');
      assert(slots.every(row => row === null), 'Frozen rows must remain off the resident array');
      frozen = true;
      return Object.freeze({length: slots.length, read: readRecord});
    },
    close,
  };
}
