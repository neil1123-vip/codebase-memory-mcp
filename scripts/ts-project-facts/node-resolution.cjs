const fs = require('node:fs');
const {createRequire, globalPaths, isBuiltin} = require('node:module');
const path = require('node:path');
const {isDeepStrictEqual} = require('node:util');

const MAX_RECORDS = 4096;
const MAX_BYTES = 2 * 1024 * 1024;
const MAX_PATH = 4096;
const MAX_LOOKUP_PATHS = 256;
const slash = name => name.replaceAll('\\', '/');
const allowedStartup = (options, args) => args.length === 0 &&
  (options === null || options === '' || /^--max-old-space-size=[1-9][0-9]*$/.test(options));

function runtime() {
  return {node: process.version, platform: process.platform, arch: process.arch,
    executable: slash(fs.realpathSync.native(process.execPath)), cwd: slash(process.cwd()),
    exec_argv: [...process.execArgv], node_options: process.env.NODE_OPTIONS ?? '',
    node_path: process.env.NODE_PATH ?? null, global_paths: globalPaths.map(slash)};
}

function validPath(name) {
  return typeof name === 'string' && name.length < MAX_PATH &&
    !name.includes('\0') && path.isAbsolute(name) && !name.includes('\\');
}

function lockedPlaywrightRequest(issuer, request) {
  if (request === 'playwright-core/lib/utilsBundle') return issuer.endsWith('.cjs');
  if (issuer.endsWith('/node_modules/playwright-core/index.js'))
    return request === './lib/bootstrap' || request === './lib/coreBundle';
  return issuer.endsWith('/node_modules/playwright-core/lib/coreBundle.js') && request === './utilsBundle';
}

function validInput(issuer, request, method) {
  return validPath(issuer) && typeof request === 'string' && request.length < MAX_PATH &&
    !isBuiltin(request) && (method === 'paths' || method === 'resolve') &&
    (/^(?:@[\w.-]+\/)?[\w-][\w.-]*$/.test(request) ||
     (method === 'resolve' && (/^\.\.?\/(?:[\w.-]+\/)*[\w.-]+\.cjs$/.test(request) ||
       lockedPlaywrightRequest(issuer, request))));
}

function resolution(resolve, request, method) {
  try {
    const result = method === 'paths' ? resolve.paths(request) : resolve(request);
    return {value: Array.isArray(result) ? result.map(slash) : slash(result), native: result};
  } catch (error) {
    return {value: {error: error.code ?? null}, error};
  }
}

function validResult(value, method) {
  if (value && typeof value === 'object' && !Array.isArray(value))
    return method === 'resolve' && value.error === 'MODULE_NOT_FOUND';
  return method === 'resolve' ? validPath(value) : Array.isArray(value) &&
    value.length <= MAX_LOOKUP_PATHS && value.every(validPath);
}

function begin() {
  const identity = runtime();
  let complete = allowedStartup(identity.node_options, identity.exec_argv);
  let bytes = Buffer.byteLength(JSON.stringify(identity)) + 128;
  const observations = new Map();
  const record = (resolve, source, request, method) => {
    const actual = resolution(resolve, request, method);
    const issuer = slash(source);
    if (complete && validInput(issuer, request, method) && validResult(actual.value, method)) {
      const key = JSON.stringify([issuer, request, method]);
      const row = {issuer, request, method, outcome: actual.value};
      if (observations.has(key)) {
        complete = isDeepStrictEqual(observations.get(key), row);
      } else {
        bytes += Buffer.byteLength(JSON.stringify(row)) + 1;
        complete = observations.size < MAX_RECORDS && bytes <= MAX_BYTES;
        if (complete) observations.set(key, row);
      }
    } else {
      complete = false;
    }
    if (actual.error) throw actual.error;
    return actual.native;
  };
  return {record, isComplete: () => complete, checkpoint() {
    const previous = {complete, bytes, size: observations.size};
    return () => {
      complete = previous.complete;
      bytes = previous.bytes;
      let index = 0;
      for (const key of observations.keys()) if (index++ >= previous.size) observations.delete(key);
    };
  }, evidence() {
    // Preserve call order so a replay observes the same Node resolver cache order.
    return complete ? {version: 1, runtime: identity, observations: [...observations.values()]} : null;
  }};
}

function verify(evidence) {
  const identity = runtime();
  if (!allowedStartup(identity.node_options, identity.exec_argv) ||
      !evidence || evidence.version !== 1 || !isDeepStrictEqual(evidence.runtime, identity) ||
      !Array.isArray(evidence.observations) || evidence.observations.length > MAX_RECORDS)
    return 'resolver identity or evidence changed';
  const observed = new Set();
  for (const row of evidence.observations) {
    if (!row || !validInput(row.issuer, row.request, row.method) ||
        !validResult(row.outcome, row.method)) return 'invalid resolver observation';
    const key = JSON.stringify([row.issuer, row.request, row.method]);
    if (observed.has(key)) return 'duplicate resolver observation';
    observed.add(key);
    const actual = resolution(createRequire(row.issuer).resolve, row.request, row.method).value;
    if (!isDeepStrictEqual(actual, row.outcome)) return 'resolver observation changed';
  }
  return '';
}

function parseStdin() {
  const input = Buffer.allocUnsafe(MAX_BYTES + 1);
  let length = 0;
  while (length < input.length) {
    const bytes = fs.readSync(0, input, length, input.length - length, null);
    if (bytes === 0) return JSON.parse(input.subarray(0, length).toString('utf8'));
    length += bytes;
  }
  throw new Error('resolver evidence exceeds byte budget');
}

if (require.main === module) {
  let reason;
  try { reason = verify(parseStdin()); }
  catch { reason = 'unreadable resolver evidence'; }
  process.stdout.write(JSON.stringify({current: reason === '', reason}) + '\n');
  process.exitCode = reason ? 1 : 0;
}

module.exports = {begin, allowedStartup};
