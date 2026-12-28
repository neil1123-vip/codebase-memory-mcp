import { describe, expect, it, vi } from 'vitest';
import { EngineError } from '../provider/engine-errors';
import { RpcIntelligenceClient } from '../provider/rpc-client';
import { FakeRpc } from '../test-support/rpc-recordings';
import { loadFileSymbols } from './selected-code-context';
import { twinLocationOf } from './twin-target';

const row = (name: string, line: number, path = 'src/main.ts', qn = `app.${name}`) => ({
    'n.name': name, 'n.qualified_name': qn, 'n.file_path': path,
    'n.start_line': String(line), 'n.end_line': String(line + 40), 'n.is_test': 'false',
});
const graphClient = (queryRows: RpcIntelligenceClient['queryRows']) => ({ queryRows, getFileOutline: vi.fn() });

const opaquePath = '@bytes:7372632fff2e7473';
const outline = (path: string) => ({
    file_path: path, cols: ['name', 'label', 'lines', 'qn'], has_more: true,
    rows: [
        ['method', 'Method', '18-28', 'app.method'],
        ['first', 'Function', '4-14', 'app.first'],
        ['duplicate', 'Function', '8-10', 'app.first'],
        ['missing', 'Function', '', 'app.missing'],
        ['inverted', 'Type', '13-12', 'app.inverted'],
    ],
});

describe('file symbol context', () => {
    it('queries fixed labels in parallel for the exact escaped file and project', async () => {
        const pending: ((value: Record<string, string>[]) => void)[] = [];
        const queryRows = vi.fn((_project: string, _query: string) => new Promise<Record<string, string>[]>((resolve) => pending.push(resolve)));
        const client = graphClient(queryRows);
        const result = loadFileSymbols(client, 'selected-project', 'src/user"s file.ts');
        expect(queryRows).toHaveBeenCalledTimes(5);
        expect(client.getFileOutline).not.toHaveBeenCalled();
        expect(queryRows.mock.calls.every((args) => args[0] === 'selected-project')).toBe(true);
        for (const [, query] of queryRows.mock.calls) {
            expect(query).toContain('n.file_path = "src/user\\"s file.ts"');
            expect(query).toContain('LIMIT 200');
        }
        pending.forEach((resolve) => resolve([]));
        await expect(result).resolves.toEqual({ symbols: [], message: '' });
    });

    it('sorts and deduplicates declaration targets without inventing full spans', async () => {
        const queryRows = vi.fn(async (_project: string, query: string) => query.includes('n:Function')
            ? [row('last', 90), row('first', 4)] : query.includes('n:Method') ? [row('first', 4), row('middle', 18)] : []);
        const result = await loadFileSymbols(graphClient(queryRows), 'preview', 'src/main.ts');
        expect(result.symbols.map((symbol) => symbol.name)).toEqual(['first', 'middle', 'last']);
        expect(result.symbols[0]).toMatchObject({ kind: 'function', projectName: 'preview',
            uri: 'file:///workspace/src/main.ts', range: { start: { line: 3, character: 0 } } });
        expect(result.symbols[0].range.end.line).toBe(4);
        expect(result.message).toBe('');
    });

    it('retains successful rows and distinguishes absent labels from failures', async () => {
        const queryRows = vi.fn(async (_project: string, query: string) => {
            if (query.includes('n:Function')) return [row('survives', 6)];
            if (query.includes('n:Interface')) throw new EngineError('query_graph', "Unknown node label 'Interface'");
            if (query.includes('n:Method')) throw new EngineError('query_graph', 'permission denied');
            return [];
        });
        const result = await loadFileSymbols(graphClient(queryRows), 'preview', 'src/main.ts');
        expect(result.symbols.map((symbol) => symbol.name)).toEqual(['survives']);
        expect(result.message).toContain('Partial results: queries failed for Method.');
        expect(result.message).toContain('Labels unavailable in this index: Interface.');
    });

    it('throws when all requests fail instead of claiming that the file has no symbols', async () => {
        const queryRows = vi.fn(async () => { throw new Error('connection lost'); });
        await expect(loadFileSymbols(graphClient(queryRows), 'preview', 'src/main.ts')).rejects.toThrow('Could not load file symbols');
    });

    it('reports both a query ceiling and a combined display ceiling', async () => {
        const queryRows = vi.fn(async (_project: string, query: string) => query.includes('n:Function')
            ? Array.from({ length: 200 }, (_, index) => row(`function${index}`, index + 1))
            : query.includes('n:Class') ? [row('extra', 250)] : []);
        const result = await loadFileSymbols(graphClient(queryRows), 'preview', 'src/main.ts');
        expect(result.symbols).toHaveLength(200);
        expect(result.message).toContain('Function reached the 200-row query limit');
        expect(result.message).toContain('Showing the first 200 returned symbols');
    });

    it('omits rows from a different file and unknown declaration positions with an explicit warning', async () => {
        const queryRows = vi.fn(async (_project: string, query: string) => query.includes('n:Function')
            ? [row('valid', 2), row('other', 3, 'src/other.ts'), row('missing', 0)] : []);
        const result = await loadFileSymbols(graphClient(queryRows), 'preview', 'src/main.ts');
        expect(result.symbols.map((symbol) => symbol.name)).toEqual(['valid']);
        expect(result.message).toContain('2 results without a valid declaration');
    });

    it('rejects missing project identity before making requests', async () => {
        const queryRows = vi.fn();
        await expect(loadFileSymbols(graphClient(queryRows), '', 'src/main.ts')).rejects.toThrow('Select a project');
        expect(queryRows).not.toHaveBeenCalled();
    });

    it.each([opaquePath, '@utf8:' + opaquePath, 'src/test\n\u0001.ts'])('opens symbols for the exact path %j', async path => {
        const rpc = new FakeRpc([{ tool: 'get_file_outline', json: outline(path) }]);
        const result = await loadFileSymbols(new RpcIntelligenceClient({ fetch: rpc.fetch }), 'preview', path);
        expect(rpc.calls).toEqual([{ tool: 'get_file_outline', args: {
            project: 'preview', file_path: path, path_encoding: 'output', format: 'json', limit: 200,
            labels: ['Function', 'Method', 'Class', 'Interface', 'Type'],
        } }]);
        expect(result.symbols.map(symbol => symbol.name)).toEqual(['first', 'method']);
        expect(twinLocationOf(result.symbols[0])).toEqual({ path, line: 4 });
        expect(result.symbols[0].range.end.line).toBe(4);
        expect(result.message).toContain('More declarations are available');
        expect(result.message).toContain('2 results without a valid declaration');
    });

    it.each([
        { file_path: '@utf8:' + opaquePath }, { has_more: undefined }, { cols: ['label', 'name', 'lines', 'qn'] },
    ])('rejects a mismatched or malformed file outline %j', async patch => {
        const rpc = new FakeRpc([{ tool: 'get_file_outline', json: { ...outline(opaquePath), ...patch } }]);
        await expect(loadFileSymbols(new RpcIntelligenceClient({ fetch: rpc.fetch }), 'preview', opaquePath))
            .rejects.toThrow(/different indexed file|invalid columns, rows, or pagination/);
        expect(rpc.toolsCalled()).toEqual(['get_file_outline']);
    });
});
