import { constants, existsSync } from 'node:fs';
import { access, stat } from 'node:fs/promises';
import { basename, dirname, join } from 'node:path';

export async function resolveEvalBinary(frontendRoot) {
    const parent = dirname(frontendRoot);
    const integrated = basename(frontendRoot) === 'graph-ui' && existsSync(join(parent, 'Makefile.cbm'));
    // In an integrated checkout a missing build must fail even if an old nested clone has a binary.
    const source = integrated ? parent : join(frontendRoot, 'cbm');
    const binary = join(source, 'build', 'c', 'codebase-memory-mcp');
    try {
        if (!(await stat(binary)).isFile()) throw new Error('kein regulaerer Dateipfad');
        await access(binary, constants.X_OK);
    } catch (err) {
        throw new Error(`Binary fehlt oder ist nicht ausfuehrbar: ${binary} `
            + `(erst 'make -f Makefile.cbm cbm-with-ui' in ${source} ausfuehren)`, { cause: err });
    }
    return binary;
}
