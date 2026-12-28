/**
 * Vom Dateipfad zum qualifizierten Namen, den der Graph fuer diese Datei fuehrt.
 *
 * Der Reader braucht diese Umrechnung, weil der Server keinen Endpunkt hat, der
 * in diesem Providerpfad eine Datei ausliefert. Was es gibt,
 * ist `get_code_snippet` auf einem indizierten Symbol, und der Modul-Knoten ist
 * das Symbol, das die ganze Datei umspannt.
 *
 * Die Regel ist an einem laufenden Server abgelesen, nicht geraten
 * (fixtures/atlas-sample, indiziert, `MATCH (n:Module) RETURN n.qualified_name,
 * n.file_path`):
 *
 *   src/services/userService.ts   -> <projekt>.src.services.userService
 *   test/userService.test.ts      -> <projekt>.test.userService.test
 *   HERKUNFT.md                   -> <projekt>.HERKUNFT
 *
 * Also: Schraegstriche werden zu Punkten, und **genau eine** Endung faellt weg,
 * die letzte. `userService.test.ts` behaelt sein `.test`, weil der Graph es
 * behaelt.
 *
 * Der File-Knoten derselben Datei traegt den ganzen Pfad samt Endung und haengt
 * `.__file__` an:
 *
 *   src/services/userService.ts   -> <projekt>.src.services.userService.ts.__file__
 *
 * Damit ist die Ableitung gegenpruefbar, und der Reader prueft sie auch: er
 * fragt den Graphen nach dem Modul-Knoten dieser Datei und nimmt dessen Namen,
 * wenn er von der Ableitung abweicht. Die Ableitung ist der schnelle Weg, der
 * Graph bleibt die Wahrheit.
 */

/** Was `.__file__` an einen File-Knoten haengt. */
export const FILE_NODE_SUFFIX = '.__file__';

/** Ein Pfad ohne fuehrenden Schraegstrich und ohne `./`. */
export function normalizeWorkspacePath(path: string): string {
    let value = path.trim().replace(/\\/g, '/');
    while (value.startsWith('./')) {
        value = value.slice(2);
    }
    while (value.startsWith('/')) {
        value = value.slice(1);
    }
    return value;
}

/** Keep filename bytes from the index, where only a slash separates directories. */
export function literalWorkspacePath(path: string): string {
    return pathSegments(path).join('/');
}

/** Match an indexed path to an absolute or workspace-relative source reply. */
export function sourceMatchesPath(reply: string, path: string, rootPath?: string): boolean {
    if (rootPath !== undefined) return reply === path || (rootPath !== '' && reply === `${rootPath}/${path}`);
    const expected = literalWorkspacePath(path);
    const literal = literalWorkspacePath(reply);
    if (literal === expected) return true;
    if (reply.startsWith('/')) return literal.endsWith(`/${expected}`);
    // Windows can return a drive or UNC root with native separators.
    return /^(?:[A-Za-z]:[\\/]|\\\\)/.test(reply)
        && literalWorkspacePath(reply.replace(/\\/g, '/')).endsWith(`/${expected}`);
}

/**
 * Der Pfad ohne seine letzte Endung.
 *
 * Ein Punkt im Verzeichnisteil zaehlt nicht (`.github/workflows/ci.yml` verliert
 * `.yml`, nicht `.github/...`), und ein Name, der nur aus einer Endung besteht
 * (`.gitignore`), behaelt sie: sonst bliebe ein leerer Name uebrig.
 */
export function stripLastExtension(path: string): string {
    const slash = path.lastIndexOf('/');
    const base = slash === -1 ? path : path.slice(slash + 1);
    const dot = base.lastIndexOf('.');
    if (dot <= 0) {
        return path;
    }
    return (slash === -1 ? '' : path.slice(0, slash + 1)) + base.slice(0, dot);
}

/** Der qualifizierte Name des Modul-Knotens, den der Graph fuer diese Datei fuehrt. */
export function moduleQualifiedName(project: string, filePath: string): string {
    const path = normalizeWorkspacePath(filePath);
    const withoutExtension = stripLastExtension(path);
    return `${project}.${withoutExtension.split('/').join('.')}`;
}

/** Der qualifizierte Name des File-Knotens derselben Datei. */
export function fileQualifiedName(project: string, filePath: string): string {
    const path = normalizeWorkspacePath(filePath);
    return `${project}.${path.split('/').join('.')}${FILE_NODE_SUFFIX}`;
}

/**
 * Der Modul-Name, der zu einem File-Knoten gehoert: Suffix ab, Endung ab.
 *
 * Das ist der Rueckweg und er existiert, damit die Ableitung gegen eine Antwort
 * des Servers gehalten werden kann, statt gegen eine zweite Ableitung.
 */
export function moduleQnFromFileQn(fileQualifiedNameValue: string): string | undefined {
    if (!fileQualifiedNameValue.endsWith(FILE_NODE_SUFFIX)) {
        return undefined;
    }
    const withExtension = fileQualifiedNameValue.slice(0, -FILE_NODE_SUFFIX.length);
    const dot = withExtension.lastIndexOf('.');
    return dot <= 0 ? withExtension : withExtension.slice(0, dot);
}

/** Die Segmente eines Pfades, wie die Breadcrumb sie zeigt. */
export function pathSegments(filePath: string): string[] {
    return filePath.split('/').filter((segment) => segment.length > 0 && segment !== '.');
}

const BYTE_PATH_PREFIX = '@bytes:';
const UTF8_PATH_PREFIX = '@utf8:';
const utf8PathDecoder = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });
const utf8PathEncoder = new TextEncoder();
const SLASH_BYTE = 0x2f;

function reservedPathPrefix(text: string): boolean {
    return text.startsWith(BYTE_PATH_PREFIX) || text.startsWith(UTF8_PATH_PREFIX);
}

function escapePathPrefix(text: string): string {
    return reservedPathPrefix(text) ? UTF8_PATH_PREFIX + text : text;
}

export function unescapeOutputPrefix(value: string): string {
    const text = value.slice(UTF8_PATH_PREFIX.length);
    return value.startsWith(UTF8_PATH_PREFIX) && reservedPathPrefix(text) ? text : value;
}

function hexPathBytes(bytes: Uint8Array): string {
    return Array.from(bytes, (byte) => byte.toString(16).padStart(2, '0')).join('');
}

function decodeBytePath(path: string): Uint8Array | undefined {
    if (!path.startsWith(BYTE_PATH_PREFIX)) return undefined;
    const hex = path.slice(BYTE_PATH_PREFIX.length);
    if (!/^(?:[0-9a-f]{2})+$/.test(hex)) return undefined;
    return Uint8Array.from(hex.match(/../g)!, (byte) => Number.parseInt(byte, 16));
}

function encodePathBytes(bytes: Uint8Array): string {
    try {
        return escapePathPrefix(utf8PathDecoder.decode(bytes));
    } catch {
        return BYTE_PATH_PREFIX + hexPathBytes(bytes);
    }
}

/** Ancestor identity uses the same whole-path encoding as the server. */
export function indexedPathParent(path: string): string {
    const bytes = decodeBytePath(path);
    if (bytes) {
        const slash = bytes.lastIndexOf(SLASH_BYTE);
        return slash === -1 ? '' : encodePathBytes(bytes.subarray(0, slash));
    }
    const text = unescapeOutputPrefix(path);
    const slash = text.lastIndexOf('/');
    return slash === -1 ? '' : escapePathPrefix(text.slice(0, slash));
}

/** Match descendants whose full path is encoded as bytes, including the separator. */
export function indexedByteDescendantPrefix(path: string): string {
    const hex = path.startsWith(BYTE_PATH_PREFIX)
        ? path
        : BYTE_PATH_PREFIX + hexPathBytes(utf8PathEncoder.encode(unescapeOutputPrefix(path)));
    return hex + '2f';
}

/** Display each component in the same form as the tree API's name field. */
export function indexedPathSegments(path: string): string[] {
    const bytes = decodeBytePath(path);
    if (!bytes) return pathSegments(unescapeOutputPrefix(path)).map(escapePathPrefix);
    const segments: string[] = [];
    let start = 0;
    for (let end = 0; end <= bytes.length; end += 1) {
        if (end === bytes.length || bytes[end] === SLASH_BYTE) {
            if (end > start) segments.push(encodePathBytes(bytes.subarray(start, end)));
            start = end + 1;
        }
    }
    return segments;
}

/** Der Dateiname ohne Verzeichnisse. Der Name eines Tabs. */
export function baseName(filePath: string): string {
    return indexedPathSegments(filePath).at(-1) ?? filePath;
}
