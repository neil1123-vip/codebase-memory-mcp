// @vitest-environment jsdom
import { act } from 'react';
import { createRoot } from 'react-dom/client';
import { expect, it, vi } from 'vitest';
import { COLUMNS, fileExists } from '../provider/cypher';
import { FakeRpc, rowsText } from '../test-support/rpc-recordings';
import GalaxyNavigator, { choicesFromSearchHits, FOCUS_GALAXY_SEARCH } from './GalaxyNavigator';
import type { GraphNode } from './types';

it('finds entry points and attaches the exact selected graph node', async () => {
    (globalThis as unknown as Record<string, unknown>).IS_REACT_ACT_ENVIRONMENT = true;
    const host = document.createElement('div'); document.body.appendChild(host);
    const root = createRoot(host);
    const entry: GraphNode = { id: 7, name: 'main', label: 'Function', status: 'entry', file_path: 'src/main.c', x: 0, y: 0, z: 0, size: 1, color: '#fff' };
    const ordinary: GraphNode = { ...entry, id: 8, name: 'helper', status: 'normal' };
    const select = vi.fn();
    try {
        await act(async () => root.render(<GalaxyNavigator nodes={[entry, ordinary]} onSelect={select} />));
        expect(host.querySelectorAll('button')).toHaveLength(2);
        await act(async () => [...host.querySelectorAll<HTMLButtonElement>('button')].find(button => button.querySelector('strong')?.textContent === 'main')!.click());
        expect(select).toHaveBeenCalledWith(entry);
        await act(async () => window.dispatchEvent(new Event('cbm:focus-galaxy-search')));
        expect(host.querySelector('details')?.open).toBe(true);
        expect(document.activeElement).toBe(host.querySelector('input'));
    } finally { await act(async () => root.unmount()); host.remove(); }
});

it('derives distinct selectable file/folder clusters from server hits outside the layout', () => {
    const choices = choicesFromSearchHits([
        { name: 'load', qualified_name: 'p.unloaded.load', file_path: 'services/db/load.ts', label: 'Function' },
        { name: 'save', qualified_name: 'p.unloaded.save', file_path: 'services/db/load.ts', label: 'Function' },
    ]);
    expect(choices.filter(choice => choice.kind === 'File')).toHaveLength(1);
    expect(choices.find(choice => choice.key === 'services/db/')?.scope)
        .toEqual({ kind: 'folder', path: 'services/db', name: 'services/db/' });
    expect(choices.find(choice => choice.key === 'services/db/load.ts')?.scope)
        .toEqual({ kind: 'file', path: 'services/db/load.ts', name: 'services/db/load.ts' });
    expect(choices.filter(choice => choice.scope.kind === 'symbol')).toHaveLength(2);
});

it('embeds lookup directly in the Galaxy controls and dismisses results after selection or Escape', async () => {
    (globalThis as unknown as Record<string, unknown>).IS_REACT_ACT_ENVIRONMENT = true;
    const host = document.createElement('div'); document.body.appendChild(host);
    const root = createRoot(host), select = vi.fn();
    const node: GraphNode = { id: 1, name: 'start', label: 'Function', x: 0, y: 0, z: 0, size: 1, color: '#fff' };
    try {
        await act(async () => root.render(<GalaxyNavigator embedded nodes={[node]} onSelect={select} />));
        expect(host.querySelector('details')).toBeNull();
        expect(host.querySelector('[role="search"] input')).not.toBeNull();
        expect(host.querySelector('.atlas-galaxy-search-results')).toBeNull();
        await act(async () => window.dispatchEvent(new Event('cbm:focus-galaxy-search')));
        expect(host.querySelector('.atlas-galaxy-search-results')).not.toBeNull();
        await act(async () => host.querySelector<HTMLButtonElement>('button')!.click());
        expect(select).toHaveBeenCalledWith(node);
        expect(host.querySelector('.atlas-galaxy-search-results')).toBeNull();
        await act(async () => window.dispatchEvent(new Event('cbm:focus-galaxy-search')));
        await act(async () => host.querySelector('input')!.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })));
        expect(host.querySelector('.atlas-galaxy-search-results')).toBeNull();
        expect(document.activeElement).toBe(host.querySelector('input'));
    } finally { await act(async () => root.unmount()); host.remove(); }
});

async function withGraphSearch(fetchImpl: typeof globalThis.fetch, check: (ui: {
    host: HTMLDivElement;
    input: HTMLInputElement;
    type: (value: string) => Promise<void>;
    select: ReturnType<typeof vi.fn>;
}) => Promise<void>) {
    (globalThis as unknown as Record<string, unknown>).IS_REACT_ACT_ENVIRONMENT = true;
    vi.useFakeTimers();
    const host = document.createElement('div');
    document.body.appendChild(host);
    const root = createRoot(host), select = vi.fn();
    try {
        await act(async () => root.render(<GalaxyNavigator embedded nodes={[]} project="sample"
            fetch={fetchImpl} onSelect={vi.fn()} onSelectScope={select} />));
        await act(async () => { window.dispatchEvent(new Event(FOCUS_GALAXY_SEARCH)); });
        const input = host.querySelector<HTMLInputElement>('input')!;
        const type = async (value: string) => {
            await act(async () => {
                Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!.call(input, value);
                input.dispatchEvent(new Event('input', { bubbles: true }));
            });
            await act(async () => vi.advanceTimersByTimeAsync(250));
        };
        await check({ host, input, type, select });
    } finally {
        await act(async () => root.unmount());
        host.remove();
        vi.useRealTimers();
    }
}

const fileRows = (...paths: string[]) => rowsText([...COLUMNS.fileExists],
    paths.map(path => [path.split('/').at(-1)!, path]));

it.each([
    { query: './remote\\match.go', path: 'remote\\match.go', misses: [] },
    { query: 'remote/match.go', path: 'remote/match.go', misses: [] },
    { query: 'remote\\match.go', path: 'remote/match.go', misses: ['remote\\match.go'] },
])('looks up and opens the unloaded index file for $query', async ({ query, path, misses }) => {
    const rpc = new FakeRpc([
        ...misses.map(miss => ({ tool: 'query_graph', when: ({ query }: Record<string, unknown>) => query === fileExists(miss), text: fileRows() })),
        { tool: 'query_graph', when: ({ query }) => query === fileExists(path), text: fileRows(path) },
    ]);
    await withGraphSearch(rpc.fetch, async ({ host, type, select }) => {
        await type(query);
        expect(rpc.calls.map(call => [call.tool, call.args.query])).toEqual(
            [...misses, path].map(path => ['query_graph', fileExists(path)]));
        const buttons = host.querySelectorAll('li button');
        expect(buttons).toHaveLength(1);
        expect(buttons[0].querySelector('strong')?.textContent).toBe(path);
        await act(async () => (buttons[0] as HTMLButtonElement).click());
        expect(select).toHaveBeenCalledExactlyOnceWith({ kind: 'file', path, name: path });
    });
});

it.each([false, true])('keeps symbol search usable if an exact file lookup has no result (error %s)', async fails => {
    const rpc = new FakeRpc([
        { tool: 'query_graph', ...(fails ? { toolError: 'query unavailable' } : { text: fileRows() }) },
        { tool: 'search_graph', recording: 'search' },
    ]);
    await withGraphSearch(rpc.fetch, async ({ host, type }) => {
        await type('remote\\match.go');
        expect(rpc.toolsCalled()).toEqual(fails ? ['query_graph', 'search_graph'] : ['query_graph', 'query_graph', 'search_graph']);
        expect([...host.querySelectorAll('li button strong')].map(name => name.textContent)).toContain('createUser');
        expect(host.querySelector('[role="status"]')?.textContent?.includes('Exact file lookup unavailable') ?? false).toBe(fails);
        await type('createUser');
        expect(rpc.toolsCalled().at(-1)).toBe('search_graph');
        expect(rpc.calls.slice(fails ? 2 : 3).map(call => call.tool)).toEqual(['search_graph']);
    });
});

it('does not query a fallback after Escape cancels a pending exact lookup', async () => {
    const rpc = new FakeRpc([{ tool: 'query_graph', text: fileRows() }]);
    let release: () => void = () => {};
    const fetchImpl = vi.fn<typeof globalThis.fetch>((input, init) => new Promise(resolve => {
        release = () => resolve(rpc.fetch(input, init));
    }));
    await withGraphSearch(fetchImpl, async ({ host, input, type }) => {
        await type('remote\\match.go');
        expect(fetchImpl).toHaveBeenCalledTimes(1);
        expect(fetchImpl.mock.calls[0][1]?.signal?.aborted).toBe(false);
        await act(async () => { input.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true })); });
        await act(async () => release());
        expect(fetchImpl.mock.calls[0][1]?.signal?.aborted).toBe(true);
        expect(fetchImpl).toHaveBeenCalledTimes(1);
        expect(rpc.toolsCalled()).toEqual(['query_graph']);
        expect(host.querySelector('.atlas-galaxy-search-results')).toBeNull();
    });
});
