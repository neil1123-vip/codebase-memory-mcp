/*
 * Der Ladeweg des Readers: Name ableiten, gegen den Graphen halten, Quelltext
 * holen, Kappung benennen.
 *
 * Die Antworten unten haben die Form, die der gebaute Server am 2026-08-28
 * wirklich geliefert hat: die kompakte Zeilenform fuer query_graph (Zahlen
 * gequotet), und fuer get_code_snippet ein JSON-Objekt, das bei einer zu langen
 * Datei `source_clipped` und `clipped_at_lines` mitschickt. Der Lauf geht durch
 * rpc-transport und rpc-client hindurch; ersetzt ist nur die Leitung.
 */
import { describe, expect, it } from 'vitest';
import { observeErrors } from '../provider/error-observer';
import type { ErrorReport } from '../provider/error-observer';
import { RpcIntelligenceClient } from '../provider/rpc-client';
import { FakeRpc, queryContains, rowsText } from '../test-support/rpc-recordings';
import type { Route } from '../test-support/rpc-recordings';
import { FileNotReadableError, loadFileDocument, truncationNoteFor } from './file-source';

const PROJECT = 'probe-small';
const MODULE_COLUMNS = ['n.qualified_name', 'n.start_line', 'n.end_line'];
const FILE_COLUMNS = ['n.qualified_name'];

function clientFor(routes: Route[]): { client: RpcIntelligenceClient; rpc: FakeRpc } {
    const rpc = new FakeRpc(routes);
    return { client: new RpcIntelligenceClient({ fetch: rpc.fetch }), rpc };
}

function moduleRoute(qualifiedName: string, endLine: number): Route {
    return {
        tool: 'query_graph',
        when: queryContains('MATCH (n:Module)'),
        text: rowsText(MODULE_COLUMNS, [[qualifiedName, '"1"', `"${endLine}"`]]),
    };
}

const noModuleRoute: Route = {
    tool: 'query_graph',
    when: queryContains('MATCH (n:Module)'),
    text: rowsText(MODULE_COLUMNS, []),
};

const legacyIndexedRoute: Route = {
    tool: 'get_code_snippet',
    when: (args) => typeof args['indexed_path'] === 'string',
    toolError: 'qualified_name is required',
};

function snippetRoute(json: Record<string, unknown>): Route {
    return { tool: 'get_code_snippet', json };
}

describe('loadFileDocument', () => {

    it('laedt ueber den Modul-Knoten und meldet die Ableitung als bestaetigt', async () => {
        const { client, rpc } = clientFor([
            moduleRoute('probe-small.src.services.userService', 43),
            snippetRoute({
                name: 'src/services/userService.ts',
                qualified_name: 'probe-small.src.services.userService',
                label: 'Module',
                start_line: 1,
                end_line: 43,
                source: 'export function createUser() {}\n',
            }),
        ]);

        const doc = await loadFileDocument(client, PROJECT, 'src/services/userService.ts');

        expect(doc.qualifiedName).toBe('probe-small.src.services.userService');
        expect(doc.derivedQualifiedName).toBe('probe-small.src.services.userService');
        expect(doc.qnSource).toBe('derived');
        expect(doc.source).toContain('createUser');
        expect(doc.truncated).toBe(false);
        expect(doc.truncationNote).toBe('');
        expect(doc.fileLastLine).toBe(43);
        // Der Quelltext kommt ueber get_code_snippet und ueber nichts sonst.
        expect(rpc.toolsCalled()).toEqual(['query_graph', 'get_code_snippet']);
        expect(rpc.callsTo('get_code_snippet')[0]?.args['qualified_name'])
            .toBe('probe-small.src.services.userService');
    });

    it('nimmt den Namen des Graphen, wenn er von der Ableitung abweicht', async () => {
        const { client, rpc } = clientFor([
            moduleRoute('probe-small.src.services.user_service', 43),
            snippetRoute({ start_line: 1, end_line: 43, source: 'x\n' }),
        ]);

        const doc = await loadFileDocument(client, PROJECT, 'src/services/userService.ts');

        expect(doc.qualifiedName).toBe('probe-small.src.services.user_service');
        expect(doc.derivedQualifiedName).toBe('probe-small.src.services.userService');
        expect(doc.qnSource).toBe('graph-module');
        expect(rpc.callsTo('get_code_snippet')[0]?.args['qualified_name'])
            .toBe('probe-small.src.services.user_service');
    });

    it('faellt auf den File-Knoten zurueck, wenn es keinen Modul-Knoten gibt', async () => {
        const { client, rpc } = clientFor([
            noModuleRoute,
            {
                tool: 'query_graph',
                when: queryContains('MATCH (n:File)'),
                text: rowsText(FILE_COLUMNS, [['probe-small.src.services.userService.ts.__file__']]),
            },
            snippetRoute({ start_line: 1, end_line: 43, source: 'x\n' }),
        ]);

        const doc = await loadFileDocument(client, PROJECT, 'src/services/userService.ts');

        expect(doc.qualifiedName).toBe('probe-small.src.services.userService.ts.__file__');
        expect(rpc.callsTo('get_code_snippet')[0]?.args['qualified_name'])
            .toBe('probe-small.src.services.userService.ts.__file__');
        // Der Rueckfallweg bringt keine Spanne mit, also ist die Dateilaenge
        // unbekannt und wird nicht erfunden.
        expect(doc.fileLastLine).toBeUndefined();
        expect(doc.qnSource).toBe('graph-file');
    });

    it('opens distinct files when a POSIX filename contains a literal backslash', async () => {
        const literalPath = 'a\\b.go';
        const literalQn = 'probe-small./a\\b.go.__file__';
        const slashQn = 'probe-small.a.b.go.__file__';
        const { client, rpc } = clientFor([
            legacyIndexedRoute,
            noModuleRoute,
            {
                tool: 'query_graph',
                when: queryContains('n.file_path = "a\\\\b.go"'),
                text: rowsText(FILE_COLUMNS, [[JSON.stringify(literalQn)]]),
            },
            {
                tool: 'query_graph',
                when: queryContains('n.file_path = "a/b.go"'),
                text: rowsText(FILE_COLUMNS, [[slashQn]]),
            },
            { tool: 'query_graph', when: queryContains('MATCH (n:File)'), text: rowsText(FILE_COLUMNS, []) },
            {
                tool: 'get_code_snippet',
                when: (args) => args['qualified_name'] === literalQn,
                json: { source: 'package literal\n' },
            },
            {
                tool: 'get_code_snippet',
                when: (args) => args['qualified_name'] === slashQn,
                json: { source: 'package nested\n' },
            },
        ]);

        await expect(loadFileDocument(client, PROJECT, literalPath, 'indexed')).resolves.toMatchObject({
            path: literalPath, qualifiedName: literalQn, qnSource: 'graph-file', source: 'package literal\n',
        });
        expect(rpc.toolsCalled()).toEqual(['get_code_snippet', 'query_graph', 'query_graph', 'get_code_snippet']);
        await expect(loadFileDocument(client, PROJECT, './' + literalPath)).resolves.toMatchObject({
            path: literalPath, qualifiedName: literalQn, source: 'package literal\n',
        });
        await expect(loadFileDocument(client, PROJECT, 'a/b.go')).resolves.toMatchObject({
            path: 'a/b.go', qualifiedName: slashQn, source: 'package nested\n',
        });
    });

    it('normalizes Windows separators after the exact path lookup misses', async () => {
        const { client, rpc } = clientFor([
            {
                ...moduleRoute('probe-small.src.main', 3),
                when: queryContains('n.file_path = "src/main.ts"'),
            },
            noModuleRoute,
            { tool: 'query_graph', when: queryContains('MATCH (n:File)'), text: rowsText(FILE_COLUMNS, []) },
            snippetRoute({ start_line: 1, end_line: 3, source: 'export const main = true;\n' }),
        ]);

        await expect(loadFileDocument(client, PROJECT, 'src\\main.ts')).resolves.toMatchObject({
            path: 'src/main.ts', qualifiedName: 'probe-small.src.main', qnSource: 'derived',
        });
        expect(rpc.toolsCalled()).toEqual(['query_graph', 'query_graph', 'query_graph', 'get_code_snippet']);
    });

    it.each([
        ['a\\b.go', 'a/b.go'],
        ['src/a\\b.go', 'src/a/b.go'],
        [' a.go', 'a.go'],
    ])('does not fall back from the indexed path %j to %j', async (indexedPath, otherPath) => {
        const { client, rpc } = clientFor([
            legacyIndexedRoute,
            {
                ...moduleRoute('probe-small.other', 1),
                when: queryContains(`n.file_path = "${otherPath}"`),
            },
            noModuleRoute,
            { tool: 'query_graph', when: queryContains('MATCH (n:File)'), text: rowsText(FILE_COLUMNS, []) },
            snippetRoute({ source: 'package other\n' }),
        ]);

        await expect(loadFileDocument(client, PROJECT, indexedPath, 'indexed')).rejects.toMatchObject({
            name: 'FileNotReadableError', path: indexedPath,
        });
        expect(rpc.toolsCalled()).toEqual(['get_code_snippet', 'query_graph', 'query_graph']);
    });

    it('preserves control characters and quoted path bytes in the exact source request', async () => {
        const path = 'src/a\u0001\n\t"\\b\u007f.go';
        const qn = `probe-small.${path}.__file__`;
        const { client, rpc } = clientFor([snippetRoute({
            indexed_path: path, qualified_name: qn, label: 'File', start_line: 1, end_line: 2,
            source: 'package literal\n',
        })]);

        await expect(loadFileDocument(client, PROJECT, path, 'indexed')).resolves.toMatchObject({
            path, qualifiedName: qn, source: 'package literal\n',
        });
        expect(rpc.calls).toEqual([{ tool: 'get_code_snippet', args: {
            project: PROJECT, indexed_path: path, source_mode: 'full', format: 'json',
        } }]);
    });

    it.each(['a\u0001\n.go', '@bytes:612fff2e676f', '@utf8:@bytes:612fff2e676f'])('does not guess a symbol for an absent indexed path %j', async (path) => {
        const { client, rpc } = clientFor([
            { tool: 'get_code_snippet', toolError: 'indexed file not found' },
        ]);

        await expect(loadFileDocument(client, PROJECT, path, 'indexed')).rejects.toMatchObject({
            name: 'FileNotReadableError', path,
        });
        expect(rpc.toolsCalled()).toEqual(['get_code_snippet']);
    });

    it.each([
        { label: 'NUL', path: 'a\0.go' },
        { label: 'an unpaired surrogate', path: 'a\uD800.go' },
        { label: '4096 UTF-8 bytes', path: 'é'.repeat(2048) },
    ])('rejects a path containing $label before querying', async ({ path }) => {
        const { client, rpc } = clientFor([
            moduleRoute('probe-small.other', 1),
            snippetRoute({ source: 'package other\n' }),
        ]);

        await expect(loadFileDocument(client, PROJECT, path, 'indexed')).rejects.toMatchObject({
            name: 'FileNotReadableError', path,
        });
        expect(rpc.toolsCalled()).toEqual([]);
    });

    it('keeps File QN verbatim for same-stem tsx when sibling css holds the Module QN', async () => {
        const tsxPath = 'src/component/LogoTitleView/index.tsx';
        const cssPath = 'src/component/LogoTitleView/index.css';
        const cssModuleQn = 'P.src.component.LogoTitleView.index';
        const tsxFileQn = 'P.src.component.LogoTitleView.index.tsx.__file__';
        const { client, rpc } = clientFor([
            {
                tool: 'query_graph',
                when: (args) => String(args['query'] ?? '').includes('MATCH (n:Module)')
                    && String(args['query'] ?? '').includes(cssPath),
                text: rowsText(MODULE_COLUMNS, [[cssModuleQn, '"1"', '"19"']]),
            },
            noModuleRoute,
            {
                tool: 'query_graph',
                when: queryContains('MATCH (n:File)'),
                text: rowsText(FILE_COLUMNS, [[tsxFileQn]]),
            },
            {
                tool: 'get_code_snippet',
                when: (args) => args['qualified_name'] === cssModuleQn,
                json: {
                    qualified_name: cssModuleQn, label: 'Module',
                    start_line: 1, end_line: 19, source: '.logo { color: red; }\n',
                },
            },
            {
                tool: 'get_code_snippet',
                when: (args) => args['qualified_name'] === tsxFileQn,
                json: {
                    qualified_name: tsxFileQn, label: 'File',
                    start_line: 1, end_line: 215, source: 'export function LogoTitleView() { return null; }\n',
                },
            },
        ]);

        const tsxDoc = await loadFileDocument(client, 'P', tsxPath);
        expect(tsxDoc.qualifiedName).toBe(tsxFileQn);
        expect(tsxDoc.qnSource).toBe('graph-file');
        expect(tsxDoc.source).toContain('LogoTitleView');
        expect(tsxDoc.source).not.toContain('.logo');
        expect(tsxDoc.lastLine).toBe(215);
        expect(tsxDoc.truncated).toBe(false);

        const cssDoc = await loadFileDocument(client, 'P', cssPath);
        expect(cssDoc.qualifiedName).toBe(cssModuleQn);
        expect(cssDoc.qnSource).toBe('derived');
        expect(cssDoc.source).toContain('.logo');
        expect(rpc.callsTo('get_code_snippet').map((c) => c.args['qualified_name']))
            .toEqual([tsxFileQn, cssModuleQn]);
    });

    it('keeps Java File QN verbatim instead of colliding with same-name Class and paginates File pages', async () => {
        const javaPath = 'src/main/java/com/example/web/OrderController.java';
        const classQn = 'P.src.main.java.com.example.web.OrderController';
        const fileQn = 'P.src.main.java.com.example.web.OrderController.java.__file__';
        const { client, rpc } = clientFor([
            noModuleRoute,
            {
                tool: 'query_graph',
                when: queryContains('MATCH (n:File)'),
                text: rowsText(FILE_COLUMNS, [[fileQn]]),
            },
            {
                tool: 'get_code_snippet',
                when: (args) => args['qualified_name'] === classQn,
                json: {
                    qualified_name: classQn, label: 'Class',
                    start_line: 24, end_line: 650, source: 'public class OrderController {}\n',
                },
            },
            {
                tool: 'get_code_snippet',
                when: (args) => args['qualified_name'] === fileQn && args['start_line'] === undefined,
                json: {
                    qualified_name: fileQn, label: 'File',
                    start_line: 1, end_line: 500, source_truncated: true, source_clipped: true,
                    next_start_line: 501, original_end_line: 650, source_mode: 'full',
                    source: 'package com.example.web;\nimport java.util.List;\n',
                },
            },
            {
                tool: 'get_code_snippet',
                when: (args) => args['qualified_name'] === fileQn && args['start_line'] === 501,
                json: {
                    qualified_name: fileQn, label: 'File',
                    start_line: 501, end_line: 650, source_mode: 'full',
                    source: '// tail of OrderController\n}\n',
                },
            },
        ]);

        const doc = await loadFileDocument(client, 'P', javaPath);
        expect(doc.qualifiedName).toBe(fileQn);
        expect(doc.qnSource).toBe('graph-file');
        expect(doc.firstLine).toBe(1);
        expect(doc.lastLine).toBe(650);
        expect(doc.fileLastLine).toBe(650);
        expect(doc.truncated).toBe(false);
        expect(doc.source).toContain('package com.example.web;');
        expect(doc.source).toContain('// tail of OrderController');
        const calls = rpc.callsTo('get_code_snippet');
        expect(calls).toHaveLength(2);
        expect(calls[0]?.args['qualified_name']).toBe(fileQn);
        expect(calls[1]?.args['qualified_name']).toBe(fileQn);
        expect(calls[1]?.args['start_line']).toBe(501);
    });

    it('benennt die fehlenden Zeilen, wenn der Server gekappt hat', async () => {
        const { client } = clientFor([
            moduleRoute('probe-large.src.big', 718),
            snippetRoute({
                qualified_name: 'probe-large.src.big',
                label: 'Module',
                start_line: 1,
                end_line: 500,
                source_clipped: true,
                clipped_at_lines: 500,
                source: 'line\n'.repeat(500),
            }),
        ]);

        const doc = await loadFileDocument(client, 'probe-large', 'src/big.ts');

        expect(doc.truncated).toBe(true);
        expect(doc.lastLine).toBe(500);
        expect(doc.fileLastLine).toBe(718);
        expect(doc.truncationNote).toContain('501-718');
        expect(doc.truncationNote).toContain('500 lines');
    });

    it('sagt, dass eine Datei ohne Modul-Knoten hier nicht lesbar ist', async () => {
        const { client } = clientFor([
            noModuleRoute,
            { tool: 'query_graph', when: queryContains('MATCH (n:File)'), text: rowsText(FILE_COLUMNS, []) },
        ]);

        await expect(loadFileDocument(client, PROJECT, 'assets/logo.svg'))
            .rejects.toBeInstanceOf(FileNotReadableError);
    });

    it('behauptet nicht, eine leere Antwort sei eine leere Datei', async () => {
        const { client } = clientFor([
            moduleRoute('probe-small.src.types', 54),
            snippetRoute({ start_line: 1, end_line: 54, source: '' }),
        ]);

        await expect(loadFileDocument(client, PROJECT, 'src/types.ts'))
            .rejects.toBeInstanceOf(FileNotReadableError);
    });
});

describe('loadFileDocument, seit dem schlanken Vertrag (#1597)', () => {

    /*
     * Auf main liefert get_code_snippet Quelltext in Seiten zu 500 Zeilen und
     * nennt die naechste in next_start_line; die wirkliche Dateilaenge steht
     * in original_end_line. Die Formen unten sind die, die der Server am
     * 2026-09-06 fuer src/ui/http_server.c (2244 Zeilen) geantwortet hat.
     */
    it('fordert vollen Quelltext an und fuegt die Seiten zusammen', async () => {
        const { client, rpc } = clientFor([
            moduleRoute('probe-small.src.ui.http_server', 2244),
            {
                tool: 'get_code_snippet',
                when: (args) => args['start_line'] === undefined,
                json: {
                    qualified_name: 'probe-small.src.ui.http_server', label: 'Module',
                    start_line: 1, end_line: 500, source_truncated: true, source_clipped: true,
                    next_start_line: 501, original_end_line: 1000, source_mode: 'full',
                    source: 'page one\n',
                },
            },
            {
                tool: 'get_code_snippet',
                when: (args) => args['start_line'] === 501,
                json: {
                    qualified_name: 'probe-small.src.ui.http_server', label: 'Module',
                    start_line: 501, end_line: 1000, source_mode: 'full', source: 'page two\n',
                },
            },
        ]);

        const doc = await loadFileDocument(client, PROJECT, 'src/ui/http_server.c');

        expect(doc.source).toBe('page one\npage two\n');
        expect(doc.firstLine).toBe(1);
        expect(doc.lastLine).toBe(1000);
        expect(doc.fileLastLine).toBe(1000);
        expect(doc.truncated).toBe(false);
        expect(doc.truncationNote).toBe('');
        const calls = rpc.callsTo('get_code_snippet');
        expect(calls).toHaveLength(2);
        expect(calls[0]?.args['source_mode']).toBe('full');
        expect(calls[1]?.args['start_line']).toBe(501);
        expect(calls[1]?.args['max_lines']).toBe(500);
    });

    it('benennt die fehlende Seite, wenn eine nicht ankommt', async () => {
        const { client } = clientFor([
            moduleRoute('probe-small.src.ui.http_server', 2244),
            {
                tool: 'get_code_snippet',
                when: (args) => args['start_line'] === undefined,
                json: {
                    start_line: 1, end_line: 500, source_clipped: true, next_start_line: 501,
                    original_end_line: 1000, source_mode: 'full', source: 'page one\n',
                },
            },
            { tool: 'get_code_snippet', when: (args) => args['start_line'] === 501, toolError: 'boom' },
        ]);

        const doc = await loadFileDocument(client, PROJECT, 'src/ui/http_server.c');

        expect(doc.source).toBe('page one\n');
        expect(doc.lastLine).toBe(500);
        expect(doc.truncated).toBe(true);
        expect(doc.truncationNote).toContain('501-1000');
        expect(doc.truncationNote).toContain('did not arrive');
    });

    it('nimmt den Platzhalter des Servers nicht als Quelltext', async () => {
        const { client } = clientFor([
            moduleRoute('probe-small.src.ui.http_server', 2244),
            snippetRoute({ start_line: 1, end_line: 500, source_mode: 'full', source: '(source not available)' }),
        ]);

        await expect(loadFileDocument(client, PROJECT, 'src/ui/http_server.c'))
            .rejects.toBeInstanceOf(FileNotReadableError);
        await expect(loadFileDocument(client, PROJECT, 'src/ui/http_server.c'))
            .rejects.toThrow(/could not read/);
    });
});

describe('indexed path source pages', () => {
    const path = '@bytes:7372632f612fff2e676f';
    const qualified_name = '@bytes:70726f62652e612eff';
    function pages(second: Record<string, unknown> = {}, first: Record<string, unknown> = {}) {
        const identity = { indexed_path: path, qualified_name, label: 'Module', source_mode: 'full' };
        return clientFor([
            {
                tool: 'get_code_snippet',
                when: (args) => args['indexed_path'] === path && args['start_line'] === undefined,
                json: { ...identity, source: 'first page\n', start_line: 1, end_line: 500,
                    next_start_line: 501, original_end_line: 503, ...first },
            },
            {
                tool: 'get_code_snippet',
                when: (args) => args['indexed_path'] === path && args['start_line'] === 501,
                json: { ...identity, source: 'second page\n', start_line: 501, end_line: 503, ...second },
            },
        ]);
    }

    it('sends the same encoded path each page and never uses an encoded qualified name as a selector', async () => {
        const { client, rpc } = pages();
        await expect(loadFileDocument(client, PROJECT, path, 'indexed')).resolves.toMatchObject({
            path, qualifiedName: qualified_name, source: 'first page\nsecond page\n', firstLine: 1,
            lastLine: 503, truncated: false,
        });
        expect(rpc.toolsCalled()).toEqual(['get_code_snippet', 'get_code_snippet']);
        expect(rpc.calls.map(call => call.args['qualified_name'])).toEqual([undefined, undefined]);
    });

    it.each([
        { indexed_path: '@utf8:' + path }, { qualified_name: 'different' }, { start_line: 502 },
    ])('keeps only the verified page when the next page changes %j', async (second) => {
        const { client } = pages(second);
        await expect(loadFileDocument(client, PROJECT, path, 'indexed')).resolves.toMatchObject({
            source: 'first page\n', lastLine: 500, truncated: true,
        });
    });

    it('does not open a first page that identifies a literal reserved-prefix filename instead', async () => {
        const { client, rpc } = pages({}, { indexed_path: '@utf8:' + path });
        await expect(loadFileDocument(client, PROJECT, path, 'indexed')).rejects.toThrow('different indexed file');
        expect(rpc.toolsCalled()).toEqual(['get_code_snippet']);
    });

    it('stops at a repeated continuation before requesting a second page', async () => {
        const { client, rpc } = pages({}, { next_start_line: 1 });
        await expect(loadFileDocument(client, PROJECT, path, 'indexed')).resolves.toMatchObject({
            source: 'first page\n', lastLine: 500, truncated: true,
        });
        expect(rpc.toolsCalled()).toEqual(['get_code_snippet']);
    });

    it('does not send an encoded identity to a legacy graph lookup when the exact selector is unavailable', async () => {
        const { client, rpc } = clientFor([legacyIndexedRoute]);
        await expect(loadFileDocument(client, PROJECT, path, 'indexed')).rejects.toThrow('qualified_name is required');
        expect(rpc.toolsCalled()).toEqual(['get_code_snippet']);
    });
});

describe('loadFileDocument announces to the frontend log', () => {
    it('a file without a module node, and the server placeholder, before it throws', async () => {
        const reports: ErrorReport[] = [];
        const stop = observeErrors((report) => reports.push(report));
        try {
            const missing = clientFor([
                noModuleRoute,
                { tool: 'query_graph', when: queryContains('MATCH (n:File)'), text: rowsText(FILE_COLUMNS, []) },
            ]);
            await expect(loadFileDocument(missing.client, PROJECT, 'assets/logo.svg'))
                .rejects.toBeInstanceOf(FileNotReadableError);

            const gone = clientFor([
                moduleRoute('probe-small.src.ui.http_server', 2244),
                snippetRoute({ start_line: 1, end_line: 500, source_mode: 'full', source: '(source not available)' }),
            ]);
            await expect(loadFileDocument(gone.client, PROJECT, 'src/ui/http_server.c'))
                .rejects.toBeInstanceOf(FileNotReadableError);
        } finally {
            stop();
        }
        expect(reports.map((report) => [report.source, report.level])).toEqual([
            ['reader', 'warn'],
            ['reader', 'warn'],
        ]);
        expect(reports[0]?.message).toContain('The index has no module node for assets/logo.svg');
        expect(reports[1]?.message).toContain('could not read src/ui/http_server.c');
    });

    it('nothing when the file loads', async () => {
        const reports: ErrorReport[] = [];
        const stop = observeErrors((report) => reports.push(report));
        try {
            const { client } = clientFor([
                moduleRoute('probe-small.src.types', 3),
                snippetRoute({ start_line: 1, end_line: 3, source_mode: 'full', source: 'a\nb\nc' }),
            ]);
            await loadFileDocument(client, PROJECT, 'src/types.ts');
        } finally {
            stop();
        }
        expect(reports).toEqual([]);
    });
});

describe('truncationNoteFor', () => {

    it('nennt Zeilen, Deckel und den Grund, warum nicht nachgeladen wird', () => {
        const note = truncationNoteFor(500, 718, 500);
        expect(note).toContain('lines 501-718 not loaded');
        expect(note).toContain('server snippet cap of 500 lines');
        expect(note).toContain('ignored');
    });

    it('erfindet keine Dateilaenge, wenn der Graph keine kennt', () => {
        const note = truncationNoteFor(500, undefined, undefined);
        expect(note).toContain('lines after 500 not loaded');
        expect(note).toContain('did not record the file length');
    });
});
