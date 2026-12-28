// Local Make builds run here from graph-ui. npm ci removes both stamps.
import { execFileSync, execSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { existsSync, readFileSync, readdirSync, rmSync, statSync, writeFileSync } from 'node:fs';
import { join, sep } from 'node:path';

const installStamp = 'node_modules/.cbm-install';
const buildStamp = 'node_modules/.cbm-build';
const proof = '.vite/license-build.json';
const readStamp = path => existsSync(path) ? readFileSync(path, 'utf8') : '';

// Include names and bytes so deletions and checkouts with older mtimes count.
function fingerprint(paths, settings) {
    const hash = createHash('sha256').update(JSON.stringify(settings));
    function add(path, entry = statSync(path, { throwIfNoEntry: false })) {
        if (!entry) return;
        if (entry.isDirectory()) {
            const children = readdirSync(path, { withFileTypes: true });
            for (const child of children.sort((a, b) => a.name.localeCompare(b.name))) {
                add(join(path, child.name), child);
            }
        } else {
            hash.update(JSON.stringify(path)).update(createHash('sha256').update(readFileSync(path)).digest());
        }
    }
    for (const path of paths) add(path);
    return hash.digest('hex');
}

const { env, platform, arch, version } = process;
const settings = pattern => Object.keys(env).filter(key => pattern.test(key)).sort().map(key => [key, env[key]]);
const dependencies = fingerprint(['package.json', 'package-lock.json', '.npmrc', 'stubs'],
    [platform, arch, version, env.NODE_ENV, settings(/^npm_config_/i)]);
const pkg = JSON.parse(readFileSync('package.json', 'utf8'));
function installed() {
    // Catch missing transitive files without hashing all package bytes or tracking Vite caches.
    const files = readdirSync('node_modules', { recursive: true, withFileTypes: true })
        .filter(entry => !entry.isDirectory())
        .map(entry => join(entry.parentPath, entry.name))
        .filter(path => !path.startsWith(`node_modules${sep}.`))
        .sort();
    return fingerprint(['node_modules/.package-lock.json',
        ...Object.keys({ ...pkg.dependencies, ...pkg.devDependencies }).map(name => `node_modules/${name}/package.json`),
        'node_modules/typescript/bin/tsc', 'node_modules/vite/bin/vite.js',
        ...['tsc', 'vite'].map(bin => `node_modules/.bin/${bin}${platform === 'win32' ? '.cmd' : ''}`),
    ], [dependencies, files]);
}

const reuse = existsSync(installStamp) && readStamp(installStamp) === installed();
if (!reuse) {
    rmSync(installStamp, { force: true });
    execSync('npm ci', { stdio: 'inherit', env: { ...env, PLAYWRIGHT_SKIP_BROWSER_DOWNLOAD: '1' } });
    writeFileSync(installStamp, installed());
} else {
    console.log('Reusing graph-ui/node_modules');
}

// Vite embeds the whole worktree's dirty state in the displayed version.
const git = platform === 'win32' ? 'C:/Program Files/Git/cmd/git.exe' : 'git';
let dirty = null;
try {
    dirty = execFileSync(git, ['status', '--porcelain'], {
        encoding: 'utf8',
        stdio: ['ignore', 'pipe', 'ignore'],
        env: { ...env, GIT_OPTIONAL_LOCKS: '0' },
    }).trim().length > 0;
} catch {
    // Vite may find Git on PATH even when this probe failed.
}
const inputs = dirty === null ? null : fingerprint(['src', 'public', 'agents/hooks/atlas-trace.py', 'index.html',
    'vite.config.ts', 'tools/license-build-inventory.ts', 'tsconfig.json', 'tsconfig.node.json',
    '.env', '.env.local', '.env.production', '.env.production.local'],
    [dependencies, settings(/^VITE_/), dirty]);
const build = () => fingerprint(['dist', proof], inputs);

if (inputs && reuse && readStamp(buildStamp) === build()) {
    console.log('Reusing graph-ui/dist');
} else {
    rmSync(buildStamp, { force: true });
    execSync('npm run build', { stdio: 'inherit' });
    if (!existsSync('dist/index.html') || !existsSync(proof)) throw new Error('Incomplete frontend build');
    if (inputs) writeFileSync(buildStamp, build());
}
