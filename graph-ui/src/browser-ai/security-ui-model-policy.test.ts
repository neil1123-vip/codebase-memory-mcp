import { spawnSync } from 'node:child_process';
import { copyFileSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { describe, expect, it } from 'vitest';

const repository = fileURLToPath(new URL('../../../', import.meta.url));
// The source audit starts several shell tools, each with its own startup cost on Windows.
const auditTimeoutMs = process.platform === 'win32' ? 15_000 : 5_000;

/** Execute the real source guard with real native boundary files and one isolated UI fixture. */
function acceptsSource(path: string, content: string): boolean {
    const root = mkdtempSync(join(tmpdir(), 'cbm-ui-model-policy-'));
    const target = join(root, 'graph-ui/src', path);
    mkdirSync(dirname(target), { recursive: true });
    mkdirSync(join(root, 'scripts'), { recursive: true });
    mkdirSync(join(root, 'src/ui'), { recursive: true });
    writeFileSync(target, content);
    for (const file of ['scripts/security-ui.sh', 'src/ui/httpd.c', 'src/ui/http_server.c']) {
        copyFileSync(join(repository, file), join(root, file));
    }
    try {
        const result = spawnSync('bash', [join(root, 'scripts/security-ui.sh')], { encoding: 'utf8', timeout: auditTimeoutMs });
        if (result.error) throw result.error;
        const report = result.stdout.trimEnd();
        if (result.status === 0 && report.endsWith('=== UI security audit passed ===')) return true;
        if (result.status === 1 && report.endsWith('=== UI SECURITY AUDIT FAILED ===') &&
            report.includes(`BLOCKED: graph-ui/src/${path}:`)) return false;
        throw new Error(`UI security audit did not complete (${result.status}): ${result.stderr || report}`);
    } finally {
        rmSync(root, { recursive: true, force: true });
    }
}

describe('UI source audit for the pinned browser model', () => {
    it('accepts the actual model policy with its exact download and documentation locations', () => {
        const policy = readFileSync(new URL('./model-policy.ts', import.meta.url), 'utf8');
        expect(acceptsSource('browser-ai/model-policy.ts', policy)).toBe(true);
    }, auditTimeoutMs);
    it.each([
        ['security-download-origins.test.ts', 'const value = "https://unrelated.example.test/model";', true],
        ['ChatMarkdown.test.tsx', 'const value = "https://example.com/image.png";', true],
        ['ChatMarkdown.tsx', 'const value = "https://example.com/image.png";', false],
        ['other.test.ts', 'const value = "https://unrelated.example.test/model";', false],
        ['model-policy.ts', 'const value = "https://huggingface.co.attacker.test/model";', false],
        ['other.ts', 'const value = "https://huggingface.co/onnx-community/Qwen2.5-Coder-0.5B-Instruct";', false],
        ['index.html', '<script src="https://huggingface.co/runtime.js"></script>', false],
    ])('checks %s with the source audit', (path, content, allowed) => {
        expect(acceptsSource(`browser-ai/${path}`, content)).toBe(allowed);
    }, auditTimeoutMs);
});
