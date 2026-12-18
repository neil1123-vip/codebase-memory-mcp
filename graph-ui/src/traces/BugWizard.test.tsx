// @vitest-environment jsdom
/**
 * Der Assistent in jsdom.
 *
 * Geprueft wird, was der Browser-Lauf am fertigen Bild nur bestaetigen kann: dass
 * ohne Beobachtung der ehrliche Satz UND die Anleitung dastehen, dass die
 * Divergenz zwei Listen mit eigenen Ueberschriften ist und nie eine Zahl, dass
 * jede Zeile der zweiten Liste sagt, was der Index ueber genau diesen Aufruf
 * weiss, und dass ein Klick auf einen Hop nichts weiter tut, als den Hop
 * zurueckzugeben.
 */
import { act } from 'react';
import { createRoot, type Root } from 'react-dom/client';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';

import BugWizard, { type BugWizardProps } from './BugWizard';
import type { BugPathNode, BugPathsDto } from './bug-paths';
import {
    BUG_WIZARD_NO_DIVERGENCE,
    BUG_WIZARD_RUNTIME_ONLY_LABEL,
    BUG_WIZARD_STATIC_ONLY_LABEL,
} from './bug-wizard-strings';

let container: HTMLDivElement;
let root: Root;

beforeEach(() => {
    (globalThis as unknown as Record<string, unknown>).IS_REACT_ACT_ENVIRONMENT = true;
    container = document.createElement('div');
    document.body.appendChild(container);
    root = createRoot(container);
});

afterEach(async () => {
    await act(async () => {
        root.unmount();
    });
    container.remove();
});

const OBSERVED = { count: 3, label: 'smoke-run', lastSeen: '2026-08-28T19:42:14Z' };

const TARGET = {
    name: 'createUser',
    qualifiedName: 'p.src.services.userService.createUser',
    filePath: 'src/services/userService.ts',
};

const EMPTY: BugPathsDto = {
    target: TARGET,
    staticPaths: [[{ name: 'registerUserRoutes', entryPoint: true }, TARGET]],
    observedPaths: [],
    staticOnly: [{ from: { name: 'registerUserRoutes' }, to: TARGET }],
    runtimeOnly: [],
    truncated: false,
    observedEvents: 0,
    depth: 4,
    chains: 6,
    flowsRead: 2,
    flowsTruncated: false,
};

const FULL: BugPathsDto = {
    ...EMPTY,
    observedPaths: [[{ name: 'registerUserRoutes' }, { ...TARGET, observed: OBSERVED }]],
    observedEvents: 2,
    staticOnly: [{ from: { name: 'create' }, to: TARGET }],
    runtimeOnly: [
        {
            from: TARGET,
            to: { name: 'validateUser', filePath: 'src/util/validate.ts' },
            observed: OBSERVED,
            indexRecordsCall: true,
        },
        {
            from: { name: 'listUsers', filePath: 'src/services/userService.ts' },
            to: { name: 'validateUser', filePath: 'src/util/validate.ts' },
            observed: OBSERVED,
            indexRecordsCall: false,
        },
    ],
};

function handlerSet() {
    return {
        onHop: vi.fn<(hop: BugPathNode) => void>(),
        onChangeTarget: vi.fn<() => void>(),
        onClose: vi.fn<() => void>(),
    };
}

type Handlers = ReturnType<typeof handlerSet>;

async function render(
    paths: BugPathsDto | undefined,
    over: Partial<Handlers & Pick<BugWizardProps, 'project' | 'loadRuntimeArchive'>> = {},
): Promise<Handlers> {
    const handlers: Handlers = { ...handlerSet(), ...over };
    await act(async () => {
        root.render(
            <BugWizard
                project={over.project ?? 'codeatlasweb-w4b'}
                target={TARGET}
                paths={paths}
                status={paths === undefined ? 'loading' : 'ready'}
                message=""
                loadRuntimeArchive={over.loadRuntimeArchive}
                onHop={handlers.onHop}
                onChangeTarget={handlers.onChangeTarget}
                onClose={handlers.onClose}
            />,
        );
    });
    return handlers;
}

const at = (testid: string): HTMLElement | null =>
    container.querySelector<HTMLElement>(`[data-testid="${testid}"]`);

const all = (testid: string): HTMLElement[] =>
    [...container.querySelectorAll<HTMLElement>(`[data-testid="${testid}"]`)];

const REPORT = 'ab'.repeat(32);
const ARCHIVE_SITE = {
    path: 'src/caller.ts',
    start_byte: 12,
    end_byte: 24,
    recorded_caller_qn: 'project.caller',
    recorded_target_qn: 'project.target',
    observed_target: { path: 'src/target.ts', name_start_byte: 4, name_end_byte: 10 },
    status: 'matched',
    observed_target_status: 'matched',
    archive_status: 'active',
};

function archiveResponse(status: 'archived' | 'not_found', callSites: unknown[] = []) {
    return { status, project: 'codeatlasweb-w4b', runtime_sha256: REPORT, call_sites: callSites };
}

async function lookupArchive(input?: string): Promise<void> {
    const form = at('atlas-runtime-archive')!.querySelector('form')!;
    await act(async () => {
        if (input !== undefined) {
            const field = form.querySelector('input')!;
            const setInput = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value')!.set!;
            setInput.call(field, input);
            field.dispatchEvent(new Event('input', { bubbles: true }));
        }
        form.dispatchEvent(new Event('submit', { bubbles: true, cancelable: true }));
    });
}

describe('BugWizard', () => {

    it('draws the four steps in the order the anatomy fixes', async () => {
        await render(FULL);
        const steps = [...container.querySelectorAll<HTMLElement>('.atlas-bugwizard-step')];
        expect(steps.map((step) => step.getAttribute('data-step'))).toEqual(['1', '2', '3', '4']);
        expect(steps.map((step) => step.getAttribute('data-testid'))).toEqual([
            'atlas-bugwizard-target',
            'atlas-bugwizard-static',
            'atlas-bugwizard-observed',
            'atlas-bugwizard-divergence',
        ]);
    });

    it('labels the expected chains as a reading of the index', async () => {
        await render(FULL);
        expect(at('atlas-bugwizard-static-origin')?.textContent).toBe('from the index');
        expect(all('atlas-bugwizard-static-chain')).toHaveLength(1);
    });

    it('says so and instructs when nothing came back, rather than showing an empty list', async () => {
        await render(EMPTY);
        const message = at('atlas-bugwizard-no-traces-message');
        expect(message?.textContent).toContain('No observed call came back');
        expect(at('atlas-bugwizard-no-traces-how')?.textContent).toContain('CLI');
        const command = at('atlas-bugwizard-no-traces-command')?.textContent ?? '';
        expect(command).toContain('codebase-memory-mcp cli ingest_traces');
        expect(command).toContain('"project":"codeatlasweb-w4b"');
        expect(command).toContain('"path"');
        expect(at('atlas-bugwizard-no-traces-format')?.textContent).toContain('2 to 256 qualified names');
        // Und der eine Satz, der erklaert, warum die Liste leer bleiben kann,
        // obwohl jemand einen Lauf eingespielt hat.
        expect(at('atlas-bugwizard-no-traces-where')?.textContent).toContain('cannot be read again');
        // Der erwartete Pfad bleibt stehen: eine halbe Antwort ist eine Antwort.
        expect(all('atlas-bugwizard-static-chain')).toHaveLength(1);
    });

    it('shows the observed count, the run and when it was last seen', async () => {
        await render(FULL);
        expect(at('atlas-bugwizard-no-traces')).toBeNull();
        const hops = all('atlas-bugwizard-observed-hop');
        expect(hops).toHaveLength(1);
        expect(hops[0].getAttribute('data-count')).toBe('3');
        expect(hops[0].getAttribute('data-label')).toBe('smoke-run');
        expect(hops[0].getAttribute('data-last-seen')).toBe(OBSERVED.lastSeen);
        expect(hops[0].textContent).toContain('observed 3 times, run "smoke-run"');
    });

    it('draws the divergence as two headed lists and never as one number', async () => {
        await render(FULL);
        const staticOnly = at('atlas-bugwizard-static-only');
        const runtimeOnly = at('atlas-bugwizard-runtime-only');
        expect(staticOnly?.textContent).toContain(BUG_WIZARD_STATIC_ONLY_LABEL);
        expect(runtimeOnly?.textContent).toContain(BUG_WIZARD_RUNTIME_ONLY_LABEL);
        expect(staticOnly?.getAttribute('data-count')).toBe('1');
        expect(runtimeOnly?.getAttribute('data-count')).toBe('2');
        expect(at('atlas-bugwizard-no-divergence')).toBeNull();
    });

    it('says per row what the index knows about that one call', async () => {
        await render(FULL);
        const verdicts = all('atlas-bugwizard-edge-verdict').map((node) => node.textContent);
        expect(verdicts).toEqual([
            'the index records this call, it is simply not on a way in',
            'the index records no such call at all',
        ]);
    });

    it('says both lists are empty instead of drawing nothing', async () => {
        await render({ ...FULL, staticOnly: [], runtimeOnly: [] });
        expect(at('atlas-bugwizard-no-divergence')?.textContent).toBe(BUG_WIZARD_NO_DIVERGENCE);
        expect(at('atlas-bugwizard-static-only')).toBeNull();
        expect(at('atlas-bugwizard-runtime-only')).toBeNull();
    });

    it('announces a walk that stopped at its bound', async () => {
        await render({ ...FULL, truncated: true });
        expect(at('atlas-bugwizard-truncated')?.textContent).toContain('4 hops or 6 chains');
    });

    it('hands a clicked hop back and does nothing else', async () => {
        const handlers = await render(FULL);
        const hop = all('atlas-bugwizard-hop')[0].querySelector('button')!;
        await act(async () => {
            hop.click();
        });
        expect(handlers.onHop).toHaveBeenCalledTimes(1);
        expect(handlers.onHop.mock.calls[0][0].name).toBe('registerUserRoutes');
        expect(handlers.onClose).not.toHaveBeenCalled();
        expect(handlers.onChangeTarget).not.toHaveBeenCalled();
    });

    it('carries the counts on the root so a run can read them without parsing', async () => {
        await render(FULL);
        const panel = at('atlas-bugwizard')!;
        expect(panel.getAttribute('data-static-paths')).toBe('1');
        expect(panel.getAttribute('data-observed-paths')).toBe('1');
        expect(panel.getAttribute('data-static-only')).toBe('1');
        expect(panel.getAttribute('data-runtime-only')).toBe('2');
        expect(panel.getAttribute('data-events')).toBe('2');
    });

    it('shows neither list nor an absence while the reading is still running', async () => {
        await render(undefined);
        expect(at('atlas-bugwizard-busy')).not.toBeNull();
        expect(at('atlas-bugwizard-static-empty')).toBeNull();
        expect(at('atlas-bugwizard-no-divergence')).toBeNull();
    });

    it('revalidates both archived endpoints without adding paths or divergence edges', async () => {
        const loadRuntimeArchive = vi.fn().mockResolvedValue(archiveResponse('archived', [
            ARCHIVE_SITE,
            { ...ARCHIVE_SITE, status: 'source_mismatch', observed_target_status: 'caller_unverified', archive_status: 'stale' },
            { ...ARCHIVE_SITE, archive_status: 'stale', archive_reason: 'binding_changed' },
        ]));
        await render(FULL, { loadRuntimeArchive });
        await lookupArchive(` ${REPORT.toUpperCase()} `);

        expect(loadRuntimeArchive).toHaveBeenCalledWith(REPORT);
        const sites = all('atlas-runtime-archive-site');
        expect(sites.map((site) => site.dataset.status)).toEqual(['active', 'stale', 'stale']);
        expect(sites[0].textContent).toContain('Caller · matched · project.caller');
        expect(sites[0].textContent).toContain('src/caller.ts · bytes [12, 24)');
        expect(sites[0].textContent).toContain('Observed target · matched · project.target');
        expect(sites[0].textContent).toContain('src/target.ts · bytes [4, 10)');
        expect(sites[1].textContent).toContain('Caller · source mismatch');
        expect(sites[1].textContent).toContain('Observed target · caller unverified');
        expect(sites[2].textContent).toContain('binding changed');
        expect(at('atlas-bugwizard')?.dataset.events).toBe('2');
        expect(all('atlas-bugwizard-observed-chain')).toHaveLength(1);
        expect(at('atlas-bugwizard-runtime-only')?.dataset.count).toBe('2');
    });

    it('shows a pinned package member and its stale status alongside indexed declarations', async () => {
        const packageSite = {
            ...ARCHIVE_SITE,
            recorded_target_qn: undefined,
            observed_target: undefined,
            observed_target_status: undefined,
            observed_package_target: {
                package: 'playwright-core', version: '1.62.1', member: 'Route.fulfill',
                path: 'lib/coreBundle.js', name_start_byte: 2802071, name_end_byte: 2802078,
            },
            observed_package_target_status: 'verified',
        };
        const loadRuntimeArchive = vi.fn().mockResolvedValue(archiveResponse('archived', [
            ARCHIVE_SITE,
            packageSite,
            { ...packageSite, archive_status: 'stale', observed_package_target_status: 'package_mismatch' },
        ]));
        await render(FULL, { loadRuntimeArchive });
        await lookupArchive(REPORT);
        const sites = all('atlas-runtime-archive-site');
        expect(sites.map((site) => site.dataset.status)).toEqual(['active', 'active', 'stale']);
        expect(sites[1]?.textContent).toContain('playwright-core@1.62.1 · Route.fulfill');
        expect(sites[1]?.textContent).toContain('lib/coreBundle.js · bytes [2802071, 2802078)');
        expect(sites[2]?.textContent).toContain('package mismatch');
    });

    it('shows approved host reports and marks revoked reports stale', async () => {
        const hostSite = {
            ...ARCHIVE_SITE,
            observed_target: undefined,
            observed_target_status: undefined,
            recorded_target_qn: undefined,
            observed_host_target: {
                runtime: 'edge', version: '157.0.4341.60', platform: 'win32-x64',
                module: 'msedge.dll', member: 'Response.prototype.json',
            },
            observed_host_target_status: 'report_verified',
        };
        const loadRuntimeArchive = vi.fn()
            .mockResolvedValueOnce(archiveResponse('archived', [hostSite]))
            .mockResolvedValueOnce(archiveResponse('archived', [
                { ...hostSite, archive_status: 'stale', observed_host_target_status: 'report_unapproved' },
            ]))
            .mockResolvedValueOnce(archiveResponse('archived', [{ ...hostSite, observed_target: ARCHIVE_SITE.observed_target }]));
        await render(EMPTY, { loadRuntimeArchive });
        await lookupArchive(REPORT);
        const [site] = all('atlas-runtime-archive-site');
        expect(site.dataset.status).toBe('active');
        expect(site.textContent).toContain('edge@157.0.4341.60 · Response.prototype.json');
        expect(site.textContent).toContain('msedge.dll · win32-x64');
        await lookupArchive();
        const [stale] = all('atlas-runtime-archive-site');
        expect(stale.dataset.status).toBe('stale');
        expect(stale.textContent).toContain('report unapproved');
        await lookupArchive();
        expect(at('atlas-runtime-archive')?.querySelector('[role="alert"]')?.textContent).toContain('invalid call site target');
    });

    it('validates report digests and distinguishes missing archives from errors', async () => {
        const loadRuntimeArchive = vi.fn()
            .mockResolvedValueOnce(archiveResponse('not_found'))
            .mockResolvedValueOnce(archiveResponse('archived'))
            .mockResolvedValueOnce(archiveResponse('archived', Array(33).fill(ARCHIVE_SITE)))
            .mockResolvedValueOnce({ ...archiveResponse('archived', [ARCHIVE_SITE]), project: 'another-project' })
            .mockRejectedValueOnce(new Error('snapshot changed'));
        await render(EMPTY, { loadRuntimeArchive });
        await lookupArchive('invalid');
        expect(loadRuntimeArchive).not.toHaveBeenCalled();
        expect(at('atlas-runtime-archive')?.querySelector('input')?.getAttribute('aria-invalid')).toBe('true');
        await lookupArchive(REPORT);
        expect(at('atlas-runtime-archive')?.querySelector('[role="status"]')?.textContent).toContain('No runtime archive found');
        await lookupArchive();
        expect(at('atlas-runtime-archive')?.querySelector('[role="status"]')?.textContent).toContain('no archived call sites');
        await lookupArchive();
        expect(at('atlas-runtime-archive')?.querySelector('[role="alert"]')?.textContent).toContain('did not match');
        expect(all('atlas-runtime-archive-site')).toHaveLength(0);
        await lookupArchive();
        expect(at('atlas-runtime-archive')?.querySelector('[role="alert"]')?.textContent).toContain('did not match');
        expect(all('atlas-runtime-archive-site')).toHaveLength(0);
        await lookupArchive();
        expect(at('atlas-runtime-archive')?.querySelector('[role="alert"]')?.textContent).toContain('snapshot changed');
    });

    it('ignores earlier responses after retry and project change', async () => {
        const pending: Array<(value: unknown) => void> = [];
        const loadRuntimeArchive = vi.fn(() => new Promise((resolve) => pending.push(resolve)));
        await render(FULL, { loadRuntimeArchive });
        await lookupArchive(REPORT);
        await lookupArchive();
        await act(async () => { pending[1](archiveResponse('not_found')); });
        await act(async () => { pending[0](archiveResponse('archived', [ARCHIVE_SITE])); });
        expect(at('atlas-runtime-archive')?.querySelector('[role="status"]')?.textContent).toContain('No runtime archive found');

        await lookupArchive();
        await render(FULL, { project: 'next-project', loadRuntimeArchive });
        await act(async () => { pending[2](archiveResponse('archived', [ARCHIVE_SITE])); });
        expect(at('atlas-runtime-archive')?.querySelector('input')?.value).toBe('');
        expect(at('atlas-runtime-archive')?.querySelector('[role="status"]')?.textContent).toBe('');
        expect(all('atlas-runtime-archive-site')).toHaveLength(0);
    });
});
