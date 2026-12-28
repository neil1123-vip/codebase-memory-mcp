#!/usr/bin/env node
import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import {writeFileIndex} from './file-index.mjs';

const temporaryRoot = path.resolve(import.meta.dirname, '../../.tmp-ts-proof-writer');
fs.mkdirSync(temporaryRoot, {recursive: true});
const temporary = fs.mkdtempSync(path.join(temporaryRoot, 'proof-'));
const hash = value => crypto.createHash('sha256').update(value).digest('hex');
const emptyRows = {length: 0, read() { assert.fail('No type rows expected'); }};
let nextDirectory = 0, checks = 0;
const write = (facts, rawSites = 1, rows = emptyRows, compact = false, indexed = false,
  packages = false, implicitOffsets = false, base64urlDigests = false, indexedFileCoverage = false) => {
  const directory = path.join(temporary, String(nextDirectory++));
  return {index: writeFileIndex(facts, rows, rawSites, directory, () => { checks++; }, undefined,
    compact, indexed, packages, implicitOffsets, base64urlDigests, indexedFileCoverage), directory};
};
const writeWithIndexedCoverage = facts => write(facts, 1, emptyRows, false, false, false, false, false, true);
const readLedger = ({index, directory}, kind) => {
  const raw = fs.readFileSync(path.join(directory, index.ledger.file));
  assert.equal(raw.length, index.ledger.byte_length);
  assert.equal(hash(raw), index.ledger.sha256);
  const groups = ['types', 'symbols', 'sites'];
  const encoding = index.ledger.descriptor_encoding;
  assert([undefined, 'implicit_offset_v1', 'implicit_offset_base64url_v1'].includes(encoding));
  let next = 0;
  for (const prior of groups.slice(0, groups.indexOf(kind)))
    for (const descriptor of index.ledger[prior])
      next += index.ledger.descriptor_encoding ? descriptor[0] :
        Array.isArray(descriptor) ? descriptor[1] : descriptor.byte_length;
  return index.ledger[kind].map(descriptor => {
    const [offset, length, digest] = index.ledger.descriptor_encoding ? [next, ...descriptor] :
      Array.isArray(descriptor) ? descriptor : [descriptor.offset, descriptor.byte_length, descriptor.sha256];
    assert.equal(offset, next);
    next += length;
    const bytes = raw.subarray(offset, offset + length);
    const hex = hash(bytes);
    assert.equal(digest, encoding === 'implicit_offset_base64url_v1' ?
      Buffer.from(hex, 'hex').toString('base64url') : hex);
    return JSON.parse(bytes);
  });
};
const facts = () => ({
  profile: 'proof_index_v1', status: 'partial', complete: false,
  diagnostics: [{code: 2307, message: 'Unresolved import retained'}],
  cache: {hit: false, projects: [{id: 'ctx', hit: false}]},
  files: [{path: 'main.ts', sha256: 'a'.repeat(64)}, {path: 'api.ts', sha256: 'b'.repeat(64)}],
  context: {projects: [{id: 'ctx', analyzed_files: ['main.ts', 'api.ts']}]},
  symbols: [],
  sites: [{path: 'main.ts', sha256: 'a'.repeat(64), contexts: ['ctx'], start: 8, end: 16, target_symbol: 0,
    type: 0, signature: 0, receiver: 0, args: [], arguments: [], contextual_params: [],
    proof: {profile: 'proof_index_v1',
      target: {status: 'unavailable', reason: 'diagnostic_context', context: 'ctx', start: 8, end: 16},
      types: {status: 'unavailable', reason: 'diagnostic_context', context: 'ctx', start: 8, end: 16}}}],
  summary: {observed_calls: 257642},
  coverage: [
    {path: 'main.ts', sha256: 'a'.repeat(64), context: 'ctx', observed_calls: 257642,
      admitted_calls: 1,
      unavailable: {reason: 'diagnostic_context', context: 'ctx', start: 0, end: 100}},
    {path: 'api.ts', sha256: 'b'.repeat(64), context: 'ctx', observed_calls: 0,
      admitted_calls: 0,
      unavailable: {reason: 'diagnostic_context', context: 'ctx', start: 0, end: 50}},
  ],
});
const budgetFailure = error => error.status === 'budget_exceeded';
try {
  const input = facts(), ordinaryOutput = write(input);
  const {index} = ordinaryOutput;
  assert.equal(index.profile, 'proof_index_v1');
  assert.equal(index.complete, false);
  assert.equal(index.counts.observed_calls, 257642);
  assert.equal(index.counts.raw_sites, 1);
  assert.equal(index.coverage_encoding, undefined);
  assert.deepEqual(index.coverage, input.coverage);
  assert.deepEqual(index.diagnostics, input.diagnostics);
  assert.deepEqual(index.chunks.map(chunk => chunk.path), ['api.ts', 'main.ts']);
  assert.equal(readLedger(ordinaryOutput, 'sites')[0].proof.types.status, 'unavailable');

  const indexedCoverage = writeWithIndexedCoverage(input);
  const {coverage_encoding, ...restored} = indexedCoverage.index;
  assert.equal(coverage_encoding, 'indexed_file_v1');
  assert.deepEqual(restored.coverage, [
    [0, 'ctx', 257642, 1, 'diagnostic_context', 100],
    [1, 'ctx', 0, 0, 'diagnostic_context', 50],
  ]);
  restored.coverage = restored.coverage.map(([fileId, context, observed, admitted, reason, end]) => ({
    ...restored.files[fileId], context, observed_calls: observed, admitted_calls: admitted,
    unavailable: {reason, context, start: 0, end},
  }));
  assert.equal(JSON.stringify(restored), JSON.stringify(index));
  assert.deepEqual(fs.readFileSync(path.join(indexedCoverage.directory, 'facts.jsonl')),
    fs.readFileSync(path.join(ordinaryOutput.directory, 'facts.jsonl')));

  const crossFile = facts(), call = crossFile.sites[0];
  crossFile.diagnostics = [];
  crossFile.symbols.push({id: 1, kind: 'FunctionDeclaration', type: 2,
    declaration: {path: 'api.ts', sha256: 'b'.repeat(64), start: 0, end: 30,
      name_start: 9, name_end: 15, external: false, excluded: false}});
  call.target_symbol = 1;
  call.type = call.signature = 2;
  call.arguments = [1];
  call.proof.target.status = call.proof.types.status = 'available';
  call.proof.target.reason = call.proof.types.reason = 'checker';
  const records = [
    {domain: 'type', depth: 1, row: {id: 1, context: 'ctx', kind: 'primitive', name: 'number'}},
    {domain: 'signature', depth: 0,
      row: {id: 2, context: 'ctx', kind: 'function', params: [1], returns: [1]}},
  ];
  const rows = {length: records.length, read: id => records[id - 1]};
  const shared = write(crossFile, 1, rows);
  for (const chunk of shared.index.chunks) {
    assert.deepEqual(chunk.types, [1, 2]);
    assert.deepEqual(chunk.symbols, [1]);
  }
  assert.deepEqual(readLedger(shared, 'types'), records);

  call.proof.browser = {callback_span: [6, 18], evaluate_span: [4, 20],
    html: {path: 'page.html', sha256: 'c'.repeat(64), script_tag_span: [2, 6]},
    scripts: [{path: 'page.js', sha256: 'd'.repeat(64)}]};
  const encoded = write(crossFile, 1, rows, true, true);
  assert.equal(encoded.index.ledger.site_encoding, 'indexed_proof_v1');
  assert.deepEqual(write(crossFile, 1, rows, true, true, false, true).index, encoded.index);
  assert.deepEqual(encoded.index.chunks, shared.index.chunks);
  assert.deepEqual(readLedger(encoded, 'types'), records);
  assert.deepEqual(readLedger(encoded, 'symbols'), crossFile.symbols);
  const [packed] = readLedger(encoded, 'sites');
  const {path: sitePath, sha256, proof: {profile, target, types, browser}, ...siteRow} = call;
  assert.deepEqual(packed, [0, siteRow, {browser,
    target: {status: target.status, reason: target.reason},
    types: {status: types.status, reason: types.reason}}]);
  assert.deepEqual(encoded.index.files[packed[0]], {path: sitePath, sha256});

  const packaged = structuredClone(crossFile);
  packaged.packages = [{id: 'target'}, {id: 'caller'}];
  const packagedCall = packaged.sites[0];
  packagedCall.package_id = 'caller';
  packagedCall.target_package = 'target';
  for (const target of ['target', '', undefined]) {
    if (target === undefined) delete packagedCall.target_package;
    else packagedCall.target_package = target;
    const output = write(packaged, 1, rows, true, true, true);
    assert.equal(output.index.ledger.site_encoding, 'indexed_proof_v2');
    assert.equal(output.index.ledger.descriptor_encoding, undefined);
    const implicit = write(packaged, 1, rows, true, true, true, true);
    assert.equal(implicit.index.ledger.descriptor_encoding, 'implicit_offset_v1');
    const base64url = write(packaged, 1, rows, true, true, true, true, true);
    assert.equal(base64url.index.ledger.descriptor_encoding, 'implicit_offset_base64url_v1');
    assert.deepEqual(write(packaged, 1, rows, true, true, true, false, true).index, output.index);
    assert.deepEqual(base64url.index.chunks, implicit.index.chunks);
    assert.deepEqual(fs.readFileSync(path.join(base64url.directory, 'facts.jsonl')),
      fs.readFileSync(path.join(implicit.directory, 'facts.jsonl')));
    assert.deepEqual(implicit.index.chunks, output.index.chunks);
    assert.deepEqual(fs.readFileSync(path.join(implicit.directory, 'facts.jsonl')),
      fs.readFileSync(path.join(output.directory, 'facts.jsonl')));
    for (const kind of ['types', 'symbols', 'sites']) {
      assert.deepEqual(implicit.index.ledger[kind], output.index.ledger[kind].map(row => row.slice(1)));
      assert.deepEqual(readLedger(implicit, kind), readLedger(output, kind));
      assert.deepEqual(readLedger(base64url, kind), readLedger(implicit, kind));
    }
    assert.deepEqual(output.index.chunks, encoded.index.chunks);
    assert.deepEqual(readLedger(output, 'types'), readLedger(encoded, 'types'));
    assert.deepEqual(readLedger(output, 'symbols'), readLedger(encoded, 'symbols'));
    const expected = {...packed[1], package_id: 1};
    if (target !== undefined) expected.target_package = target ? 0 : '';
    assert.deepEqual(readLedger(output, 'sites'), [[packed[0], expected, packed[2]]]);
    assert.equal(packagedCall.package_id, 'caller');
    assert.equal(packagedCall.target_package, target);
  }
  packagedCall.target_package = 'missing';
  assert.throws(() => write(packaged, 1, rows, true, true, true), /unknown package/);

  crossFile.context.projects.push({id: 'ctx2', analyzed_files: ['main.ts', 'api.ts']});
  crossFile.coverage.push(...crossFile.coverage.map(row => ({...row, context: 'ctx2',
    observed_calls: 0, admitted_calls: 0, unavailable: {...row.unavailable, context: 'ctx2'}})));
  call.contexts.push('ctx2');
  types.context = 'ctx2';
  crossFile.files.reverse();
  const multi = write(crossFile, 1, rows, true, true);
  const [[fileId, multiRow, multiProof]] = readLedger(multi, 'sites');
  assert.equal(fileId, 1);
  assert.deepEqual(multiProof, {browser,
    target: {status: target.status, reason: target.reason, context: 'ctx'},
    types: {status: types.status, reason: types.reason, context: 'ctx2'}});
  for (const proof of [multiProof.target, multiProof.types])
    Object.assign(proof, {start: multiRow.start, end: multiRow.end});
  assert.deepEqual({...multiRow, ...multi.index.files[fileId], proof: {profile, ...multiProof}}, call);

  for (const [compact, indexed] of [[true, false], [false, true]]) {
    const ordinary = write(crossFile, 1, rows, compact, indexed, true, true);
    assert.equal(ordinary.index.ledger.descriptor_encoding, undefined);
    assert.equal(ordinary.index.ledger.site_encoding, undefined);
    assert.equal(Array.isArray(ordinary.index.ledger.sites[0]), compact);
    assert.deepEqual(readLedger(ordinary, 'sites'), [call]);
  }
  const mismatch = facts();
  mismatch.sites[0].sha256 = 'b'.repeat(64);
  assert.throws(() => write(mismatch, 1, emptyRows, true, true), /Proof site source differs/);

  const expanded = facts(), [repeated] = expanded.sites;
  // Each restored row adds 4 KiB by the decoder's estimate, including UTF-8 path bytes.
  const limit = 32 * 1024 * 1024 / 4096;
  const longPath = '界'.repeat(1298) + 'a.ts';
  repeated.path = expanded.files[0].path = expanded.coverage[0].path = longPath;
  expanded.context.projects[0].analyzed_files[0] = longPath;
  expanded.sites = Array(limit).fill(repeated);
  expanded.coverage[0].admitted_calls = limit;
  assert.equal(write(expanded, limit, emptyRows, true, true).index.counts.sites, limit);
  expanded.sites.push(repeated);
  expanded.coverage[0].admitted_calls++;
  const expandedDirectory = path.join(temporary, String(nextDirectory));
  assert.throws(() => write(expanded, limit + 1, emptyRows, true, true), error =>
    budgetFailure(error) && error.outputByteLimit && /reconstructed proof byte budget/.test(error.message));
  assert.equal(fs.existsSync(path.join(expandedDirectory, 'facts.jsonl')), false);

  for (const mutate of [
    value => { value.coverage[0].sha256 = value.files[1].sha256; },
    value => { value.coverage[0].unavailable.start = 1; },
    value => { value.coverage[0].observed_calls--; },
    value => { value.coverage[0].admitted_calls = 0; },
    value => { value.coverage.pop(); },
    value => { value.coverage.push(value.coverage[0]); },
    value => { value.cache.hit = true; },
    value => { value.cache.projects[0].hit = true; },
    value => { value.sites[0].proof.target.context = 'outside'; },
    value => { value.sites[0].proof.types.end++; },
    value => { value.sites[0].receiver = 1; },
  ]) {
    const invalid = facts();
    mutate(invalid);
    assert.throws(() => write(invalid));
    assert.throws(() => writeWithIndexedCoverage(invalid));
  }
  assert.throws(() => write(facts(), 100001), budgetFailure);
  assert.throws(() => write(facts(), 1, {length: 20001}), budgetFailure);
  const tooManySymbols = facts();
  tooManySymbols.symbols = Array(20001).fill({});
  assert.throws(() => write(tooManySymbols), budgetFailure);

  const legacy = facts();
  delete legacy.profile;
  legacy.status = 'ok';
  legacy.complete = true;
  legacy.diagnostics = [];
  const legacyResult = write(legacy).index;
  assert.equal(legacyResult.profile, 'file_index_v1');
  assert.equal(legacyResult.counts.observed_calls, undefined);
  assert.deepEqual(writeWithIndexedCoverage(legacy).index, legacyResult);
  const negotiatedLegacy = write(legacy, 1, emptyRows, true, true);
  assert.equal(negotiatedLegacy.index.ledger.site_encoding, undefined);
  assert.deepEqual(readLedger(negotiatedLegacy, 'sites'), legacy.sites);
  assert.throws(() => write(legacy, 100001), budgetFailure);
  legacy.diagnostics.push({message: 'Must not admit diagnostics under v1'});
  assert.throws(() => write(legacy));
  legacy.diagnostics = [];
  legacy.complete = false;
  assert.throws(() => write(legacy));

  const oversized = facts();
  oversized.sites[0].padding = 'x'.repeat(32 * 1024 * 1024);
  const failedLedgerDirectory = path.join(temporary, String(nextDirectory));
  assert.throws(() => write(oversized), budgetFailure);
  assert.equal(fs.existsSync(path.join(failedLedgerDirectory, 'facts.jsonl')), false);
  const nearLimit = facts();
  nearLimit.summary.padding = '';
  const combinedBytes = index => Buffer.byteLength(JSON.stringify(index)) + 1 + index.ledger.byte_length;
  const byteLimit = 32 * 1024 * 1024;
  nearLimit.summary.padding = 'x'.repeat(byteLimit - combinedBytes(writeWithIndexedCoverage(nearLimit).index));
  const failedMetadataDirectory = path.join(temporary, String(nextDirectory));
  const combinedBudgetFailure = error => budgetFailure(error) && error.outputByteLimit &&
    /combined output byte budget/.test(error.message);
  assert.throws(() => write(nearLimit), combinedBudgetFailure);
  assert.equal(fs.existsSync(path.join(failedMetadataDirectory, 'facts.jsonl')), false);
  assert.equal(combinedBytes(writeWithIndexedCoverage(nearLimit).index), byteLimit);
  nearLimit.summary.padding += 'x';
  assert.throws(() => writeWithIndexedCoverage(nearLimit), combinedBudgetFailure);
  assert(checks > 0);
  console.log('proof-index writer: PASS');
} finally {
  const resolved = path.resolve(temporary);
  assert(resolved.startsWith(path.resolve(temporaryRoot) + path.sep));
  fs.rmSync(resolved, {recursive: true});
}
