import { useEffect, useMemo, useRef, useState } from 'react';
import { COLUMNS, fileExists } from '../provider/cypher';
import { RpcIntelligenceClient } from '../provider/rpc-client';
import type { SearchGraphHit } from '../provider/rpc-schemas';
import { fileQueryPaths } from '../search/path-query';
import type { GraphScope } from './graph-scope';
import { galaxyNodeNameText } from './galaxy-strings';
import { graphNodeName, graphNodeTitle, nodeDisplayName, nodeFilePath } from './node-names';
import type { GraphNode } from './types';

export const FOCUS_GALAXY_SEARCH = 'cbm:focus-galaxy-search';
/** `name` is the shown name (a Branch node reads "django-demo · detached HEAD", round 4, N1); `title` keeps the one of the index. */
interface Choice { key: string; name: string; title?: string; detail: string; kind: string; scope: GraphScope; node?: GraphNode }
const indexedFileChoice = (path: string): Choice => ({
    key: path, name: path, kind: 'File', detail: 'Indexed file', scope: { kind: 'file', path, name: path },
});

async function findIndexedPath(client: RpcIntelligenceClient, project: string, query: string, signal: AbortSignal): Promise<string | undefined> {
    for (const path of fileQueryPaths(query)) {
        if (signal.aborted) return undefined;
        const rows = await client.queryRows(project, fileExists(path));
        if (rows.some(row => row[COLUMNS.fileExists[1]] === path)) return path;
        if (rows.length) throw new Error('The index returned a different file path.');
    }
    return undefined;
}

/** Server hits also expose selectable file/folder clusters outside the layout. */
export function choicesFromSearchHits(hits: readonly SearchGraphHit[]): Choice[] {
    const choices = new Map<string, Choice>();
    for (const hit of hits) {
        const path = nodeFilePath({ ...hit });
        const shown = nodeDisplayName({ name: hit.name, label: hit.label, qualifiedName: hit.qualified_name });
        if (hit.qualified_name) choices.set(hit.qualified_name, { key: hit.qualified_name, name: shown,
            ...shown !== hit.name ? { title: galaxyNodeNameText.branchTitle(shown, hit.name, hit.qualified_name) } : {},
            detail: path ?? hit.qualified_name, kind: hit.label ?? 'Symbol',
            scope: { kind: 'symbol', qualifiedName: hit.qualified_name, name: hit.name } });
        if (!path) continue;
        choices.set(path, indexedFileChoice(path));
        const parts = path.split('/');
        for (let i = 1; i < parts.length; i++) {
            const folder = parts.slice(0, i).join('/');
            if (!folder) continue;
            choices.set(folder + '/', { key: folder + '/', name: folder + '/', kind: 'Folder', detail: 'Indexed folder',
                scope: { kind: 'folder', path: folder, name: folder + '/' } });
        }
    }
    return [...choices.values()];
}
/** Exact names first, then names that start with the search word, then folders and files, then the rest.
 * The name in the index counts like the shown one: "cbm · working tree" is "working-tree" there. */
export function searchPriority(choice: Choice, needle: string): number {
    const names = [choice.name, 'name' in choice.scope ? choice.scope.name : undefined].filter((name): name is string => Boolean(name)).map(name => name.toLocaleLowerCase());
    return names.includes(needle) ? 0 : names.some(name => name.startsWith(needle)) ? 1 : choice.kind === 'Folder' || choice.kind === 'File' ? 2 : 3;
}
/** One search for graph symbols and file/folder clusters, including unloaded symbols. */
export default function GalaxyNavigator({ nodes, onSelect, onSelectScope, project, fetch: fetchImpl, embedded = false }: {
    nodes: readonly GraphNode[]; onSelect: (node: GraphNode) => void; onSelectScope?: (scope: GraphScope) => void;
    project?: string; fetch?: typeof globalThis.fetch;
    embedded?: boolean;
}) {
    const [query, setQuery] = useState('');
    const [remote, setRemote] = useState<{ query: string; project: string; choices: Choice[]; exact?: true }>();
    const [status, setStatus] = useState('');
    const [pickerOpen, setPickerOpen] = useState(false);
    const canSelectScope = onSelectScope !== undefined;
    const container = useRef<HTMLDivElement>(null);
    const details = useRef<HTMLDetailsElement>(null), input = useRef<HTMLInputElement>(null);
    useEffect(() => {
        const focus = () => { if (details.current) details.current.open = true; setPickerOpen(true); input.current?.focus(); };
        window.addEventListener(FOCUS_GALAXY_SEARCH, focus);
        return () => window.removeEventListener(FOCUS_GALAXY_SEARCH, focus);
    }, []);
    useEffect(() => {
        if (!embedded || !pickerOpen) return;
        const dismiss = (event: PointerEvent) => {
            if (event.target instanceof Node && !container.current?.contains(event.target)) setPickerOpen(false);
        };
        window.addEventListener('pointerdown', dismiss);
        return () => window.removeEventListener('pointerdown', dismiss);
    }, [embedded, pickerOpen]);
    useEffect(() => {
        setRemote(undefined); setStatus('');
        if (!project || query.trim().length < 2 || (embedded && !pickerOpen)) return;
        const abort = new AbortController();
        const timer = setTimeout(() => {
            setStatus('Searching index…');
            const client = new RpcIntelligenceClient({ fetch: fetchImpl, signal: abort.signal });
            void (async () => {
                let exactFailed = false;
                if (canSelectScope) {
                    const path = await findIndexedPath(client, project, query, abort.signal).catch(() => {
                        exactFailed = true;
                        return undefined;
                    });
                    if (abort.signal.aborted) return;
                    if (path !== undefined) {
                        setRemote({ query, project, choices: [indexedFileChoice(path)], exact: true });
                        setStatus('');
                        return;
                    }
                }
                const result = await client.searchGraph(project, { query: query.trim(), limit: 12, signal: abort.signal });
                if (abort.signal.aborted) return;
                setRemote({ query, project, choices: choicesFromSearchHits(result.results) });
                setStatus(exactFailed ? 'Exact file lookup unavailable · symbol matches shown'
                    : result.total && result.total > 12 ? 'Top matches · refine to narrow' : '');
            })().catch(() => { if (!abort.signal.aborted) setStatus('Index search unavailable · loaded matches shown'); });
        }, 250);
        return () => { clearTimeout(timer); abort.abort(); };
    }, [project, query, fetchImpl, embedded, pickerOpen, canSelectScope]);
    const matches = useMemo(() => {
        const settled = remote?.query === query && remote.project === project ? remote : undefined;
        if (settled?.exact) return settled.choices;
        const needle = query.trim().toLocaleLowerCase();
        const choices: Choice[] = [], paths = new Map<string, number>();
        for (const node of nodes) {
            const file = nodeFilePath(node);
            if (file) {
                paths.set(file, (paths.get(file) ?? 0) + 1);
                const parts = file.split('/');
                for (let i = 1; i < parts.length; i++) {
                    const directory = parts.slice(0, i).join('/') + '/'; paths.set(directory, (paths.get(directory) ?? 0) + 1);
                }
            }
            const shown = graphNodeName(node);
            if (!needle || [shown, node.name, node.qualified_name, file].some(value => value?.toLocaleLowerCase().includes(needle))) {
                choices.push({ key: node.qualified_name ?? `node:${node.id}`, name: shown,
                    ...shown !== node.name ? { title: graphNodeTitle(node) } : {},
                    detail: file ?? node.qualified_name ?? node.label, kind: node.label,
                    scope: { kind: 'node', id: node.id, name: node.name, qualifiedName: node.qualified_name }, node });
            }
        }
        if (onSelectScope) for (const [path, count] of paths) if (needle && path.toLocaleLowerCase().includes(needle)) {
            const folder = path.endsWith('/');
            choices.push({ key: path, name: path, detail: `${count.toLocaleString()} loaded nodes`, kind: folder ? 'Folder' : 'File',
                scope: { kind: folder ? 'folder' : 'file', path: path.replace(/\/$/, ''), name: path } });
        }
        const priority = (choice: Choice) => searchPriority(choice, needle);
        const unique = new Map(choices.map(choice => [choice.key, choice]));
        for (const choice of settled?.choices ?? []) if (!unique.has(choice.key)) unique.set(choice.key, choice);
        return [...unique.values()].sort((a, b) => priority(a) - priority(b) || a.name.localeCompare(b.name)).slice(0, 12);
    }, [nodes, project, query, remote, onSelectScope]);
    const results = <>
        {status && <small role="status">{status}</small>}
        <ul>{matches.map(choice => <li key={choice.key}>
            <button type="button" title={choice.title} onClick={() => {
                if (choice.node) onSelect(choice.node); else onSelectScope?.(choice.scope);
                if (details.current) details.current.open = false;
                setPickerOpen(false);
            }}><span className="atlas-graph-result-kind">{choice.kind}</span><strong>{choice.name}</strong><span>{choice.detail}</span></button>
        </li>)}</ul>
        {matches.length === 0 && <p>No matching indexed nodes.</p>}
    </>;
    if (embedded) return <div ref={container} className="atlas-galaxy-search-container" role="search" aria-label="Galaxy exploration"
        onKeyDown={event => {
            if (event.key === 'Escape') { event.stopPropagation(); setPickerOpen(false); input.current?.focus(); }
        }}>
        <input ref={input} type="search" aria-label="Find a graph node" placeholder="Find node, file or folder…"
            value={query} onFocus={() => setPickerOpen(true)} onChange={event => { setQuery(event.target.value); setPickerOpen(true); }} />
        {pickerOpen && <div className="atlas-galaxy-node-picker atlas-galaxy-search-results">{results}</div>}
    </div>;
    return <details ref={details} className="atlas-galaxy-navigator" onKeyDown={event => {
        if (event.key === 'Escape') { event.stopPropagation(); details.current!.open = false; details.current?.querySelector('summary')?.focus(); }
    }}>
        <summary>Find node or cluster</summary>
        <div className="atlas-galaxy-node-picker">
            <input ref={input} type="search" aria-label="Find a graph node" placeholder="Symbol, file, or folder…"
                value={query} onChange={event => setQuery(event.target.value)} />
            {results}
        </div>
    </details>;
}
