// @vitest-environment jsdom
import { act } from 'react';
import { createRoot, type Root } from 'react-dom/client';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import BehaviorSourceEvidence from './BehaviorSourceEvidence';
import { callToolJson } from '../provider/rpc-transport';
import type { SystemSymbol } from './system-architecture-source';
vi.mock('../provider/rpc-transport', () => ({ callToolJson: vi.fn() }));
const symbol: SystemSymbol = { id: 1, name: 'start', qualified_name: 'sample.start', label: 'Function', component_id: 'api', file_path: 'src/api.ts', start_line: 10 };
const snippet = { qualified_name: 'sample.start', file_path: '/repo/src/api.ts', source_mode: 'full', source: 'start()\nnext()\n', start_line: 10, end_line: 11 };
const bytePath = '@bytes:7372632fff2e7473';
const indexedSnippet = { ...snippet, indexed_path: bytePath, qualified_name: '@bytes:73616d706c652eff',
    label: 'Module', start_line: 2, source: 'before()\n'.repeat(8) + snippet.source };
let container: HTMLDivElement, root: Root;
beforeEach(() => { (globalThis as unknown as Record<string, unknown>).IS_REACT_ACT_ENVIRONMENT = true; vi.clearAllMocks(); container = document.createElement('div'); document.body.append(container); root = createRoot(container); });
afterEach(async () => { await act(async () => root.unmount()); container.remove(); });
async function render(project = 'sample', active = true, filePath = symbol.file_path) {
    await act(async () => root.render(<BehaviorSourceEvidence project={project} generation="g1"
        symbol={{ ...symbol, file_path: filePath }} active={active} onNavigate={vi.fn()} />));
}
describe('behavior source evidence', () => {
    it('requests bounded JSON source and highlights only a verified line', async () => {
        vi.mocked(callToolJson).mockResolvedValue(snippet); await render();
        expect(callToolJson).toHaveBeenCalledWith('get_code_snippet', expect.objectContaining({ format: 'json', source_mode: 'full', max_lines: 32 }), expect.objectContaining({ signal: expect.any(AbortSignal) }));
        expect(container.querySelector('[data-selected="true"]')?.textContent).toContain('start()');
    });
    it('keeps the returned Linux path distinct from the nested path', async () => {
        vi.mocked(callToolJson).mockResolvedValue({ ...snippet, file_path: '/repo/src\\api.ts' });
        await render('sample', true, './src\\api.ts');
        expect(container.querySelector('[data-selected="true"]')?.textContent).toContain('start()');
        await render();
        expect(container.querySelector('pre')).toBeNull();
        expect(container.textContent).toContain('The returned source does not match');
    });
    it.each([bytePath, '@utf8:' + bytePath])('requests the exact indexed path %j for encoded source', async indexedPath => {
        vi.mocked(callToolJson).mockResolvedValue({ ...indexedSnippet, indexed_path: indexedPath });
        await render('sample', true, indexedPath);
        expect(callToolJson).toHaveBeenCalledExactlyOnceWith('get_code_snippet', {
            project: 'sample', indexed_path: indexedPath, format: 'json', source_mode: 'full',
            start_line: 2, max_lines: 32,
        }, { signal: expect.any(AbortSignal) });
        expect(container.querySelector('[data-selected="true"]')?.textContent).toContain('start()');
    });
    it.each([
        { indexed_path: '@utf8:' + bytePath }, { qualified_name: '' }, { start_line: 3 },
    ])('rejects indexed source with a changed identity or first line %j', async reply => {
        vi.mocked(callToolJson).mockResolvedValue({ ...indexedSnippet, ...reply });
        await render('sample', true, bytePath);
        expect(container.querySelector('pre')).toBeNull();
        expect(container.textContent).toMatch(/different indexed file|requested line range/);
    });
    it('rejects source identity/range mismatches instead of attaching it to the selected call', async () => {
        vi.mocked(callToolJson).mockResolvedValue({ ...snippet, qualified_name: 'other.start' }); await render();
        expect(container.querySelector('pre')).toBeNull(); expect(container.textContent).toContain('Source identity changed');
        vi.mocked(callToolJson).mockResolvedValue({ ...snippet, end_line: 15 }); await render('another');
        expect(container.querySelector('pre')).toBeNull(); expect(container.textContent).toContain('Source line range could not be verified');
    });
    it('aborts and ignores a source reply after the project changes', async () => {
        let finish!: (value: unknown) => void;
        vi.mocked(callToolJson).mockImplementationOnce(() => new Promise(resolve => { finish = resolve; })).mockResolvedValue({ ...snippet, source: 'new()\nnext()' });
        await render(); const signal = vi.mocked(callToolJson).mock.calls[0][2]?.signal;
        await render('other'); expect(signal?.aborted).toBe(true);
        await act(async () => finish(snippet)); expect(container.textContent).toContain('new()'); expect(container.textContent).not.toContain('start()');
    });
    it('does not request source for an inactive workspace', async () => { await render('sample', false); expect(callToolJson).not.toHaveBeenCalled(); });
});
