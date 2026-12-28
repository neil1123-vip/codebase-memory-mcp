import { useId, useRef, useState, type FormEvent, type JSX } from 'react';

interface ArchiveSite {
    archiveStatus: 'active' | 'stale';
    archiveReason?: string;
    caller: { name: string; location: string; status: string };
    target: { name: string; location: string; status: string };
}

type ArchiveState =
    | { kind: 'idle' | 'loading' | 'not_found' }
    | { kind: 'error'; message: string; invalid?: boolean }
    | { kind: 'archived'; sites: ArchiveSite[] };

function isRecord(value: unknown): value is Record<string, unknown> {
    return typeof value === 'object' && value !== null && !Array.isArray(value);
}

function isText(value: unknown): value is string {
    return typeof value === 'string' && value.length > 0;
}

function archiveLocation(path: unknown, start: unknown, end: unknown): string | undefined {
    if (!isText(path) || typeof start !== 'number' || typeof end !== 'number' ||
        !Number.isSafeInteger(start) || !Number.isSafeInteger(end) || start < 0 || end <= start) {
        return undefined;
    }
    return `${path} · bytes [${start}, ${end})`;
}

function parseArchiveSite(value: unknown): ArchiveSite {
    if (!isRecord(value)) {
        throw new Error('The archive returned an invalid call site.');
    }
    const targetFields = ['observed_target', 'observed_package_target', 'observed_host_target'] as const;
    const supplied = targetFields.filter(field => value[field] !== undefined);
    const field = supplied[0];
    const target = field && value[field];
    if (supplied.length !== 1 || !field || !isRecord(target)) {
        throw new Error('The archive returned an invalid call site target.');
    }
    let targetName = value.recorded_target_qn;
    let targetLocation: string | undefined;
    let activeTargetStatus = 'matched';
    const targetStatus = value[`${field}_status`];
    if (field === 'observed_package_target') {
        if (!isText(target.package) || !isText(target.version) || !isText(target.member)) {
            throw new Error('The archive returned an invalid package target.');
        }
        targetName = `${target.package}@${target.version} · ${target.member}`;
        activeTargetStatus = 'verified';
    } else if (field === 'observed_host_target') {
        if (!isText(target.runtime) || !isText(target.version) || !isText(target.member) ||
            !isText(target.module) || !isText(target.platform)) {
            throw new Error('The archive returned an invalid host target.');
        }
        targetName = `${target.runtime}@${target.version} · ${target.member}`;
        targetLocation = `${target.module} · ${target.platform}`;
        activeTargetStatus = 'report_verified';
    }
    const callerLocation = archiveLocation(value.path, value.start_byte, value.end_byte);
    targetLocation ??= archiveLocation(target.path, target.name_start_byte, target.name_end_byte);
    if (!callerLocation || !targetLocation || !isText(value.recorded_caller_qn) ||
        !isText(targetName) || !isText(value.status) || !isText(targetStatus) ||
        (value.archive_reason !== undefined && !isText(value.archive_reason)) ||
        (value.archive_status !== 'active' && value.archive_status !== 'stale') ||
        (value.archive_status === 'active' &&
            (value.status !== 'matched' || targetStatus !== activeTargetStatus ||
                value.archive_reason))) {
        throw new Error('The archive returned an invalid call site.');
    }
    return {
        archiveStatus: value.archive_status,
        archiveReason: value.archive_reason,
        caller: { name: value.recorded_caller_qn, location: callerLocation, status: value.status },
        target: { name: targetName, location: targetLocation, status: targetStatus },
    };
}

function parseArchive(value: unknown, project: string, digest: string): ArchiveState {
    if (!isRecord(value) || value.project !== project || value.runtime_sha256 !== digest ||
        !Array.isArray(value.call_sites) || value.call_sites.length > 32) {
        throw new Error('The archive response did not match this lookup.');
    }
    if (value.status === 'not_found' && value.call_sites.length === 0) return { kind: 'not_found' };
    if (value.status === 'archived') return { kind: 'archived', sites: value.call_sites.map(parseArchiveSite) };
    throw new Error('The archive returned an invalid status.');
}

function ArchiveSiteRow({ site }: { site: ArchiveSite }): JSX.Element {
    return (
        <li data-testid="atlas-runtime-archive-site" data-status={site.archiveStatus} style={{ overflowWrap: 'anywhere' }}>
            <strong>{site.archiveStatus === 'active' ? 'Active' : 'Stale'}</strong>
            {site.archiveReason !== undefined && (
                <span> · {site.archiveReason.replaceAll('_', ' ')}</span>
            )}
            <div>
                Caller · {site.caller.status.replaceAll('_', ' ')} · <code>{site.caller.name}</code>
            </div>
            <div className="atlas-bugwizard-qualified">{site.caller.location}</div>
            <div>
                Observed target · {site.target.status.replaceAll('_', ' ')} · <code>{site.target.name}</code>
            </div>
            <div className="atlas-bugwizard-qualified">{site.target.location}</div>
        </li>
    );
}

export default function RuntimeArchive({ project, load }: {
    project: string;
    load: (digest: string) => Promise<unknown>;
}): JSX.Element {
    const id = useId();
    const request = useRef(0);
    const [input, setInput] = useState('');
    const [state, setState] = useState<ArchiveState>({ kind: 'idle' });

    async function lookup(event: FormEvent<HTMLFormElement>): Promise<void> {
        event.preventDefault();
        const sequence = ++request.current;
        const digest = input.trim().toLowerCase();
        if (!/^[0-9a-f]{64}$/.test(digest)) {
            setState({ kind: 'error', invalid: true, message: 'Enter a 64-character hexadecimal report SHA-256.' });
            return;
        }
        setState({ kind: 'loading' });
        try {
            const result = await load(digest);
            if (sequence === request.current) setState(parseArchive(result, project, digest));
        } catch (error) {
            if (sequence === request.current) {
                const detail = error instanceof Error ? ` ${error.message}` : '';
                setState({ kind: 'error', message: `Could not revalidate the runtime archive.${detail}` });
            }
        }
    }

    return (
        <section className="atlas-bugwizard-edges" aria-labelledby={`${id}-title`} data-testid="atlas-runtime-archive">
            <h3 className="atlas-bugwizard-eyebrow" id={`${id}-title`}>Runtime archive</h3>
            <form className="atlas-bugwizard-target" onSubmit={(event) => { void lookup(event); }}>
                <label htmlFor={id}>Report SHA-256</label>
                <input
                    id={id}
                    className="atlas-impact-ref-input"
                    spellCheck={false}
                    autoComplete="off"
                    value={input}
                    aria-invalid={state.kind === 'error' && state.invalid === true}
                    onChange={(event) => {
                        request.current++;
                        setInput(event.currentTarget.value);
                        setState({ kind: 'idle' });
                    }}
                />
                <button className="atlas-bugwizard-button" type="submit">Revalidate</button>
            </form>
            {state.kind === 'error' && <p className="atlas-bugwizard-alarm" role="alert">{state.message}</p>}
            <div role="status">
                {state.kind === 'loading' && <p className="atlas-bugwizard-busy">Revalidating archived call sites…</p>}
                {state.kind === 'not_found' && <p className="atlas-bugwizard-empty">No runtime archive found for this report.</p>}
                {state.kind === 'archived' && state.sites.length === 0 && (
                    <p className="atlas-bugwizard-empty">This report has no archived call sites.</p>
                )}
            </div>
            {state.kind === 'archived' && state.sites.length > 0 && (
                <ul aria-label="Revalidated call sites">
                    {state.sites.map((site, index) => <ArchiveSiteRow key={index} site={site} />)}
                </ul>
            )}
        </section>
    );
}
