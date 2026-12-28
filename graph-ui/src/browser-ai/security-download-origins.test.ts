import { spawnSync } from 'node:child_process';
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { describe, expect, it } from 'vitest';

const guard = fileURLToPath(new URL('../../../scripts/security-strings.sh', import.meta.url));

/** Exercise the production binary guard with a binary-data fixture, not a text-file exemption. */
function acceptsBinaryUrl(url: string): boolean {
    const directory = mkdtempSync(join(tmpdir(), 'cbm-model-origin-'));
    const fixture = join(directory, 'fixture.bin');
    writeFileSync(fixture, Buffer.concat([Buffer.from([0, 1, 2, 3, 255, 254, 253, 252]), Buffer.from(url), Buffer.from([0, 0, 255, 255])]));
    try {
        const result = spawnSync('bash', [guard, fixture], { encoding: 'utf8' });
        if (result.error) throw result.error;
        const report = result.stdout.trimEnd();
        if (result.status === 0 && report.endsWith('=== Binary string audit passed ===')) return true;
        if (result.status === 1 && report.endsWith('=== BINARY STRING AUDIT FAILED ===') &&
            report.includes(`BLOCKED: Unauthorized URL in binary: ${url}`)) return false;
        throw new Error(`Binary string audit did not complete (${result.status}): ${result.stderr || report}`);
    } finally {
        rmSync(directory, { recursive: true, force: true });
    }
}

describe('binary audit for the explicit model download origins', () => {
    it.each([
        ['https://huggingface.co', true],
        ['https://us.aws.cdn.hf.co;', true],
        ['https://huggingface.co/onnx-community/Qwen2.5-Coder-0.5B-Instruct', true],
        ['https://huggingface.co.attacker.test/model', false],
        ['https://us.aws.cdn.hf.co.attacker.test/model', false],
        ['https://unrelated.example.test/model', false],
    ])('checks %s with the binary audit', (url, allowed) => {
        expect(acceptsBinaryUrl(url)).toBe(allowed);
    });
});
