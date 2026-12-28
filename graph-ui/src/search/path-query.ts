/** A repository-relative path request, kept intact instead of split into words. */
export function fileQueryPath(query: string): string | undefined {
    const path = query.trim().replace(/^(?:\.\/)+/, '');
    if (!path || path.startsWith('/') || path.endsWith('/') || /^[A-Za-z]:/.test(path)
        || /[\x00-\x1f\x7f]/.test(path) || path.split('/').some(part => !part || part === '..' || part === '.')) return undefined;
    return /[\\/]/.test(path) || /\.[^\s.]+$/.test(path) ? path : undefined;
}

/** A literal path comes first. A second spelling is safe to try after an exact miss. */
export function fileQueryPaths(query: string): string[] {
    const literal = fileQueryPath(query);
    if (!literal) return [];
    const compatible = literal.includes('\\') ? fileQueryPath(literal.replace(/\\/g, '/')) : undefined;
    return compatible ? [literal, compatible] : [literal];
}
