import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';

const MAX_BYTES = 32 * 1024 * 1024;
const hash = raw => crypto.createHash('sha256').update(raw).digest('hex');
const budget = message => {
  throw Object.assign(new Error(message), {status: 'budget_exceeded'});
};
const byteBudget = message => {
  throw Object.assign(new Error(message), {status: 'budget_exceeded', outputByteLimit: true});
};
const scalarTypes = ['underlying', 'elem', 'key', 'receiver'];
const arrayTypes = ['params', 'returns', 'args', 'embeds', 'signatures', 'type_params'];

function proofCoverage(facts, rawSiteCount) {
  assert.equal(facts.status, 'partial');
  assert.equal(facts.complete, false);
  assert(Array.isArray(facts.diagnostics));
  assert.equal(facts.cache.hit, false);
  assert((facts.cache.projects || []).every(project => project.hit === false));
  const files = new Map(facts.files.map(file => [file.path, file]));
  const expected = new Set();
  for (const project of facts.context.projects)
    for (const path of project.analyzed_files) expected.add(JSON.stringify([path, project.id]));
  assert(Array.isArray(facts.coverage));
  let observed = 0, admitted = 0;
  for (const row of facts.coverage) {
    const file = files.get(row.path), unavailable = row.unavailable;
    assert(file && file.sha256 === row.sha256, 'Proof coverage source differs');
    assert(expected.delete(JSON.stringify([row.path, row.context])),
      'Proof coverage is duplicated or outside its context');
    assert(Number.isSafeInteger(row.observed_calls) && row.observed_calls >= 0 &&
      Number.isSafeInteger(row.admitted_calls) && row.admitted_calls >= 0 &&
      row.admitted_calls <= row.observed_calls, 'Invalid proof coverage counts');
    assert(unavailable && ['diagnostic_context', 'proof_not_demanded'].includes(unavailable.reason) &&
      unavailable.context === row.context && unavailable.start === 0 &&
      Number.isSafeInteger(unavailable.end) && unavailable.end >= 0,
    'Invalid proof coverage unavailable range');
    observed += row.observed_calls;
    admitted += row.admitted_calls;
    assert(Number.isSafeInteger(observed) && Number.isSafeInteger(admitted),
      'Proof coverage count overflow');
  }
  assert.equal(expected.size, 0, 'Proof coverage is incomplete');
  assert.equal(admitted, rawSiteCount, 'Proof coverage admitted count differs');
  assert.equal(observed, facts.summary.observed_calls, 'Proof coverage observed count differs');
  for (const site of facts.sites) {
    assert.equal(site.proof?.profile, 'proof_index_v1');
    for (const field of ['target', 'types']) {
      const proof = site.proof[field];
      assert(proof && ['available', 'unavailable'].includes(proof.status) &&
        typeof proof.reason === 'string' && proof.reason.length &&
        site.contexts.includes(proof.context) &&
        proof.start === site.start && proof.end === site.end,
      'Invalid site proof');
    }
    if (site.proof.types.status === 'unavailable')
      assert(!site.type && !site.signature && !site.receiver &&
        !site.args.length && !site.arguments.length && !site.contextual_params.length,
      'Unavailable site types carry evidence');
  }
  return observed;
}

const indexProof = ({start, end, context, ...proof}, contexts) => {
  if (contexts.length !== 1 || contexts[0] !== context) proof.context = context;
  return proof;
};

function indexedProofSite(site, fileId, packPackage) {
  const {path, sha256, proof: siteProof, ...row} = site;
  if (packPackage) {
    row.package_id = packPackage(row.package_id);
    if (row.target_package !== undefined && row.target_package !== '') row.target_package = packPackage(row.target_package);
  }
  const {profile, target, types, ...extraProof} = siteProof;
  return [fileId, row, {...extraProof, target: indexProof(target, row.contexts), types: indexProof(types, row.contexts)}];
}

export function indexedProofSiteBytes(site, fileLimit, packageLimit, symbol) {
  // Include the row, line ending, 32 MiB-bounded descriptor and its chunk reference.
  const reserved = 96;
  return Buffer.byteLength(JSON.stringify(indexedProofSite(site, fileLimit, () => packageLimit))) + reserved +
    (symbol ? Buffer.byteLength(JSON.stringify(symbol)) + reserved : 0);
}

export function writeFileIndex(facts, rows, rawSiteCount, directory, check, reservedFd,
  compactLedgerDescriptors = false, indexedProofRows = false, indexedPackageIds = false,
  implicitLedgerOffsets = false, base64urlLedgerDigests = false, indexedFileCoverage = false) {
  const proof = facts.profile === 'proof_index_v1';
  const compact = proof && compactLedgerDescriptors;
  const indexed = compact && indexedProofRows;
  const packCoverage = proof && indexedFileCoverage;
  const packPackages = indexed && indexedPackageIds;
  const implicitOffsets = packPackages && implicitLedgerOffsets;
  const base64urlDigests = implicitOffsets && base64urlLedgerDigests;
  if (rows.length > 20000 || facts.symbols.length > 20000 ||
      rawSiteCount > 100000 || facts.sites.length > rawSiteCount)
    budget('File index cumulative fact budget exceeded');
  assert(Number.isSafeInteger(rawSiteCount) && rawSiteCount >= 0);
  assert(Number.isSafeInteger(rows.length) && rows.length >= 0);
  let observed;
  if (proof) observed = proofCoverage(facts, rawSiteCount);
  else {
    assert.equal(facts.status, 'ok');
    assert.equal(facts.complete, true);
    assert.equal(facts.diagnostics.length, 0);
  }
  fs.mkdirSync(directory, {recursive: true});
  const file = path.join(directory, 'facts.jsonl');
  let fd = reservedFd, owned = false, bytes = 0, written = 0, buffered = 0;
  let expansionBytes = 0;
  const pendingBytes = Buffer.allocUnsafe(64 * 1024);
  const digest = crypto.createHash('sha256');
  const descriptors = {types: [], symbols: [], sites: []};
  const typeReferences = [], ownedTypes = new Map(), ownedSymbols = new Map();
  const typeDeclarations = [], nominalSymbols = new Map();
  const fileSites = new Map(facts.files.map(file => [file.path, []]));
  const fileIds = indexed || packCoverage ? new Map(facts.files.map((file, index) => [file.path, index])) : undefined;
  const packageIds = packPackages ? new Map(facts.packages.map(({id}, index) => [id, index])) : undefined;
  const declarationKey = declaration => declaration ? JSON.stringify([
    declaration.path, declaration.sha256, declaration.start, declaration.end,
    declaration.name_start, declaration.name_end, declaration.external, declaration.excluded,
  ]) : undefined;
  const addOwned = (map, declaration, id) => {
    if (!declaration || declaration.external || declaration.excluded) return;
    assert(fileSites.has(declaration.path), 'Owned declaration is outside discovery');
    if (!map.has(declaration.path)) map.set(declaration.path, []);
    map.get(declaration.path).push(id);
  };
  const refs = values => {
    const result = new Set();
    for (const id of values) {
      assert(Number.isSafeInteger(id) && id >= 0 && id <= rows.length,
        'Invalid file index type reference');
      if (id) result.add(id);
    }
    return [...result];
  };
  const references = row => refs([
    ...scalarTypes.map(key => row[key] || 0),
    ...arrayTypes.flatMap(key => row[key] || []),
    ...['fields', 'methods'].flatMap(key => (row[key] || []).map(member => member.type || 0)),
  ]);
  const writeBytes = (buffer, length) => {
    for (let offset = 0; offset < length;) {
      check();
      const count = fs.writeSync(fd, buffer, offset, length - offset, written);
      if (!count) throw new Error('File index write made no progress');
      offset += count;
      written += count;
    }
  };
  const flush = () => {
    writeBytes(pendingBytes, buffered);
    buffered = 0;
  };
  const append = (kind, value) => {
    check();
    const raw = Buffer.from(JSON.stringify(value) + '\n');
    if (bytes + raw.length > MAX_BYTES) byteBudget('File index ledger byte budget exceeded');
    const sha256 = base64urlDigests ? crypto.createHash('sha256').update(raw).digest('base64url') : hash(raw);
    const descriptor = implicitOffsets ? [raw.length, sha256] :
      compact ? [bytes, raw.length, sha256] :
      {offset: bytes, byte_length: raw.length, sha256};
    if (buffered + raw.length > pendingBytes.length) flush();
    if (raw.length > pendingBytes.length) writeBytes(raw, raw.length);
    else {
      raw.copy(pendingBytes, buffered);
      buffered += raw.length;
    }
    digest.update(raw);
    bytes += raw.length;
    descriptors[kind].push(descriptor);
  };
  try {
    if (fd === undefined) {
      fd = fs.openSync(file, 'wx+');
      owned = true;
    }
    assert.equal(fs.fstatSync(fd).size, 0, 'File index destination must be empty');
    for (let id = 1; id <= rows.length; id++) {
      const record = rows.read(id);
      assert.equal(record.row.id, id);
      assert(record.domain === 'type' || record.domain === 'signature');
      assert(Number.isInteger(record.depth) && record.depth >= 0 && record.depth <= 10);
      append('types', record);
      typeReferences.push(references(record.row));
      typeDeclarations.push(declarationKey(record.row.declaration));
      addOwned(ownedTypes, record.row.declaration, id);
    }
    for (const [index, symbol] of facts.symbols.entries()) {
      assert.equal(symbol.id, index + 1);
      refs([symbol.type || 0, symbol.declared_type || 0, symbol.receiver || 0]);
      append('symbols', symbol);
      addOwned(ownedSymbols, symbol.declaration, symbol.id);
      if (['ClassDeclaration', 'InterfaceDeclaration', 'TypeAliasDeclaration'].includes(symbol.kind)) {
        const key = declarationKey(symbol.declaration);
        if (key) {
          if (!nominalSymbols.has(key)) nominalSymbols.set(key, []);
          nominalSymbols.get(key).push(symbol.id);
        }
      }
    }
    for (const [index, site] of facts.sites.entries()) {
      assert(fileSites.has(site.path), 'File index site is outside discovery');
      fileSites.get(site.path).push(index + 1);
      if (!indexed) {
        append('sites', site);
        continue;
      }
      const {path: sitePath, sha256, contexts} = site;
      const fileId = fileIds.get(sitePath);
      assert.equal(sha256, facts.files[fileId].sha256, 'Proof site source differs');
      // Match the native decoder's budget for the file identity and restored proof fields.
      expansionBytes += Buffer.byteLength(sitePath) + Buffer.byteLength(sha256) + 128;
      if (contexts.length === 1) expansionBytes += 2 * Buffer.byteLength(contexts[0]);
      const row = indexedProofSite(site, fileId, packPackages ? id => {
        assert(packageIds.has(id), 'Proof site references an unknown package');
        expansionBytes += Buffer.byteLength(id);
        return packageIds.get(id);
      } : undefined);
      if (expansionBytes > MAX_BYTES) byteBudget('File index reconstructed proof byte budget exceeded');
      append('sites', row);
    }
    const chunks = [...facts.files].sort((a, b) =>
      Buffer.compare(Buffer.from(a.path), Buffer.from(b.path))).map(file => {
      check();
      const typeIds = new Set(), symbolIds = new Set(), pending = [...ownedTypes.get(file.path) || []];
      const addSymbol = id => {
        assert(Number.isInteger(id) && id >= 0 && id <= facts.symbols.length,
          'Invalid file index target symbol');
        if (!id || symbolIds.has(id)) return;
        symbolIds.add(id);
        const symbol = facts.symbols[id - 1];
        pending.push(...refs([symbol.type || 0, symbol.declared_type || 0, symbol.receiver || 0]));
      };
      for (const id of ownedSymbols.get(file.path) || []) addSymbol(id);
      for (const id of fileSites.get(file.path)) {
        const site = facts.sites[id - 1];
        addSymbol(site.target_symbol || 0);
        pending.push(...refs([site.receiver || 0, site.type || 0, site.signature || 0,
          ...site.args || [], ...site.arguments || [],
          ...(site.contextual_params || []).flatMap(callback =>
            [callback.type || 0, ...callback.parameters.map(parameter => parameter.type || 0)])]));
      }
      while (pending.length) {
        check();
        const id = pending.pop();
        if (typeIds.has(id)) continue;
        typeIds.add(id);
        pending.push(...typeReferences[id - 1]);
        for (const symbol of nominalSymbols.get(typeDeclarations[id - 1]) || [])
          addSymbol(symbol);
      }
      return {path: file.path, contexts: facts.context.projects.filter(project =>
        project.analyzed_files.includes(file.path)).map(project => project.id),
      types: [...typeIds].sort((a, b) => a - b), symbols: [...symbolIds].sort((a, b) => a - b),
      sites: fileSites.get(file.path)};
    });
    const output = {...facts, schema: 3, kind: 'typescript_chunk_index', language: 'typescript',
      profile: proof ? 'proof_index_v1' : 'file_index_v1', types: [], symbols: [], sites: [],
      counts: {types: rows.length, symbols: facts.symbols.length, raw_sites: rawSiteCount,
        sites: facts.sites.length, ...(proof ? {observed_calls: observed} : {})},
      ledger: {file: 'facts.jsonl', byte_length: bytes, sha256: digest.digest('hex'), ...descriptors,
        ...(indexed ? {site_encoding: packPackages ? 'indexed_proof_v2' : 'indexed_proof_v1'} : {}),
        ...(implicitOffsets ? {descriptor_encoding: base64urlDigests ?
          'implicit_offset_base64url_v1' : 'implicit_offset_v1'} : {})},
      chunks};
    if (packCoverage) {
      output.coverage_encoding = 'indexed_file_v1';
      output.coverage = facts.coverage.map(row => [fileIds.get(row.path), row.context,
        row.observed_calls, row.admitted_calls, row.unavailable.reason, row.unavailable.end]);
    }
    // The CLI emits a trailing LF on stdout.
    if (bytes + Buffer.byteLength(JSON.stringify(output)) + 1 > MAX_BYTES)
      byteBudget('File index combined output byte budget exceeded');
    flush();
    assert.equal(fs.fstatSync(fd).size, bytes, 'File index ledger length changed');
    check();
    return output;
  } catch (error) {
    if (owned) {
      fs.closeSync(fd);
      fd = undefined;
      fs.unlinkSync(file);
    } else if (error.outputByteLimit && fd !== undefined) {
      fs.ftruncateSync(fd, 0);
    }
    throw error;
  } finally {
    if (owned && fd !== undefined) fs.closeSync(fd);
  }
}
