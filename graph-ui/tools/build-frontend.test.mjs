import { execFileSync, execSync } from 'node:child_process';
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { expect, it, vi } from 'vitest';

vi.mock('node:child_process', () => ({ execFileSync: vi.fn(), execSync: vi.fn() }));

function put(file, contents) {
    mkdirSync(dirname(file), { recursive: true });
    writeFileSync(file, contents);
}

it('only repeats the frontend steps invalidated by changed inputs or outputs', async () => {
    const cwd = process.cwd();
    const root = mkdtempSync(join(tmpdir(), 'cbm-frontend-'));
    const ui = join(root, 'graph-ui');
    mkdirSync(ui);
    let porcelain = '';
    execFileSync.mockImplementation((_git, args) => {
        expect(args).toEqual(['status', '--porcelain']);
        if (porcelain === null) throw new Error('git unavailable');
        return porcelain;
    });
    execSync.mockImplementation((command, options) => {
        if (command === 'npm ci') {
            expect(options.env.PLAYWRIGHT_SKIP_BROWSER_DOWNLOAD).toBe('1');
            rmSync('node_modules', { recursive: true, force: true });
            put('node_modules/.package-lock.json', '{}');
            put('node_modules/typescript/lib/_tsc.js', 'compiler');
        } else {
            const source = readFileSync('src/app.ts', 'utf8');
            if (source === 'fail') throw new Error('failed build');
            put('dist/index.html', source);
            put('.vite/license-build.json', '{}');
        }
    });
    async function run(...commands) {
        vi.resetModules();
        execSync.mockClear();
        await import('./build-frontend.mjs');
        expect(execSync.mock.calls.map(([command]) => command)).toEqual(commands);
    }
    try {
        process.chdir(ui);
        vi.stubEnv('VITE_EXPERIMENTAL_AGENTS', 'false');
        put('package.json', '{}');
        put('package-lock.json', '{}');
        put('src/app.ts', 'first');
        await run('npm ci', 'npm run build');
        await run();
        put('../core.c', 'int changed;');
        porcelain = ' M core.c\n';
        await run('npm run build');
        put('../other.c', 'int also_changed;');
        porcelain += ' M other.c\n';
        put('node_modules/.vite/deps/chunk.js', 'dev cache');
        await run();
        rmSync('../other.c');
        rmSync('../core.c');
        porcelain = '';
        await run('npm run build');
        porcelain = null;
        await run('npm run build');
        await run('npm run build');
        porcelain = '';
        await run('npm run build');
        await run();
        rmSync('node_modules/typescript/lib/_tsc.js');
        await run('npm ci', 'npm run build');
        expect(readFileSync('node_modules/typescript/lib/_tsc.js', 'utf8')).toBe('compiler');
        put('src/app.ts', 'updated');
        await run('npm run build');
        rmSync('dist/index.html');
        await run('npm run build');
        put('dist/index.html', 'corrupt');
        await run('npm run build');
        expect(readFileSync('dist/index.html', 'utf8')).toBe('updated');
        vi.stubEnv('VITE_EXPERIMENTAL_AGENTS', 'true');
        await run('npm run build');
        put('package-lock.json', '{}\n');
        await run('npm ci', 'npm run build');
        rmSync('node_modules/.package-lock.json');
        await run('npm ci', 'npm run build');
        put('src/app.ts', 'fail');
        await expect(run()).rejects.toThrow('failed build');
        put('src/app.ts', 'updated');
        await run('npm run build');
        await run();
    } finally {
        process.chdir(cwd);
        vi.unstubAllEnvs();
        rmSync(root, { recursive: true, force: true });
    }
});
