import assert from 'node:assert/strict';
import { mkdir, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { test } from 'node:test';
import { resolveEvalBinary } from '../../tools/lib/eval-binary.mjs';

test('eval uses the current checkout build and preserves the standalone clone layout', async (t) => {
    const parent = await mkdtemp(join(tmpdir(), 'cbm-eval-layout-'));
    t.after(() => rm(parent, { recursive: true, force: true }));
    const frontend = join(parent, 'graph-ui');
    const nestedBinary = join(frontend, 'cbm', 'build', 'c', 'codebase-memory-mcp');
    const integratedBinary = join(parent, 'build', 'c', 'codebase-memory-mcp');
    await mkdir(dirname(nestedBinary), { recursive: true });
    await writeFile(nestedBinary, '', { mode: 0o700 });
    assert.equal(await resolveEvalBinary(frontend), nestedBinary);

    await writeFile(join(parent, 'Makefile.cbm'), '');
    await assert.rejects(resolveEvalBinary(frontend), (error) => error.message.includes(integratedBinary));

    await mkdir(dirname(integratedBinary), { recursive: true });
    await writeFile(integratedBinary, '', { mode: 0o700 });
    assert.equal(await resolveEvalBinary(frontend), integratedBinary);
});
