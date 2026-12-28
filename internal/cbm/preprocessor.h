#ifndef CBM_PREPROCESSOR_H
#define CBM_PREPROCESSOR_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* #1989: build-system export macros (UE "<MOD>_API", CMake generate_export_header
 * "<lib>_EXPORT", ...) are defined empty on the real compile command line but are
 * invisible to tree-sitter, so `class MOD_API Foo` misparses with the macro token
 * as the type name. The preprocessed second pass predefines the conventional
 * export-macro-shaped identifiers found in a source file as empty, mirroring the
 * real build line. The candidate list is bounded. */
#define CBM_EXPORT_MACRO_MAX 32
#define CBM_EXPORT_MACRO_NAME_MAX 96

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t expanded_offset;
    uint32_t source_offset;
    uint32_t source_line;
    uint32_t invocation_offset;
    uint32_t enum_offset;
    uint32_t length;
} CBMEnumNameSpelling;

typedef struct {
    uint32_t start, end; // Physical byte range of NAME(...), end exclusive.
    int header;          // Index into included_files, -1 for a local definition.
    int unique_local;    // A single local definition, without header overrides.
} CBMMacroInvocation;

typedef struct CBMPreprocessedSource {
    char *source;
    uint32_t *original_line_by_expanded_line; // 1-based; 0 means directive/unmapped.
    uint8_t *belongs_to_main_file;            // 1-based; true only for the original input file.
    int expanded_line_count;
    /* The repository files the #include lookup read (repository-relative,
     * sorted, each once), whether or not the run that followed includes kept
     * its expansion: the expansion depends on their bytes either way. */
    char **included_files;
    int included_count;
    CBMMacroInvocation *macro_calls; // Active, direct invocations in source order.
    size_t macro_call_count;
    struct CBMCLinkage *linkage; // Active C-family declarations and macro spellings.
    uint32_t *string_joins;      // Whitespace between concatenated strings involving a macro call.
    size_t string_join_count;
    uint32_t iterator_include;       // Wrapper opening quote, 0 if absent, UINT32_MAX if unsafe.
    int trusted_expansion;           // Physical lines, no discarded run or computed include.
    CBMEnumNameSpelling *enum_names; // Exact local spellings, in expanded byte order.
    size_t enum_name_count;
    uint32_t *test_heads; // Expanded offsets of the static keyword emitted by TEST.
    size_t test_head_count;
} CBMPreprocessedSource;

enum {
    CBM_CPP_MULTIPLE_DECLS = 2,
    CBM_CPP_EXTERNAL_DECLARATION = 3,
    CBM_CPP_SCALAR_VOID = 1,
    CBM_CPP_SCALAR_CHAR32 = 11,
    CBM_CPP_SCALAR_SIGNED_CHAR = 16,
    CBM_CPP_SCALAR_LONG_DOUBLE = 23,
    CBM_CPP_RESULT_PREFIX = 2,
};

unsigned cbm_cpp_scalar_word(const char *name, size_t length);
unsigned cbm_cpp_scalar_add_word(unsigned words, unsigned word);
unsigned cbm_cpp_scalar_code(unsigned words);

/* One flag digit, one return type, then one letter per by-value parameter.
 * Exact comparison and argument counting work for any declaration length. */
int cbm_cpp_scalar_result_signature(unsigned words, int nothrow, char *out);

// A NULL spelling means the original call did not survive as a single identifier.
typedef struct CBMCCallee {
    uint32_t start;
    int header_linkage; // -1 internal, 0 unproven, 1 external, or a CBM_CPP_* declaration state.
    const char *name;
    size_t cpp_signature_offset; // Zero means no proven signature.
} CBMCCallee;

size_t cbm_preprocessed_callees(const CBMPreprocessedSource *pp, CBMCCallee *out);
size_t cbm_preprocessed_signatures(const CBMPreprocessedSource *pp, const char **out);
int cbm_preprocessed_header_linkage(const CBMPreprocessedSource *pp, const char *name);
int cbm_preprocessed_cpp_header_guard(const CBMPreprocessedSource *pp, const char *name);
void cbm_preprocessed_confirm_cpp_raw_call(CBMPreprocessedSource *pp, uint32_t start);
void cbm_preprocessed_confirm_cpp_expanded_call(CBMPreprocessedSource *pp, uint32_t start,
                                                uint32_t end, const char *name);
uint32_t cbm_preprocessed_cpp_raw_call(const CBMPreprocessedSource *pp, uint32_t start,
                                       uint32_t end);

const CBMEnumNameSpelling *cbm_preprocessed_enum_name(const CBMPreprocessedSource *pp,
                                                      uint32_t expanded_offset);

/* Supplies the files of the indexed repository to the #include lookup of the
 * preprocessed pass. rel_path is relative to the repository root, '/'-separated
 * and normalised. read returns a buffer of *out_len bytes, handed back to
 * release once consumed, or NULL when the repository holds no such file. */
typedef struct {
    char *(*read)(const void *userdata, const char *rel_path, size_t *out_len);
    void (*release)(const void *userdata, char *data);
    const void *userdata;
} CBMIncludeReader;

// Collect conventional export-macro-shaped identifiers (ALL_CAPS ending in
// _API/_EXPORT/_IMPORT/_DLLEXPORT/_DEPRECATED, with at most one trailing
// underscore as in GTEST_API_) from the source, up to max_out unique names.
// Returns the number of names stored in out.
int cbm_export_macro_candidates(const char *source, int source_len,
                                char (*out)[CBM_EXPORT_MACRO_NAME_MAX], int max_out);

// Preprocess C/C++ source: expand macros, evaluate #ifdef. #include is not
// followed (no include reader): every included header contributes nothing.
// Returns malloc-allocated expanded source, or NULL if no expansion needed/on failure.
// extra_defines: NULL-terminated array of "NAME=VALUE" strings (can be NULL).
// include_paths: kept for API compatibility; not consulted (see cbm_preprocess_with_map).
// The returned string must be freed with cbm_preprocess_free().
char *cbm_preprocess(const char *source, int source_len, const char *filename,
                     const char **extra_defines, const char **include_paths, int cpp_mode);

// Preprocess and return source plus expanded-line -> original-line ownership map.
// filename is the file's path relative to the indexed repository root. Quoted
// #include and __has_include names resolve through `reader` only, in the
// including file's directory within the repository root; a NULL reader
// resolves nothing. Angle-bracket names and computed #include lines resolve to
// nothing, and include_paths is not consulted, so the expansion is a function
// of the indexed tree alone. The expanded buffer holds the main file's own
// tokens only: what an included header defines (macros, #if state) shapes it,
// but the header's body is not part of it; the header is indexed as its own
// file. When the run that follows includes ends in #error (or another stop that
// discards the expansion), the file falls back to its expansion without includes.
// For files with only quoted includes to evaluate, the result carries read
// dependencies and macro calls, with NULL source and line maps.
// Returns NULL if no preprocessing is needed or preprocessing fails.
// Free with cbm_preprocessed_source_free().
CBMPreprocessedSource *cbm_preprocess_with_map(const char *source, int source_len,
                                               const char *filename, const char **extra_defines,
                                               const char **include_paths, int cpp_mode,
                                               const CBMIncludeReader *reader);
/* Same C expansion, with additional evidence needed only for damaged RAW trees. */
CBMPreprocessedSource *cbm_preprocess_c_recovery(const char *source, int source_len,
                                                 const char *filename, const char **extra_defines,
                                                 const CBMIncludeReader *reader);

// Free preprocessed source returned by cbm_preprocess.
void cbm_preprocess_free(char *expanded);

// Free preprocessed source and line maps returned by cbm_preprocess_with_map.
void cbm_preprocessed_source_free(CBMPreprocessedSource *pp);

#ifdef __cplusplus
}
#endif

#endif // CBM_PREPROCESSOR_H
