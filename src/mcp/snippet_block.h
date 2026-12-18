#ifndef CBM_MCP_SNIPPET_BLOCK_H
#define CBM_MCP_SNIPPET_BLOCK_H

#include <stddef.h>

typedef struct {
    int start;
    int end;
} cbm_snippet_span_t;

typedef struct {
    size_t byte_offset; /* start of the symbol in the verified file */
    cbm_snippet_span_t source;
    cbm_snippet_span_t context[3]; /* signature and up to two nearby declarations */
    int count;
} cbm_snippet_block_t;

/* All ranges are inclusive physical file lines in the verified buffer. A
 * non-NULL reason asks the caller to use its normal focus_line page instead. */
const char *cbm_snippet_block(const char *path, const char *bytes, size_t length,
                              int first, int last, int focus, int max_lines,
                              cbm_snippet_block_t *out);

#endif
