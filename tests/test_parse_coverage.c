/*
 * test_parse_coverage.c — Reproduce-first suite for the best-effort
 * parse-coverage signal (#963, Signal A).
 *
 * ── The gap being reproduced ────────────────────────────────────────────────
 * When tree-sitter hits a construct it cannot parse (ERROR/MISSING nodes in
 * the tree), extraction silently drops every definition inside the failed
 * region — the file looks fully indexed but is not. `ts_node_has_error(root)`
 * detects this, yet nothing consumed it: CBMFileResult gained the fields
 * parse_incomplete / error_ranges / error_region_count, but the parse site in
 * cbm_extract_file_impl never sets them.
 *
 * Canonical trigger: the preprocessor-blind #ifdef-split-brace pattern in C —
 * both branches open `fn(...) {` and share ONE closing brace, so the raw text
 * is brace-unbalanced → ERROR node → the guarded function never becomes a
 * Function node while neighbors extract fine.
 *
 * ── The contract these tests enforce ────────────────────────────────────────
 *   RED  (unfixed): parse_incomplete is never set → flagged-file tests fail.
 *   GREEN (fixed):  cbm_extract_file sets parse_incomplete=true iff the tree
 *                   contains ERROR/MISSING nodes, records the 1-based line
 *                   ranges of the TOP-MOST error regions ("start-end,..."),
 *                   bounded by the 256-region cap, and clean files stay
 *                   completely unflagged (no false positives).
 *
 * BEST-EFFORT framing (must never be weakened the other way): a flag means
 * "constructs here were dropped — prefer grep"; the ABSENCE of a flag is NOT
 * a completeness guarantee. These tests only pin down the detectable class.
 */

#include "test_framework.h"
#include "cbm.h"
#include "lang_specs.h"
#include "preprocessor.h"
#include "sql_values.h"        /* #1735 value-row scanner */
#include "sqlite3.h"
#include "foundation/compat.h" /* cbm_setenv / cbm_unsetenv */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* Convenience extract wrapper (same shape as test_extraction_imports.c). */
static CBMFileResult *do_extract(const char *src, CBMLanguage lang, const char *path) {
    return cbm_extract_file(src, (int)strlen(src), lang, "covproj", path, 0, NULL, NULL);
}

/* Return 1 if any extracted definition has the given short name. */
static int has_def(CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* ── Fixtures ─────────────────────────────────────────────────────────────── */

/* #ifdef-split-brace: both branches open `guarded(...) {`, one shared `}`.
 * Preprocessor-blind parse sees unbalanced braces → ERROR region around
 * lines 5–11; ok_before/ok_after remain extractable. */
static const char *C_IFDEF_SPLIT = "#include <stdio.h>\n"                      /* 1 */
                                   "\n"                                        /* 2 */
                                   "void ok_before(void) { printf(\"a\"); }\n" /* 3 */
                                   "\n"                                        /* 4 */
                                   "#ifdef FEATURE_A\n"                        /* 5 */
                                   "static int guarded(int x) {\n"             /* 6 */
                                   "#else\n"                                   /* 7 */
                                   "static int guarded_alt(int x) {\n"         /* 8 */
                                   "#endif\n"                                  /* 9 */
                                   "    return x + 1;\n"                       /* 10 */
                                   "}\n"                                       /* 11 */
                                   "\n"                                        /* 12 */
                                   "void ok_after(void) { printf(\"b\"); }\n"; /* 13 */

static const char *C_CLEAN = "#include <stdio.h>\n"
                             "\n"
                             "void alpha(void) { printf(\"a\"); }\n"
                             "\n"
                             "static int beta(int x) {\n"
                             "    return x + 1;\n"
                             "}\n";

/* `def broken(:` parses with an ERROR region, but tree-sitter error recovery
 * still yields the `broken` function def — a DEFINITELY RECOVERED miss. */
static const char *PY_BROKEN_RECOVERED = "def ok():\n"
                                         "    return 1\n"
                                         "\n"
                                         "def broken(:\n"
                                         "    pass\n"
                                         "\n"
                                         "def ok2():\n"
                                         "    return 2\n";

/* Pure operator garbage between defs: an ERROR region no def walker can
 * recover anything from — a genuine, unrecovered miss. */
static const char *PY_GARBAGE = "def ok():\n"
                                "    return 1\n"
                                "\n"
                                "%%% ((( garbage ))) %%%\n"
                                "??? !!!\n"
                                "\n"
                                "def ok2():\n"
                                "    return 2\n";

static const char *PY_CLEAN = "def ok():\n"
                              "    return 1\n"
                              "\n"
                              "def ok2():\n"
                              "    return 2\n";

/* #1610 fixtures follow. Refinement fixtures live here so they sit beside the
 * split-brace fixture they build on. */

/* Same split-brace shape as C_IFDEF_SPLIT, plus real garbage further down.
 * Guards against over-suppression: the preprocessor explains the guarded
 * region but explains nothing about the garbage, so BOTH must stay flagged
 * and they must be reported as two separate ranges, not one big one. */
static const char *C_IFDEF_SPLIT_PLUS_GARBAGE = "#include <stdio.h>\n"              /* 1 */
                                                "\n"                                /* 2 */
                                                "void ok_before(void) { }\n"        /* 3 */
                                                "\n"                                /* 4 */
                                                "#ifdef FEATURE_A\n"                /* 5 */
                                                "static int guarded(int x) {\n"     /* 6 */
                                                "#else\n"                           /* 7 */
                                                "static int guarded_alt(int x) {\n" /* 8 */
                                                "#endif\n"                          /* 9 */
                                                "    return x + 1;\n"               /* 10 */
                                                "}\n"                               /* 11 */
                                                "\n"                                /* 12 */
                                                "%%% ((( &&& ))) %%%\n"             /* 13 */
                                                "\n"                                /* 14 */
                                                "void ok_after(void) { }\n";        /* 15 */

/* Perl formats have a line-oriented body terminated by a lone dot.  The
 * following named sub pins the important recovery boundary: a grammar must
 * both accept the format and resume normal declaration parsing afterwards. */
static const char *PERL_FORMAT_WITH_FOLLOWING_SUB = "package Report;\n"
                                                    "format REPORT =\n"
                                                    "@<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<\n"
                                                    "$headline\n"
                                                    ".\n"
                                                    "sub after_format { return 1; }\n";

/* A grammar refresh must not hide real Perl syntax loss. */
static const char *PERL_MALFORMED = "package Broken;\n"
                                    "sub before_error { return 1; }\n"
                                    "} ] } ]\n"
                                    "sub after_error { return 2; }\n";

/* #1261: a `Language = python` method body is lexed by the ObjectScript
 * grammar's external scanner. Up to intersystems/tree-sitter-objectscript
 * a7ffcdf it only balanced braces, so a brace inside a Python string, comment
 * or docstring ran the body past its closing `}` and the following methods were
 * lost in an ERROR region. Since upstream v1.9.15 the scanner lexes these
 * bodies with Python's string, triple-quote and `#`-comment rules. */
static const char *OBJECTSCRIPT_PYTHON_BODY_BRACES =
    "Class Demo.Py Extends %RegisteredObject\n"
    "{\n"
    "ClassMethod Fmt() As %String [ Language = python ]\n"
    "{\n"
    "    s = \"open { only\"\n"
    "    return s\n"
    "}\n"
    "ClassMethod Note() As %String [ Language = python ]\n"
    "{\n"
    "    # a } in a comment\n"
    "    return 'x'\n"
    "}\n"
    "ClassMethod Doc() As %String [ Language = python ]\n"
    "{\n"
    "    \"\"\"docstring with { and no close\"\"\"\n"
    "    return 'y'\n"
    "}\n"
    "ClassMethod After() As %String\n"
    "{\n"
    "    Quit \"after\"\n"
    "}\n"
    "}\n";

/* The refreshed scanner must still report a Python body that never closes. */
static const char *OBJECTSCRIPT_PYTHON_BODY_UNCLOSED =
    "Class Demo.Broken Extends %RegisteredObject\n"
    "{\n"
    "ClassMethod Fmt() As %String [ Language = python ]\n"
    "{\n"
    "    return \"x\"\n";

/* ── Tests ────────────────────────────────────────────────────────────────── */

TEST(c_ifdef_split_brace_sets_parse_incomplete) {
    CBMFileResult *r = do_extract(C_IFDEF_SPLIT, CBM_LANG_C, "split.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error); /* parse succeeded — this is the silent-partial class */
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 1);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_GT((int)strlen(r->error_ranges), 0);
    cbm_free_result(r);
    PASS();
}

TEST(c_ifdef_split_brace_neighbors_still_extracted) {
    /* Documents WHY the flag matters: the file is partially indexed —
     * neighbors extract, so nothing else hints at the dropped region. */
    CBMFileResult *r = do_extract(C_IFDEF_SPLIT, CBM_LANG_C, "split.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "ok_before"));
    ASSERT_TRUE(r->parse_incomplete);
    cbm_free_result(r);
    PASS();
}

TEST(c_error_range_points_at_failed_region) {
    /* The recorded range must overlap the #ifdef construct (lines 5–11) so an
     * agent can be pointed at the exact unparsed region. Format is
     * "start-end[,start-end...]", 1-based, inclusive. */
    CBMFileResult *r = do_extract(C_IFDEF_SPLIT, CBM_LANG_C, "split.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    unsigned int start = 0;
    unsigned int end = 0;
    ASSERT_EQ(sscanf(r->error_ranges, "%u-%u", &start, &end), 2);
    ASSERT_GTE(start, 1u);
    ASSERT_LTE(start, 11u); /* starts at or before the region's last line */
    ASSERT_GTE(end, 5u);    /* ends at or after the region's first line   */
    ASSERT_LTE(end, 13u);   /* never past EOF */
    ASSERT_LTE(start, end);
    cbm_free_result(r);
    PASS();
}

TEST(c_clean_file_not_flagged) {
    /* No false positives: a clean parse must stay completely unflagged. */
    CBMFileResult *r = do_extract(C_CLEAN, CBM_LANG_C, "clean.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_NULL(r->error_ranges);
    ASSERT_TRUE(has_def(r, "alpha"));
    ASSERT_TRUE(has_def(r, "beta"));
    cbm_free_result(r);
    PASS();
}

TEST(py_unrecovered_garbage_sets_parse_incomplete) {
    CBMFileResult *r = do_extract(PY_GARBAGE, CBM_LANG_PYTHON, "garbage.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 1);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(has_def(r, "ok")); /* partial: clean defs still extracted */
    cbm_free_result(r);
    PASS();
}

TEST(py_recovered_def_not_flagged) {
    /* Recovery subtraction: `def broken(:` produces an ERROR region, but the
     * def walker still recovers `broken` covering the whole region — the
     * construct IS in the graph, so flagging it would be a false miss. */
    CBMFileResult *r = do_extract(PY_BROKEN_RECOVERED, CBM_LANG_PYTHON, "broken.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "broken")); /* the recovery that justifies unflagging */
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

TEST(py_clean_file_not_flagged) {
    CBMFileResult *r = do_extract(PY_CLEAN, CBM_LANG_PYTHON, "clean.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

/* Read the trailing "+<N>" truncation marker off a range string. Returns N, or
 * 0 when the string carries no marker. */
static int ranges_dropped_marker(const char *ranges) {
    const char *plus = ranges ? strrchr(ranges, '+') : NULL;
    if (!plus || !isdigit((unsigned char)plus[1])) {
        return 0;
    }
    return atoi(plus + 1);
}

TEST(error_region_cap_is_honored) {
    /* Pathological input: many separate unrecoverable garbage blocks
     * interleaved with valid defs. The collector must stay bounded by its
     * 256-region cap (matches CBM_MAX_ERROR_REGIONS in cbm.c) — pathological
     * input can't blow up the report, and the flag itself still fires. */
    enum { GARBAGE_BLOCKS = 400, LINE_CAP = 256 };
    char *src = (char *)malloc(GARBAGE_BLOCKS * 96 + 1);
    ASSERT_NOT_NULL(src);
    size_t off = 0;
    for (int i = 0; i < GARBAGE_BLOCKS; i++) {
        off += (size_t)snprintf(
            src + off, 96, "def ok%d():\n    return %d\n%%%%%% garbage%d ((( %%%%%%\n", i, i, i);
    }
    CBMFileResult *r = do_extract(src, CBM_LANG_PYTHON, "many_errors.py");
    free(src);
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 1);
    ASSERT_LTE(r->error_region_count, LINE_CAP);
    ASSERT_NOT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

/* A clipped range list must say so. 400 garbage blocks overrun the 256-region
 * cap, so the report keeps 256 ranges and ends with a "+<N>" marker naming the
 * number thrown away. Without the marker the short list reads as a complete
 * one, which is the whole defect this guards. */
TEST(error_region_cap_reports_what_it_dropped) {
    enum { GARBAGE_BLOCKS = 400, LINE_CAP = 256 };
    char *src = (char *)malloc(GARBAGE_BLOCKS * 96 + 1);
    ASSERT_NOT_NULL(src);
    size_t off = 0;
    for (int i = 0; i < GARBAGE_BLOCKS; i++) {
        off += (size_t)snprintf(
            src + off, 96, "def ok%d():\n    return %d\n%%%%%% garbage%d ((( %%%%%%\n", i, i, i);
    }
    CBMFileResult *r = do_extract(src, CBM_LANG_PYTHON, "cap_marker.py");
    free(src);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(r->error_ranges);
    /* The cap bound, so the kept list is full and the marker is present. */
    ASSERT_EQ(r->error_region_count, LINE_CAP);
    int dropped = ranges_dropped_marker(r->error_ranges);
    ASSERT_GTE(dropped, 1);
    /* Every block produces at most one region, so the total cannot exceed the
     * number of blocks — a marker that overcounts would fail here. */
    ASSERT_LTE(r->error_region_count + dropped, GARBAGE_BLOCKS);
    /* The marker is a SUFFIX: nothing follows it, or a reader stops early and
     * silently loses every range after it. */
    const char *plus = strrchr(r->error_ranges, '+');
    ASSERT_NOT_NULL(plus);
    for (const char *c = plus + 1; *c; c++) {
        ASSERT_TRUE(isdigit((unsigned char)*c));
    }
    cbm_free_result(r);
    PASS();
}

/* Inverse guard: a file that stays under the cap must carry NO marker, or
 * every ordinary report would look clipped. */
TEST(uncapped_ranges_carry_no_marker) {
    const char *src = "def ok():\n    return 1\n%%% garbage (((\ndef ok2():\n    return 2\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_PYTHON, "small.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_EQ(ranges_dropped_marker(r->error_ranges), 0);
    ASSERT_NULL(strchr(r->error_ranges, '+'));
    cbm_free_result(r);
    PASS();
}

/* Trailing recovered functions AFTER the failed #ifdef region must not
 * unflag it: recovery evidence must originate INSIDE the region, and the
 * unrecovered lines (the first branch's `guarded`) keep it flagged. */
TEST(c_trailing_recovered_defs_keep_flag) {
    const char *src = "void ok_before(void) { }\n"
                      "#ifdef A\n"
                      "static int guarded(int x) {\n"
                      "#else\n"
                      "static int guarded_alt(int x) {\n"
                      "#endif\n"
                      "    return x + 1;\n"
                      "}\n"
                      "void ok_after(void) { }\n"
                      "static int nested_ok(int y) { return y; }\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_C, "probe.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "guarded_alt")); /* partial recovery inside the region */
    ASSERT_TRUE(r->parse_incomplete);       /* ...but `guarded` is still lost */
    ASSERT_GTE(r->error_region_count, 1);
    cbm_free_result(r);
    PASS();
}

/* ── Suite ────────────────────────────────────────────────────────────────── */

/* ── #1610: a missing FINAL NEWLINE is not a parse failure ────────────────────
 *
 * A file that does not end with "\n" leaves the grammar's mandatory line
 * terminator MISSING. That node is ZERO-WIDTH and sits at EOF: the parser
 * consumed no source for it, so by construction nothing was dropped — no
 * construct can live in a zero-byte span. Every instruction still parses.
 *
 * Reported on #1610 for Dockerfile, where a reporter proved with a byte-exact
 * matrix that the trigger is independent of BOM, CRLF/LF, exec-form vs
 * shell-form and file length — it is purely the absent final newline.
 *
 * It was never Dockerfile-specific: tcl, fish, gomod and hyprlang flag the same
 * way, while ini, fsharp, beancount and others do NOT — only because those
 * grammars declare the terminator token hidden rather than visible. Whether a
 * user saw a phantom parse_partial came down to a grammar-authoring accident.
 *
 * The cost was not cosmetic: a phantom flag writes a "<project>::missed" shadow
 * row, and until #1609 that row removed the whole project from cross-repo
 * linking, as source AND as target. */
TEST(dockerfile_missing_final_newline_not_flagged_issue1610) {
    const char *src = "FROM mcr.microsoft.com/dotnet/aspnet:8.0\n"
                      "ENTRYPOINT [\"dotnet\", \"App.dll\"]"; /* deliberately no \n */
    CBMFileResult *r = do_extract(src, CBM_LANG_DOCKERFILE, "Dockerfile");
    ASSERT_NOT_NULL(r);
    bool flagged = r->parse_incomplete;
    cbm_free_result(r);
    if (flagged) {
        FAIL("a Dockerfile lacking only its final newline must not be parse_partial");
    }
    PASS();
}

/* The same bytes WITH the newline must stay clean — pins the equivalence the
 * reporter's matrix proved, so a future change cannot "fix" one by breaking the
 * other. */
TEST(dockerfile_with_final_newline_still_clean_issue1610) {
    const char *src = "FROM mcr.microsoft.com/dotnet/aspnet:8.0\n"
                      "ENTRYPOINT [\"dotnet\", \"App.dll\"]\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_DOCKERFILE, "Dockerfile");
    ASSERT_NOT_NULL(r);
    bool flagged = r->parse_incomplete;
    cbm_free_result(r);
    if (flagged) {
        FAIL("a terminated Dockerfile must not be parse_partial");
    }
    PASS();
}

/* #1746: on Windows, a Dockerfile whose final instruction is followed by one
 * ASCII space and then EOF was reported as parse_partial. */
TEST(dockerfile_trailing_space_at_eof_not_flagged_issue1746) {
    const char *src = "FROM scratch\nENTRYPOINT [\"a\"] ";
    CBMFileResult *r = do_extract(src, CBM_LANG_DOCKERFILE, "Dockerfile");
    ASSERT_NOT_NULL(r);
    bool flagged = r->parse_incomplete;
    if (flagged) {
        fprintf(stderr, "  exact issue #1746 fixture flagged: ranges=%s\n",
                r->error_ranges ? r->error_ranges : "(none)");
    }
    cbm_free_result(r);
    if (flagged) {
        FAIL("trailing horizontal whitespace at Dockerfile EOF must not be parse_partial");
    }
    PASS();
}

/* The same bytes WITH the LF must stay clean. This is a separate test so the
 * control executes even while the exact affected fixture is RED. */
TEST(dockerfile_trailing_space_with_final_newline_clean_issue1746) {
    const char *src = "FROM scratch\nENTRYPOINT [\"a\"] \n";
    CBMFileResult *r = do_extract(src, CBM_LANG_DOCKERFILE, "Dockerfile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    cbm_free_result(r);
    PASS();
}

/* Removing the trailing space while retaining EOF must also stay clean. */
TEST(dockerfile_without_trailing_space_at_eof_clean_issue1746) {
    const char *src = "FROM scratch\nENTRYPOINT [\"a\"]";
    CBMFileResult *r = do_extract(src, CBM_LANG_DOCKERFILE, "Dockerfile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    cbm_free_result(r);
    PASS();
}

/* The reporter also observed the same failure when the first line uses CRLF. */
TEST(dockerfile_crlf_trailing_space_at_eof_not_flagged_issue1746) {
    const char *src = "FROM scratch\r\nENTRYPOINT [\"a\"] ";
    CBMFileResult *r = do_extract(src, CBM_LANG_DOCKERFILE, "Dockerfile");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    cbm_free_result(r);
    PASS();
}

/* Language-general, not a Dockerfile patch: these four were each proven to flag
 * on a stripped trailing newline. */
TEST(missing_final_newline_not_flagged_across_grammars_issue1610) {
    struct {
        const char *src;
        CBMLanguage lang;
        const char *path;
    } cases[] = {
        {"proc foo {} {}\nproc bar {} {}", CBM_LANG_TCL, "a.tcl"},
        {"function foo\n  echo hi\nend", CBM_LANG_FISH, "a.fish"},
        {"module example.com/m\n\ngo 1.21", CBM_LANG_GOMOD, "go.mod"},
        {"general {\n  gaps_in = 5\n}", CBM_LANG_HYPRLANG, "hypr.conf"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = do_extract(cases[i].src, cases[i].lang, cases[i].path);
        ASSERT_NOT_NULL(r);
        bool flagged = r->parse_incomplete;
        if (flagged) {
            fprintf(stderr, "  %s flagged: ranges=%s\n", cases[i].path,
                    r->error_ranges ? r->error_ranges : "(none)");
        }
        cbm_free_result(r);
        if (flagged) {
            FAIL("an unterminated final line must not be parse_partial in any grammar");
        }
    }
    PASS();
}

/* GUARD (the reason this suppression is safe rather than convenient): the rule
 * is ZERO-WIDTH AT EOF only. A real failure earlier in the file must still be
 * reported, and its range must name the broken line — not be swallowed along
 * with the terminator. */
TEST(real_error_before_eof_still_flagged_without_final_newline_issue1610) {
    /* Built from C_IFDEF_SPLIT, the fixture this suite already proves is
     * flagged, with its trailing newline removed. Two conditions now hold at
     * once: a genuine width-bearing ERROR mid-file, AND an unterminated last
     * line. Suppressing the EOF terminator must not swallow the real one. */
    size_t n = strlen(C_IFDEF_SPLIT);
    char *unterminated = (char *)malloc(n + 1);
    ASSERT_NOT_NULL(unterminated);
    memcpy(unterminated, C_IFDEF_SPLIT, n);
    unterminated[n - 1] = '\0'; /* drop the final newline */

    CBMFileResult *r = do_extract(unterminated, CBM_LANG_C, "split.c");
    free(unterminated);
    ASSERT_NOT_NULL(r);
    bool flagged = r->parse_incomplete;
    bool has_ranges = r->error_ranges != NULL;
    cbm_free_result(r);
    if (!flagged) {
        FAIL("a real mid-file parse failure must still be reported when the file also lacks its "
             "final newline");
    }
    if (!has_ranges) {
        FAIL("a reported failure must still name its line range");
    }
    PASS();
}

/* GUARD: a MISSING/ERROR node WITH WIDTH at EOF is a genuine loss and must
 * still be flagged. The construct here is broken whether or not the line is
 * terminated, so neither the zero-width rule nor the virtual final newline
 * (#2078) may excuse it.
 *
 * This guard used a Makefile whose final recipe line lacks its newline, which
 * really did drop the recipe from the tree. Since #2078 the parser sees that
 * line terminated and the recipe parses, so there is no loss left to report --
 * see makefile_unterminated_recipe_is_parsed_issue2078. */
TEST(width_bearing_error_at_eof_still_flagged_issue1610) {
    const char *src = "def ok():\n    return 1\nx = (1,"; /* unclosed at EOF */
    CBMFileResult *r = do_extract(src, CBM_LANG_PYTHON, "eof.py");
    ASSERT_NOT_NULL(r);
    bool flagged = r->parse_incomplete;
    cbm_free_result(r);
    if (!flagged) {
        FAIL("a width-bearing parse failure at EOF must still be reported");
    }
    PASS();
}

/* #2078: the recipe the old #1610 guard lost is now parsed -- the file is not
 * flagged, with or without a trailing blank. */
TEST(makefile_unterminated_recipe_is_parsed_issue2078) {
    const char *cases[] = {"all:\n\techo hi", "all:\n\techo hi "};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = do_extract(cases[i], CBM_LANG_MAKEFILE, "Makefile");
        ASSERT_NOT_NULL(r);
        bool flagged = r->parse_incomplete;
        cbm_free_result(r);
        if (flagged) {
            FAIL("an unterminated final recipe line must parse like a terminated one");
        }
    }
    PASS();
}

/* #1838: tree-sitter-perl v1.0.0 rejects a valid line-oriented format and
 * reports the file as partial.  The supported upstream v1.2.1 grammar accepts
 * the format and preserves declaration extraction beyond its dot terminator. */
TEST(perl_format_followed_by_named_sub_is_complete_issue1838) {
    CBMFileResult *r = do_extract(PERL_FORMAT_WITH_FOLLOWING_SUB, CBM_LANG_PERL, "report.pl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    bool partial = r->parse_incomplete;
    int error_regions = r->error_region_count;
    bool has_error_ranges = r->error_ranges != NULL;
    bool has_following_sub = has_def(r, "after_format");
    if (partial || error_regions != 0 || has_error_ranges || !has_following_sub) {
        fprintf(stderr, "  Perl format result: partial=%d regions=%d ranges=%s following_sub=%d\n",
                partial, error_regions, r->error_ranges ? r->error_ranges : "(none)",
                has_following_sub);
        cbm_free_result(r);
        FAIL("a valid Perl format and its following named sub must parse completely");
    }
    cbm_free_result(r);
    PASS();
}

TEST(perl_malformed_source_remains_partial_issue1838) {
    CBMFileResult *r = do_extract(PERL_MALFORMED, CBM_LANG_PERL, "broken.pl");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 1);
    ASSERT_NOT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

TEST(objectscript_python_body_braces_parse_completely_issue1261) {
    CBMFileResult *r =
        do_extract(OBJECTSCRIPT_PYTHON_BODY_BRACES, CBM_LANG_OBJECTSCRIPT_UDL, "Py.cls");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    bool partial = r->parse_incomplete;
    int error_regions = r->error_region_count;
    bool all_methods =
        has_def(r, "Fmt") && has_def(r, "Note") && has_def(r, "Doc") && has_def(r, "After");
    if (partial || error_regions != 0 || !all_methods) {
        fprintf(stderr,
                "  ObjectScript Python-body result: partial=%d regions=%d ranges=%s "
                "Fmt=%d Note=%d Doc=%d After=%d\n",
                partial, error_regions, r->error_ranges ? r->error_ranges : "(none)",
                has_def(r, "Fmt"), has_def(r, "Note"), has_def(r, "Doc"), has_def(r, "After"));
        cbm_free_result(r);
        FAIL("braces inside Python strings, comments and docstrings must not run a "
             "Language = python body past its closing brace");
    }
    cbm_free_result(r);
    PASS();
}

TEST(objectscript_unclosed_python_body_remains_partial_issue1261) {
    CBMFileResult *r =
        do_extract(OBJECTSCRIPT_PYTHON_BODY_UNCLOSED, CBM_LANG_OBJECTSCRIPT_UDL, "Broken.cls");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 1);
    cbm_free_result(r);
    PASS();
}

/* ── #1746: trailing blanks before EOF are still just an absent newline ───────
 *
 * #1610 suppressed the zero-width MISSING terminator but tested for it with
 * `end == source_len`. Trailing blanks are extras owned by no node, so
 * `ENTRYPOINT ["a"] ` + EOF parks it at [29,29) while source_len is 30.
 *
 * The reporter's byte-exact controls pin the trigger to the PAIR: `] ` + EOF
 * flags, `] ` + newline is clean, `]` + EOF is clean. */
TEST(dockerfile_trailing_blank_at_eof_not_flagged_issue1746) {
    const char *cases[] = {
        "FROM scratch\nENTRYPOINT [\"a\"] ",     /* space + EOF — the report */
        "FROM scratch\nENTRYPOINT [\"a\"]\t",    /* tab + EOF */
        "FROM scratch\nENTRYPOINT [\"a\"]\v",    /* vertical tab + EOF */
        "FROM scratch\nENTRYPOINT [\"a\"]\f",    /* form feed + EOF */
        "FROM scratch\nENTRYPOINT [\"a\"]  \t ", /* run of blanks + EOF */
        "FROM scratch\nENTRYPOINT [\"a\"] \r",   /* CRLF file truncated to CR */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = do_extract(cases[i], CBM_LANG_DOCKERFILE, "Dockerfile");
        ASSERT_NOT_NULL(r);
        bool flagged = r->parse_incomplete;
        if (flagged) {
            fprintf(stderr, "  case %zu flagged: ranges=%s\n", i,
                    r->error_ranges ? r->error_ranges : "(none)");
        }
        cbm_free_result(r);
        if (flagged) {
            FAIL("trailing blanks must not turn an absent final newline into parse_partial");
        }
    }
    PASS();
}

/* GUARD: widening the tail must not swallow a genuine mid-file failure just
 * because the file happens to end in blanks. */
TEST(real_error_before_eof_still_flagged_with_trailing_blank_issue1746) {
    size_t n = strlen(C_IFDEF_SPLIT);
    char *buf = (char *)malloc(n + 1);
    ASSERT_NOT_NULL(buf);
    memcpy(buf, C_IFDEF_SPLIT, n + 1);
    buf[n - 1] = ' '; /* final newline becomes a blank */

    CBMFileResult *r = do_extract(buf, CBM_LANG_C, "split.c");
    free(buf);
    ASSERT_NOT_NULL(r);
    bool flagged = r->parse_incomplete;
    bool has_ranges = r->error_ranges != NULL;
    cbm_free_result(r);
    if (!flagged) {
        FAIL("a real mid-file parse failure must still be reported when the file ends in blanks");
    }
    if (!has_ranges) {
        FAIL("a reported failure must still name its line range");
    }
    PASS();
}

/* GUARD: a WIDTH-BEARING loss at EOF stays honest with a blank tail too, and
 * only zero-width nodes are excused. (Formerly the unterminated Makefile
 * recipe, which #2078 now parses -- see the #1610 guard above.) */
TEST(width_bearing_error_at_eof_still_flagged_with_trailing_blank_issue1746) {
    const char *src = "def ok():\n    return 1\nx = (1, ";
    CBMFileResult *r = do_extract(src, CBM_LANG_PYTHON, "eof.py");
    ASSERT_NOT_NULL(r);
    bool flagged = r->parse_incomplete;
    cbm_free_result(r);
    if (!flagged) {
        FAIL("a width-bearing parse failure at EOF must still be reported when the file ends in "
             "blanks");
    }
    PASS();
}

/* ── Phase 2: refine raw ranges with the preprocessed tree ──────────────────
 *
 * The raw parse sees both #ifdef branches at once, so its ERROR node covers
 * the whole guarded construct (lines 5-11). The PREPROCESSED parse sees only
 * the branch the preprocessor picked, and parses it clean. Every original
 * line that shows up clean in that second parse is therefore accounted for,
 * and reporting it as unparsed is false.
 *
 * What is left is the branch the preprocessor threw away — line 6 here. That
 * one really is missing from the graph, so it stays flagged. Directive lines
 * (#ifdef / #else / #endif) hold no construct, so a range never starts or
 * ends on one.
 */

/* Return 1 if the "a-b,c-d" range string covers 1-based `line`. */
static int ranges_cover_line(const char *ranges, unsigned int line) {
    const char *p = ranges;
    while (p && *p) {
        unsigned int s = 0, e = 0;
        if (sscanf(p, "%u-%u", &s, &e) == 2 && line >= s && line <= e) {
            return 1;
        }
        p = strchr(p, ',');
        if (p) {
            p++;
        }
    }
    return 0;
}

/* Total lines covered by every range in the string. */
static unsigned int ranges_total_span(const char *ranges) {
    const char *p = ranges;
    unsigned int total = 0;
    while (p && *p) {
        unsigned int s = 0, e = 0;
        if (sscanf(p, "%u-%u", &s, &e) == 2 && e >= s) {
            total += e - s + 1;
        }
        p = strchr(p, ',');
        if (p) {
            p++;
        }
    }
    return total;
}

TEST(c_ifdef_split_range_narrows_to_dropped_branch) {
    /* RED before the refinement: the raw range covers the whole 5-11
     * construct. GREEN after: only line 6, the branch the preprocessor did
     * not pick, is still reported. */
    CBMFileResult *r = do_extract(C_IFDEF_SPLIT, CBM_LANG_C, "split.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 6u)); /* dropped branch */
    ASSERT_LTE(ranges_total_span(r->error_ranges), 3u);  /* was 7 lines */
    cbm_free_result(r);
    PASS();
}

TEST(c_ifdef_split_range_excludes_lines_the_preprocessor_explained) {
    /* Lines 10 and 11 are the shared body and closing brace. They parse
     * clean once a branch is chosen, so pointing an agent at them is wrong. */
    CBMFileResult *r = do_extract(C_IFDEF_SPLIT, CBM_LANG_C, "split.c");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 10u));
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 11u));
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 3u)); /* ok_before */
    cbm_free_result(r);
    PASS();
}

TEST(c_ifdef_split_range_never_starts_on_a_directive) {
    /* Lines 5, 7 and 9 are bare #ifdef / #else / #endif. No construct can
     * live on them, so they must not appear in a range. */
    CBMFileResult *r = do_extract(C_IFDEF_SPLIT, CBM_LANG_C, "split.c");
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 5u));
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 7u));
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 9u));
    cbm_free_result(r);
    PASS();
}

TEST(c_refinement_does_not_suppress_real_garbage) {
    /* Anti-over-suppression. The preprocessor cannot explain line 13, so it
     * stays flagged even though the guarded region above it narrowed. */
    CBMFileResult *r = do_extract(C_IFDEF_SPLIT_PLUS_GARBAGE, CBM_LANG_C, "both.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 13u)); /* the garbage */
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 3u)); /* ok_before */
    cbm_free_result(r);
    PASS();
}

TEST(c_clean_file_stays_unflagged_after_refinement) {
    /* The refinement must never invent a range on a file that parses. */
    CBMFileResult *r = do_extract(C_CLEAN, CBM_LANG_C, "clean.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

/* The whole-file class, and the reason the parse_unusable kind exists.
 *
 * The Phase 2 refinement that narrows a whole-file range using the
 * preprocessed parse only runs for C, C++ and CUDA. A Python file whose root
 * node is ERROR gets no such help, so it still reports one range covering
 * every line — and one range over 80% of a file is not advice worth printing. */
TEST(python_whole_file_error_is_unusable) {
    const char *src = ")))\n((( \n]]] [[[\ndef x(:\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_PYTHON, "unparseable.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_TRUE(r->parse_unusable);
    ASSERT_EQ(r->error_region_count, 1);
    ASSERT_NOT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

/* Inverse guard, and the one that keeps the kind meaningful: a file with a
 * real but LOCAL parse failure must stay parse_partial. If this flipped, every
 * flagged file would say "read the source" and the ranges would stop earning
 * their keep. */
TEST(local_error_stays_partial_not_unusable) {
    const char *src = "def ok():\n    return 1\n%%% garbage (((\ndef ok2():\n    return 2\n"
                      "def ok3():\n    return 3\ndef ok4():\n    return 4\n"
                      "def ok5():\n    return 5\ndef ok6():\n    return 6\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_PYTHON, "local_error.py");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_FALSE(r->parse_unusable);
    cbm_free_result(r);
    PASS();
}

/* A clean file is neither. */
TEST(clean_file_is_neither_partial_nor_unusable) {
    CBMFileResult *r = do_extract(C_CLEAN, CBM_LANG_C, "clean_kinds.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_FALSE(r->parse_unusable);
    cbm_free_result(r);
    PASS();
}

/* The C file that started this work must NOT land in the unusable class. Its
 * whole-file range is exactly what Phase 2 broke up, so if this ever flips
 * back to true the refinement has stopped working. */
TEST(c_ifdef_split_is_partial_never_unusable) {
    CBMFileResult *r = do_extract(C_IFDEF_SPLIT, CBM_LANG_C, "split_kind.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_FALSE(r->parse_unusable);
    cbm_free_result(r);
    PASS();
}

/* A clean tree alone is not enough: #963 used to salvage a Variable named
 * "int", losing the declaration the caller was looking for. */
TEST(c_thread_local_declarators_issue963) {
    const char *src = "static _Thread_local int x = 1;\n"
                      "static _Thread_local int *p;\n"
                      "static _Thread_local char b[8];\n"
                      "static _Thread_local char *slots[3][2];\n"
                      "static _Thread_local void (*before_launch)(void);\n"
                      "static void prototype(void);\n"
                      "int *(*factory(void))(int);\n"
                      "int _Thread_local_suffix;\n"
                      "int _True;\n"
                      "int _Typedef;\n"
                      "int first = 3, *second, third[4], fourth(void), (*fifth)(int);\n"
                      "void f(void) { x = 1; }";
    CBMFileResult *r = do_extract(src, CBM_LANG_C, "tls.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->tree_has_error);
    ASSERT_FALSE(r->parse_incomplete);
    const char *names[] = {"x", "p", "b", "slots", "before_launch"};
    for (int line = 1; line <= 5; line++) {
        int found = 0;
        for (int i = 0; i < r->defs.count; i++) {
            CBMDefinition *d = &r->defs.items[i];
            if (d->start_line == line && strcmp(d->label, "Variable") == 0) {
                ASSERT_STR_EQ(names[line - 1], d->name);
                found++;
            }
        }
        ASSERT_EQ(found, 1);
    }
    ASSERT_FALSE(has_def(r, "int"));
    ASSERT_FALSE(has_def(r, "prototype"));
    ASSERT_FALSE(has_def(r, "factory"));
    ASSERT_TRUE(has_def(r, "_Thread_local_suffix"));
    ASSERT_TRUE(has_def(r, "_True"));
    ASSERT_TRUE(has_def(r, "_Typedef"));
    ASSERT_TRUE(has_def(r, "first"));
    ASSERT_TRUE(has_def(r, "second"));
    ASSERT_TRUE(has_def(r, "third"));
    ASSERT_FALSE(has_def(r, "fourth"));
    ASSERT_TRUE(has_def(r, "fifth"));
    ASSERT_TRUE(has_def(r, "f"));
    cbm_free_result(r);
    PASS();
}

TEST(c_storage_and_function_pointer_macros) {
    const char *src = "#include \"foundation/compat.h\"\n"
                      "#include <windows.h>\n"
                      "static CBM_TLS char bufs[3][8];\n"
                      "static CBM_TLS void (*hook)(int);\n"
                      "static _Atomic(const char *) value;\n"
                      "static _Atomic(hook_t) sink = 0;\n"
                      "_Atomic(int) counter;\n"
                      "struct state { _Atomic(Node *) head; };\n"
                      "typedef BOOL (WINAPI *query_fn)(HANDLE, BOOL*, PHANDLE);\n"
                      "typedef void (CALLBACK *callback_fn)(int);\n"
                      "int after(void) { return read_value(value); }\n"
                      "static CBM_TLS slot_t *current;\n"
                      "static CBM_TLS char (*lookup)[12];\n"
                      "static const char *note = \"CBM_TLS\";";
    CBMFileResult *r = do_extract(src, CBM_LANG_C, "storage.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->tree_has_error);
    const char *names[] = {"bufs", "hook", "value", "sink", "counter",
                           "head", "query_fn", "callback_fn", "after", "current", "lookup"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        ASSERT_TRUE(has_def(r, names[i]));
    ASSERT_FALSE(has_def(r, "HANDLE"));
    ASSERT_FALSE(has_def(r, "PHANDLE"));
    int calls = 0;
    for (int i = 0; i < r->calls.count; i++) {
        CBMCall *c = &r->calls.items[i];
        if (strcmp(c->callee_name, "read_value") != 0)
            continue;
        ASSERT_EQ(c->start_line, 11);
        ASSERT_EQ(c->site_start_byte, (uint32_t)(strstr(src, "read_value") - src));
        calls++;
    }
    ASSERT_EQ(calls, 1);
    cbm_free_result(r);
    PASS();
}

TEST(c_postfix_attributes_preserve_variable_spelling) {
    const char *src = "#include \"foundation/compat.h\"\n"
                      "static CBM_TLS int tls_count;\n"
                      "#ifdef _WIN32\n"
                      "extern const int slot;\n"
                      "static const void *const postfix_anchor __attribute__((used)) = &slot;\n"
                      "static void prototype(void) __attribute__((unused));\n"
                      "static const char *text = \"__attribute__((used))\";\n"
                      "#endif\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_C, "attributes.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->tree_has_error);
    ASSERT_TRUE(has_def(r, "tls_count"));
    ASSERT_TRUE(has_def(r, "text"));
    int found = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->label, "Variable") != 0)
            continue;
        ASSERT_TRUE(strcmp(d->name, "prototype") != 0);
        if (strcmp(d->name, "postfix_anchor") != 0)
            continue;
        ASSERT_EQ(d->start_line, 5);
        ASSERT_EQ(d->end_line, d->start_line);
        ASSERT_NOT_NULL(r->cached_tree);
        uint32_t start = (uint32_t)(strstr(src, d->name) - src);
        uint32_t end = start + (uint32_t)strlen(d->name);
        TSNode name = ts_node_named_descendant_for_byte_range(ts_tree_root_node(r->cached_tree),
                                                              start, end);
        ASSERT_FALSE(ts_node_is_null(name));
        ASSERT_STR_EQ(ts_node_type(name), "identifier");
        ASSERT_EQ(ts_node_start_byte(name), start);
        ASSERT_EQ(ts_node_end_byte(name), end);
        found++;
    }
    ASSERT_EQ(found, 1);
    cbm_free_result(r);

    src = "#include \"foundation/compat.h\"\n"
          "static CBM_TLS int tls_count;\n"
          "#ifdef _WIN32\n"
          "static const void *const broken __attribute__((used)) = &;\n"
          "#endif\n";
    r = do_extract(src, CBM_LANG_C, "invalid_attribute.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 4));
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 2));
    ASSERT_FALSE(has_def(r, "broken"));
    ASSERT_TRUE(has_def(r, "tls_count"));
    cbm_free_result(r);
    PASS();
}

TEST(c_declaration_recovery_keeps_real_errors) {
    const char *src = "#include \"foundation/compat.h\"\n"
                      "static _Thread_local int ok;\n"
                      "static CBM_TLS int items[3];\n"
                      "static _Thread_local int broken = ;\n"
                      "int after(void) { return 1; }\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_C, "bad.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 4));
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 3));
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 2));
    ASSERT_TRUE(has_def(r, "ok"));
    ASSERT_TRUE(has_def(r, "items"));
    ASSERT_TRUE(has_def(r, "after"));
    cbm_free_result(r);

    r = do_extract("typedef int LIB_TLS;\n"
                   "static LIB_TLS int invalid;\n"
                   "void bad(void) { _Atomic(T); }\n"
                   "void bad2(void) { _Atomic(T) + value; }\n",
                   CBM_LANG_C, "ambiguous.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 2));
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 3));
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 4));
    for (int i = 0; i < r->calls.count; i++)
        ASSERT_TRUE(strcmp(r->calls.items[i].callee_name, "_Atomic") != 0);
    cbm_free_result(r);

    r = do_extract("typedef int CALLBACK;\n"
                   "typedef _Atomic(CALLBACK *) atomic_ptr;\n"
                   "static _Atomic int regular;\n",
                   CBM_LANG_C, "atomic.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->tree_has_error);
    ASSERT_TRUE(has_def(r, "atomic_ptr"));
    ASSERT_TRUE(has_def(r, "regular"));
    cbm_free_result(r);

    r = do_extract("extern _Thread_local int shared;\n"
                   "extern _Atomic(hook_t) on_walk;\n"
                   "extern char *slots[3][2], *cursor, letters[10];\n"
                   "extern void (*callback)(int);\n"
                   "extern int ********************deep;\n"
                   "int (*factory(void))(int);\n",
                   CBM_LANG_CPP, "shared.h");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->tree_has_error);
    ASSERT_TRUE(has_def(r, "shared"));
    ASSERT_TRUE(has_def(r, "on_walk"));
    ASSERT_TRUE(has_def(r, "slots"));
    ASSERT_TRUE(has_def(r, "cursor"));
    ASSERT_TRUE(has_def(r, "letters"));
    ASSERT_TRUE(has_def(r, "callback"));
    ASSERT_TRUE(has_def(r, "deep"));
    ASSERT_FALSE(has_def(r, "factory"));
    cbm_free_result(r);
    PASS();
}

TEST(c_modifier_requires_unambiguous_header) {
    const char *cases[] = {
        "static CBM_TLS int invalid;\n",
        "#include \"other.h\"\nstatic CBM_TLS int invalid;\n",
        "#if 0\n#include \"foundation/compat.h\"\n#endif\nstatic CBM_TLS int invalid;\n",
        "#include \"foundation/compat.h\"\nstatic OTHER_TLS int invalid;\n",
        "#include \"foundation/compat.h\"\ntypedef int CBM_TLS;\nstatic CBM_TLS int invalid;\n",
        "#include \"foundation/compat.h\"\n#undef CBM_TLS\nstatic CBM_TLS int invalid;\n",
        "typedef int (CALLBACK *bad)(int);\n",
        "#if 0\n#include <windows.h>\n#endif\ntypedef int (WINAPI *bad)(int);\n",
        "#include <windows.h>\ntypedef int CALLBACK;\ntypedef int (CALLBACK *bad)(int);\n",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CBMFileResult *r = do_extract(cases[i], CBM_LANG_C, "shadow.c");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(r->tree_has_error);
        ASSERT_TRUE(r->parse_incomplete);
        cbm_free_result(r);
    }
    CBMFileResult *r = do_extract("#ifndef _WIN32\n#else\n#include <windows.h>\n"
                                  "typedef BOOL(WINAPI *query_fn)(HANDLE, BOOL*);\n#endif\n",
                                  CBM_LANG_C, "conditional.c");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->tree_has_error);
    ASSERT_TRUE(has_def(r, "query_fn"));
    cbm_free_result(r);
    r = do_extract("#ifdef _WIN32\n#include <windows.h>\n#else\n"
                   "typedef BOOL(WINAPI *bad_fn)(HANDLE, BOOL*);\n#endif\n"
                   "#ifdef _WIN32\ntypedef BOOL(WINAPI *ok_fn)(HANDLE, BOOL*);\n#endif\n",
                   CBM_LANG_C, "exclusive.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->tree_has_error);
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 4));
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 7));
    ASSERT_TRUE(has_def(r, "ok_fn"));
    cbm_free_result(r);
    PASS();
}

TEST(c_foreach_macro_keeps_calls_and_scopes) {
    const char *src = "#include <yyjson/yyjson.h>\n"
                      "#define OTHER yyjson_arr_foreach /* C#/F# */\n"
                      "void f(void) {\n"
                      "  yyjson_arr_foreach(get_array(), i, n, val) /* items */ {\n"
                      "    yyjson_obj_foreach(val, j, m, key, item) { consume(item); }\n"
                      "    next_item();\n"
                      "  }\n"
                      "  yyjson_mut_arr_foreach(a, i, n, val) { mutate(val); }\n"
                      "  yyjson_mut_obj_foreach(o, j, m, key, val) { update(val); }\n"
                      "  done(\"#undef yyjson_obj_foreach\");\n"
                      "}\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_C, "iterator.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->tree_has_error);
    ASSERT_FALSE(r->parse_incomplete);
    const struct { const char *name; int line, depth; } want[] = {
        {"yyjson_arr_foreach", 4, 0}, {"get_array", 4, 0}, {"yyjson_obj_foreach", 5, 1},
        {"consume", 5, 2}, {"next_item", 6, 1}, {"yyjson_mut_arr_foreach", 8, 0},
        {"mutate", 8, 1}, {"yyjson_mut_obj_foreach", 9, 0}, {"update", 9, 1}, {"done", 10, 0},
    };
    for (size_t j = 0; j < sizeof(want) / sizeof(want[0]); j++) {
        int found = 0;
        const char *pos = strstr(strstr(src, "void f"), want[j].name);
        ASSERT_NOT_NULL(pos);
        for (int i = 0; i < r->calls.count; ++i) {
            CBMCall *call = &r->calls.items[i];
            if (strcmp(call->callee_name, want[j].name) ||
                call->source_origin != CBM_SOURCE_ORIGIN_RAW)
                continue;
            ASSERT_EQ(call->start_line, want[j].line);
            ASSERT_EQ(call->site_start_byte, (uint32_t)(pos - src));
            ASSERT_EQ(call->loop_depth, want[j].depth);
            found++;
        }
        ASSERT_EQ(found, 1);
    }
    cbm_free_result(r);

    cbm_setenv("CBM_TEST_WALK_BUDGET_NODES", "65", 1);
    r = do_extract(src, CBM_LANG_C, "truncated.c");
    cbm_unsetenv("CBM_TEST_WALK_BUDGET_NODES");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->walk_truncated);
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 4));
    cbm_free_result(r);
    PASS();
}

TEST(c_foreach_macro_preserves_unrelated_errors) {
    const char *bad[] = {
        "void f(){ yyjson_arr_foreach(a,i,n,v) { work(); } }\n",
        "#include <yyjson.h>\nvoid f(){ yyjson_arr_foreach(a,i,n) { work(); } }\n",
        "#include <yyjson.h>\nvoid f(){ yyjson_arr_foreach(a,/*i*/n,v) { work(); } }\n",
        "#include <yyjson.h>\nvoid f(){ yyjson_arr_foreach(a,i,0,v) { work(); } }\n",
        "#include <yyjson.h>\nvoid f(){ other_arr_foreach(a,i,n,v) { work(); } }\n",
        "#define YYJSON_H\n#include <yyjson.h>\n"
        "void f(){ yyjson_arr_foreach(a,i,n,v) { work(); } }\n",
        "#include <yyjson.h>\n#undef yyjson_arr_foreach\n"
        "void f(){ yyjson_arr_foreach(a,i,n,v) { work(); } }\n",
        "#include <yyjson.h>\n%:undef yyjson_arr_foreach\n"
        "void f(){ yyjson_arr_foreach(a,i,n,v) { work(); } }\n",
        "#include <yyjson.h>\n#/**/undef yyjson_arr_foreach\n"
        "void f(){ yyjson_arr_foreach(a,i,n,v) { work(); } }\n",
        "#include <yyjson.h>\n#undef \\\n yyjson_arr_foreach\n"
        "void f(){ yyjson_arr_foreach(a,i,n,v) { work(); } }\n",
        "#include <yyjson.h>\n#define yyjson_arr_foreach(a,b,c,d) other(a,b,c,d)\n"
        "void f(){ yyjson_arr_foreach(a,i,n,v) { work(); } }\n",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        CBMFileResult *r = do_extract(bad[i], CBM_LANG_C, "other.c");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(r->parse_incomplete);
        for (int j = 0; j < r->calls.count; j++)
            if (!strcmp(r->calls.items[j].callee_name, "work"))
                ASSERT_EQ(r->calls.items[j].loop_depth, 0);
        cbm_free_result(r);
    }
    CBMFileResult *r = do_extract("#include \"yyjson.h\"\nvoid f(){\n"
                                  "yyjson_arr_foreach(a,i,n,v) { work(); } missing()\n"
                                  "}\n", CBM_LANG_C, "adjacent.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 3));
    cbm_free_result(r);
    const char *guarded = "#include <yyjson.h>\n"
                          "void f(){ yyjson_arr_foreach(a,i,n,v) { work(); } }\n";
    const char *defines[] = {"YYJSON_H=1", NULL};
    r = cbm_extract_file(guarded, (int)strlen(guarded), CBM_LANG_C, "covproj", "guard.c",
                         0, defines, NULL);
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    cbm_free_result(r);
    PASS();
}

/* Two error nodes can sit on ONE line. Line 113 of scripts/setup-windows.ps1
 * did exactly that, and the report used to read "113-113,113-113" — the same
 * line named twice. A line range says nothing new the second time, so repeated
 * or overlapping regions must collapse into one. That line (a bare `--` native
 * argument) parses since tree-sitter-powershell v0.26.6; two comparisons with a
 * missing right operand (#3259's case) keep two errors on one line. */
static const char *PS_TWO_ERRORS_ONE_LINE = "Write-Host \"start\"\n"              /* 1 */
                                            "if (1 -eq) { } elseif (2 -ne) { }\n" /* 2 */
                                            "Write-Host \"end\"\n";               /* 3 */

/* An error region that runs to the end of the file stops just after the last
 * newline. Tree-sitter calls that position row N, column 0 — a row that holds
 * no text. Reading it as a line number named a line past the end of the file:
 * scripts/setup-windows.ps1 has 326 lines and the report said "245-327". */
static const char *PS_ERROR_TO_EOF = "} else {\n"             /* 1 */
                                     "    if ($a) {\n"        /* 2 */
                                     "        Write-Host x\n" /* 3 */
                                     "}\n";                   /* 4 */

TEST(coverage_repeated_error_line_reports_one_range_issue963) {
    CBMFileResult *r =
        cbm_extract_file(PS_TWO_ERRORS_ONE_LINE, (int)strlen(PS_TWO_ERRORS_ONE_LINE),
                         CBM_LANG_POWERSHELL, "covproj", "two_errors.ps1", 0, NULL, NULL);
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    /* Line 2 carries two separate error nodes. It must be named once. */
    ASSERT_STR_EQ(r->error_ranges, "2-2");
    ASSERT_EQ(r->error_region_count, 1);
    cbm_free_result(r);
    PASS();
}

TEST(coverage_range_never_ends_past_the_last_line_issue963) {
    int len = (int)strlen(PS_ERROR_TO_EOF);
    CBMFileResult *r = cbm_extract_file(PS_ERROR_TO_EOF, len, CBM_LANG_POWERSHELL, "covproj",
                                        "error_to_eof.ps1", 0, NULL, NULL);
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    /* The file has four lines and ends with a newline. Line 5 does not exist. */
    ASSERT_STR_EQ(r->error_ranges, "1-4");
    ASSERT_NULL(strstr(r->error_ranges, "5"));
    cbm_free_result(r);
    PASS();
}

/* ── Residual ranges (2026-09-16) ─────────────────────────────────────────
 * The recovery subtraction used to be all-or-nothing: a region stayed flagged
 * whole unless every one of its lines was covered by a definition that started
 * inside it. On torvalds/linux one ERROR node that swallowed the second half of
 * kernel/sched/core.c (lines 5522-11284) survived on the strength of the
 * comment and macro lines BETWEEN its 286 extracted functions, and
 * check_index_coverage told a reader 68 % of the scheduler was unindexed. The
 * ranges must now name only the lines no extracted definition covers. */

/* A brace-unbalanced junk line between two clean functions: the recovery
 * walker still extracts both functions, so the reported range must not cover
 * either of them, only the junk. */
static const char *C_JUNK_BETWEEN_FUNCTIONS = "int alpha(void) {\n" /* 1 */
                                              "    return 1;\n"     /* 2 */
                                              "}\n"                 /* 3 */
                                              "\n"                  /* 4 */
                                              "} ] junk ( {\n"      /* 5 */
                                              "\n"                  /* 6 */
                                              "int beta(void) {\n"  /* 7 */
                                              "    return 2;\n"     /* 8 */
                                              "}\n"                 /* 9 */
                                              "\n"                  /* 10 */
                                              "int gamma(void) {\n" /* 11 */
                                              "    return 3;\n"     /* 12 */
                                              "}\n";                /* 13 */

static int range_covers_line(const char *ranges, unsigned int line) {
    const char *p = ranges;
    while (p && *p) {
        unsigned int s = 0;
        unsigned int e = 0;
        if (sscanf(p, "%u-%u", &s, &e) == 2 && s <= line && line <= e) {
            return 1;
        }
        p = strchr(p, ',');
        if (p) {
            p++;
        }
    }
    return 0;
}

TEST(coverage_range_never_covers_an_extracted_definition) {
    CBMFileResult *r = do_extract(C_JUNK_BETWEEN_FUNCTIONS, CBM_LANG_C, "junk.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "alpha"));
    ASSERT_TRUE(has_def(r, "beta"));
    ASSERT_TRUE(has_def(r, "gamma"));
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    /* Every extracted definition's own lines are in the graph, so no reported
     * range may cover its start line. */
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (!d->label || strcmp(d->label, "Module") == 0) {
            continue;
        }
        ASSERT_FALSE(range_covers_line(r->error_ranges, d->start_line));
    }
    /* And the junk line itself is still reported. */
    ASSERT_TRUE(range_covers_line(r->error_ranges, 5u));
    cbm_free_result(r);
    PASS();
}

/* The lines between recovered definitions are comments and blanks here: a gap
 * with no code in it is not a miss, so nothing may be reported for it. The
 * junk line stays reported. */
static const char *C_JUNK_WITH_COMMENT_GAPS = "int alpha(void) {\n"                /* 1 */
                                              "    return 1;\n"                    /* 2 */
                                              "}\n"                                /* 3 */
                                              "/* between alpha and the junk */\n" /* 4 */
                                              "} ] junk ( {\n"                     /* 5 */
                                              "// trailing note\n"                 /* 6 */
                                              "int beta(void) {\n"                 /* 7 */
                                              "    return 2;\n"                    /* 8 */
                                              "}\n";                               /* 9 */

TEST(coverage_gap_of_only_comments_is_not_a_miss) {
    CBMFileResult *r = do_extract(C_JUNK_WITH_COMMENT_GAPS, CBM_LANG_C, "gaps.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "alpha"));
    ASSERT_TRUE(has_def(r, "beta"));
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    ASSERT_TRUE(range_covers_line(r->error_ranges, 5u));
    ASSERT_FALSE(range_covers_line(r->error_ranges, 1u));
    ASSERT_FALSE(range_covers_line(r->error_ranges, 7u));
    ASSERT_FALSE(range_covers_line(r->error_ranges, 9u));
    cbm_free_result(r);
    PASS();
}

TEST(grammar_dialect_extensions_are_not_parse_gaps) {
    CBMFileResult *css = do_extract("@custom-variant dark (&:is(.dark *));\n"
                                    ":root { --color-primary: #2563eb; }\n",
                                    CBM_LANG_CSS, "tailwind.css");
    ASSERT_NOT_NULL(css);
    ASSERT_FALSE(css->parse_incomplete);
    cbm_free_result(css);

    CBMFileResult *scss = do_extract("$primary: #6366F1 !default;\n"
                                     "$line-height-root: 1.6 !default;\n"
                                     "@use 'vuetify/settings';\n",
                                     CBM_LANG_SCSS, "settings.scss");
    ASSERT_NOT_NULL(scss);
    ASSERT_FALSE(scss->parse_incomplete);
    cbm_free_result(scss);

    CBMFileResult *powershell =
        do_extract("$sizeMiB = [math]::Round((Get-Item -LiteralPath $SourceExe).Length / 1MB, 2)\n",
                    CBM_LANG_POWERSHELL, "replace.ps1");
    ASSERT_NOT_NULL(powershell);
    ASSERT_FALSE(powershell->parse_incomplete);
    cbm_free_result(powershell);
    PASS();
}

TEST(html_paragraph_end_tag_at_eof_is_optional) {
    static const char *const sources[] = {
        "<!doctype html><title>Page service</title><p>page service",
        "<!doctype html><title>Page service</title><p>page service\n",
        "<!doctype html><title>Page service</title><P id='page'>page service\r\n",
        "<html><body><p><em>page service</em>",
    };
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_HTML)));
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        TSTree *tree = ts_parser_parse_string(parser, NULL, sources[i],
                                              (uint32_t)strlen(sources[i]));
        ASSERT_NOT_NULL(tree);
        ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(tree)));
        ASSERT_EQ(ts_node_end_byte(ts_tree_root_node(tree)), strlen(sources[i]));
        ts_tree_delete(tree);
        CBMFileResult *r = do_extract(sources[i], CBM_LANG_HTML, "page.html");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_FALSE(r->parse_incomplete);
        ASSERT_EQ(r->error_region_count, 0);
        ASSERT_NULL(r->error_ranges);
        cbm_free_result(r);
    }
    ts_parser_delete(parser);
    PASS();
}

TEST(html_required_closing_tags_stay_partial) {
    static const char *const sources[] = {
        "<div>page service",
        "<a><p>page service",
        "<x-panel><p>page service",
        "<p><span>page service",
        "<p id='unclosed>page service",
    };
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        CBMFileResult *r = do_extract(sources[i], CBM_LANG_HTML, "broken.html");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(r->parse_incomplete);
        ASSERT_GTE(r->error_region_count, 1);
        cbm_free_result(r);
    }
    PASS();
}

TEST(go_new_expression_arguments_are_complete) {
    static const char *const expressions[] = {
        "1", "-1", "1.5", "\"on\"", "`raw`", "'x'", "true", "1 + 2",
    };
    for (size_t i = 0; i < sizeof(expressions) / sizeof(expressions[0]); i++) {
        char source[256];
        snprintf(source, sizeof(source),
                 "package sample\nfunc allocate() { _ = new(%s) }\n", expressions[i]);
        CBMFileResult *r = do_extract(source, CBM_LANG_GO, "new_expr.go");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        if (r->parse_incomplete) {
            fprintf(stderr, "  incomplete Go expression: %s\n", expressions[i]);
        }
        ASSERT_FALSE(r->parse_incomplete);
        ASSERT_EQ(r->error_region_count, 0);
        ASSERT_NULL(r->error_ranges);
        ASSERT_TRUE(has_def(r, "allocate"));
        cbm_free_result(r);
    }
    PASS();
}

TEST(go_new_expression_keeps_nested_calls_and_spans) {
    static const char source[] =
        "package sample\n"
        "func value() int { return 1 }\n"
        "func allocate() { _ = new(value() + 1); _ = new(new(value())) }\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_GO, "new_nested.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    const char *caller_qn = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, "allocate") == 0) {
            caller_qn = r->defs.items[i].qualified_name;
        }
    }
    ASSERT_NOT_NULL(caller_qn);
    const char *first = strstr(source, "new(value()") + 4;
    const char *second = strstr(source, "new(new(value()") + 8;
    int value_calls = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (!call->callee_name) {
            continue;
        }
        if (strcmp(call->callee_name, "value") == 0) {
            uint32_t start = (uint32_t)((value_calls == 0 ? first : second) - source);
            ASSERT_NOT_NULL(call->enclosing_func_qn);
            ASSERT_STR_EQ(call->enclosing_func_qn, caller_qn);
            ASSERT_EQ(call->site_start_byte, start);
            ASSERT_EQ(call->site_end_byte, start + strlen("value()"));
            value_calls++;
        }
    }
    ASSERT_EQ(value_calls, 2);
    cbm_free_result(r);
    PASS();
}

TEST(go_new_type_arguments_and_literal_controls_stay_complete) {
    static const char source[] =
        "package sample\n"
        "type Item struct { Value int }\n"
        "func allocate() {\n"
        "  _ = new(Item); _ = new([]Item); _ = new(map[string]Item)\n"
        "  _ = new(chan Item); _ = new([2]Item); _ = new(func() int)\n"
        "  _ = make([]Item, 1); _ = \"new(1)\" // new(1)\n"
        "}\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_GO, "new_types.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_GO)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    static const char *const expected_types[] = {
        "type_identifier", "slice_type", "map_type", "channel_type", "array_type",
        "function_type",
    };
    int new_calls = 0;
    TSTreeCursor cursor = ts_tree_cursor_new(root);
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (strcmp(ts_node_type(node), "call_expression") == 0) {
            TSNode function = ts_node_child_by_field_name(node, "function", 8);
            uint32_t start = ts_node_start_byte(function);
            if (ts_node_end_byte(function) - start == 3 &&
                memcmp(source + start, "new", 3) == 0) {
                TSNode args = ts_node_child_by_field_name(node, "arguments", 9);
                ASSERT_LT(new_calls, 6);
                ASSERT_STR_EQ(ts_node_type(ts_node_named_child(args, 0)),
                              expected_types[new_calls]);
                new_calls++;
            }
        }
        if (ts_tree_cursor_goto_first_child(&cursor)) {
            continue;
        }
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                goto go_types_done;
            }
        }
    }
go_types_done:
    ASSERT_EQ(new_calls, 6);
    ts_tree_cursor_delete(&cursor);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    cbm_free_result(r);
    PASS();
}

TEST(go_new_malformed_expression_stays_partial) {
    CBMFileResult *r =
        do_extract("package sample\nfunc allocate() { _ = new(1 +) }\n",
                   CBM_LANG_GO, "new_broken.go");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 1);
    cbm_free_result(r);
    PASS();
}

static char *sqlite_corpus_source(const char *name) {
    char path[256];
    snprintf(path, sizeof(path), "tests/fixtures/sqlite/%s.sql", name);
    FILE *file = fopen(path, "rb");
    if (!file)
        return NULL;
    char *source = malloc(8192);
    if (!source) {
        fclose(file);
        return NULL;
    }
    size_t len = fread(source, 1, 8191, file);
    bool valid = !ferror(file) && feof(file);
    fclose(file);
    if (!valid) {
        free(source);
        return NULL;
    }
    source[len] = '\0';
    return source;
}

static bool sqlite_corpus_span(TSNode root, const char *kind, uint32_t start, uint32_t end) {
    TSNode node = ts_node_descendant_for_byte_range(root, start, end);
    while (!ts_node_is_null(node)) {
        if (ts_node_start_byte(node) == start && ts_node_end_byte(node) == end &&
            strcmp(ts_node_type(node), kind) == 0)
            return true;
        node = ts_node_parent(node);
    }
    return false;
}

TEST(sqlite_typeless_columns_keep_constraints_and_spans) {
    const char *source = "CREATE TABLE records (id PRIMARY KEY, key, required NOT NULL, "
                         "parent REFERENCES refs(id), amount DEFAULT 7, "
                         "checked CHECK(abs(amount)>0), typed TEXT);";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    sqlite3_stmt *stmt = NULL;
    ASSERT_EQ(sqlite3_prepare_v3(db, source, -1, SQLITE_PREPARE_NO_VTAB, &stmt, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, (uint32_t)strlen(source), (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    const char *const columns[] = {"id PRIMARY KEY", "key", "required NOT NULL",
        "parent REFERENCES refs(id)", "amount DEFAULT 7", "checked CHECK(abs(amount)>0)", "typed TEXT"};
    for (size_t i = 0; i < sizeof(columns) / sizeof(columns[0]); i++) {
        uint32_t start = (uint32_t)(strstr(source, columns[i]) - source);
        ASSERT_TRUE(sqlite_corpus_span(root, "column_definition", start, start + strlen(columns[i])));
    }
    uint32_t ref = (uint32_t)(strstr(source, "refs(id)") - source);
    ASSERT_TRUE(sqlite_corpus_span(root, "object_reference", ref, ref + 4));
    ASSERT_TRUE(sqlite_corpus_span(root, "identifier", ref + 5, ref + 7));
    ts_tree_delete(tree);
    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "typeless.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    ASSERT_EQ(result->calls.count, 1);
    uint32_t call = (uint32_t)(strstr(source, "abs(amount)") - source);
    ASSERT_EQ(result->calls.items[0].site_start_byte, call);
    ASSERT_EQ(result->calls.items[0].site_end_byte, call + strlen("abs(amount)"));
    cbm_free_result(result);

    const char *const malformed[] = {"CREATE TABLE broken (x,, y);",
        "CREATE TABLE broken (x DEFAULT, y);", "CREATE TABLE broken (x, CHECK(abs(x)>));",
        "CREATE TABLE broken (x) STRICT;", "CREATE TABLE broken (x PRIMARY KEY AUTOINCREMENT);"};
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); i++) {
        stmt = NULL;
        ASSERT_EQ(sqlite3_prepare_v3(db, malformed[i], -1, SQLITE_PREPARE_NO_VTAB, &stmt, NULL),
                  SQLITE_ERROR);
        ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
        result = do_extract(malformed[i], CBM_LANG_SQL, "typeless_broken.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_TRUE(result->has_error || result->parse_incomplete);
        cbm_free_result(result);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    const char *generic = "CREATE TABLE t (a STORED, b ASC, c INT, KEY c (c));\n"
                          "INSERT INTO t PARTITION (part) (c) VALUES (1);";
    tree = cbm_parse_source(parser, generic, (uint32_t)strlen(generic), (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    uint32_t stored = (uint32_t)(strstr(generic, "STORED") - generic);
    uint32_t asc = (uint32_t)(strstr(generic, "ASC") - generic);
    uint32_t index = (uint32_t)(strstr(generic, "KEY c (c)") - generic);
    uint32_t partition = (uint32_t)(strstr(generic, "PARTITION (part)") - generic);
    ASSERT_TRUE(sqlite_corpus_span(root, "object_reference", stored, stored + 6));
    ASSERT_TRUE(sqlite_corpus_span(root, "object_reference", asc, asc + 3));
    ASSERT_TRUE(sqlite_corpus_span(root, "constraint", index, index + 9));
    ASSERT_TRUE(sqlite_corpus_span(root, "table_partition", partition, partition + 16));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(sqlite_typeless_alter_keeps_collation_calls_and_errors) {
    const char *schema = "CREATE TABLE t (id INT COLLATE BINARY);";
    const char *alter = "ALTER TABLE t ADD COLUMN x COLLATE NOCASE CHECK(abs(id)>0);";
    char source[256];
    snprintf(source, sizeof(source), "%s\n%s\nALTER TABLE t ADD y;", schema, alter);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, (uint32_t)strlen(source), (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    uint32_t clause = (uint32_t)(strstr(source, "COLLATE NOCASE") - source);
    ASSERT_TRUE(sqlite_corpus_span(root, "keyword_collate", clause, clause + 7));
    ASSERT_TRUE(sqlite_corpus_span(root, "identifier", clause + 8, clause + 14));
    uint32_t name = (uint32_t)(strstr(source, "ADD y") - source) + 4;
    ASSERT_TRUE(sqlite_corpus_span(root, "column_definition", name, name + 1));
    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "alter_typeless.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    ASSERT_EQ(result->calls.count, 1);
    uint32_t call = (uint32_t)(strstr(source, "abs(id)") - source);
    ASSERT_EQ(result->calls.items[0].site_start_byte, call);
    ASSERT_EQ(result->calls.items[0].site_end_byte, call + 7);
    cbm_free_result(result);
    ts_tree_delete(tree);

    static const struct { const char *column; bool strict; bool accepted; } cases[] = {
        {"x", false, true}, {"x COLLATE NOCASE CHECK(abs(id)>0)", false, true},
        {"x PRIMARY KEY", false, false}, {"x UNIQUE", false, false},
        {"x COLLATE", false, false}, {"x CHECK(abs(id)>)", false, false},
        {"x", true, false}, {"x TEXT COLLATE NOCASE", true, true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        sqlite3 *db = NULL;
        ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
        const char *create = cases[i].strict ? "CREATE TABLE t (id INT) STRICT;" : schema;
        ASSERT_EQ(sqlite3_exec(db, create, NULL, NULL, NULL), SQLITE_OK);
        char statement[128];
        snprintf(statement, sizeof(statement), "ALTER TABLE t ADD COLUMN %s;", cases[i].column);
        sqlite3_stmt *prepared = NULL;
        int status = sqlite3_prepare_v3(db, statement, -1, 0, &prepared, NULL);
        if (status == SQLITE_OK)
            status = sqlite3_step(prepared);
        ASSERT_EQ(status, cases[i].accepted ? SQLITE_DONE : SQLITE_ERROR);
        sqlite3_finalize(prepared);
        ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
        snprintf(source, sizeof(source), "PRAGMA foreign_keys=ON;\n%s\n%s", create, statement);
        result = do_extract(source, CBM_LANG_SQL, "alter_typeless_diag.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(result->has_error || result->parse_incomplete, !cases[i].accepted);
        cbm_free_result(result);
    }

    const char *generic = "ALTER TABLE t ADD c CHECK(abs(id)>0);\n"
                          "ALTER TABLE t ADD CONSTRAINT c UNIQUE(id);\n"
                          "ALTER TABLE t ADD COLUMN x INT AFTER id;";
    tree = cbm_parse_source(parser, generic, (uint32_t)strlen(generic), (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    uint32_t constraint = (uint32_t)(strstr(generic, "ADD c") - generic);
    ASSERT_TRUE(sqlite_corpus_span(root, "add_constraint", constraint, constraint + 22));
    uint32_t position = (uint32_t)(strstr(generic, "AFTER id") - generic);
    ASSERT_TRUE(sqlite_corpus_span(root, "column_position", position, position + 8));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(sqlite_unique_column_collation_preserves_calls) {
    const char *source = "PRAGMA foreign_keys=ON;\n"
                         "CREATE TABLE t (a TEXT CHECK(length(a)>0), b INTEGER, "
                         "UNIQUE (a COLLATE \"nocase\" DESC, b ASC));\n"
                         "CREATE TABLE named (a TEXT, b INTEGER, c TEXT, "
                         "CONSTRAINT uq_plain UNIQUE (c), "
                         "CONSTRAINT \"uq collated\" UNIQUE (a COLLATE NOCASE DESC, b ASC));";
    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "unique_collation.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    ASSERT_EQ(result->calls.count, 1);
    ASSERT_STR_EQ(result->calls.items[0].callee_name, "length");
    uint32_t call = (uint32_t)(strstr(source, "length(a)") - source);
    ASSERT_EQ(result->calls.items[0].site_start_byte, call);
    ASSERT_EQ(result->calls.items[0].site_end_byte, call + 9);
    cbm_free_result(result);
    PASS();
}

TEST(sqlite_doubled_identifier_quotes_preserve_foreign_key_spans) {
    static const char source[] =
        "PRAGMA foreign_keys=ON;\n"
        "CREATE TABLE \"Parent\"\"dot\" (\"Id\"\"col\" INTEGER PRIMARY KEY);\n"
        "CREATE TABLE `Child``dot` (`X``col` REFERENCES \"PARENT\"\"DOT\"(\"ID\"\"COL\"));\n"
        "CREATE TABLE `Second``parent` (`Id``col` INTEGER PRIMARY KEY);\n"
        "CREATE TABLE \"Child\"\"second\" (\"Y\"\"col\" REFERENCES `SECOND``PARENT`);\n";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO \"Parent\"\"dot\" VALUES(1);"
                              "INSERT INTO `Second``parent` VALUES(2);"
                              "INSERT INTO `Child``dot` VALUES(1);"
                              "INSERT INTO \"Child\"\"second\" VALUES(2);",
                           NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO `Child``dot` VALUES(2);", NULL, NULL, NULL),
              SQLITE_CONSTRAINT);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO \"Child\"\"second\" VALUES(1);", NULL, NULL, NULL),
              SQLITE_CONSTRAINT);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "doubled_quotes.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    static const struct {
        CBMUsageKind kind;
        const char *reference, *owner, *target;
    } expected[] = {
        {CBM_USAGE_SQL_FOREIGN_TABLE, "\"PARENT\"\"DOT\"", "`Child``dot`", "\"Parent\"\"dot\""},
        {CBM_USAGE_SQL_FOREIGN_TABLE, "`SECOND``PARENT`", "\"Child\"\"second\"", "`Second``parent`"},
        {CBM_USAGE_SQL_FOREIGN_COLUMN, "\"ID\"\"COL\"", "`Child``dot`.`X``col`",
         "\"Parent\"\"dot\".\"Id\"\"col\""},
        {CBM_USAGE_SQL_FOREIGN_IMPLICIT_COLUMN, "`SECOND``PARENT`", "\"Child\"\"second\".\"Y\"\"col\"",
         "`Second``parent`.`Id``col`"},
    };
    int found[sizeof(expected) / sizeof(expected[0])] = {0};
    int usages = 0;
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_FOREIGN_TABLE &&
            usage->kind != CBM_USAGE_SQL_FOREIGN_COLUMN &&
            usage->kind != CBM_USAGE_SQL_FOREIGN_IMPLICIT_COLUMN)
            continue;
        usages++;
        for (size_t j = 0; j < sizeof(expected) / sizeof(expected[0]); j++) {
            uint32_t start = (uint32_t)(strstr(source, expected[j].reference) - source);
            if (usage->kind != expected[j].kind || usage->site_start_byte != start)
                continue;
            char owner[128], target[128];
            snprintf(owner, sizeof(owner), "covproj.doubled_quotes.%s", expected[j].owner);
            snprintf(target, sizeof(target), "covproj.doubled_quotes.%s", expected[j].target);
            ASSERT_STR_EQ(usage->enclosing_func_qn, owner);
            ASSERT_STR_EQ(usage->ref_name, target);
            ASSERT_EQ(usage->site_end_byte, start + strlen(expected[j].reference));
            found[j]++;
        }
    }
    ASSERT_EQ(usages, sizeof(expected) / sizeof(expected[0]));
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++)
        ASSERT_EQ(found[i], 1);
    cbm_free_result(result);

    static const char generic[] =
        "SELECT \"col\" \"alias\", ARRAY[1,2], vals[1][2] FROM `key`;";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, generic, sizeof(generic) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    uint32_t array = (uint32_t)(strstr(generic, "ARRAY") - generic);
    uint32_t subscript = (uint32_t)(strstr(generic, "vals") - generic);
    ASSERT_TRUE(sqlite_corpus_span(root, "array", array, array + 10));
    ASSERT_TRUE(sqlite_corpus_span(root, "subscript", subscript, subscript + 10));
    ts_tree_delete(tree);

    static const char malformed[] = "CREATE TABLE \"broken\"\"name (id INTEGER);";
    tree = cbm_parse_source(parser, malformed, sizeof(malformed) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    ASSERT_TRUE(ts_node_has_error(ts_tree_root_node(tree)));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(sqlite_explicit_index_and_insert_targets_match_local_spelling) {
    static const char source[] =
        "CREATE TABLE \"Parent\" (id INTEGER PRIMARY KEY);\n"
        "CREATE INDEX lookup ON PARENT(id);\n"
        "INSERT INTO \"Parent\" VALUES(0);\n"
        "BEGIN TRANSACTION;\n"
        "INSERT INTO parent VALUES(1);\n"
        "INSERT INTO pArEnT VALUES(2);\n"
        "COMMIT;\n"
        "INSERT INTO main.parent VALUES(3);\n"
        "CREATE TABLE \"Other\" (id INTEGER PRIMARY KEY);\n"
        "CREATE TEMP TABLE [OTHER] (id INTEGER PRIMARY KEY);\n"
        "INSERT INTO other VALUES(1);\n"
        "CREATE TABLE \"Both\" (id INTEGER PRIMARY KEY);\n"
        "CREATE TABLE IF NOT EXISTS [BOTH] (id INTEGER PRIMARY KEY);\n"
        "INSERT INTO both VALUES(1);\n"
        "INSERT INTO before_decl VALUES(1);\n"
        "CREATE TABLE \"Before_Decl\" (id INTEGER PRIMARY KEY);\n"
        "CREATE VIEW copy_of_parent AS SELECT id FROM parent;\n";
    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "table_targets.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    static const char *const expected[] = {
        "PARENT", "\"Parent\" VALUES(0)", "parent VALUES(1)", "pArEnT"};
    bool seen[sizeof(expected) / sizeof(expected[0])] = {0};
    int count = 0;
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_TABLE_TARGET)
            continue;
        ASSERT_STR_EQ(usage->ref_name, "covproj.table_targets.\"Parent\"");
        ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.table_targets");
        for (size_t j = 0; j < sizeof(expected) / sizeof(expected[0]); j++)
            if (usage->site_start_byte == (uint32_t)(strstr(source, expected[j]) - source)) {
                uint32_t size = expected[j][0] == '"' ? 8 : 6;
                ASSERT_EQ(usage->site_end_byte, usage->site_start_byte + size);
                seen[j] = true;
            }
        count++;
    }
    ASSERT_EQ(count, sizeof(expected) / sizeof(expected[0]));
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++)
        ASSERT_TRUE(seen[i]);
    cbm_free_result(result);
    PASS();
}

TEST(sqlite_bracketed_schema_names_preserve_foreign_key_spans) {
    static const char source[] =
        "CREATE TABLE [Parent.dot] ([I d] INTEGER PRIMARY KEY);\n"
        "CREATE TABLE [Child.dot] ([X.y] REFERENCES [PARENT.DOT]([I D]));\n"
        "CREATE TABLE implicit (x REFERENCES [parent.dot]);\n";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO [Parent.dot] VALUES(1);"
                              "INSERT INTO [Child.dot] VALUES(1);"
                              "INSERT INTO implicit VALUES(1);",
                           NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO [Child.dot] VALUES(2);", NULL, NULL, NULL),
              SQLITE_CONSTRAINT);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO implicit VALUES(2);", NULL, NULL, NULL),
              SQLITE_CONSTRAINT);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    static const struct {
        const char *source, *path;
        int table_count, column_count;
    } cases[] = {
        {source, "names.sql", 2, 2},
        {"CREATE TABLE [p] ([A], [B], PRIMARY KEY([B], [A]));"
         "CREATE TABLE [c] ([X], [Y], FOREIGN KEY([X],[Y]) REFERENCES [P]);",
         "composite.sql", 1, 2},
        {"CREATE TABLE [p[x] ([a[b] PRIMARY KEY); CREATE TABLE [q] (c REFERENCES \"p[x\"(\"a[b\"));",
         "open_bracket.sql", 1, 1},
        {"CREATE TABLE [p] ([id] INTEGER PRIMARY KEY); CREATE TABLE [c] (pid REFERENCES [P]);"
         "ALTER TABLE [P] ADD COLUMN [z z];",
         "alter.sql", 1, 1},
        {"CREATE TABLE p (id PRIMARY KEY); CREATE TABLE IF NOT EXISTS [P] (id PRIMARY KEY);"
         "CREATE TABLE c (pid REFERENCES [p]);",
         "duplicate.sql", 0, 0},
        {"CREATE TABLE [p] (id INTEGER PRIMARY KEY);"
         "CREATE TABLE [c] (pid REFERENCES main.[p]);"
         "CREATE TABLE aux.[q] (id PRIMARY KEY); CREATE TABLE [d] (x REFERENCES [q]);",
         "qualified.sql", 0, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *result = do_extract(cases[i].source, CBM_LANG_SQL, cases[i].path);
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->has_error || result->parse_incomplete);
        int tables = 0, columns = 0;
        for (int j = 0; j < result->usages.count; j++) {
            const CBMUsage *usage = &result->usages.items[j];
            if (usage->kind == CBM_USAGE_SQL_FOREIGN_TABLE) {
                tables++;
            } else if (usage->kind == CBM_USAGE_SQL_FOREIGN_COLUMN ||
                       usage->kind == CBM_USAGE_SQL_FOREIGN_IMPLICIT_COLUMN) {
                columns++;
                if (i == 0) {
                    bool implicit = usage->kind == CBM_USAGE_SQL_FOREIGN_IMPLICIT_COLUMN;
                    const char *token = implicit ? "[parent.dot]" : "[I D]";
                    uint32_t at = (uint32_t)(strstr(source, token) - source);
                    ASSERT_EQ(usage->site_start_byte, at);
                    ASSERT_EQ(usage->site_end_byte, at + strlen(token));
                    ASSERT_STR_EQ(usage->enclosing_func_qn, implicit ? "covproj.names.implicit.x"
                                                                  : "covproj.names.[Child.dot].[X.y]");
                    ASSERT_STR_EQ(usage->ref_name, "covproj.names.[Parent.dot].[I d]");
                } else if (i == 1) {
                    const char *target = strcmp(usage->enclosing_func_qn, "covproj.composite.[c].[X]") == 0
                                             ? "covproj.composite.[p].[B]" : "covproj.composite.[p].[A]";
                    ASSERT_STR_EQ(usage->ref_name, target);
                } else if (i == 3) {
                    const uint32_t at = (uint32_t)(strstr(cases[i].source, "[P]") - cases[i].source);
                    ASSERT_EQ(usage->site_start_byte, at);
                    ASSERT_EQ(usage->site_end_byte, at + 3);
                    ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.alter.[c].pid");
                    ASSERT_STR_EQ(usage->ref_name, "covproj.alter.[p].[id]");
                }
            }
        }
        ASSERT_EQ(tables, cases[i].table_count);
        ASSERT_EQ(columns, cases[i].column_count);
        cbm_free_result(result);
    }
    PASS();
}

TEST(sqlite_single_quoted_ddl_names_preserve_foreign_key_spans) {
    static const char source[] =
        "CREATE TABLE 'P''ARENT' (id INTEGER PRIMARY KEY);\n"
        "CREATE TABLE 'child' (pid, note TEXT DEFAULT 'p''arent', "
        "FOREIGN KEY (pid) REFERENCES 'p''arent'(id));\n"
        "SELECT 'p''arent';\n";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "PRAGMA foreign_keys=ON;", NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO 'child' (pid) VALUES (1);", NULL, NULL, NULL),
              SQLITE_CONSTRAINT);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "single_names.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    const char *reference = strstr(source, "REFERENCES 'p''arent'(id)");
    ASSERT_NOT_NULL(reference);
    uint32_t start = (uint32_t)(reference - source) + sizeof("REFERENCES ") - 1;
    int tables = 0, columns = 0;
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (usage->kind == CBM_USAGE_SQL_FOREIGN_TABLE) {
            tables++;
            ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.single_names.'child'");
            ASSERT_STR_EQ(usage->ref_name, "covproj.single_names.'P''ARENT'");
            ASSERT_EQ(usage->site_start_byte, start);
            ASSERT_EQ(usage->site_end_byte, start + sizeof("'p''arent'") - 1);
        } else if (usage->kind == CBM_USAGE_SQL_FOREIGN_COLUMN) {
            columns++;
            ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.single_names.'child'.pid");
            ASSERT_STR_EQ(usage->ref_name, "covproj.single_names.'P''ARENT'.id");
            ASSERT_EQ(usage->site_start_byte, start + sizeof("'p''arent'"));
            ASSERT_EQ(usage->site_end_byte, start + sizeof("'p''arent'") + 2);
        }
    }
    ASSERT_EQ(tables, 1);
    ASSERT_EQ(columns, 1);
    cbm_free_result(result);

    result = do_extract("CREATE TABLE main.parent (id INTEGER PRIMARY KEY);"
                        "CREATE TABLE child (pid REFERENCES 'parent'(id));",
                        CBM_LANG_SQL, "single_names_qualified.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    for (int i = 0; i < result->usages.count; i++) {
        ASSERT_TRUE(result->usages.items[i].kind != CBM_USAGE_SQL_FOREIGN_TABLE &&
                    result->usages.items[i].kind != CBM_USAGE_SQL_FOREIGN_COLUMN);
    }
    cbm_free_result(result);
    PASS();
}

TEST(sqlite_bracketed_qualified_fields_preserve_trigger_column_spans) {
    static const char source[] =
        "CREATE TABLE t([X\"Y]); CREATE TABLE audit(value); CREATE TABLE [OLD]([X\"Y]);\n"
        "CREATE TRIGGER tr AFTER UPDATE ON t WHEN NEW.[x\"y] > 0 BEGIN\n"
        "  INSERT INTO audit VALUES (OLD.[X\"Y]);\n"
        "  SELECT NEW.[X\"Y] FROM t AS NEW;\n"
        "  INSERT INTO audit SELECT OLD.[X\"Y] FROM main.t AS [OLD];\n"
        "END;\n"
        "INSERT INTO t VALUES (1); UPDATE t SET \"X\"\"Y\"=2;\n";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    sqlite3_stmt *stmt = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT value FROM audit;", -1, &stmt, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(stmt, 0), 1);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(stmt, 0), 2);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "bracket_fields.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    uint32_t when = (uint32_t)(strstr(source, "NEW.[x\"y]") - source);
    uint32_t body = (uint32_t)(strstr(source, "OLD.[X\"Y]") - source);
    int when_refs = 0, body_refs = 0;
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        ASSERT_TRUE(strcmp(usage->ref_name, "[OLD]") != 0);
        if (usage->kind != CBM_USAGE_SQL_TRIGGER_COLUMN)
            continue;
        ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.bracket_fields.main.tr");
        ASSERT_STR_EQ(usage->ref_name, "covproj.bracket_fields.t.[X\"Y]");
        ASSERT_TRUE(usage->site_start_byte == when || usage->site_start_byte == body);
        ASSERT_EQ(usage->site_end_byte, usage->site_start_byte + sizeof("NEW.[x\"y]") - 1);
        when_refs += usage->site_start_byte == when;
        body_refs += usage->site_start_byte == body;
    }
    ASSERT_EQ(when_refs, 1);
    ASSERT_EQ(body_refs, 1);
    cbm_free_result(result);

    static const char generic[] = "SELECT t.[x], ARRAY[1,2], vals[1:2] FROM t;";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, generic, sizeof(generic) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    uint32_t field = (uint32_t)(strstr(generic, "t.[x]") - generic);
    uint32_t array = (uint32_t)(strstr(generic, "ARRAY") - generic);
    uint32_t subscript = (uint32_t)(strstr(generic, "vals") - generic);
    ASSERT_TRUE(sqlite_corpus_span(root, "field", field, field + sizeof("t.[x]") - 1));
    ASSERT_TRUE(sqlite_corpus_span(root, "array", array, array + sizeof("ARRAY[1,2]") - 1));
    ASSERT_TRUE(sqlite_corpus_span(root, "subscript", subscript, subscript + sizeof("vals[1:2]") - 1));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(sqlite_explicit_end_transactions_preserve_foreign_key_spans) {
    static const struct {
        const char *begin, *end;
        bool commits, parse_error, sqlite_error;
    } cases[] = {
        {"BEGIN TRANSACTION;", "END;", true, false, false},
        {"BEGIN;", "END TRANSACTION;", true, false, false},
        {"BEGIN TRANSACTION;", "END", true, false, false},
        {"BEGIN;", "END /* complete */ TRANSACTION /* complete */;", true, false, false},
        {"BEGIN;", "END TRANSACTION -- complete", true, false, false},
        {"BEGIN TRANSACTION;", "END OTHER;", false, true, true},
        {"BEGIN;", "END TRANSACTION named;", false, true, false},
        {"BEGIN;", "END TRANSACTION named extra;", false, true, true},
        {"BEGIN;", "END TRANSACTION CREATE TABLE extra (x);", false, true, true},
        {"BEGIN TRANSACTION; BEGIN;", "END TRANSACTION;", false, true, true},
        {"BEGIN;", "END;", false, false, false},
        {"PRAGMA foreign_keys=ON; BEGIN;", "END;", true, false, false},
        {"PRAGMA foreign_keys=ON; BEGIN;", "END", true, false, false},
        {"PRAGMA foreign_keys=ON; BEGIN;", "END /* complete */\r\n-- final comment", true, false, false},
        {"BEGIN;", "END", false, false, false},
        {"PRAGMA foreign_keys=ON; BEGIN; CREATE TABLE t (x); CREATE TABLE [T] (y);",
         "END", false, false, true},
        {"PRAGMA foreign_keys=ON; BEGIN;", "CREATE TABLE invalid (x, x); END;",
         false, false, true},
        {"PRAGMA foreign_keys=ON; BEGIN; CREATE TABLE extra AS SELECT 1;",
         "END;", false, false, false},
        {"BEGIN TRANSACTION;", "ROLLBACK;", false, false, false},
        {"BEGIN DEFERRED;", "END;", true, false, false},
        {"PRAGMA foreign_keys=ON; BEGIN /* lock */ IMMEDIATE TRANSACTION;", "COMMIT",
         true, false, false},
        {"PRAGMA foreign_keys=ON; BEGIN EXCLUSIVE;", "END TRANSACTION",
         true, false, false},
        {"PRAGMA foreign_keys=ON; BEGIN EXCLUSIVE;", "ROLLBACK", false, false, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char source[256];
        int len = snprintf(source, sizeof(source),
                           "%s CREATE TABLE p (id INTEGER PRIMARY KEY);"
                           "CREATE TABLE c (pid REFERENCES p); %s",
                           cases[i].begin, cases[i].end);
        ASSERT_TRUE(len > 0 && (size_t)len < sizeof(source));
        sqlite3 *db = NULL;
        ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL),
                  cases[i].sqlite_error ? SQLITE_ERROR : SQLITE_OK);
        ASSERT_EQ(sqlite3_get_autocommit(db), !cases[i].sqlite_error);
        ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

        CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "end_transaction.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(result->has_error || result->parse_incomplete, cases[i].parse_error);
        uint32_t start = (uint32_t)(strstr(source, "p);") - source);
        int tables = 0, columns = 0;
        for (int j = 0; j < result->usages.count; j++) {
            const CBMUsage *usage = &result->usages.items[j];
            if (usage->kind == CBM_USAGE_SQL_FOREIGN_TABLE) {
                tables++;
                ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.end_transaction.c");
                ASSERT_STR_EQ(usage->ref_name, "covproj.end_transaction.p");
            } else if (usage->kind == CBM_USAGE_SQL_FOREIGN_IMPLICIT_COLUMN) {
                columns++;
                ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.end_transaction.c.pid");
                ASSERT_STR_EQ(usage->ref_name, "covproj.end_transaction.p.id");
            } else {
                continue;
            }
            ASSERT_EQ(usage->site_start_byte, start);
            ASSERT_EQ(usage->site_end_byte, start + 1);
        }
        ASSERT_EQ(tables, cases[i].commits ? 1 : 0);
        ASSERT_EQ(columns, cases[i].commits ? 1 : 0);
        cbm_free_result(result);
    }
    PASS();
}

TEST(sqlite_transaction_modes_accept_standalone_commands) {
    static const struct { const char *sql; bool native, parsed; } cases[] = {
        {"BEGIN IMMEDIATE", true, true},
        {"begin /* lock */ deferred transaction -- final comment", true, true},
        {"BEGIN EXCLUSIVE;", true, true},
        {"BEGIN IMMEDIATE TRANSACTION;", true, true},
        {"BEGIN IMMEDIATELY", false, false},
        {"BEGIN DEFERRED EXCLUSIVE;", false, false},
        {"BEGIN IMMEDIATE SELECT 1; COMMIT;", false, false},
        {"BEGIN TRANSACTION IMMEDIATE;", true, false},
        {"BEGIN IMMEDIATE TRANSACTION named;", true, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        sqlite3 *db = NULL;
        ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, cases[i].sql, NULL, NULL, NULL),
                  cases[i].native ? SQLITE_OK : SQLITE_ERROR);
        ASSERT_EQ(sqlite3_get_autocommit(db), !cases[i].native);
        ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

        CBMFileResult *result = do_extract(cases[i].sql, CBM_LANG_SQL, "begin_mode.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(result->has_error || result->parse_incomplete, !cases[i].parsed);
        ASSERT_EQ(result->calls.count, 0);
        cbm_free_result(result);
    }
    PASS();
}

TEST(sqlite_strict_options_preserve_calls_and_real_errors) {
    static const struct { const char *sql; bool accepted; } cases[] = {
        {"CREATE TABLE t (x INTEGER CHECK(abs(x)>0), y TEXT) STRICT;", true},
        {"CREATE TABLE t (x INTEGER PRIMARY KEY CHECK(abs(x)>0)) WITHOUT ROWID, STRICT;", true},
        {"CREATE TABLE t (x INTEGER PRIMARY KEY CHECK(abs(x)>0)) STRICT /* option */,\n"
         " WITHOUT ROWID;", true},
        {"CREATE TABLE t (x INTEGER PRIMARY KEY CHECK(abs(x)>0)) STRICT", true},
        {"CREATE TABLE t (x VARCHAR CHECK(abs(x)>0)) STRICT;", false},
        {"CREATE TABLE t (x INTEGER CHECK(abs(x)>0)) STRICT, WITHOUT ROWID;", false},
        {"CREATE TABLE t (x INTEGER CHECK(abs(x)>0)) STRICT, BOGUS;", false},
        {"CREATE TABLE t (x INTEGER CHECK(abs(x)>0)) STRICT extra;", false},
        {"CREATE TEMP TABLE attached.t (x INTEGER CHECK(abs(x)>0)) STRICT;", false},
        {"CREATE TABLE sqlite_probe (x INTEGER CHECK(abs(x)>0)) STRICT;", false},
        {"CREATE EXTERNAL TABLE t (x INTEGER CHECK(abs(x)>0)) STRICT;", false},
        {"CREATE UNLOGGED TABLE t (x INTEGER CHECK(abs(x)>0)) STRICT;", false},
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *sql = cases[i].sql;
        uint32_t len = (uint32_t)strlen(sql);
        sqlite3_stmt *stmt = NULL;
        const char *tail = NULL;
        int rc = sqlite3_prepare_v3(db, sql, (int)len, SQLITE_PREPARE_NO_VTAB, &stmt, &tail);
        ASSERT_EQ(rc, cases[i].accepted ? SQLITE_OK : SQLITE_ERROR);
        if (cases[i].accepted)
            ASSERT_TRUE(stmt && tail == sql + len);
        ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
        TSTree *tree = cbm_parse_source(parser, sql, len, (TSParseOptions){0});
        ASSERT_NOT_NULL(tree);
        TSNode root = ts_tree_root_node(tree);
        ASSERT_EQ(ts_node_has_error(root), !cases[i].accepted);
        uint32_t call = (uint32_t)(strstr(sql, "abs(x)") - sql);
        ASSERT_TRUE(sqlite_corpus_span(root, "invocation", call, call + 6));
        ts_tree_delete(tree);
        CBMFileResult *result = do_extract(sql, CBM_LANG_SQL, "strict.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(result->has_error || result->parse_incomplete, !cases[i].accepted);
        ASSERT_EQ(result->calls.count, 1);
        ASSERT_STR_EQ(result->calls.items[0].callee_name, "abs");
        ASSERT_EQ(result->calls.items[0].site_start_byte, call);
        ASSERT_EQ(result->calls.items[0].site_end_byte, call + 6);
        cbm_free_result(result);
    }
    ts_parser_delete(parser);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_generated_columns_keep_call_spans_and_report_errors) {
    static const struct {
        const char *constraint;
        const char *call;
        bool accepted;
    } cases[] = {
        {"INT GENERATED ALWAYS AS (abs(x)) STORED", "abs(x)", true},
        {"INT AS (abs(x)) VIRTUAL", "abs(x)", true},
        {"INT AS (abs(x))", "abs(x)", true},
        {"INT AS abs(x)", "abs(x)", false},
        {"INT AS (abs(x)) DEFAULT 0", "abs(x)", false},
        {"INT AS (abs(x)) PRIMARY KEY", "abs(x)", false},
        {"INT AS (random())", "random()", false},
        {"INT AS (abs(missing))", "abs(missing)", false},
        {"AS(abs(x))", "abs(x)", true},
        {"GENERATED /* keep */ ALWAYS AS\n(abs(x)) STORED", "abs(x)", true},
        {"AS /* keep */ (abs(x)) VIRTUAL", "abs(x)", true},
        {"AS (abs(x)+)", "abs(x)", false},
        {"AS (random())", "random()", false},
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char source[256];
        int len = snprintf(source, sizeof(source),
                           "PRAGMA foreign_keys=ON;\nCREATE TABLE t (x INT, y %s, z TEXT);\n",
                           cases[i].constraint);
        ASSERT_TRUE(len > 0 && (size_t)len < sizeof(source));
        sqlite3_stmt *stmt = NULL;
        int rc = sqlite3_prepare_v3(db, strstr(source, "CREATE TABLE"), -1,
                                   SQLITE_PREPARE_NO_VTAB, &stmt, NULL);
        ASSERT_EQ(rc, cases[i].accepted ? SQLITE_OK : SQLITE_ERROR);
        ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
        CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "generated.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(result->has_error || result->parse_incomplete, !cases[i].accepted);
        ASSERT_EQ(result->calls.count, 1);
        uint32_t call = (uint32_t)(strstr(source, cases[i].call) - source);
        ASSERT_EQ(result->calls.items[0].site_start_byte, call);
        ASSERT_EQ(result->calls.items[0].site_end_byte, call + strlen(cases[i].call));
        cbm_free_result(result);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *result =
        do_extract("PRAGMA foreign_keys=ON;\nCREATE TABLE t (x INT, y INT AS (custom(x)));\n",
                   CBM_LANG_SQL, "generated_extension.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    cbm_free_result(result);
    result = do_extract("CREATE TABLE t (x INT, y INT AS abs(x));\n", CBM_LANG_SQL,
                        "generated_generic.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    cbm_free_result(result);

    const char *generic = "CREATE TABLE t (w AS NOT NULL, x GENERATED, y AS[], "
                          "z GENERATED.some_type);";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, generic, (uint32_t)strlen(generic), (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    uint32_t as = (uint32_t)(strstr(generic, "AS NOT") - generic);
    uint32_t generated = (uint32_t)(strstr(generic, "GENERATED,") - generic);
    uint32_t array = (uint32_t)(strstr(generic, "[]") - generic);
    uint32_t qualified = (uint32_t)(strstr(generic, "GENERATED.some_type") - generic);
    ASSERT_TRUE(sqlite_corpus_span(root, "object_reference", as, as + 2));
    ASSERT_TRUE(sqlite_corpus_span(root, "object_reference", generated, generated + 9));
    ASSERT_TRUE(sqlite_corpus_span(root, "array_size_definition", array, array + 2));
    ASSERT_TRUE(sqlite_corpus_span(root, "object_reference", qualified, qualified + 19));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(sqlite_conflict_clauses_preserve_constraint_calls) {
    static const struct {
        const char *constraints;
        bool accepted;
    } cases[] = {
        {"id INTEGER PRIMARY KEY ON CONFLICT IGNORE, CHECK(abs(id)>0)", true},
        {"id INTEGER NOT NULL ON /* keep */ CONFLICT FAIL CHECK(abs(id)>0)", true},
        {"id INTEGER UNIQUE ON CONFLICT REPLACE, CHECK(abs(id)>0)", true},
        {"id INTEGER, CHECK(abs(id)>0) ON CONFLICT ROLLBACK", true},
        {"id INTEGER, UNIQUE(id) ON CONFLICT ABORT, CHECK(abs(id)>0)", true},
        {"id INTEGER PRIMARY KEY ON CONFLICT RETRY, CHECK(abs(id)>0)", false},
        {"id INTEGER REFERENCES parent(id) ON CONFLICT IGNORE, CHECK(abs(id)>0)", false},
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char source[256];
        int len = snprintf(source, sizeof(source),
                           "PRAGMA foreign_keys=ON;\nCREATE TABLE t (%s);\n", cases[i].constraints);
        ASSERT_TRUE(len > 0 && (size_t)len < sizeof(source));
        sqlite3_stmt *stmt = NULL;
        int rc = sqlite3_prepare_v3(db, strstr(source, "CREATE TABLE"), -1,
                                   SQLITE_PREPARE_NO_VTAB, &stmt, NULL);
        ASSERT_EQ(rc, cases[i].accepted ? SQLITE_OK : SQLITE_ERROR);
        ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
        TSTree *tree = cbm_parse_source(parser, source, (uint32_t)len, (TSParseOptions){0});
        ASSERT_NOT_NULL(tree);
        TSNode root = ts_tree_root_node(tree);
        ASSERT_EQ(ts_node_has_error(root), !cases[i].accepted);
        const char *comment = strstr(source, "/* keep */");
        if (comment) {
            uint32_t offset = (uint32_t)(comment - source);
            ASSERT_TRUE(sqlite_corpus_span(root, "marginalia", offset, offset + 10));
        }
        ts_tree_delete(tree);
        CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "conflict.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(result->has_error || result->parse_incomplete, !cases[i].accepted);
        ASSERT_EQ(result->calls.count, 1);
        ASSERT_STR_EQ(result->calls.items[0].callee_name, "abs");
        uint32_t call = (uint32_t)(strstr(source, "abs(id)") - source);
        ASSERT_EQ(result->calls.items[0].site_start_byte, call);
        ASSERT_EQ(result->calls.items[0].site_end_byte, call + 7);
        cbm_free_result(result);
    }
    ts_parser_delete(parser);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_unique_conflict_without_dialect_hint) {
    static const struct { const char *sql; bool valid, accepted; } cases[] = {
        {"CREATE TABLE cursorDiskKV (key TEXT UNIQUE ON CONFLICT REPLACE, value BLOB)", true, true},
        {"CREATE TABLE t(id INTEGER UNIQUE /* keep */ ON CONFLICT ABORT CHECK(abs(id)>0));", true, true},
        {"CREATE TABLE t(id INTEGER UNIQUE ON CONFLICT IGNORE);", true, true},
        {"CREATE TABLE t(id INTEGER UNIQUE ON CONFLICT FAIL);", true, true},
        {"CREATE TABLE t(id INTEGER UNIQUE ON CONFLICT ROLLBACK);", true, true},
        {"CREATE TABLE t(id INTEGER UNIQUE\r\nON\r\nCONFLICT\r\nREPLACE);", true, true},
        {"CREATE TABLE t(id UNIQUE ON CONFLICT IGNORE);", true, true},
        {"CREATE TABLE t(id INTEGER UNIQUE ON CONFLICT RETRY);", false, false},
        {"CREATE TABLE t(id INTEGER UNIQUE ON CONFLICT REPLACE, id TEXT);", false, false},
        {"CREATE TABLE t(id INTEGER UNIQUE, ON CONFLICT REPLACE);", false, false},
        {"CREATE TABLE t(id INTEGER REFERENCES parent ON CONFLICT REPLACE);", false, false},
        {"CREATE TABLE t(id INTEGER NOT NULL ON CONFLICT REPLACE);", true, false},
        {"CREATE TABLE t(id INTEGER, UNIQUE(id) ON CONFLICT REPLACE);", true, true},
        {"CREATE TABLE t(id INTEGER, CONSTRAINT uq UNIQUE(id) ON /* keep */ CONFLICT ABORT, "
         "CHECK(abs(id)>0));", true, true},
        {"CREATE TABLE t(id INTEGER, UNIQUE KEY uq(id) ON CONFLICT REPLACE);", false, false},
        {"CREATE TABLE t(id INTEGER, UNIQUE(id) ON CONFLICT REPLACE) ENGINE=InnoDB;", false, false},
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *source = cases[i].sql;
        sqlite3_stmt *stmt = NULL;
        const char *tail = NULL;
        int rc = sqlite3_prepare_v3(db, source, -1, SQLITE_PREPARE_NO_VTAB, &stmt, &tail);
        ASSERT_EQ(rc, cases[i].valid ? SQLITE_OK : SQLITE_ERROR);
        if (cases[i].valid)
            ASSERT_TRUE(stmt && tail == source + strlen(source));
        ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);

        CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "unique_conflict.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(result->has_error || result->parse_incomplete, !cases[i].accepted);
        const char *call = strstr(source, "abs(id)");
        ASSERT_EQ(result->calls.count, call != NULL);
        if (call) {
            uint32_t offset = (uint32_t)(call - source);
            ASSERT_STR_EQ(result->calls.items[0].callee_name, "abs");
            ASSERT_EQ(result->calls.items[0].site_start_byte, offset);
            ASSERT_EQ(result->calls.items[0].site_end_byte, offset + 7);
        }
        cbm_free_result(result);
    }
    ASSERT_EQ(sqlite3_exec(db, cases[0].sql, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO cursorDiskKV VALUES ('key', X'01'), ('key', X'02')",
                           NULL, NULL, NULL), SQLITE_OK);
    sqlite3_stmt *rows = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT hex(value) FROM cursorDiskKV", -1, &rows, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(rows), SQLITE_ROW);
    ASSERT_STR_EQ((const char *)sqlite3_column_text(rows, 0), "02");
    ASSERT_EQ(sqlite3_step(rows), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(rows), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_table_unique_conflict_preserves_neighboring_statements) {
    static const char source[] =
        "CREATE TABLE t (id INTEGER, UNIQUE(id) ON CONFLICT FAIL);\n"
        "CREATE TABLE later (next_column TEXT);\n"
        "SELECT next_column ILIKE 'x%' ESCAPE '!' FROM later;\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    static const struct { const char *kind, *span; } spans[] = {
        {"column_definition", "id INTEGER"},
        {"column_definition", "next_column TEXT"},
        {"keyword_like", "ILIKE"},
        {"keyword_escape", "ESCAPE"},
    };
    for (size_t i = 0; i < sizeof(spans) / sizeof(spans[0]); i++) {
        uint32_t start = (uint32_t)(strstr(source, spans[i].span) - source);
        ASSERT_TRUE(sqlite_corpus_span(root, spans[i].kind, start, start + strlen(spans[i].span)));
    }
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

static const char sqlite_migration_parent[] =
    "-- \xe5\xad\x97\xe8\x8a\x82\r\nPRAGMA main.foreign_keys=ON;\r\nBEGIN DEFERRED;\r\n"
    "CREATE TABLE parent(Id INTEGER PRIMARY KEY);\r\n"
    "INSERT INTO parent VALUES (1);\r\nCOMMIT;\r\n";

static const char sqlite_migration_child[] =
    "-- \xe5\xad\x97\xe8\x8a\x82\r\nPRAGMA foreign_keys=ON;\r\nBEGIN EXCLUSIVE TRANSACTION;\r\n"
    "CREATE TABLE child(pid INTEGER REFERENCES PARENT NOT NULL, alt INTEGER REFERENCES parent(id));\r\n"
    "CREATE TABLE local(value INTEGER REFERENCES parent);\r\n"
    "INSERT INTO child VALUES (1, 1);\r\nCOMMIT;\r\n";

static bool sqlite_migration_has_span(const CBMSQLiteMigrationInput *files,
                                       CBMSQLiteMigrationSpan span, uint32_t file,
                                       const char *start_of_token, uint32_t length) {
    const char *source = files[file].source;
    const char *start = strstr(source, start_of_token);
    return start && span.file_index == file && span.start == (uint32_t)(start - source) &&
           span.end == span.start + length;
}

TEST(sqlite_migration_replay_proves_cross_file_foreign_key_spans) {
    static const CBMSQLiteMigrationInput files[] = {
        {sqlite_migration_parent, sizeof(sqlite_migration_parent) - 1},
        {sqlite_migration_child, sizeof(sqlite_migration_child) - 1},
    };
    CBMSQLiteMigrationFK proofs[CBM_SQLITE_MIGRATION_MAX_PROOFS];
    uint32_t count = 0;
    ASSERT_EQ(cbm_sqlite_replay_migrations(files, 2, proofs, &count), CBM_SQLITE_MIGRATION_OK);
    ASSERT_EQ(count, 3u);
    for (uint32_t i = 0; i < count; ++i) {
        ASSERT_TRUE(sqlite_migration_has_span(files, proofs[i].target_table, 0, "parent(Id", 6));
        ASSERT_TRUE(sqlite_migration_has_span(files, proofs[i].target_column, 0, "Id INTEGER", 2));
    }
    ASSERT_TRUE(proofs[0].implicit);
    ASSERT_FALSE(proofs[1].implicit);
    ASSERT_TRUE(proofs[2].implicit);
    ASSERT_TRUE(sqlite_migration_has_span(files, proofs[0].source_table, 1, "child(pid", 5));
    ASSERT_TRUE(sqlite_migration_has_span(files, proofs[1].source_table, 1, "child(pid", 5));
    ASSERT_TRUE(sqlite_migration_has_span(files, proofs[2].source_table, 1, "local(value", 5));
    ASSERT_TRUE(sqlite_migration_has_span(files, proofs[0].source_column, 1, "pid INTEGER", 3));
    ASSERT_TRUE(sqlite_migration_has_span(files, proofs[1].source_column, 1, "alt INTEGER", 3));
    ASSERT_TRUE(sqlite_migration_has_span(files, proofs[2].source_column, 1, "value INTEGER", 5));
    ASSERT_TRUE(sqlite_migration_has_span(files, proofs[0].site, 1, "PARENT NOT NULL", 6));
    ASSERT_TRUE(sqlite_migration_has_span(files, proofs[1].site, 1, "id));", 2));
    ASSERT_TRUE(sqlite_migration_has_span(files, proofs[2].site, 1, "parent);", 6));
    PASS();
}

TEST(sqlite_migration_replay_rejects_incomplete_databases) {
    static const char empty_child[] =
        "PRAGMA foreign_keys=ON; BEGIN; CREATE TABLE orphan(pid INTEGER REFERENCES parent); COMMIT;";
    static const char invalid_row[] =
        "PRAGMA foreign_keys=ON; BEGIN; INSERT INTO child VALUES (2, 2); COMMIT;";
    static const char conditional_table[] =
        "PRAGMA foreign_keys=ON; BEGIN; CREATE TABLE IF NOT EXISTS extra(id INTEGER); COMMIT;";
    static const char wrong_primary_key[] =
        "PRAGMA foreign_keys=ON; BEGIN; CREATE TABLE wrong(pid INTEGER REFERENCES parent(other)); COMMIT;";
    static const char same_file[] =
        "PRAGMA foreign_keys=ON; BEGIN; CREATE TABLE parent(id INTEGER PRIMARY KEY);"
        "CREATE TABLE child(pid INTEGER REFERENCES parent); COMMIT;";
    static const CBMSQLiteMigrationInput parent = {sqlite_migration_parent,
                                                   sizeof(sqlite_migration_parent) - 1};
    static const CBMSQLiteMigrationInput child = {sqlite_migration_child,
                                                  sizeof(sqlite_migration_child) - 1};
    CBMSQLiteMigrationInput files[] = {parent, child, {0}};
    CBMSQLiteMigrationFK proofs[CBM_SQLITE_MIGRATION_MAX_PROOFS];
    uint32_t count = 0;
    ASSERT_EQ(cbm_sqlite_replay_migrations(files, 2, proofs, &count), CBM_SQLITE_MIGRATION_OK);
    ASSERT_EQ(count, 3u);

    const CBMSQLiteMigrationInput rejected[] = {
        {invalid_row, sizeof(invalid_row) - 1},
        {conditional_table, sizeof(conditional_table) - 1},
        {wrong_primary_key, sizeof(wrong_primary_key) - 1},
        {invalid_row, CBM_SQLITE_MIGRATION_MAX_FILE_BYTES + 1},
        {invalid_row, sizeof(invalid_row)},
    };
    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); ++i) {
        files[2] = rejected[i];
        count = 3;
        ASSERT_EQ(cbm_sqlite_replay_migrations(files, 3, proofs, &count), CBM_SQLITE_MIGRATION_REJECTED);
        ASSERT_EQ(count, 0u);
    }
    files[0] = (CBMSQLiteMigrationInput){empty_child, sizeof(empty_child) - 1};
    files[1] = parent;
    ASSERT_EQ(cbm_sqlite_replay_migrations(files, 2, proofs, &count), CBM_SQLITE_MIGRATION_REJECTED);
    ASSERT_EQ(count, 0u);
    ASSERT_EQ(cbm_sqlite_replay_migrations(files, 1, proofs, &count), CBM_SQLITE_MIGRATION_REJECTED);
    ASSERT_EQ(count, 0u);
    files[0] = (CBMSQLiteMigrationInput){same_file, sizeof(same_file) - 1};
    ASSERT_EQ(cbm_sqlite_replay_migrations(files, 1, proofs, &count), CBM_SQLITE_MIGRATION_OK);
    ASSERT_EQ(count, 0u);
    PASS();
}

TEST(sqlite_foreign_key_compat_preserves_reference_and_call_spans) {
    static const struct {
        const char *constraint;
        bool accepted;
    } cases[] = {
        {"fk INTEGER REFERENCES parent(id) DEFERRABLE INITIALLY DEFERRED", true},
        {"fk INTEGER REFERENCES parent(id) ON DELETE RESTRICT NOT DEFERRABLE\n"
         " /* timing */ INITIALLY IMMEDIATE", true},
        {"fk INTEGER, FOREIGN KEY(fk) REFERENCES parent(id) DEFERRABLE INITIALLY DEFERRED", true},
        {"fk INTEGER REFERENCES parent(id) DEFERRABLE", true},
        {"fk INTEGER REFERENCES parent(id) DEFERRABLE INITIALLY DEFERRED NOT NULL", true},
        {"fk INTEGER, FOREIGN KEY(fk) REFERENCES parent(id) DEFERRABLE, CHECK(x>1)", true},
        {"fk INTEGER REFERENCES parent(id) DEFERRABLE /* keep */ INITIALLY DEFERRED NOT NULL", true},
        {"fk INTEGER, FOREIGN KEY(fk) REFERENCES parent(id) DEFERRABLE /* keep */ INITIALLY IMMEDIATE,"
         " CHECK(x>1)", true},
        {"fk INTEGER CONSTRAINT fk_parent REFERENCES parent(id)", true},
        {"fk INTEGER CONSTRAINT /* keep */ \"referenced parent\" REFERENCES parent(id)"
         " DEFERRABLE INITIALLY DEFERRED", true},
        {"fk INTEGER, CONSTRAINT [parent key] FOREIGN KEY(fk) REFERENCES parent(id)"
         " DEFERRABLE INITIALLY DEFERRED", true},
        {"fk INTEGER, CONSTRAINT 'parent key' FOREIGN KEY(fk) REFERENCES parent(id)", true},
        {"fk INTEGER, CONSTRAINT \"fk \"\"q\"\" ) ;\" FOREIGN KEY(fk) REFERENCES parent(id)", true},
        {"fk INTEGER REFERENCES parent(id) INITIALLY DEFERRED", false},
        {"fk INTEGER REFERENCES parent(id) DEFERRABLE INITIALLY LATER", false},
        {"fk INTEGER REFERENCES parent(id) DEFERRABLE /* keep */ INITIALLY LATER", false},
        {"fk INTEGER REFERENCES parent(id) DEFERRABLE, x INTEGER", false},
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char source[512];
        int len = snprintf(source, sizeof(source),
                           "PRAGMA foreign_keys=ON;\n"
                           "CREATE TABLE child (x INTEGER CHECK(abs(x)>0), %s);\n",
                           cases[i].constraint);
        ASSERT_TRUE(len > 0 && (size_t)len < sizeof(source));
        const char *ddl = strstr(source, "CREATE TABLE");
        sqlite3_stmt *stmt = NULL;
        int rc = sqlite3_prepare_v3(db, ddl, -1, SQLITE_PREPARE_NO_VTAB, &stmt, NULL);
        ASSERT_EQ(rc, cases[i].accepted ? SQLITE_OK : SQLITE_ERROR);
        ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
        TSTree *tree = cbm_parse_source(parser, source, (uint32_t)len, (TSParseOptions){0});
        ASSERT_NOT_NULL(tree);
        TSNode root = ts_tree_root_node(tree);
        ASSERT_EQ(ts_node_has_error(root), !cases[i].accepted);
        if (cases[i].accepted) {
            uint32_t target = (uint32_t)(strstr(source, "parent(id)") - source);
            ASSERT_TRUE(sqlite_corpus_span(root, "object_reference", target, target + 6));
            ASSERT_TRUE(sqlite_corpus_span(root, "identifier", target + 7, target + 9));
            const char *comment = strstr(source, "/* keep */");
            if (comment) {
                uint32_t offset = (uint32_t)(comment - source);
                ASSERT_TRUE(sqlite_corpus_span(root, "marginalia", offset, offset + 10));
            }
        }
        ts_tree_delete(tree);
        CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "deferred_fk.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_EQ(result->has_error || result->parse_incomplete, !cases[i].accepted);
        ASSERT_EQ(result->calls.count, 1);
        ASSERT_STR_EQ(result->calls.items[0].callee_name, "abs");
        uint32_t call = (uint32_t)(strstr(source, "abs(x)") - source);
        ASSERT_EQ(result->calls.items[0].site_start_byte, call);
        ASSERT_EQ(result->calls.items[0].site_end_byte, call + 6);
        cbm_free_result(result);
    }
    ts_parser_delete(parser);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sql_named_foreign_key_recovery_preserves_later_tables) {
    static const char sql[] =
        "CREATE TABLE p (a INT PRIMARY KEY);\n"
        "CREATE TABLE child (\n"
        "  a INT PRIMARY KEY REFERENCES p(a),\n"
        "  CONSTRAINT named_fk FOREIGN KEY (a)\n"
        ")\n"
        "CREATE TABLE next_bad (a INT, FOREIGN KEY (a)));\n"
        "\n"
        "CREATE TABLE another_good (a INT REFERENCES p(a));\n";
    CBMFileResult *result = do_extract(sql, CBM_LANG_SQL, "named_fk_recovery.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_TRUE(result->parse_incomplete);
    ASSERT_STR_EQ(result->error_ranges, "5-5,6-6,4-4");
    ASSERT_TRUE(has_def(result, "another_good"));

    const char *parent_column = strstr(sql, "REFERENCES p(a)") + sizeof("REFERENCES p(") - 1;
    const char *later_column = strstr(parent_column, "REFERENCES p(a)") + sizeof("REFERENCES p(") - 1;
    int earlier = 0, later = 0;
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_FOREIGN_COLUMN)
            continue;
        ASSERT_STR_EQ(usage->ref_name, "covproj.named_fk_recovery.p.a");
        const char *column = parent_column;
        if (strcmp(usage->enclosing_func_qn, "covproj.named_fk_recovery.another_good.a") == 0) {
            column = later_column;
            later++;
        } else {
            ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.named_fk_recovery.child.a");
            earlier++;
        }
        ASSERT_EQ(usage->site_start_byte, (uint32_t)(column - sql));
        ASSERT_EQ(usage->site_end_byte, usage->site_start_byte + 1);
    }
    ASSERT_EQ(earlier, 1);
    ASSERT_EQ(later, 1);
    cbm_free_result(result);
    PASS();
}

TEST(sql_foreign_key_diagnoses_unequal_explicit_column_lists) {
    static const char *sources[] = {
        "CONSTRAINT fk FOREIGN KEY(a,b) REFERENCES rejected(a)",
        "CONSTRAINT fk FOREIGN KEY(a) REFERENCES rejected(a, /* keep */ b)",
    };
    const char *prefix =
        "CREATE TABLE rejected (a INTEGER, b INTEGER, PRIMARY KEY(a,b));\n"
        "CREATE TABLE accepted (a INTEGER PRIMARY KEY);\n"
        "CREATE TABLE child (a INTEGER, b INTEGER,\n";
    const char *suffix = ",\nCONSTRAINT valid_fk FOREIGN KEY(a) REFERENCES accepted(a));\n";
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        char sql[512];
        int len = snprintf(sql, sizeof(sql), "%s%s%s", prefix, sources[i], suffix);
        ASSERT_TRUE(len > 0 && (size_t)len < sizeof(sql));
        CBMFileResult *result = do_extract(sql, CBM_LANG_SQL, "foreign_key_arity.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_TRUE(result->parse_incomplete);
        ASSERT_STR_EQ(result->error_ranges, "4-4");
        int tables = 0, columns = 0;
        for (int j = 0; j < result->usages.count; j++) {
            const CBMUsage *usage = &result->usages.items[j];
            if (usage->kind == CBM_USAGE_SQL_FOREIGN_TABLE) {
                ASSERT_EQ(usage->site_start_byte, (uint32_t)(strstr(sql, "accepted(a)") - sql));
                tables++;
            }
            if (usage->kind == CBM_USAGE_SQL_FOREIGN_COLUMN)
                columns++;
        }
        ASSERT_EQ(tables, 1);
        ASSERT_EQ(columns, 1);
        cbm_free_result(result);
    }
    PASS();
}

TEST(sql_foreign_key_diagnoses_missing_child_columns) {
    const char *sql =
        "CREATE TABLE rejected (a INTEGER PRIMARY KEY);\n"
        "CREATE TABLE accepted (a INTEGER PRIMARY KEY);\n"
        "CREATE TABLE child (a INTEGER,\n"
        "CONSTRAINT fk FOREIGN KEY(missing) REFERENCES rejected(a),\n"
        "CONSTRAINT valid_fk FOREIGN KEY(a) REFERENCES accepted(a));\n";
    CBMFileResult *result = do_extract(sql, CBM_LANG_SQL, "foreign_key_local.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_TRUE(result->parse_incomplete);
    ASSERT_STR_EQ(result->error_ranges, "4-4");
    int tables = 0, columns = 0;
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (usage->kind == CBM_USAGE_SQL_FOREIGN_TABLE) {
            ASSERT_EQ(usage->site_start_byte, (uint32_t)(strstr(sql, "accepted(a)") - sql));
            tables++;
        }
        if (usage->kind == CBM_USAGE_SQL_FOREIGN_COLUMN)
            columns++;
    }
    ASSERT_EQ(tables, 1);
    ASSERT_EQ(columns, 1);
    cbm_free_result(result);
    PASS();
}

TEST(sql_foreign_key_keeps_uncertain_child_column_names) {
    static const char *const sources[] = {
        "CREATE TABLE child (LIKE public.parent, FOREIGN KEY(id) REFERENCES parent(id));",
        "CREATE TABLE child (a INT /*! , id INT */, FOREIGN KEY(id) REFERENCES parent(id));",
        "CREATE TABLE child (a INT /*M! , id INT */, FOREIGN KEY(id) REFERENCES parent(id));",
        "CREATE TABLE child (a INT, FOREIGN KEY(my_row_id) REFERENCES parent(id));",
        "CREATE TABLE IF NOT EXISTS child (a INT, FOREIGN KEY(id) REFERENCES parent(id));",
        "CREATE TABLE child (\"ID\" INT, FOREIGN KEY(\"id\") REFERENCES parent(id));",
    };
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        char sql[256];
        int len = snprintf(sql, sizeof(sql), "CREATE TABLE parent (id INT PRIMARY KEY);\n%s", sources[i]);
        ASSERT_TRUE(len > 0 && (size_t)len < sizeof(sql));
        CBMFileResult *result = do_extract(sql, CBM_LANG_SQL, "foreign_key_local.sql");
        ASSERT_NOT_NULL(result);
        ASSERT_FALSE(result->parse_incomplete);
        int tables = 0;
        for (int j = 0; j < result->usages.count; j++) {
            if (result->usages.items[j].kind == CBM_USAGE_SQL_FOREIGN_TABLE)
                tables++;
        }
        ASSERT_EQ(tables, 1);
        cbm_free_result(result);
    }
    PASS();
}

TEST(sqlite_corpus_schema_keeps_ddl_columns_references_and_spans) {
    char *source = sqlite_corpus_source("schema");
    ASSERT_NOT_NULL(source);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, (uint32_t)strlen(source), (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    static const struct {
        const char *kind, *context;
        uint32_t offset, length;
    } sites[] = {
        {"identifier", "parent (", 0, 6},
        {"identifier", "child (", 0, 5},
        {"identifier", "id INTEGER PRIMARY KEY AUTOINCREMENT", 0, 2},
        {"column_definition", "parent_id INTEGER REFERENCES parent(id)", 0, 0},
        {"object_reference", "REFERENCES parent(id)", 11, 6},
        {"identifier", "REFERENCES parent(id)", 18, 2},
        {"identifier", "status TEXT DEFAULT pending", 0, 6},
        {"literal", "pending NOT NULL", 0, 7},
        {"literal", "-1 NOT NULL", 0, 2},
        {"keyword_current_timestamp", "CURRENT_TIMESTAMP", 0, 0},
        {"literal", "TRUE NOT NULL", 0, 4},
        {"literal", "FALSE,", 0, 5},
        {"literal", "absent INTEGER DEFAULT NULL", 23, 4},
        {"invocation", "lower('NEW')", 0, 0},
        {"field", "CHECK (score >= -1)", 7, 5},
        {"alter_table", "ALTER TABLE main.child ADD COLUMN \"note limit\" INTEGER", 0, 0},
        {"column_definition", "note TEXT DEFAULT pending CHECK (length(note) <= score + `note limit`)", 0, 0},
        {"literal", "pending CHECK", 0, 7},
        {"invocation", "length(note)", 0, 0},
        {"field", "score + `note limit`", 0, 5},
        {"field", "+ `note limit`", 2, 12},
        {"alter_table", "ALTER TABLE child RENAME COLUMN note TO memo", 0, 0},
        {"identifier", "note TO memo", 0, 4},
        {"identifier", "note TO memo", 8, 4},
        {"alter_table", "ALTER TABLE child DROP COLUMN memo", 0, 0},
        {"identifier", "DROP COLUMN memo", 12, 4},
        {"field", "c.id", 0, 0},
        {"field", "c.parent_id", 0, 0},
        {"field", "p.id", 0, 0},
        {"object_reference", "FROM child AS c", 5, 5},
        {"object_reference", "JOIN parent AS p", 5, 6},
        {"field", "c.status", 0, 0},
        {"object_reference", "FROM child;\n", 5, 5},
    };
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        const char *site = strstr(source, sites[i].context);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source) + sites[i].offset;
        uint32_t length = sites[i].length ? sites[i].length : (uint32_t)strlen(sites[i].context);
        if (!sqlite_corpus_span(root, sites[i].kind, start, start + length))
            fprintf(stderr, "  missing SQLite %s at %u:%u (%s)\n", sites[i].kind, start,
                    start + length, sites[i].context);
        ASSERT_TRUE(sqlite_corpus_span(root, sites[i].kind, start, start + length));
    }
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "corpus_schema.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    static const char *const entities[] = {"parent", "child", "active_child", "child_copy"};
    for (size_t i = 0; i < sizeof(entities) / sizeof(entities[0]); i++) {
        int matches = 0;
        for (int j = 0; j < r->defs.count; j++) {
            const CBMDefinition *def = &r->defs.items[j];
            if (strcmp(def->name, entities[i]) != 0)
                continue;
            ASSERT_STR_EQ(def->label, i == 2 ? "View" : "Table");
            matches++;
        }
        ASSERT_EQ(matches, 1);
    }
    const char *lower = strstr(source, "lower('NEW')");
    int calls = 0, bare_references = 0, fk_tables = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (call->site_start_byte == (uint32_t)(lower - source)) {
            ASSERT_STR_EQ(call->callee_name, "lower");
            ASSERT_EQ(call->site_end_byte, (uint32_t)(lower - source) + strlen("lower('NEW')"));
            calls++;
        }
    }
    const char *pending = strstr(source, "pending NOT NULL");
    const char *foreign_table = strstr(source, "REFERENCES parent(id)") + strlen("REFERENCES ");
    for (int i = 0; i < r->usages.count; i++) {
        const CBMUsage *usage = &r->usages.items[i];
        bare_references += r->usages.items[i].site_start_byte == (uint32_t)(pending - source);
        if (usage->kind != CBM_USAGE_SQL_FOREIGN_TABLE)
            continue;
        ASSERT_STR_EQ(usage->ref_name, "covproj.corpus_schema.parent");
        ASSERT_EQ(usage->site_start_byte, (uint32_t)(foreign_table - source));
        ASSERT_EQ(usage->site_end_byte, (uint32_t)(foreign_table - source) + strlen("parent"));
        fk_tables++;
    }
    ASSERT_EQ(calls, 1);
    ASSERT_EQ(bare_references, 0);
    ASSERT_EQ(fk_tables, 1);
    cbm_free_result(r);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    free(source);
    PASS();
}

TEST(sqlite_corpus_trigger_entities_relations_and_spans) {
    char *source = sqlite_corpus_source("triggers");
    ASSERT_NOT_NULL(source);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, (uint32_t)strlen(source), (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    static const char *const fields[] = {
        "NEW.parent_id", "OLD.parent_id", "NEW.status", "NEW.id", "OLD.id",
    };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        const char *site = strstr(source, fields[i]);
        ASSERT_NOT_NULL(site);
        uint32_t start = (uint32_t)(site - source);
        ASSERT_TRUE(sqlite_corpus_span(root, "field", start, start + (uint32_t)strlen(fields[i])));
    }
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "corpus_triggers.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    const char *module = NULL, *touch = NULL, *insert = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *def = &r->defs.items[i];
        if (strcmp(def->label, "Module") == 0)
            module = def->qualified_name;
        else if (strcmp(def->name, "touch") == 0) {
            ASSERT_STR_EQ(def->label, "Function");
            ASSERT_EQ(def->start_line, 5);
            ASSERT_EQ(def->end_line, 12);
            touch = def->qualified_name;
        } else if (strcmp(def->name, "insert_child") == 0) {
            ASSERT_STR_EQ(def->label, "Function");
            ASSERT_EQ(def->start_line, 13);
            ASSERT_EQ(def->end_line, 17);
            insert = def->qualified_name;
        }
    }
    ASSERT_NOT_NULL(module);
    ASSERT_NOT_NULL(touch);
    ASSERT_NOT_NULL(insert);
    ASSERT_TRUE(has_def(r, "child"));
    ASSERT_TRUE(has_def(r, "audit"));
    ASSERT_TRUE(has_def(r, "child_view"));
    ASSERT_FALSE(has_def(r, "fake"));
    static const char *const calls[] = {
        "before_trigger(0)", "lower(NEW.status)", "changed(NEW.id)", "unchanged(OLD.id)",
        "coalesce(NEW.status, 'new')", "after_trigger(9)",
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        const char *site = strstr(source, calls[i]);
        ASSERT_NOT_NULL(site);
        int matches = 0;
        for (int j = 0; j < r->calls.count; j++) {
            const CBMCall *call = &r->calls.items[j];
            if (call->site_start_byte != (uint32_t)(site - source))
                continue;
            ASSERT_EQ(strlen(call->callee_name), strcspn(calls[i], "("));
            ASSERT_EQ(memcmp(call->callee_name, calls[i], strlen(call->callee_name)), 0);
            ASSERT_EQ(call->site_end_byte, (uint32_t)(site - source) + strlen(calls[i]));
            ASSERT_STR_EQ(call->enclosing_func_qn,
                          i == 0 || i == 5 ? module : i == 4 ? insert : touch);
            matches++;
        }
        ASSERT_EQ(matches, 1);
    }
    static const struct {
        const char *context, *name;
        bool insert;
    } tables[] = {
        {"ON child\n", "child", false},
        {"UPDATE child SET", "child", false},
        {"INTO audit(", "audit", false},
        {"FROM audit WHERE", "audit", false},
        {"ON child_view\n", "child_view", true},
        {"INTO child(", "child", true},
    };
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); i++) {
        const char *context = strstr(source, tables[i].context);
        ASSERT_NOT_NULL(context);
        const char *site = strstr(context, tables[i].name);
        ASSERT_NOT_NULL(site);
        int matches = 0;
        for (int j = 0; j < r->usages.count; j++) {
            const CBMUsage *usage = &r->usages.items[j];
            if (usage->site_start_byte != (uint32_t)(site - source))
                continue;
            ASSERT_EQ(usage->site_end_byte, (uint32_t)(site - source) + strlen(tables[i].name));
            ASSERT_STR_EQ(usage->ref_name, tables[i].name);
            ASSERT_STR_EQ(usage->enclosing_func_qn, tables[i].insert ? insert : touch);
            matches++;
        }
        ASSERT_EQ(matches, 1);
    }
    cbm_free_result(r);
    free(source);
    PASS();
}

TEST(sqlite_corpus_damage_preserves_adjacent_entities_and_scopes) {
    char *source = sqlite_corpus_source("malformed");
    ASSERT_NOT_NULL(source);
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "corpus_malformed.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 4);
    ASSERT_NOT_NULL(strstr(r->error_ranges, "3-3"));
    ASSERT_NOT_NULL(strstr(r->error_ranges, "5-5"));
    ASSERT_NOT_NULL(strstr(r->error_ranges, "7-7"));
    ASSERT_NOT_NULL(strstr(r->error_ranges, "11-11"));
    ASSERT_NOT_NULL(strstr(r->error_ranges, "16-16"));
    static const char *const tables[] = {
        "before_damage", "after_default", "after_alter", "after_header", "after_body",
    };
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); i++)
        ASSERT_TRUE(has_def(r, tables[i]));
    ASSERT_FALSE(has_def(r, "broken_header"));
    const char *module = NULL, *survivor = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *def = &r->defs.items[i];
        if (strcmp(def->label, "Module") == 0)
            module = def->qualified_name;
        if (strcmp(def->name, "survivor") == 0) {
            ASSERT_STR_EQ(def->label, "Function");
            ASSERT_EQ(def->start_line, 13);
            ASSERT_EQ(def->end_line, 14);
            survivor = def->qualified_name;
        }
    }
    ASSERT_NOT_NULL(module);
    ASSERT_NOT_NULL(survivor);
    static const char *const calls[] = {"survived(NEW.id)", "final_call(id)"};
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        const char *site = strstr(source, calls[i]);
        ASSERT_NOT_NULL(site);
        int matches = 0;
        for (int j = 0; j < r->calls.count; j++) {
            const CBMCall *call = &r->calls.items[j];
            if (call->site_start_byte != (uint32_t)(site - source))
                continue;
            ASSERT_EQ(call->site_end_byte, (uint32_t)(site - source) + strlen(calls[i]));
            ASSERT_STR_EQ(call->enclosing_func_qn, i == 0 ? survivor : module);
            matches++;
        }
        ASSERT_EQ(matches, 1);
    }
    const char *site = strstr(source, "INTO after_body");
    ASSERT_NOT_NULL(site);
    site += strlen("INTO ");
    int refs = 0;
    for (int i = 0; i < r->usages.count; i++) {
        const CBMUsage *usage = &r->usages.items[i];
        if (usage->site_start_byte == (uint32_t)(site - source)) {
            ASSERT_EQ(usage->site_end_byte, (uint32_t)(site - source) + strlen("after_body"));
            ASSERT_STR_EQ(usage->ref_name, "after_body");
            ASSERT_STR_EQ(usage->enclosing_func_qn, survivor);
            refs++;
        }
    }
    ASSERT_EQ(refs, 1);
    cbm_free_result(r);
    free(source);
    PASS();
}

TEST(sqlite_corpus_prepare_is_a_syntax_reference_without_execution) {
    char *valid = sqlite_corpus_source("schema");
    char *broken = sqlite_corpus_source("malformed");
    ASSERT_NOT_NULL(valid);
    ASSERT_NOT_NULL(broken);
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, NULL), SQLITE_OK);
    static const char *const accepted[] = {"CREATE TABLE parent", "CREATE TABLE child (",
                                          "CREATE VIEW active_child"};
    static const char *const rejected[] = {"CREATE TABLE broken_default"};
    for (int damaged = 0; damaged < 2; damaged++) {
        const char *source = damaged ? broken : valid;
        size_t count = damaged ? sizeof(rejected) / sizeof(rejected[0])
                               : sizeof(accepted) / sizeof(accepted[0]);
        for (size_t i = 0; i < count; i++) {
            const char *start = strstr(source, damaged ? rejected[i] : accepted[i]);
            ASSERT_NOT_NULL(start);
            const char *end = strchr(start, ';');
            ASSERT_NOT_NULL(end);
            sqlite3_stmt *statement = NULL;
            const char *tail = NULL;
            int rc = sqlite3_prepare_v3(db, start, (int)(end + 1 - start), SQLITE_PREPARE_NO_VTAB,
                                       &statement, &tail);
            ASSERT_EQ(rc, damaged ? SQLITE_ERROR : SQLITE_OK);
            if (damaged) {
                if (sqlite3_error_offset(db) < 0)
                    fprintf(stderr, "  SQLite rejected %s without a syntax offset: %s\n",
                            rejected[i], sqlite3_errmsg(db));
                ASSERT_GTE(sqlite3_error_offset(db), 0);
            } else {
                ASSERT_NOT_NULL(statement);
                ASSERT_TRUE(tail == end + 1);
            }
            ASSERT_EQ(sqlite3_finalize(statement), SQLITE_OK);
        }
    }
    /* No sqlite3_step: even the accepted CREATE TABLE left no schema behind. */
    ASSERT_EQ(sqlite3_table_column_metadata(db, NULL, "parent", NULL, NULL, NULL, NULL, NULL, NULL),
              SQLITE_ERROR);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    free(valid);
    free(broken);
    PASS();
}

TEST(sqlite_schema_extensions_keep_columns_and_calls) {
    static const char source[] =
        "PRAGMA foreign_keys=OFF;\n"
        "CREATE TABLE parent (id INTEGER PRIMARY KEY) WITHOUT ROWID;\n"
        "CREATE TABLE child (\n"
        "  id INTEGER,\n"
        "  parent_id INTEGER,\n"
        "  CONSTRAINT `fk_child` FOREIGN KEY (parent_id) REFERENCES parent(id)\n"
        ");\n"
        "SELECT hook(id) FROM child;\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "sqlite_schema.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_TRUE(has_def(r, "parent"));
    ASSERT_TRUE(has_def(r, "child"));
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(tree)));
    int columns = 0;
    int parent_id = 0;
    TSTreeCursor cursor = ts_tree_cursor_new(ts_tree_root_node(tree));
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (strcmp(ts_node_type(node), "column_definition") == 0) {
            columns++;
            uint32_t start = ts_node_start_byte(node);
            uint32_t length = ts_node_end_byte(node) - start;
            parent_id += length == strlen("parent_id INTEGER") &&
                         memcmp(source + start, "parent_id INTEGER", length) == 0;
        }
        if (ts_tree_cursor_goto_first_child(&cursor)) {
            continue;
        }
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor)) {
                goto sqlite_columns_done;
            }
        }
    }
sqlite_columns_done:
    ASSERT_EQ(columns, 3);
    ASSERT_EQ(parent_id, 1);
    ts_tree_cursor_delete(&cursor);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    int hook_calls = 0;
    const char *site = strstr(source, "hook(id)");
    ASSERT_NOT_NULL(site);
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (call->callee_name && strcmp(call->callee_name, "hook") == 0) {
            ASSERT_EQ(call->site_start_byte, (uint32_t)(site - source));
            ASSERT_EQ(call->site_end_byte, (uint32_t)(site - source) + strlen("hook(id)"));
            hook_calls++;
        }
    }
    ASSERT_EQ(hook_calls, 1);
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_triggers_keep_calls_tables_and_exact_scope) {
    static const char source[] =
        "CREATE TABLE child (id INT, marker INT); CREATE TABLE audit (id INT);\n"
        "SELECT hook(0);\n"
        "CREATE TEMP TRIGGER IF NOT EXISTS touch\n"
        "AFTER UPDATE OF id, marker ON main.child FOR EACH ROW\n"
        "WHEN hook(NEW.id) > 0 AND NEW.marker IS NOT NULL\n"
        "BEGIN\n"
        "  UPDATE child SET id = CASE WHEN NEW.id > 0 THEN hook(NEW.id) ELSE OLD.id END;\n"
        "  INSERT INTO audit SELECT id FROM child WHERE marker <> 'END; CREATE TRIGGER fake';\n"
        "  DELETE FROM audit WHERE id = OLD.id;\n"
        "  SELECT hook(CASE WHEN NEW.id > 0 THEN NEW.id ELSE OLD.id END); -- END;\n"
        "END;\n"
        "SELECT hook(9);\n"
        "CREATE TRIGGER remove BEFORE DELETE ON child BEGIN SELECT hook(OLD.id); END; "
        "SELECT hook(10);\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "sqlite_triggers.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    const char *touch_qn = NULL, *remove_qn = NULL, *module_qn = NULL;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *def = &r->defs.items[i];
        if (strcmp(def->name, "touch") == 0) {
            ASSERT_STR_EQ(def->label, "Function");
            ASSERT_EQ(def->start_line, 3);
            ASSERT_EQ(def->end_line, 11);
            touch_qn = def->qualified_name;
        } else if (strcmp(def->name, "remove") == 0) {
            ASSERT_STR_EQ(def->label, "Function");
            ASSERT_EQ(def->start_line, 13);
            ASSERT_EQ(def->end_line, 13);
            remove_qn = def->qualified_name;
        } else if (strcmp(def->label, "Module") == 0) {
            module_qn = def->qualified_name;
        }
    }
    ASSERT_NOT_NULL(touch_qn);
    ASSERT_NOT_NULL(remove_qn);
    ASSERT_NOT_NULL(module_qn);
    ASSERT_FALSE(has_def(r, "fake"));
    static const char *const sites[] = {
        "hook(0)", "hook(NEW.id)", "hook(NEW.id)",
        "hook(CASE WHEN NEW.id > 0 THEN NEW.id ELSE OLD.id END)",
        "hook(9)", "hook(OLD.id)", "hook(10)",
    };
    const char *search = source;
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        const char *site = strstr(search, sites[i]);
        ASSERT_NOT_NULL(site);
        int matches = 0;
        for (int j = 0; j < r->calls.count; j++) {
            const CBMCall *call = &r->calls.items[j];
            if (call->site_start_byte != (uint32_t)(site - source))
                continue;
            ASSERT_STR_EQ(call->callee_name, "hook");
            ASSERT_EQ(call->site_end_byte, (uint32_t)(site - source) + strlen(sites[i]));
            ASSERT_STR_EQ(call->enclosing_func_qn,
                          i >= 1 && i <= 3 ? touch_qn : i == 5 ? remove_qn : module_qn);
            matches++;
        }
        ASSERT_EQ(matches, 1);
        search = site + strlen(sites[i]);
    }
    static const char *const tables[] = {
        "main.child FOR", "child SET", "audit SELECT", "child WHERE", "audit WHERE",
    };
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); i++) {
        const char *site = strstr(source, tables[i]);
        ASSERT_NOT_NULL(site);
        if (i == 0)
            site += 5;
        size_t len = strcspn(site, " ");
        int matches = 0;
        for (int j = 0; j < r->usages.count; j++) {
            const CBMUsage *usage = &r->usages.items[j];
            if (usage->site_start_byte == (uint32_t)(site - source) &&
                usage->site_end_byte == (uint32_t)(site - source) + len) {
                ASSERT_STR_EQ(usage->enclosing_func_qn, touch_qn);
                ASSERT_EQ(strlen(usage->ref_name), len);
                ASSERT_EQ(memcmp(usage->ref_name, site, len), 0);
                matches++;
            }
        }
        ASSERT_EQ(matches, 1);
    }
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_trigger_text_inside_literals_does_not_define_triggers) {
    static const char source[] =
        "SELECT $$; "
        "CREATE TRIGGER ghost AFTER INSERT ON child BEGIN SELECT hook(1); END; "
        "$$;\n"
        "SELECT $body$; "
        "CREATE TRIGGER ghost_tag AFTER INSERT ON child BEGIN SELECT hook(2); END; "
        "$body$;\n"
        "SELECT '; CREATE TRIGGER ghost_string AFTER INSERT ON child BEGIN SELECT 1; END;';\n"
        "/* ; CREATE TRIGGER ghost_comment AFTER INSERT ON child BEGIN SELECT 1; END; */\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "trigger_literals.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_FALSE(has_def(r, "ghost"));
    ASSERT_FALSE(has_def(r, "ghost_tag"));
    ASSERT_FALSE(has_def(r, "ghost_string"));
    ASSERT_FALSE(has_def(r, "ghost_comment"));
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_trigger_schema_identity_and_builtin_call_are_preserved) {
    static const char source[] =
        "CREATE TABLE child (id INT, marker INT);\n"
        "CREATE TRIGGER main.touch AFTER UPDATE OF id ON child\n"
        "WHEN NEW.id != OLD.id AND NEW.marker IS OLD.marker\n"
        "BEGIN UPDATE child SET marker = COALESCE(NEW.marker, NEW.id * 1000); END;\n"
        "CREATE TEMPORARY TRIGGER touch AFTER INSERT ON child\n"
        "BEGIN SELECT hook(NEW.id); END;\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "trigger_identity.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    const char *main_qn = NULL, *temp_qn = NULL;
    int triggers = 0;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *def = &r->defs.items[i];
        if (strcmp(def->name, "touch") != 0)
            continue;
        ASSERT_STR_EQ(def->label, "Function");
        if (def->start_line == 2)
            main_qn = def->qualified_name;
        if (def->start_line == 5)
            temp_qn = def->qualified_name;
        triggers++;
    }
    ASSERT_EQ(triggers, 2);
    ASSERT_NOT_NULL(main_qn);
    ASSERT_NOT_NULL(temp_qn);
    ASSERT_TRUE(strcmp(main_qn, temp_qn) != 0);
    const char *coalesce = strstr(source, "COALESCE(NEW.marker, NEW.id * 1000)");
    const char *hook = strstr(source, "hook(NEW.id)");
    ASSERT_NOT_NULL(coalesce);
    ASSERT_NOT_NULL(hook);
    int builtins = 0, hooks = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (call->site_start_byte == (uint32_t)(coalesce - source)) {
            ASSERT_STR_EQ(call->callee_name, "COALESCE");
            ASSERT_STR_EQ(call->enclosing_func_qn, main_qn);
            ASSERT_EQ(call->site_end_byte,
                      (uint32_t)(coalesce - source) + strlen("COALESCE(NEW.marker, NEW.id * 1000)"));
            builtins++;
        }
        if (call->site_start_byte == (uint32_t)(hook - source)) {
            ASSERT_STR_EQ(call->callee_name, "hook");
            ASSERT_STR_EQ(call->enclosing_func_qn, temp_qn);
            ASSERT_EQ(call->site_end_byte, (uint32_t)(hook - source) + strlen("hook(NEW.id)"));
            hooks++;
        }
    }
    ASSERT_EQ(builtins, 1);
    ASSERT_EQ(hooks, 1);
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_trigger_multiline_create_preserves_call_lines) {
    static const char source[] =
        "CREATE\r\n"
        "TRIGGER touch AFTER INSERT ON child\n"
        "WHEN hook(NEW.id) > 0\n"
        "BEGIN SELECT hook(OLD.id); END;\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "trigger_multiline.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    int hooks = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (strcmp(call->callee_name, "hook") != 0)
            continue;
        const char *site = strstr(source, hooks == 0 ? "hook(NEW.id)" : "hook(OLD.id)");
        ASSERT_NOT_NULL(site);
        ASSERT_EQ(call->start_line, hooks == 0 ? 3 : 4);
        ASSERT_EQ(call->site_start_byte, (uint32_t)(site - source));
        ASSERT_EQ(call->site_end_byte, (uint32_t)(site - source) + strlen("hook(NEW.id)"));
        hooks++;
    }
    ASSERT_EQ(hooks, 2);
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_default_syntax_errors_are_reported_without_changing_spans) {
    static const char source[] =
        "PRAGMA user_version=1;\n"
        "CREATE TABLE defaults (\n"
        "  a INT DEFAULT NOT NULL,\n"
        "  b INT DEFAULT (hook()) + NOT NULL,\n"
        "  c INT DEFAULT 0 NOT LIKE NULL\n"
        ");\n"
        "SELECT hook(9);\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(tree)));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "sqlite_default_syntax.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 3);
    ASSERT_STR_EQ(r->error_ranges, "3-3,4-4,5-5");
    ASSERT_TRUE(has_def(r, "defaults"));
    int calls = 0;
    const char *search = source;
    static const char *const sites[] = {"hook()", "hook(9)"};
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
        const char *site = strstr(search, sites[i]);
        ASSERT_NOT_NULL(site);
        for (int j = 0; j < r->calls.count; j++) {
            const CBMCall *call = &r->calls.items[j];
            if (call->site_start_byte != (uint32_t)(site - source))
                continue;
            ASSERT_STR_EQ(call->callee_name, "hook");
            ASSERT_EQ(call->site_end_byte, (uint32_t)(site - source) + strlen(sites[i]));
            ASSERT_EQ(call->start_line, i == 0 ? 4 : 7);
            calls++;
        }
        search = site + strlen(sites[i]);
    }
    ASSERT_EQ(calls, 2);
    cbm_free_result(r);

    static const char *const autoincrement[] = {
        "CREATE TABLE t(\n"
        " id INTEGER PRIMARY KEY AUTOINCREMENT,\n"
        " x INT DEFAULT 0 NOT LIKE NULL,\n"
        " y INT\n"
        ");\n",
        "CREATE TABLE t(\n"
        " id INTEGER PRIMARY KEY AUTOINCREMENT,\n"
        " x INT DEFAULT 0 NOT LIKE NULL,\n"
        " y INT CHECK(missing > 0)\n"
        ");\n",
    };
    for (size_t i = 0; i < sizeof(autoincrement) / sizeof(autoincrement[0]); i++) {
        r = do_extract(autoincrement[i], CBM_LANG_SQL, "sqlite_autoincrement_default.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_TRUE(r->parse_incomplete);
        ASSERT_EQ(r->error_region_count, i == 0 ? 1 : 2);
        ASSERT_STR_EQ(r->error_ranges, i == 0 ? "3-3" : "1-5,3-3");
        cbm_free_result(r);
    }
    PASS();
}

TEST(sqlite_valid_default_expressions_stay_clean) {
    static const char source[] =
        "PRAGMA foreign_keys=ON;\n"
        "CREATE TABLE defaults (\n"
        "  a INT DEFAULT 0 NOT NULL,\n"
        "  b INT DEFAULT -1 NOT NULL,\n"
        "  c TEXT DEFAULT 'x',\n"
        "  d TEXT DEFAULT CURRENT_TIMESTAMP NOT NULL,\n"
        "  e TEXT DEFAULT 'NOT NULL; PRAGMA user_version=1;',\n"
        "  f INT DEFAULT (hook()) NOT NULL,\n"
        "  g INT DEFAULT (NOT NULL),\n"
        "  h INT DEFAULT (0 NOT LIKE NULL),\n"
        "  i BLOB DEFAULT X'abcd' NOT NULL,\n"
        "  j INT DEFAULT NULL NOT NULL\n"
        ");\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "sqlite_valid_defaults.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_TRUE(has_def(r, "defaults"));
    const char *site = strstr(source, "hook()");
    ASSERT_NOT_NULL(site);
    int calls = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        if (call->site_start_byte == (uint32_t)(site - source)) {
            ASSERT_STR_EQ(call->callee_name, "hook");
            ASSERT_EQ(call->site_end_byte, (uint32_t)(site - source) + strlen("hook()"));
            ASSERT_EQ(call->start_line, 8);
            calls++;
        }
    }
    ASSERT_EQ(calls, 1);
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_bare_defaults_preserve_columns_literals_and_call_spans) {
    static const char source[] =
        "PRAGMA foreign_keys=ON;\n"
        "CREATE TABLE defaults (\n"
        "  a TEXT DEFAULT bare_value,\n"
        "  b TEXT DEFAULT x NOT NULL,\n"
        "  c TEXT DEFAULT long_name /* retained */ NOT\r\n"
        "    NULL,\n"
        "  d TEXT DEFAULT unique_value UNIQUE,\n"
        "  e TEXT DEFAULT indexed,\n"
        "  f TEXT DEFAULT abort,\n"
        "  g TEXT DEFAULT action NOT NULL,\n"
        "  h TEXT DEFAULT key UNIQUE,\n"
        "  i TEXT DEFAULT pragma,\n"
        "  tail INT\n"
        ");\n"
        "SELECT hook(tail) FROM defaults;\n";
    static const char *const values[] = {
        "bare_value", "x NOT", "long_name", "unique_value",
        "indexed", "abort", "action NOT", "key UNIQUE", "pragma",
    };
    static const size_t lengths[] = {10, 1, 9, 12, 7, 5, 6, 3, 6};
    static const char *const names[] = {"a", "b", "c", "d", "e", "f", "g", "h", "i", "tail"};
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(tree)));
    int columns = 0, defaults = 0;
    TSTreeCursor cursor = ts_tree_cursor_new(ts_tree_root_node(tree));
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (strcmp(ts_node_type(node), "column_definition") == 0) {
            ASSERT_LT(columns, 10);
            TSNode name = ts_node_child_by_field_name(node, "name", 4);
            ASSERT_FALSE(ts_node_is_null(name));
            ASSERT_EQ(ts_node_end_byte(name) - ts_node_start_byte(name), strlen(names[columns]));
            ASSERT_TRUE(memcmp(source + ts_node_start_byte(name), names[columns],
                               strlen(names[columns])) == 0);
            columns++;
        }
        if (strcmp(ts_node_type(node), "literal") == 0) {
            for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
                const char *site = strstr(source, values[i]);
                ASSERT_NOT_NULL(site);
                if (ts_node_start_byte(node) == (uint32_t)(site - source)) {
                    ASSERT_EQ(ts_node_end_byte(node), (uint32_t)(site - source) + lengths[i]);
                    defaults++;
                }
            }
        }
        if (ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor))
                goto bare_defaults_done;
        }
    }
bare_defaults_done:
    ASSERT_EQ(columns, 10);
    ASSERT_EQ(defaults, 9);
    ts_tree_cursor_delete(&cursor);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "sqlite_bare_defaults.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_TRUE(has_def(r, "defaults"));
    const char *hook = strstr(source, "hook(tail)");
    ASSERT_NOT_NULL(hook);
    int calls = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        ASSERT_STR_EQ(call->callee_name, "hook");
        ASSERT_EQ(call->site_start_byte, (uint32_t)(hook - source));
        ASSERT_EQ(call->site_end_byte, (uint32_t)(hook - source) + strlen("hook(tail)"));
        ASSERT_EQ(call->start_line, 15);
        calls++;
    }
    ASSERT_EQ(calls, 1);
    for (int i = 0; i < r->usages.count; i++) {
        for (size_t j = 0; j < sizeof(values) / sizeof(values[0]); j++) {
            const char *site = strstr(source, values[j]);
            ASSERT_TRUE(r->usages.items[i].site_start_byte != (uint32_t)(site - source));
        }
    }
    ASSERT_NOT_NULL(strstr(source, "x NOT NULL"));
    ASSERT_NOT_NULL(strstr(source, "long_name /* retained */ NOT\r\n    NULL"));
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_cross_column_checks_preserve_default_and_call_spans) {
    static const char source[] =
        "PRAGMA foreign_keys=ON;\n"
        "CREATE TABLE checked (\n"
        "  id INTEGER PRIMARY KEY AUTOINCREMENT CHECK(id >= minimum),\n"
        "  label TEXT DEFAULT indexed CHECK(length(label) >= minimum),\n"
        "  note TEXT DEFAULT plain /* ) , */ NOT NULL CHECK(minimum >= 0),\n"
        "  minimum INT,\n"
        "  CONSTRAINT bounds CHECK(minimum >= 0 AND id >= minimum)\n"
        ");\n"
        "SELECT hook(label, minimum) FROM checked;\n";
    static const char *const names[] = {"id", "label", "note", "minimum"};
    static const char *const values[] = {"indexed", "plain"};
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(tree)));
    int columns = 0, defaults = 0;
    TSTreeCursor cursor = ts_tree_cursor_new(ts_tree_root_node(tree));
    for (;;) {
        TSNode node = ts_tree_cursor_current_node(&cursor);
        if (strcmp(ts_node_type(node), "column_definition") == 0) {
            ASSERT_LT(columns, 4);
            TSNode name = ts_node_child_by_field_name(node, "name", 4);
            ASSERT_FALSE(ts_node_is_null(name));
            ASSERT_EQ(ts_node_end_byte(name) - ts_node_start_byte(name), strlen(names[columns]));
            ASSERT_TRUE(memcmp(source + ts_node_start_byte(name), names[columns],
                               strlen(names[columns])) == 0);
            columns++;
        }
        if (strcmp(ts_node_type(node), "literal") == 0) {
            for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
                const char *site = strstr(source, values[i]);
                if (ts_node_start_byte(node) == (uint32_t)(site - source)) {
                    ASSERT_EQ(ts_node_end_byte(node), (uint32_t)(site - source) + strlen(values[i]));
                    defaults++;
                }
            }
        }
        if (ts_tree_cursor_goto_first_child(&cursor))
            continue;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (!ts_tree_cursor_goto_parent(&cursor))
                goto cross_column_checks_done;
        }
    }
cross_column_checks_done:
    ASSERT_EQ(columns, 4);
    ASSERT_EQ(defaults, 2);
    ts_tree_cursor_delete(&cursor);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "sqlite_cross_column_checks.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_TRUE(has_def(r, "checked"));
    static const char *const calls[] = {"length(label)", "hook(label, minimum)"};
    static const char *const callees[] = {"length", "hook"};
    static const int lines[] = {4, 9};
    int matched = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        for (size_t j = 0; j < sizeof(calls) / sizeof(calls[0]); j++) {
            const char *site = strstr(source, calls[j]);
            if (call->site_start_byte != (uint32_t)(site - source))
                continue;
            ASSERT_STR_EQ(call->callee_name, callees[j]);
            ASSERT_EQ(call->site_end_byte, (uint32_t)(site - source) + strlen(calls[j]));
            ASSERT_EQ(call->start_line, lines[j]);
            matched++;
        }
    }
    ASSERT_EQ(matched, 2);
    for (int i = 0; i < r->usages.count; i++) {
        for (size_t j = 0; j < sizeof(values) / sizeof(values[0]); j++) {
            const char *site = strstr(source, values[j]);
            ASSERT_TRUE(r->usages.items[i].site_start_byte != (uint32_t)(site - source));
        }
    }
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_add_column_checks_require_prior_table_columns) {
    static const char *const before[] = {
        "CREATE TABLE decoy (score INTEGER); CREATE TABLE child (other INTEGER);\n",
        "CREATE TABLE child (other INTEGER);\n",
        "CREATE TABLE child (score INTEGER); ALTER TABLE child RENAME COLUMN score TO other;\n",
        "CREATE TABLE child (score INTEGER); CREATE TABLE IF NOT EXISTS CHILD (other INTEGER);\n",
        "CREATE TABLE child (score INTEGER); CREATE TEMP TABLE CHILD (other INTEGER);\n",
        "CREATE TABLE child (score INTEGER); ATTACH DATABASE ':memory:' AS auxiliary;\n",
    };
    for (size_t i = 0; i < sizeof(before) / sizeof(before[0]); i++) {
        char source[512];
        snprintf(source, sizeof(source), "PRAGMA foreign_keys=ON;\n%s"
                 "ALTER TABLE child ADD COLUMN note TEXT DEFAULT pending CHECK (length(note) <= score);\n"
                 "ALTER TABLE child ADD COLUMN score INTEGER;\n", before[i]);
        CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "sqlite_add_column_scope.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(r->parse_incomplete);
        ASSERT_NOT_NULL(strstr(r->error_ranges, "3-3"));
        cbm_free_result(r);
    }
    PASS();
}

TEST(sqlite_main_add_column_checks_reject_other_schema_columns) {
    static const char *const before[] = {
        "CREATE TABLE main.\"child\" (other INTEGER); CREATE TEMP TABLE `child` (\"score value\" INTEGER);\n",
        "CREATE TABLE main.\"child\" (other INTEGER); CREATE TABLE temp.\"CHILD\" (other INTEGER);\n"
        "ALTER TABLE `child` ADD COLUMN \"score value\" INTEGER;\n",
        "CREATE TABLE main.\"child\" (other INTEGER); CREATE TABLE temp.\"CHILD\" (other INTEGER);\n"
        "ALTER TABLE temp.`child` ADD COLUMN \"score value\" INTEGER;\n",
    };
    for (size_t i = 0; i < sizeof(before) / sizeof(before[0]); i++) {
        char source[512];
        snprintf(source, sizeof(source), "PRAGMA foreign_keys=ON;\n%s"
                 "ALTER TABLE Main.\"child\" ADD COLUMN note TEXT DEFAULT pending CHECK (length(note) <= `score value`);\n",
                 before[i]);
        CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "sqlite_add_column_main_scope.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(r->parse_incomplete);
        ASSERT_NOT_NULL(strstr(r->error_ranges, i == 0 ? "3-3" : "4-4"));
        cbm_free_result(r);
    }
    PASS();
}

TEST(sqlite_invalid_sibling_checks_do_not_project_autoincrement) {
    static const char source[] =
        "CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT,\n"
        "  y INT CHECK(missing > 0));\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    /* AUTOINCREMENT now parses natively. Its sibling CHECK is a SQLite
     * schema error, so retain the syntax and diagnose the original list. */
    ASSERT_FALSE(ts_node_has_error(root));
    const char *site = strstr(source, "AUTOINCREMENT");
    ASSERT_NOT_NULL(site);
    uint32_t start = (uint32_t)(site - source), end = start + strlen("AUTOINCREMENT");
    ASSERT_TRUE(sqlite_corpus_span(root, "keyword_auto_increment", start, end));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "sqlite_invalid_check.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "t"));
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 1);
    ASSERT_NOT_NULL(r->error_ranges);
    cbm_free_result(r);

    static const char *const valid[] = {
        "CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT CHECK(y > 0),\n"
        "  y INT CHECK(y > 0));\n",
        "CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT,\n"
        "  y INT CHECK(hook(y) > 0));\n",
        "CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT,\n"
        "  y TEXT COLLATE custom);\n",
    };
    for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
        r = do_extract(valid[i], CBM_LANG_SQL, "sqlite_valid_check.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(has_def(r, "t"));
        if (i == 2) {
            /* The application may register the collation outside this file. */
            parser = ts_parser_new();
            ASSERT_NOT_NULL(parser);
            ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
            tree = cbm_parse_source(parser, valid[i], (uint32_t)strlen(valid[i]),
                                    (TSParseOptions){0});
            ASSERT_NOT_NULL(tree);
            const char *collate = strstr(valid[i], "COLLATE");
            uint32_t offset = (uint32_t)(collate - valid[i]);
            ASSERT_TRUE(sqlite_corpus_span(ts_tree_root_node(tree), "keyword_collate", offset,
                                          offset + strlen("COLLATE")));
            ts_tree_delete(tree);
            ts_parser_delete(parser);
        }
        ASSERT_FALSE(r->parse_incomplete);
        ASSERT_EQ(r->error_region_count, 0);
        cbm_free_result(r);
    }
    PASS();
}

TEST(sql_table_definitions_do_not_hide_inner_parser_errors) {
    static const char *const sources[] = {
        "CREATE TABLE t (x INT DEFAULT,\n  y INT);\n",
        "CREATE TABLE t (x INT CHECK(x >),\n  y INT);\n",
    };
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        TSParser *parser = ts_parser_new();
        ASSERT_NOT_NULL(parser);
        ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
        TSTree *tree = cbm_parse_source(parser, sources[i], (uint32_t)strlen(sources[i]),
                                       (TSParseOptions){0});
        ASSERT_NOT_NULL(tree);
        ASSERT_TRUE(ts_node_has_error(ts_tree_root_node(tree)));
        ts_tree_delete(tree);
        ts_parser_delete(parser);
        CBMFileResult *r = do_extract(sources[i], CBM_LANG_SQL, "sql_inner_errors.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(has_def(r, "t"));
        ASSERT_TRUE(r->parse_incomplete);
        ASSERT_GTE(r->error_region_count, 1);
        cbm_free_result(r);
    }
    PASS();
}

TEST(sqlite_bare_default_recovery_keeps_invalid_columns_partial) {
    static const char *const sources[] = {
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT x+1);\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT x());\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT a.b);\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT x y);\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT);\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT x NOT);\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT x CHECK(x >));\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT x CHECK(missing > 0));\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT x, y INT CHECK(y >));\n",
        "PRAGMA user_version=1;\n"
        "CREATE TABLE t (x TEXT DEFAULT x, y INT CHECK(missing > 0));\n",
        "PRAGMA user_version=1;\n"
        "CREATE TABLE t (x TEXT DEFAULT x CHECK(y > 0), y INT CHECK(y >));\n",
        "PRAGMA user_version=1;\n"
        "CREATE TABLE t (x TEXT DEFAULT x, y INT DEFAULT invalid());\n",
        "PRAGMA user_version=1;\n"
        "CREATE TABLE t (x TEXT DEFAULT x, y INT DEFAULT (missing));\n",
        "CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT CHECK(y > 0),\n"
        "  y INT CHECK(missing > 0));\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT SELECT);\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT NOT);\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT indexed());\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT indexed+1);\n",
        "PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT indexed extra);\n",
        "CREATE TABLE t (id INT PRIMARY KEY AUTOINCREMENT, x TEXT DEFAULT x);\n",
        ("PRAGMA user_version=1;\n"
         "CREATE TABLE t (id INTEGER AUTOINCREMENT, x TEXT DEFAULT x);\n"),
    };
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        CBMFileResult *r = do_extract(sources[i], CBM_LANG_SQL, "sqlite_bare_broken.sql");
        ASSERT_NOT_NULL(r);
        if (!r->parse_incomplete)
            fprintf(stderr, "  incorrectly clean bare SQLite default: %s", sources[i]);
        ASSERT_TRUE(r->parse_incomplete);
        ASSERT_GTE(r->error_region_count, 1);
        cbm_free_result(r);
    }
    PASS();
}

TEST(sqlite_bare_default_recovery_requires_real_dialect_evidence) {
    static const char *const sources[] = {
        "CREATE TABLE t (x TEXT DEFAULT x);\n",
        "-- PRAGMA user_version=1;\nCREATE TABLE t (x TEXT DEFAULT x);\n",
        "/* PRIMARY KEY AUTOINCREMENT ) WITHOUT ROWID */\n"
        "CREATE TABLE t (x TEXT DEFAULT x);\n",
        "SELECT '; PRAGMA user_version=1; PRIMARY KEY AUTOINCREMENT ) WITHOUT ROWID';\n"
        "CREATE TABLE t (x TEXT DEFAULT x);\n",
        "SELECT $$; PRAGMA user_version=1;$$;\nCREATE TABLE t (x TEXT DEFAULT x);\n",
        "CREATE TABLE t (\"PRAGMA\" TEXT DEFAULT x);\n",
        "CREATE TABLE t (x TEXT DEFAULT indexed);\n",
    };
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        CBMFileResult *r = do_extract(sources[i], CBM_LANG_SQL, "generic_bare_defaults.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(r->parse_incomplete);
        ASSERT_GTE(r->error_region_count, 1);
        cbm_free_result(r);
    }
    static const char *const sqlite_sources[] = {
        "CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT, x TEXT DEFAULT x);\n",
        "CREATE TABLE t (id INTEGER PRIMARY KEY, x TEXT DEFAULT x) WITHOUT ROWID;\n",
        "CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT, x TEXT DEFAULT 0);\n",
    };
    for (size_t i = 0; i < sizeof(sqlite_sources) / sizeof(sqlite_sources[0]); i++) {
        CBMFileResult *r = do_extract(sqlite_sources[i], CBM_LANG_SQL, "sqlite_bare_markers.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        if (r->parse_incomplete)
            fprintf(stderr, "  incorrectly partial SQLite marker: %s", sqlite_sources[i]);
        ASSERT_FALSE(r->parse_incomplete);
        ASSERT_TRUE(has_def(r, "t"));
        cbm_free_result(r);
    }
    PASS();
}

TEST(generic_sql_defaults_do_not_use_sqlite_diagnostics_without_dialect_evidence) {
    static const char *const sources[] = {
        "CREATE TABLE t (x INT DEFAULT NOT NULL);\n",
        "CREATE TABLE t (x INT DEFAULT (hook()) + NOT NULL);\n",
        "CREATE TABLE t (x INT DEFAULT 0 NOT LIKE NULL);\n",
        "-- PRAGMA user_version=1;\nCREATE TABLE t (x INT DEFAULT NOT NULL);\n",
        "SELECT '; PRAGMA user_version=1; PRIMARY KEY AUTOINCREMENT ) WITHOUT ROWID';\n"
        "CREATE TABLE t (x INT DEFAULT 0 NOT LIKE NULL);\n",
        "SELECT $$; PRAGMA user_version=1;$$;\n"
        "CREATE TABLE t (x INT DEFAULT NOT NULL);\n",
        "CREATE TABLE t (\"PRAGMA\" INT DEFAULT NOT NULL);\n",
    };
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        CBMFileResult *r = do_extract(sources[i], CBM_LANG_SQL, "generic_defaults.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_FALSE(r->parse_incomplete);
        cbm_free_result(r);
    }
    PASS();
}

TEST(sqlite_extensions_do_not_hide_malformed_source_or_triggers) {
    static const char *const sources[] = {
        "UPDATE child SET id = ;\n",
        "PRAGMA foreign_keys = ;\n",
        "PRAGMA foreign_keys =\n",
        "CREATE TABLE child (id INT, CONSTRAINT fk FOREIGN KEY (id) REFERENCES );\n",
        "CREATE TABLE child (id INT) WITHOUT ;\n",
        "CREATE TRIGGER touch AFTER INSERT ON child BEGIN UPDATE child SET id = ; END;\n",
        "CREATE TRIGGER touch AFTER INSERT ON child WHEN hook(NEW.id) > BEGIN SELECT 1; END;\n",
        "CREATE TRIGGER touch AFTER INSERT ON child BEGIN SELECT 1 END;\n",
        "CREATE TRIGGER touch AFTER INSERT ON child BEGIN SELECT 1;\n",
        "CREATE TRIGGER touch AFTER ON child BEGIN SELECT 1; END;\n",
        "CREATE TRIGGER touch AFTER UPDATE OF ON child BEGIN SELECT 1; END;\n",
        "CREATE TRIGGER $touch AFTER INSERT ON child BEGIN SELECT 1; END;\n",
        "CREATE TRIGGER SELECT AFTER INSERT ON child BEGIN SELECT 1; END;\n",
        "CREATE TRIGGER SELECT.touch AFTER INSERT ON child BEGIN SELECT 1; END;\n",
        "CREATE TEMP TRIGGER main.touch AFTER INSERT ON child BEGIN SELECT 1; END;\n",
        "CREATE TRIGGER touch AFTER INSERT ON child WHEN hook(NEW.id), 1 BEGIN SELECT 1; END;\n",
        "CREATE TRIGGER touch AFTER INSERT ON child WHEN hook(NEW.id) AS value BEGIN SELECT 1; END;\n",
        "CREATE TRIGGER touch AFTER INSERT ON child WHEN id FROM child BEGIN SELECT 1; END;\n",
    };
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        /* BEGIN blocks are shared by SQL dialects; make SQLite explicit. */
        char sqlite_source[512];
        int length = snprintf(sqlite_source, sizeof(sqlite_source),
                              "PRAGMA foreign_keys=ON;\n%s", sources[i]);
        ASSERT_GT(length, 0);
        ASSERT_LT((size_t)length, sizeof(sqlite_source));
        CBMFileResult *r = do_extract(sqlite_source, CBM_LANG_SQL, "sqlite_broken.sql");
        ASSERT_NOT_NULL(r);
        if (!r->parse_incomplete) {
            fprintf(stderr, "  incorrectly clean SQLite source: %s", sources[i]);
        }
        ASSERT_TRUE(r->parse_incomplete);
        ASSERT_GTE(r->error_region_count, 1);
        cbm_free_result(r);
    }
    static const char *const valid[] = {
        "PRAGMA foreign_keys=ON;\n"
        "CREATE TRIGGER \"SELECT\" AFTER INSERT ON child BEGIN SELECT 1; END;\n",
        "PRAGMA foreign_keys=ON;\n"
        "CREATE TRIGGER key AFTER INSERT ON child BEGIN SELECT 1; END;\n",
        "PRAGMA foreign_keys=ON;\n"
        "CREATE TRIGGER indexed AFTER INSERT ON child BEGIN SELECT 1; END;\n",
        "CREATE TRIGGER autoincrement AFTER INSERT ON child\n"
        "FOR EACH ROW EXECUTE FUNCTION f();\n",
        "CREATE TRIGGER autoincrement AFTER INSERT ON child FOR EACH ROW\n"
        "BEGIN INSERT INTO audit VALUES (NEW.id); END;\n",
    };
    for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
        CBMFileResult *r = do_extract(valid[i], CBM_LANG_SQL, "sqlite_quoted_trigger.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->parse_incomplete);
        ASSERT_EQ(r->error_region_count, 0);
        cbm_free_result(r);
    }
    PASS();
}

/* ── #1735: SQL data dumps ───────────────────────────────────────────────────
 * A mysqldump file is a few CREATE TABLEs followed by megabytes of literal
 * INSERT rows. Tree-sitter built a full tree for every row until the parse
 * budget ran out, and the whole file — tables included — was skipped as
 * "parse timeout". Literal-only rows after the first of each VALUES list are
 * now kept out of the parse (sql_values.c). These tests pin that nothing the
 * full parse extracted outside those rows is lost (and, for standard '' escapes
 * the grammar reads correctly, that nothing changes at all), that a row which
 * can reference something is still parsed, and that the parse no longer grows
 * with the row count. */

typedef struct {
    char *s;
    size_t len;
    size_t cap;
} cov_buf_t;

static void cov_put(cov_buf_t *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    if (b->len + (size_t)n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (b->len + (size_t)n + 1 > cap) {
            cap *= 2;
        }
        char *grown = realloc(b->s, cap);
        if (!grown) {
            va_end(ap2);
            return;
        }
        b->s = grown;
        b->cap = cap;
    }
    vsnprintf(b->s + b->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
}

static const char *const DUMP_WORDS[] = {"Kabul", "Herat",     "Amsterdam",    "O'Brien",
                                         "Haag",  "Rotterdam", "Zuid-Holland", "Utrecht"};
enum { DUMP_WORD_COUNT = sizeof(DUMP_WORDS) / sizeof(DUMP_WORDS[0]) };
static const char *const DUMP_ODD[] = {"NULL", "-12.5", "0x1F",  "_binary 'ab'", "DEFAULT",
                                       "TRUE", "1e-3",  "X'0A'", "''",           "'a''b'"};
enum { DUMP_ODD_COUNT = sizeof(DUMP_ODD) / sizeof(DUMP_ODD[0]) };

/* Deterministic mysqldump-shaped SQL: two tables and a view, then `stmts`
 * extended INSERTs of `rows` tuples. `mysql_esc` writes a quote inside a string
 * as \' (MySQL) instead of '' (standard). `mixed` puts one tuple holding a
 * subquery and one holding a function call in the middle of every INSERT. The
 * first two INSERTs separate their tuples with a newline and with a comment, the
 * way pretty-printed dumps do. */
static char *sql_dump(int stmts, int rows, bool mysql_esc, bool mixed) {
    cov_buf_t b = {NULL, 0, 0};
    cov_put(&b, "-- MySQL dump 10.13\n"
                "/*!40101 SET NAMES utf8mb4 */;\n"
                "CREATE TABLE `city` (\n"
                "  `ID` int NOT NULL,\n"
                "  `Name` char(35) NOT NULL DEFAULT '',\n"
                "  `CountryCode` char(3),\n"
                "  `Note` text,\n"
                "  `Population` int\n"
                ");\n"
                "CREATE TABLE country (Code char(3), Name char(52));\n"
                "CREATE VIEW big_cities AS SELECT Name FROM city WHERE Population > 1000000;\n"
                "LOCK TABLES `city` WRITE;\n");
    uint32_t seed = 1735;
    int id = 1;
    for (int s = 0; s < stmts; s++) {
        cov_put(&b, "INSERT INTO `city` VALUES ");
        const char *sep = s == 0 ? ",\n" : (s == 1 ? ", /* split */ " : ",");
        for (int r = 0; r < rows; r++) {
            if (r > 0) {
                cov_put(&b, "%s", sep);
            }
            if (mixed && r == rows / 2) {
                cov_put(&b, "((SELECT MAX(Code) FROM country),'x','AAA',NULL,1)");
                continue;
            }
            if (mixed && r == rows / 2 + 1) {
                cov_put(&b, "(%d,UPPER('y'),'BBB',NULL,2)", id++);
                continue;
            }
            seed = seed * 1103515245u + 12345u;
            const char *w = DUMP_WORDS[(seed >> 8) % DUMP_WORD_COUNT];
            cov_put(&b, "(%d,'", id++);
            for (const char *p = w; *p; p++) {
                cov_put(&b, *p == '\'' ? (mysql_esc ? "\\'" : "''") : "%c", *p);
            }
            cov_put(&b, "','%c%c%c',%s,%u)", 'A' + (int)(seed % 26), 'A' + (int)((seed >> 5) % 26),
                    'A' + (int)((seed >> 10) % 26), DUMP_ODD[(seed >> 12) % DUMP_ODD_COUNT],
                    (seed >> 3) % 9000000u);
        }
        cov_put(&b, ";\n");
    }
    cov_put(&b, "UNLOCK TABLES;\n");
    return b.s;
}

static void fp_s(cov_buf_t *b, const char *s) {
    cov_put(b, "%s|", s ? s : "~");
}

/* Everything the graph is built from except calls and usages, in order (those
 * two are compared site by site, sites_agree). */
static char *result_fingerprint(const CBMFileResult *r) {
    cov_buf_t b = {NULL, 0, 0};
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        fp_s(&b, d->label);
        fp_s(&b, d->name);
        fp_s(&b, d->qualified_name);
        fp_s(&b, d->signature);
        fp_s(&b, d->return_type);
        fp_s(&b, d->structural_profile);
        fp_s(&b, d->body_tokens);
        cov_put(&b, "%u-%u c%d l%d\n", d->start_line, d->end_line, d->complexity, d->lines);
    }
    for (int i = 0; i < r->imports.count; i++) {
        fp_s(&b, r->imports.items[i].local_name);
        fp_s(&b, r->imports.items[i].module_path);
        cov_put(&b, "imp\n");
    }
    for (int i = 0; i < r->rw.count; i++) {
        fp_s(&b, r->rw.items[i].var_name);
        cov_put(&b, "rw%d\n", (int)r->rw.items[i].is_write);
    }
    for (int i = 0; i < r->type_refs.count; i++) {
        fp_s(&b, r->type_refs.items[i].type_name);
        cov_put(&b, "tref\n");
    }
    for (int i = 0; i < r->env_accesses.count; i++) {
        fp_s(&b, r->env_accesses.items[i].env_key);
        cov_put(&b, "env\n");
    }
    for (int i = 0; i < r->throws.count; i++) {
        fp_s(&b, r->throws.items[i].exception_name);
        cov_put(&b, "throw\n");
    }
    for (int i = 0; i < r->string_refs.count; i++) {
        fp_s(&b, r->string_refs.items[i].value);
        cov_put(&b, "sref%d\n", (int)r->string_refs.items[i].kind);
    }
    cov_put(&b, "ta%d it%d rc%d ib%d ch%d\n", r->type_assigns.count, r->impl_traits.count,
            r->resolved_calls.count, r->infra_bindings.count, r->channels.count);
    return b.s;
}

static int has_usage_named(const CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->usages.count; i++) {
        if (r->usages.items[i].ref_name && strstr(r->usages.items[i].ref_name, name)) {
            return 1;
        }
    }
    return 0;
}

static int has_call_named(const CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->calls.count; i++) {
        if (r->calls.items[i].callee_name && strstr(r->calls.items[i].callee_name, name)) {
            return 1;
        }
    }
    return 0;
}

typedef struct {
    const char *name;
    uint32_t start;
    uint32_t end;
} cov_site_t;

static int collect_sites(const CBMFileResult *r, bool calls, cov_site_t **out) {
    int n = calls ? r->calls.count : r->usages.count;
    *out = calloc((size_t)(n > 0 ? n : 1), sizeof(cov_site_t));
    for (int i = 0; i < n && *out; i++) {
        (*out)[i] =
            calls ? (cov_site_t){r->calls.items[i].callee_name, r->calls.items[i].site_start_byte,
                                 r->calls.items[i].site_end_byte}
                  : (cov_site_t){r->usages.items[i].ref_name, r->usages.items[i].site_start_byte,
                                 r->usages.items[i].site_end_byte};
    }
    return *out ? n : 0;
}

static bool site_in(cov_site_t s, const cov_site_t *arr, int n) {
    for (int i = 0; i < n; i++) {
        if (arr[i].start == s.start && arr[i].end == s.end && s.name && arr[i].name &&
            strcmp(arr[i].name, s.name) == 0) {
            return true;
        }
    }
    return false;
}

/* Calls (calls=true) or usages, cut parse against full parse:
 *  - nothing the full parse found outside the dropped rows may be missing;
 *  - with `exact`, the cut parse may find nothing the full parse did not.
 * The full parse does find things INSIDE dropped rows: the SQL grammar reads
 * DEFAULT and a _binary introducer as identifiers, and a MySQL \' escape it
 * does not know turns the rest of a string into one. None of those names
 * anything. Without `exact` (MySQL escapes) the cut parse may find more: the
 * full parse's error recovery around a misread escape swallows neighbouring
 * rows, a subquery row among them, and the cut parse no longer misreads them. */
static bool sites_agree(const char *src, const CBMFileResult *cut, const CBMFileResult *full,
                        bool calls, bool exact) {
    cov_site_t *cs = NULL;
    cov_site_t *fs = NULL;
    int cn = collect_sites(cut, calls, &cs);
    int fn = collect_sites(full, calls, &fs);
    CBMSqlKeptRanges k = {NULL, 0};
    (void)cbm_sql_values_kept_ranges(src, (uint32_t)strlen(src), &k);
    bool ok = cs && fs;
    for (int i = 0; ok && exact && i < cn; i++) {
        if (!site_in(cs[i], fs, fn)) {
            fprintf(stderr, "  %s only in the cut parse\n", cs[i].name);
            ok = false;
        }
    }
    for (int i = 0; ok && i < fn; i++) {
        if (site_in(fs[i], cs, cn)) {
            continue;
        }
        for (uint32_t j = 0; j < k.count; j++) {
            if (fs[i].start < k.items[j].end_byte && fs[i].end > k.items[j].start_byte) {
                fprintf(stderr, "  %s lost outside the dropped rows\n", fs[i].name);
                ok = false;
            }
        }
    }
    cbm_sql_kept_ranges_free(&k);
    free(cs);
    free(fs);
    return ok;
}

static int count_calls_named(const CBMFileResult *r, const char *name) {
    int n = 0;
    for (int i = 0; i < r->calls.count; i++) {
        if (r->calls.items[i].callee_name && strcmp(r->calls.items[i].callee_name, name) == 0) {
            n++;
        }
    }
    return n;
}

/* The same source parsed with the row exclusion and without it (test seam). */
static CBMFileResult *extract_sql_full(const char *src, const char *path) {
    cbm_setenv("CBM_TEST_SQL_FULL_PARSE_ON", path, 1);
    CBMFileResult *r = do_extract(src, CBM_LANG_SQL, path);
    cbm_unsetenv("CBM_TEST_SQL_FULL_PARSE_ON");
    return r;
}

TEST(sql_dump_literal_rows_leave_the_graph_unchanged_issue1735) {
    for (int esc = 0; esc < 2; esc++) {
        char *src = sql_dump(4, 60, esc == 1, true);
        ASSERT_NOT_NULL(src);
        CBMFileResult *cut = do_extract(src, CBM_LANG_SQL, "dump.sql");
        CBMFileResult *full = extract_sql_full(src, "dump.sql");
        ASSERT_NOT_NULL(cut);
        ASSERT_NOT_NULL(full);
        ASSERT_FALSE(cut->has_error);
        ASSERT_TRUE(has_def(cut, "big_cities"));
        char *fp_cut = result_fingerprint(cut);
        char *fp_full = result_fingerprint(full);
        ASSERT_NOT_NULL(fp_cut);
        ASSERT_NOT_NULL(fp_full);
        ASSERT_STR_EQ(fp_cut, fp_full);
        ASSERT_TRUE(sites_agree(src, cut, full, true, esc == 0));
        ASSERT_TRUE(sites_agree(src, cut, full, false, esc == 0));
        /* Every INSERT's subquery row is parsed. */
        ASSERT_EQ(count_calls_named(cut, "MAX"), 4);
        /* ...and the rows really were left out: under a quarter of the file
         * is parsed. */
        CBMSqlKeptRanges k = {NULL, 0};
        ASSERT_TRUE(cbm_sql_values_kept_ranges(src, (uint32_t)strlen(src), &k));
        size_t kept = 0;
        for (uint32_t j = 0; j < k.count; j++) {
            kept += k.items[j].end_byte - k.items[j].start_byte;
        }
        cbm_sql_kept_ranges_free(&k);
        ASSERT_LT(kept * 4, strlen(src));
        free(fp_cut);
        free(fp_full);
        cbm_free_result(cut);
        cbm_free_result(full);
        free(src);
    }
    PASS();
}

TEST(sql_dump_tuple_with_subquery_or_call_is_still_parsed_issue1735) {
    char *src = sql_dump(1, 20, true, true);
    ASSERT_NOT_NULL(src);
    CBMFileResult *r = do_extract(src, CBM_LANG_SQL, "dump.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_usage_named(r, "country")); /* from the subquery row */
    ASSERT_TRUE(has_call_named(r, "UPPER"));    /* from the function-call row */
    cbm_free_result(r);
    free(src);
    PASS();
}

TEST(sql_dump_parse_does_not_grow_with_the_row_count_issue1735) {
    /* A count, not a clock: with literal rows kept out, doubling them must not
     * add a single tree node. */
    char *small = sql_dump(1, 500, true, false);
    char *big = sql_dump(1, 1000, true, false);
    ASSERT_NOT_NULL(small);
    ASSERT_NOT_NULL(big);
    CBMFileResult *rs = do_extract(small, CBM_LANG_SQL, "small.sql");
    CBMFileResult *rb = do_extract(big, CBM_LANG_SQL, "big.sql");
    ASSERT_NOT_NULL(rs);
    ASSERT_NOT_NULL(rb);
    ASSERT_EQ(rs->tree_nodes, rb->tree_nodes);
    ASSERT_EQ(rs->defs.count, rb->defs.count);
    cbm_free_result(rs);
    cbm_free_result(rb);
    free(small);
    free(big);
    PASS();
}

TEST(sql_dump_of_many_megabytes_is_indexed_not_timed_out_issue1735) {
    /* ~26 MB with MySQL escapes. The production parse budget is CPU time, so
     * extracting under it made the verdict a function of runner speed (an
     * ASan arm leg tripped it). The property behind "indexed, not timed out"
     * is a count: the parse work is set by the statements, not by the rows.
     * So: extract unbudgeted, assert the outcome, and bound the tree by the
     * same 330 statements carrying only a handful of rows each (the full
     * parse built a tree node for every row token). */
    char *src = sql_dump(330, 2000, true, true);
    char *few = sql_dump(330, 4, true, true);
    ASSERT_NOT_NULL(src);
    ASSERT_NOT_NULL(few);
    size_t len = strlen(src);
    ASSERT_GT(len, (size_t)24 * 1024 * 1024);
    CBMFileResult *r =
        cbm_extract_file(src, (int)len, CBM_LANG_SQL, "covproj", "world.sql", 0, NULL, NULL);
    CBMFileResult *rf =
        cbm_extract_file(few, (int)strlen(few), CBM_LANG_SQL, "covproj", "few.sql", 0, NULL, NULL);
    free(src);
    free(few);
    ASSERT_NOT_NULL(r);
    ASSERT_NOT_NULL(rf);
    bool indexed = !r->has_error && has_def(r, "big_cities") && has_usage_named(r, "country");
    uint32_t nodes = r->tree_nodes;
    uint32_t few_nodes = rf->tree_nodes;
    cbm_free_result(r);
    cbm_free_result(rf);
    ASSERT_TRUE(indexed);
    ASSERT_GT(few_nodes, 0);
    ASSERT_LTE(nodes, 2 * few_nodes);
    PASS();
}

/* The text the parser sees: every kept range, concatenated. */
static char *kept_text(const char *src, const CBMSqlKeptRanges *k) {
    cov_buf_t b = {NULL, 0, 0};
    cov_put(&b, "%s", "");
    for (uint32_t i = 0; i < k->count; i++) {
        cov_put(&b, "%.*s", (int)(k->items[i].end_byte - k->items[i].start_byte),
                src + k->items[i].start_byte);
    }
    return b.s;
}

TEST(sql_values_scanner_excludes_only_literal_rows_issue1735) {
    /* {source, what the parser sees} — NULL means nothing is excluded. */
    static const char *const cases[][2] = {
        {"INSERT INTO t VALUES (1,'a'),(2,'b\\'c'),(3,NULL);", "INSERT INTO t VALUES (1,'a');"},
        {"INSERT INTO t VALUES (1),(f(2)),(3);", "INSERT INTO t VALUES (1),(f(2));"},
        {"insert into t values (1),(-2.5e3),(0x1F),(_binary 'x'),(DEFAULT),(true),(X'0A'),"
         "('it''s'),(.5),();",
         "insert into t values (1);"},
        {"REPLACE INTO t VALUES (1), /* c */ (2), (3);", "REPLACE INTO t VALUES (1);"},
        {"INSERT INTO t VALUES (1),(2) -- c\n,(3);", "INSERT INTO t VALUES (1) -- c\n;"},
        {"INSERT INTO t VALUES (1),((SELECT id FROM u)),(x),(\"q\"),(`b`),(a.b);", NULL},
        {"INSERT INTO t VALUES (1),('a\nb'),(2);", "INSERT INTO t VALUES (1),('a\nb');"},
        {"INSERT INTO t VALUES (1),(2) ON DUPLICATE KEY UPDATE a=VALUES(a);",
         "INSERT INTO t VALUES (1) ON DUPLICATE KEY UPDATE a=VALUES(a);"},
        {"INSERT INTO t (a, b) VALUES (1, 2), (3, 4);", "INSERT INTO t (a, b) VALUES (1, 2);"},
        {"SELECT 'INSERT INTO t VALUES (1),(2)';", NULL},
        {"-- INSERT INTO t VALUES (1),(2)\nSELECT 1;", NULL},
        {"/* INSERT INTO t VALUES (1),(2) */ SELECT 1;", NULL},
        {"SELECT * FROM (VALUES (1),(2)) AS v(x);", NULL},
        {"CREATE FUNCTION f() AS $$ SELECT 1; INSERT INTO t VALUES (1),(2); $$;", NULL},
        {"INSERT INTO t VALUES (1),(2", NULL},
        {"INSERT INTO t VALUES (1),(1abc),(2);", "INSERT INTO t VALUES (1),(1abc);"},
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const char *src = cases[c][0];
        CBMSqlKeptRanges k = {NULL, 0};
        bool cut = cbm_sql_values_kept_ranges(src, (uint32_t)strlen(src), &k);
        if (!cases[c][1]) {
            if (cut) {
                fprintf(stderr, "  case %zu excluded rows unexpectedly: %s\n", c, src);
            }
            ASSERT_FALSE(cut);
            continue;
        }
        ASSERT_TRUE(cut);
        char *seen = kept_text(src, &k);
        ASSERT_NOT_NULL(seen);
        ASSERT_STR_EQ(seen, cases[c][1]);
        free(seen);
        cbm_sql_kept_ranges_free(&k);
    }
    PASS();
}

TEST(sql_values_scanner_keeps_positions_of_kept_text_issue1735) {
    const char *src = "INSERT INTO t VALUES\n(1),\n(2);\nCREATE TABLE u (id int);\n";
    CBMSqlKeptRanges k = {NULL, 0};
    ASSERT_TRUE(cbm_sql_values_kept_ranges(src, (uint32_t)strlen(src), &k));
    ASSERT_EQ(k.count, 2u);
    /* excluded: ",\n(2)" from byte 24 (row 1, col 3) to byte 29 (row 2, col 3) */
    ASSERT_EQ(k.items[0].start_byte, 0u);
    ASSERT_EQ(k.items[0].end_byte, 24u);
    ASSERT_EQ(k.items[0].end_point.row, 1u);
    ASSERT_EQ(k.items[0].end_point.column, 3u);
    ASSERT_EQ(k.items[1].start_byte, 29u);
    ASSERT_EQ(k.items[1].start_point.row, 2u);
    ASSERT_EQ(k.items[1].start_point.column, 3u);
    ASSERT_EQ(k.items[1].end_byte, (uint32_t)strlen(src));
    ASSERT_EQ(k.items[1].end_point.row, 4u);
    ASSERT_EQ(k.items[1].end_point.column, 0u);
    cbm_sql_kept_ranges_free(&k);
    /* The table after the cut keeps its real line. */
    CBMFileResult *r = do_extract(src, CBM_LANG_SQL, "pos.sql");
    ASSERT_NOT_NULL(r);
    bool found = false;
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].name && strcmp(r->defs.items[i].name, "u") == 0) {
            ASSERT_EQ(r->defs.items[i].start_line, 4u);
            found = true;
        }
    }
    ASSERT_TRUE(found);
    cbm_free_result(r);
    PASS();
}

/* ── #1736: a lone '&' in JSX is text, not a parse failure ────────────────
 * Upstream tree-sitter-javascript (and the tsx dialect built on it) accepted
 * '&' inside a JSX string only before a space/digit or as a complete
 * character reference, and never inside JSX text, so `href="...?a=1&b=2"`
 * (the reporter's Google Fonts URL) or `<p>Tom &Jerry</p>` produced an ERROR
 * node and a parse_partial flag. Both grammars are now self-maintained forks
 * (tools/tree-sitter-javascript, tools/tree-sitter-tsx). Each case wraps the
 * JSX in a component and puts a second function AFTER it, so a pass also
 * proves the definitions around the JSX are extracted. */
static const char *const JSX_AMP_BODIES[] = {
    /* the #1736 shape: '&' + letter in a double-quoted attribute */
    "<link href=\"https://fonts.x/css2?family=Inter:wght@300;400&family=Syne&display=swap\" />",
    "<link href='https://x.com/a?a=1&b=2' />", /* single-quoted attribute */
    "<p title=\"a&\">x</p>",                   /* '&' right before the quote */
    "<p>Tom &Jerry</p>",                       /* '&' + letter in JSX text */
    "<p>Tom & Jerry</p>",                      /* '&' + space in JSX text */
    "<th className=\"p-4 font-semibold\">Role & Dept</th>", /* #2481 report reproduction */
    "<p>x &1 y</p>",                           /* '&' + digit in JSX text */
    /* controls: references keep parsing; '& ' / '&1' in attributes */
    "<p title=\"x&amp;y&#38;z & w &1\">A&amp;B &#38; C</p>",
};

static const struct {
    CBMLanguage lang;
    const char *path;
} JSX_AMP_LANGS[] = {
    {CBM_LANG_JAVASCRIPT, "app/page.js"},
    {CBM_LANG_JAVASCRIPT, "app/page.jsx"},
    {CBM_LANG_TSX, "app/layout.tsx"},
};

enum { JSX_AMP_SRC_CAP = 512 };

TEST(jsx_lone_ampersand_is_not_parse_partial_issue1736) {
    size_t nb = sizeof(JSX_AMP_BODIES) / sizeof(JSX_AMP_BODIES[0]);
    size_t nl = sizeof(JSX_AMP_LANGS) / sizeof(JSX_AMP_LANGS[0]);
    int failures = 0;
    for (size_t l = 0; l < nl; l++) {
        for (size_t b = 0; b < nb; b++) {
            char src[JSX_AMP_SRC_CAP];
            snprintf(src, sizeof(src),
                     "export default function Page() {\n  return (\n    %s\n  );\n}\n"
                     "export function After() {\n  return 1;\n}\n",
                     JSX_AMP_BODIES[b]);
            CBMFileResult *r = do_extract(src, JSX_AMP_LANGS[l].lang, JSX_AMP_LANGS[l].path);
            ASSERT_NOT_NULL(r);
            bool bad = r->parse_incomplete || !has_def(r, "Page") || !has_def(r, "After");
            if (bad) {
                fprintf(stderr, "  %s flagged=%d ranges=%s body=%s\n", JSX_AMP_LANGS[l].path,
                        (int)r->parse_incomplete, r->error_ranges ? r->error_ranges : "(none)",
                        JSX_AMP_BODIES[b]);
                failures++;
            }
            cbm_free_result(r);
        }
    }
    ASSERT_EQ(failures, 0);
    PASS();
}

/* GUARD against an inert test: the same wrapper with genuinely broken JSX is
 * still flagged in every one of the three languages, so the green above is the
 * grammar accepting '&', not the signal being switched off. */
TEST(jsx_broken_markup_still_parse_partial_issue1736) {
    size_t nl = sizeof(JSX_AMP_LANGS) / sizeof(JSX_AMP_LANGS[0]);
    for (size_t l = 0; l < nl; l++) {
        const char *src = "export default function Page() {\n  return (\n"
                          "    <p title=\"a\" =>x</p>\n  );\n}\n"
                          "export function After() {\n  return 1;\n}\n";
        CBMFileResult *r = do_extract(src, JSX_AMP_LANGS[l].lang, JSX_AMP_LANGS[l].path);
        ASSERT_NOT_NULL(r);
        bool flagged = r->parse_incomplete;
        cbm_free_result(r);
        ASSERT_TRUE(flagged);
    }
    PASS();
}

/* ── TypeScript and TSX: valid shapes the vendored parsers misread ───────────
 * Both dialects are built from one source, tools/tree-sitter-tsx/define-grammar.js,
 * with one rule per issue below. Each case must parse completely in .ts and
 * .tsx, keep its call, and keep the function after it. */
typedef struct {
    const char *name;
    const char *src;
    const char *callee;
} ts_refresh_case_t;

static const struct {
    CBMLanguage lang;
    const char *path;
} TS_REFRESH_LANGS[] = {
    {CBM_LANG_TYPESCRIPT, "src/api.ts"},
    {CBM_LANG_TSX, "src/api.tsx"},
};

enum { TS_REFRESH_SRC_CAP = 1024 };

/* The cases that fail in some dialect (each reported); 0 when all pass. */
static int ts_refresh_failures(const ts_refresh_case_t *cases, size_t nc) {
    size_t nl = sizeof(TS_REFRESH_LANGS) / sizeof(TS_REFRESH_LANGS[0]);
    int failures = 0;
    for (size_t l = 0; l < nl; l++) {
        for (size_t c = 0; c < nc; c++) {
            char src[TS_REFRESH_SRC_CAP];
            snprintf(src, sizeof(src), "%sexport function after() {\n  return 1;\n}\n",
                     cases[c].src);
            CBMFileResult *r = do_extract(src, TS_REFRESH_LANGS[l].lang, TS_REFRESH_LANGS[l].path);
            if (!r) {
                failures++;
                continue;
            }
            int call = has_call_named(r, cases[c].callee);
            int after = has_def(r, "after");
            if (r->parse_incomplete || !call || !after) {
                fprintf(stderr, "  %s %s: flagged=%d ranges=%s call=%d after=%d\n",
                        TS_REFRESH_LANGS[l].path, cases[c].name, (int)r->parse_incomplete,
                        r->error_ranges ? r->error_ranges : "(none)", call, after);
                failures++;
            }
            cbm_free_result(r);
        }
    }
    return failures;
}

/* #1975: a tagged template with type arguments, db<Row[]>`...` (the
 * reporter's file), parsed as an ERROR node, so the tag got no CALLS edge. */
TEST(ts_generic_tagged_template_parses_issue1975) {
    static const ts_refresh_case_t cases[] = {
        {"#1975 generic tagged template",
         "type Row = { id: string }\n"
         "declare const db: any\n"
         "export async function withGeneric(): Promise<Row[]> {\n"
         "  const rows = await db<Row[]>`SELECT id FROM widgets`\n"
         "  return rows\n"
         "}\n",
         "db"},
    };
    ASSERT_EQ(ts_refresh_failures(cases, sizeof(cases) / sizeof(cases[0])), 0);
    PASS();
}

/* #3248: a call whose type argument is typeof import(...), the reporter's
 * Vitest shape, fell apart into a comparison and an ERROR node. */
TEST(ts_typeof_import_type_argument_parses_issue3248) {
    static const ts_refresh_case_t cases[] = {
        {"#3248 typeof import type argument",
         "async function load() {\n"
         "  const actual = await importOriginal<typeof import('./math')>();\n"
         "  return actual;\n"
         "}\n",
         "importOriginal"},
    };
    ASSERT_EQ(ts_refresh_failures(cases, sizeof(cases) / sizeof(cases[0])), 0);
    PASS();
}

/* #2576: an import type array, import('./types').Order[], in a generic call's
 * type argument. In the reporter's file it flagged the file and cost orders
 * its call to request; alone in a call it flagged the file and lost the
 * call. #2594 listed the shapes its recovery carve-out left uncovered: a
 * Unicode identifier, spaces between the tokens, a comment inside import(),
 * and more properties. */
TEST(ts_import_type_array_in_type_argument_parses_issue2576) {
    static const ts_refresh_case_t cases[] = {
        {"#2576 the reporter's file",
         "async function request<T>(\n"
         "): Promise<T> {\n"
         "}\n"
         "export const api = {\n"
         "  login: (user: string, pass: string) =>\n"
         "    request<{ token: string; user: import('./types').User }>(\n"
         "    ),\n"
         "  changePass: (oldPass: string, newPass: string) =>\n"
         "    request<{ message: string }>('/auth/change', {\n"
         "    }),\n"
         "  orders: () =>\n"
         "    request<{ data: import('./types').Order[] }>('/orders'),\n"
         "};\n",
         "request"},
        {"#2576 alone in a generic call",
         "export function load() {\n"
         "  return request<import('./types').Order[]>('/o');\n"
         "}\n",
         "request"},
        {"#2594 Unicode identifier",
         "export function load() {\n"
         "  return request<import('./tipos').Pedido_\xc3\xb1[]>('/pedidos');\n"
         "}\n",
         "request"},
        {"#2594 spaces between tokens",
         "export function load() {\n"
         "  return request< import ( './types' ) . Order [ ] >('/o');\n"
         "}\n",
         "request"},
        {"#2594 comment inside import()",
         "export function load() {\n"
         "  return request<import(/* types */ './types').Order[]>('/o');\n"
         "}\n",
         "request"},
        {"#2594 more properties",
         "export function load() {\n"
         "  return request<import('./types').ns.Order[]>('/o');\n"
         "}\n",
         "request"},
    };
    ASSERT_EQ(ts_refresh_failures(cases, sizeof(cases) / sizeof(cases[0])), 0);
    PASS();
}

/* GUARD against an inert test: a broken import type array in the same
 * position is still flagged in both dialects, so the greens above are the
 * grammar reading the valid shapes, not the signal being switched off. */
TEST(ts_import_type_array_broken_still_parse_partial_issue2576) {
    size_t nl = sizeof(TS_REFRESH_LANGS) / sizeof(TS_REFRESH_LANGS[0]);
    for (size_t l = 0; l < nl; l++) {
        const char *src = "export function load() {\n"
                          "  return request<import('./types').Order[>('/o');\n"
                          "}\n"
                          "export function after() {\n  return 1;\n}\n";
        CBMFileResult *r = do_extract(src, TS_REFRESH_LANGS[l].lang, TS_REFRESH_LANGS[l].path);
        ASSERT_NOT_NULL(r);
        bool flagged = r->parse_incomplete;
        cbm_free_result(r);
        ASSERT_TRUE(flagged);
    }
    PASS();
}

/* ── JSON, Rust and C++: valid shapes the vendored parsers misread ───────────
 * json is upstream's newer parser; rust and cpp are built from tools/, one rule
 * per issue below. Each case must parse completely and keep its definitions. */
static int g1_parse_failures(CBMLanguage lang, const char *path, const char *src,
                             const char *const *defs) {
    CBMFileResult *r = do_extract(src, lang, path);
    if (!r) {
        return 1;
    }
    int failures = 0;
    if (r->parse_incomplete || r->error_region_count != 0) {
        fprintf(stderr, "  %s: flagged=%d ranges=%s\n", path, (int)r->parse_incomplete,
                r->error_ranges ? r->error_ranges : "(none)");
        failures++;
    }
    for (size_t i = 0; defs && defs[i]; i++) {
        if (!has_def(r, defs[i])) {
            fprintf(stderr, "  %s: no definition %s\n", path, defs[i]);
            failures++;
        }
    }
    cbm_free_result(r);
    return failures;
}

/* #3235: a JSON number whose exponent has a plus sign, 3.4028234663852886e+38,
 * was an ERROR node, so the file was parse_partial. */
TEST(json_plus_signed_exponent_parses_issue3235) {
    const char *src = "{\n"
                      "  \"max\": 3.4028234663852886e+38,\n"
                      "  \"big\": 1E+5,\n"
                      "  \"small\": -2.5e-3,\n"
                      "  \"plain\": 7e2\n"
                      "}\n";
    ASSERT_EQ(g1_parse_failures(CBM_LANG_JSON, "config/limits.json", src, NULL), 0);
    PASS();
}

/* #3237: an attribute before a tuple element other than the first, Bevy's
 * add_systems shape, was an ERROR node. */
TEST(rust_attribute_on_tuple_element_parses_issue3237) {
    static const char *const defs[] = {"build", "pair", NULL};
    const char *src = "fn build(app: &mut App) {\n"
                      "    app.add_systems(Update, (\n"
                      "        draw,\n"
                      "        #[cfg(feature = \"dev\")]\n"
                      "        debug_overlay,\n"
                      "        draw_status,\n"
                      "    ));\n"
                      "}\n"
                      "fn pair() -> (u8, u8) {\n"
                      "    (1, #[allow(unused)] 2)\n"
                      "}\n";
    ASSERT_EQ(g1_parse_failures(CBM_LANG_RUST, "src/app.rs", src, defs), 0);
    PASS();
}

/* #3233: an explicit instantiation of a class template has no declarator,
 * `template struct ui::Builder<&ui::on_click>;`; it got a MISSING identifier. */
TEST(cpp_class_explicit_instantiation_parses_issue3233) {
    static const char *const defs[] = {"on_click", "Builder", "Foo", "run", NULL};
    const char *src = "namespace ui {\n"
                      "void on_click() {}\n"
                      "template <auto F> struct Builder {\n"
                      "  void build() { F(); }\n"
                      "};\n"
                      "}\n"
                      "template struct ui::Builder<&ui::on_click>;\n"
                      "template <typename T> class Foo {\n"
                      " public:\n"
                      "  void run() {}\n"
                      "};\n"
                      "template class Foo<int>;\n"
                      "extern template class Foo<long>;\n";
    ASSERT_EQ(g1_parse_failures(CBM_LANG_CPP, "src/builder.cpp", src, defs), 0);
    PASS();
}

/* #2482: an empty braced default argument, `Options options = {}`, read as a
 * compound literal with a MISSING type, so the file was parse_partial, and a
 * function whose rvalue reference parameter had one was no Function. */
TEST(cpp_empty_brace_default_argument_parses_issue2482) {
    static const char *const defs[] = {"configure", "tune", "resize", "main", NULL};
    const char *src = "struct Options { int level; };\n"
                      "void configure(Options options = {}) { (void)options; }\n"
                      "void tune(int a, std::vector<int> values = {}, const Options &b = { }) {}\n"
                      "void take(Options &&options = {}) {}\n"
                      "struct Widget {\n"
                      "  void resize(int width = {}, int height = {}) {}\n"
                      "};\n"
                      "int main() {\n"
                      "  configure();\n"
                      "  return 0;\n"
                      "}\n";
    ASSERT_EQ(g1_parse_failures(CBM_LANG_CPP, "src/options.cpp", src, defs), 0);
    CBMFileResult *r = do_extract(src, CBM_LANG_CPP, "src/options.cpp");
    ASSERT_NOT_NULL(r);
    bool take_is_function = false;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        take_is_function = take_is_function || (d->name && strcmp(d->name, "take") == 0 &&
                                                d->label && strcmp(d->label, "Function") == 0);
    }
    cbm_free_result(r);
    ASSERT_TRUE(take_is_function);
    PASS();
}

/* GUARD (#2482): the default argument rule takes only the empty list. This file
 * has no such default, but its macro line is a parse error. With a full
 * initializer list as the default, the parser resumed at the `{` of a later
 * function (`auto state = value ... {`) and lost every definition. */
TEST(cpp_empty_brace_default_keeps_broken_file_issue2482) {
    const char *src = "namespace app::config {\n"
                      "Result<std::vector<int>> read_ports(Value list, std::string_view name) {\n"
                      "  std::vector<int> ports;\n"
                      "  for (auto item : list) {\n"
                      "    ASSIGN_OR_RETURN(auto port, read_int(item, name, \"ports\"));\n"
                      "    ports.push_back(port);\n"
                      "  }\n"
                      "  return ports;\n"
                      "}\n"
                      "Result<bool> is_missing(Value& value) {\n"
                      "  bool missing = false;\n"
                      "  auto state = value.check().get(missing);\n"
                      "  return missing;\n"
                      "}\n"
                      "int64_t remaining(std::string_view view, size_t pos) {\n"
                      "  return static_cast<int64_t>(pos == std::string_view::npos\n"
                      "                                  ? view.size()\n"
                      "                                  : view.size() - pos - 1);\n"
                      "}\n"
                      "}  // namespace app::config\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_CPP, "src/config.cpp");
    ASSERT_NOT_NULL(r);
    bool named = false;
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        named = named || (d->name && strcmp(d->name, "read_ports") == 0 && d->qualified_name &&
                          strstr(d->qualified_name, "app::config.read_ports"));
    }
    cbm_free_result(r);
    ASSERT_TRUE(named);
    PASS();
}

/* GUARD (#2482): `{}` is one token in that rule. As two tokens, a default with
 * values, `= {{"key", "value"}}`, was no longer repaired as a missing type: the
 * class around it and the method disappeared. */
TEST(cpp_nonempty_brace_default_keeps_class_issue2482) {
    const char *src = "namespace app {\n"
                      "class SinkTest : public Base {\n"
                      "  void add_gauge(const std::string& name, uint64_t value, bool used = true,\n"
                      "                 const TagVector& tags = {{\"key\", \"value\"}}) {\n"
                      "    snapshot(name, value);\n"
                      "  }\n"
                      "  void after() {}\n"
                      "};\n"
                      "}  // namespace app\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_CPP, "src/sink_test.cpp");
    ASSERT_NOT_NULL(r);
    bool cls = has_def(r, "SinkTest");
    bool method = has_def(r, "add_gauge");
    bool after = has_def(r, "after");
    cbm_free_result(r);
    ASSERT_TRUE(cls);
    ASSERT_TRUE(method);
    ASSERT_TRUE(after);
    PASS();
}

/* GUARD (#3233, #949): Godot's GDCLASS(Name, Base) line in a class body stays
 * flagged -- a macro whose expansion can define members the graph does not see
 * -- while the class and its written members are still read. */
TEST(cpp_godot_gdclass_line_stays_flagged_issue3233) {
    const char *src = "class MyNode : public ::godot::Node {\n"
                      "    GDCLASS(MyNode, ::godot::Node)\n"
                      "public:\n"
                      "    void set_speed(int value) { (void)value; }\n"
                      "};\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_CPP, "src/my_node.hpp");
    ASSERT_NOT_NULL(r);
    bool flagged = r->parse_incomplete;
    int regions = r->error_region_count;
    bool ranges_ok = r->error_ranges && strcmp(r->error_ranges, "2-2") == 0;
    bool cls = has_def(r, "MyNode");
    bool member = has_def(r, "set_speed");
    cbm_free_result(r);
    ASSERT_TRUE(flagged);
    ASSERT_EQ(regions, 1);
    ASSERT_TRUE(ranges_ok);
    ASSERT_TRUE(cls);
    ASSERT_TRUE(member);
    PASS();
}

/* ── CSS and PowerShell: valid shapes the vendored parsers misread ───────────
 * css is built from tools/ with two rules and a four-line scanner change;
 * powershell is upstream's v0.26.6 plus one rule. Each case must parse
 * completely and keep its definitions and the calls after the shape. */
static int g2_parse_failures(CBMLanguage lang, const char *path, const char *src,
                             const char *const *defs, const char *const *calls) {
    CBMFileResult *r = do_extract(src, lang, path);
    if (!r) {
        return 1;
    }
    int failures = 0;
    if (r->parse_incomplete || r->error_region_count != 0) {
        fprintf(stderr, "  %s: flagged=%d ranges=%s\n", path, (int)r->parse_incomplete,
                r->error_ranges ? r->error_ranges : "(none)");
        failures++;
    }
    for (size_t i = 0; defs && defs[i]; i++) {
        if (!has_def(r, defs[i])) {
            fprintf(stderr, "  %s: no definition %s\n", path, defs[i]);
            failures++;
        }
    }
    for (size_t i = 0; calls && calls[i]; i++) {
        if (!has_call_named(r, calls[i])) {
            fprintf(stderr, "  %s: no call %s\n", path, calls[i]);
            failures++;
        }
    }
    cbm_free_result(r);
    return failures;
}

/* #3234: a named container query, `@container sidebar (max-width: 760px)`, was
 * an ERROR node; the calls inside it and after it must be read. */
TEST(css_named_container_query_parses_issue3234) {
    static const char *const calls[] = {"var", "calc", "min", NULL};
    const char *src = "@container sidebar (max-width: 760px) {\n"
                      "  .card { color: var(--brand); }\n"
                      "}\n"
                      "@container card (min-width: 400px) and (max-width: 800px) {\n"
                      "  .title { font-size: min(2rem, 5vw); }\n"
                      "}\n"
                      ".after { width: calc(100% - 2rem); }\n";
    ASSERT_EQ(g2_parse_failures(CBM_LANG_CSS, "src/layout.css", src, NULL, calls), 0);
    PASS();
}

/* #3234: Tailwind v4's `@custom-variant dark (&:is(.dark *));` was an ERROR
 * node: the pseudo-class colon is only taken before a `{`. */
TEST(css_custom_variant_selector_parses_issue3234) {
    static const char *const calls[] = {"calc", NULL};
    const char *src = "@custom-variant dark (&:is(.dark *));\n"
                      "@custom-variant theme-midnight (&:where([data-theme=midnight] *));\n"
                      ".after { width: calc(100% - 2rem); }\n";
    ASSERT_EQ(g2_parse_failures(CBM_LANG_CSS, "src/theme.css", src, NULL, calls), 0);
    PASS();
}

/* GUARD (#3234): the scanner's new early return sits in the pseudo-class path.
 * In a block, where a declaration can follow, `a:b;` stays a declaration and
 * `&:hover { }` / `li:first-child { }` stay nested rules, as before. */
TEST(css_block_declarations_and_pseudo_classes_unchanged_issue3234) {
    static const char *const calls[] = {"var", "calc", NULL};
    const char *src = ".card {\n"
                      "  color: red;\n"
                      "  &:hover { color: var(--hover); }\n"
                      "  a:b;\n"
                      "  li:first-child { margin: calc(1rem + 2px); }\n"
                      "}\n";
    ASSERT_EQ(g2_parse_failures(CBM_LANG_CSS, "src/card.css", src, NULL, calls), 0);
    PASS();
}

/* #3236: native-command arguments (a bare `--` or `-`) and an unquoted
 * Select-Object list before `; return` were ERROR nodes. */
TEST(powershell_native_arguments_and_comma_list_parse_issue3236) {
    static const char *const defs[] = {"Invoke-Helper", "Get-Log", "Get-Names", "Use-Names", NULL};
    static const char *const calls[] = {"git", "tar", "Invoke-Helper", "Get-Names", NULL};
    const char *src = "function Invoke-Helper {\n"
                      "    param($Rest)\n"
                      "    return $Rest\n"
                      "}\n"
                      "function Get-Log {\n"
                      "    git log -- src/app.ps1\n"
                      "    tar -xf -\n"
                      "    Invoke-Helper -- --verbose\n"
                      "}\n"
                      "function Get-Names {\n"
                      "    $items = Get-ChildItem . | Select-Object Name, Length; return $items\n"
                      "}\n"
                      "function Use-Names {\n"
                      "    Invoke-Helper (Get-Names)\n"
                      "}\n";
    ASSERT_EQ(g2_parse_failures(CBM_LANG_POWERSHELL, "scripts/build.ps1", src, defs, calls), 0);
    PASS();
}

/* #3236: -cin, -cnotin, -iin and -inotin, the case-sensitive and -insensitive
 * forms of -in and -notin, were ERROR nodes. */
TEST(powershell_case_set_operators_parse_issue3236) {
    static const char *const defs[] = {"Invoke-Helper", "Test-Case", NULL};
    static const char *const calls[] = {"Invoke-Helper", NULL};
    const char *src = "function Invoke-Helper {\n"
                      "    param($x)\n"
                      "    return $x\n"
                      "}\n"
                      "function Test-Case {\n"
                      "    param($names)\n"
                      "    if (\"Bob\" -cin $names) { Invoke-Helper 1 }\n"
                      "    if (\"x\" -cnotin $names) { Invoke-Helper 2 }\n"
                      "    if (\"ALICE\" -iin $names) { Invoke-Helper 3 }\n"
                      "    if (\"eve\" -inotin $names) { Invoke-Helper 4 }\n"
                      "}\n";
    ASSERT_EQ(g2_parse_failures(CBM_LANG_POWERSHELL, "scripts/check.ps1", src, defs, calls), 0);
    PASS();
}

/* ── #1748: C# 12 collection expressions in conditional branches ─────────────
 * The vendored tree-sitter-c-sharp (pin 88366631d598) predated upstream's
 * collection-expression support (#402, first released in v0.23.4): `[...]` was
 * only reachable as an element_binding_expression, so an empty or a second
 * collection literal after `?`/`:` had no valid parse and error recovery ate
 * the surrounding statement. Every body below is valid C# 12; the method that
 * FOLLOWS it pins that extraction resumes after the conditional. */
#define CS_1748_WRAP(body)                         \
    "class M\n"                                    \
    "{\n"                                          \
    "    async Task Go(bool c, List<int> items)\n" \
    "    {\n" body "\n"                            \
    "    }\n"                                      \
    "    Task<List<int>> F() => null;\n"           \
    "    void AfterConditional() { }\n"            \
    "}\n"

TEST(cs_collection_expression_in_conditional_is_complete_issue1748) {
    static const char *const bodies[] = {
        /* the reported shape: wrapped ternary, empty collection first */
        CS_1748_WRAP("        var x = c\n            ? []\n            : await F();"),
        CS_1748_WRAP("        var x = c ? []\n            : await F();"),
        CS_1748_WRAP("        List<int> x = c\n            ? []\n            : [items.First()];"),
        /* both branches collection expressions, single line */
        CS_1748_WRAP("        List<int> x = c ? [] : [1];"),
        /* single-line, single collection branch (also failed on the old pin) */
        CS_1748_WRAP("        var x = c ? [] : items;"),
        CS_1748_WRAP("        var x = c ? [] : await F();"),
        CS_1748_WRAP("        return c ? [] : items;"),
        CS_1748_WRAP("        if (c) return c ? [] : items;"),
        CS_1748_WRAP("        var x = c ? items : [];"),
        CS_1748_WRAP("        var x = c switch { true => [], _ => items };"),
        CS_1748_WRAP("        int[] a = [1, 2, ..items];"),
        /* control: the same wrapped shape without a collection expression */
        CS_1748_WRAP("        var x = c\n            ? null\n            : await F();"),
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        CBMFileResult *r = do_extract(bodies[i], CBM_LANG_CSHARP, "M.cs");
        ASSERT_NOT_NULL(r);
        bool partial = r->parse_incomplete;
        bool has_after = has_def(r, "AfterConditional");
        if (partial || !has_after) {
            fprintf(stderr, "  case %zu: partial=%d ranges=%s after_def=%d\n", i, partial,
                    r->error_ranges ? r->error_ranges : "(none)", has_after);
            failures++;
        }
        cbm_free_result(r);
    }
    if (failures != 0) {
        FAIL("valid C# 12 collection expressions in conditional branches must parse completely");
    }
    PASS();
}

/* Calls nested in a collection expression (element and spread) must still be
 * extracted after the refresh moved them under collection_expression /
 * expression_element / spread_element (previously element_binding_expression /
 * argument / range_expression). */
TEST(cs_calls_inside_collection_expression_extracted_issue1748) {
    const char *src = "class M\n"
                      "{\n"
                      "    int[] Build(bool c)\n"
                      "    {\n"
                      "        return c ? [] : [Head(), ..Tail()];\n"
                      "    }\n"
                      "    int Head() => 1;\n"
                      "    int[] Tail() => null;\n"
                      "}\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_CSHARP, "M.cs");
    ASSERT_NOT_NULL(r);
    bool partial = r->parse_incomplete;
    bool head = false;
    bool tail = false;
    for (int i = 0; i < r->calls.count; i++) {
        const char *n = r->calls.items[i].callee_name;
        if (n && strcmp(n, "Head") == 0) {
            head = true;
        }
        if (n && strcmp(n, "Tail") == 0) {
            tail = true;
        }
    }
    cbm_free_result(r);
    ASSERT_FALSE(partial);
    ASSERT_TRUE(head);
    ASSERT_TRUE(tail);
    PASS();
}

/* GUARD: the refreshed grammar must not hide genuinely broken C#. */
TEST(cs_malformed_conditional_remains_partial_issue1748) {
    CBMFileResult *r =
        do_extract(CS_1748_WRAP("        var x = c ? ] : ;"), CBM_LANG_CSHARP, "M.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_NOT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

/* ── #2078: every file is parsed as if it ended with a newline ───────────────
 *
 * Several grammars need a line terminator that a file's last line may simply
 * not have. tree-sitter-markdown is the sharpest case: an opening code fence,
 * an ATX heading or a bare list marker as the final bytes of a file leaves a
 * WIDTH-BEARING ERROR (so the #1610 zero-width rule cannot excuse it), and a
 * file that is only "```" came back as a whole-file error. Appending one "\n"
 * made every one of these clean -- the reporter proved it on 21 real files.
 *
 * cbm now feeds the parser one virtual "\n" past EOF when the last byte is not
 * already a newline, then clamps the tree back to the real length, so no
 * consumer sees a byte, a line or a range that is not in the file. */
TEST(markdown_unterminated_last_line_is_clean_issue2078) {
    const char *cases[] = {
        "text\n```", /* opening fence at EOF (upstream PR #262, closed unmerged) */
        "```",       /* the whole file is one opening fence */
        "# Top",     /* ATX heading */
        "- ",        /* bare list marker */
    };
    int flagged = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = do_extract(cases[i], CBM_LANG_MARKDOWN, "doc.md");
        ASSERT_NOT_NULL(r);
        if (r->parse_incomplete || r->parse_unusable) {
            fprintf(stderr, "  case %zu flagged: partial=%d unusable=%d ranges=%s\n", i,
                    r->parse_incomplete, r->parse_unusable,
                    r->error_ranges ? r->error_ranges : "(none)");
            flagged++;
        }
        cbm_free_result(r);
    }
    if (flagged) {
        FAIL("a markdown file must not be flagged only because its last line is unterminated");
    }
    PASS();
}

/* Controls: the same bytes WITH the newline were already clean and stay so. */
TEST(markdown_terminated_last_line_controls_unchanged_issue2078) {
    const char *cases[] = {"text\n```\n", "```\n", "# Top\n", "- \n"};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = do_extract(cases[i], CBM_LANG_MARKDOWN, "doc.md");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->parse_incomplete);
        ASSERT_FALSE(r->parse_unusable);
        cbm_free_result(r);
    }
    PASS();
}

/* Everything extraction reports, as one string, so two results compare
 * byte-for-byte: defs (every text field and range), calls (exact byte spans),
 * imports and the coverage verdict. */
typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} dump_buf_t;

static void dump_str(dump_buf_t *b, const char *tag, const char *s) {
    int n = snprintf(b->buf + b->len, b->cap - b->len, " %s=%s", tag, s ? s : "~");
    if (n > 0 && (size_t)n < b->cap - b->len) {
        b->len += (size_t)n;
    }
}

static void dump_num(dump_buf_t *b, const char *tag, long v) {
    int n = snprintf(b->buf + b->len, b->cap - b->len, " %s=%ld", tag, v);
    if (n > 0 && (size_t)n < b->cap - b->len) {
        b->len += (size_t)n;
    }
}

/* The Module def spans the whole file, and its end line follows the line
 * convention for a terminated last line (#1967), so it is compared on its own
 * rather than through the dump. */
static char *dump_extraction(const CBMFileResult *r) {
    dump_buf_t b = {(char *)calloc(1u << 16, 1), 1u << 16, 0};
    if (!b.buf) {
        return NULL;
    }
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && strcmp(d->label, "Module") == 0) {
            continue;
        }
        dump_str(&b, "\nD", d->qualified_name);
        dump_str(&b, "name", d->name);
        dump_str(&b, "label", d->label);
        dump_num(&b, "start", d->start_line);
        dump_num(&b, "end", d->end_line);
        dump_num(&b, "lines", d->lines);
        dump_num(&b, "cx", d->complexity);
        dump_num(&b, "params", d->param_count);
        dump_str(&b, "sig", d->signature);
        dump_str(&b, "ret", d->return_type);
        dump_str(&b, "doc", d->docstring);
        dump_str(&b, "prof", d->structural_profile);
        dump_str(&b, "tok", d->body_tokens);
    }
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *c = &r->calls.items[i];
        dump_str(&b, "\nC", c->callee_name);
        dump_str(&b, "in", c->enclosing_func_qn);
        dump_num(&b, "line", c->start_line);
        dump_num(&b, "from", (long)c->site_start_byte);
        dump_num(&b, "to", (long)c->site_end_byte);
        dump_num(&b, "args", c->arg_count);
    }
    for (int i = 0; i < r->imports.count; i++) {
        dump_str(&b, "\nI", r->imports.items[i].local_name);
        dump_str(&b, "path", r->imports.items[i].module_path);
    }
    dump_str(&b, "\nP", r->error_ranges);
    dump_num(&b, "partial", r->parse_incomplete);
    dump_num(&b, "unusable", r->parse_unusable);
    dump_str(&b, "", "\n");
    return b.buf;
}

static uint32_t module_end_line(const CBMFileResult *r) {
    for (int i = 0; i < r->defs.count; i++) {
        if (r->defs.items[i].label && strcmp(r->defs.items[i].label, "Module") == 0) {
            return r->defs.items[i].end_line;
        }
    }
    return 0;
}

static char *extract_dump(const char *src, CBMLanguage lang, const char *path,
                          uint32_t *module_end) {
    CBMFileResult *r = do_extract(src, lang, path);
    if (!r) {
        return NULL;
    }
    char *d = dump_extraction(r);
    if (module_end) {
        *module_end = module_end_line(r);
    }
    cbm_free_result(r);
    return d;
}

/* GUARD: for code grammars a trailing newline is insignificant, so a file
 * without one must extract byte-identically to the same file with one -- every
 * def, range, text field and call byte span. The virtual newline may never
 * show up as phantom content or a phantom line. */
TEST(code_without_final_newline_extracts_identically_issue2078) {
    struct {
        const char *src; /* no trailing newline */
        CBMLanguage lang;
        const char *path;
        uint32_t lines;
    } cases[] = {
        {"#include <stdio.h>\n\nstatic int beta(int x) {\n    return x + 1;\n}\n\n"
         "void alpha(void) { printf(\"a\"); beta(2); }",
         CBM_LANG_C, "a.c", 7},
        {"import os\n\n\nclass K:\n    def m(self, a):\n        return os.path.join(a)\n\n\n"
         "def f(x):\n    \"\"\"doc\"\"\"\n    return K().m(x)",
         CBM_LANG_PYTHON, "a.py", 11},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t n = strlen(cases[i].src);
        char *terminated = (char *)malloc(n + 2);
        ASSERT_NOT_NULL(terminated);
        memcpy(terminated, cases[i].src, n);
        terminated[n] = '\n';
        terminated[n + 1] = '\0';
        uint32_t bare_module_end = 0;
        char *bare = extract_dump(cases[i].src, cases[i].lang, cases[i].path, &bare_module_end);
        char *term = extract_dump(terminated, cases[i].lang, cases[i].path, NULL);
        free(terminated);
        ASSERT_NOT_NULL(bare);
        ASSERT_NOT_NULL(term);
        bool same = strcmp(bare, term) == 0;
        if (!same) {
            fprintf(stderr, "  %s differs:\n--- without final newline%s--- with final newline%s",
                    cases[i].path, bare, term);
        }
        free(bare);
        free(term);
        if (!same) {
            FAIL("extraction must not depend on whether the last line is terminated");
        }
        if (bare_module_end != cases[i].lines) {
            fprintf(stderr, "  %s: module ends on line %u, file has %u\n", cases[i].path,
                    bare_module_end, cases[i].lines);
            FAIL("the virtual newline must not add a line to the module");
        }
    }
    PASS();
}

/* GUARD against phantom content: a heading on an unterminated last line is a
 * one-line file. No def may end past line 1, no text may carry the virtual
 * newline, and the result must equal the terminated file's. */
TEST(virtual_newline_adds_no_phantom_line_or_text_issue2078) {
    CBMFileResult *r = do_extract("# Top", CBM_LANG_MARKDOWN, "top.md");
    ASSERT_NOT_NULL(r);
    bool found = has_def(r, "Top");
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->end_line > 1 || d->start_line > 1) {
            fprintf(stderr, "  def %s spans %u-%u\n", d->name ? d->name : "?", d->start_line,
                    d->end_line);
            cbm_free_result(r);
            FAIL("no def may reach past the last real line");
        }
        if ((d->name && strchr(d->name, '\n')) || (d->signature && strchr(d->signature, '\n'))) {
            cbm_free_result(r);
            FAIL("no extracted text may contain the virtual newline");
        }
    }
    cbm_free_result(r);
    if (!found) {
        /* Before #2078 the unterminated heading was silently dropped: no
         * Section, and no parse_partial flag to say so. */
        FAIL("the heading on an unterminated last line must be extracted as a Section");
    }
    PASS();
}

/* GUARD: the empty file and a file that is exactly "\n" get no virtual
 * newline (nothing is unterminated) and stay clean. */
TEST(empty_and_newline_only_files_unchanged_issue2078) {
    const char *srcs[] = {"", "\n"};
    CBMLanguage langs[] = {CBM_LANG_MARKDOWN, CBM_LANG_PYTHON, CBM_LANG_C};
    const char *paths[] = {"e.md", "e.py", "e.c"};
    for (size_t s = 0; s < 2; s++) {
        for (size_t l = 0; l < 3; l++) {
            CBMFileResult *r = do_extract(srcs[s], langs[l], paths[l]);
            ASSERT_NOT_NULL(r);
            ASSERT_FALSE(r->parse_incomplete);
            ASSERT_FALSE(r->parse_unusable);
            cbm_free_result(r);
        }
    }
    PASS();
}

/* #1967: every line counter over one source buffer answers the same
 * question the same way. A trailing newline ends the last line; it does not
 * open a new one. */
TEST(source_line_count_one_convention) {
    ASSERT_EQ(cbm_source_line_count("", 0), 1u);
    ASSERT_EQ(cbm_source_line_count("a", 1), 1u);
    ASSERT_EQ(cbm_source_line_count("a\n", 2), 1u);
    ASSERT_EQ(cbm_source_line_count("\n", 1), 1u);
    ASSERT_EQ(cbm_source_line_count("a\nb", 3), 2u);
    ASSERT_EQ(cbm_source_line_count("a\nb\n", 4), 2u);
    ASSERT_EQ(cbm_source_line_count("a\n\n", 3), 2u);
    ASSERT_EQ(cbm_source_line_count("a\r\nb\r\n", 6), 2u);
    /* src_len bounds the count, not a NUL terminator. */
    ASSERT_EQ(cbm_source_line_count("a\nb\nc", 2), 1u);
    PASS();
}

/* ── #2211: Pascal/Delphi identifiers with non-ASCII letters ─────────────────
 * Delphi accepts non-ASCII letters in identifiers; 1C integrations call its
 * OLE API through late-bound Variants with Cyrillic member names. Upstream
 * tree-sitter-pascal's identifier token was ASCII-only, so every such name was
 * an ERROR node and the unit came out parse_partial. The Cyrillic text is
 * written as UTF-8 hex escapes (the source stays ASCII); a `" "` split follows
 * an escape run whenever the next character is a hex digit. */

/* The reporter's snippet (#2211), verbatim apart from the escaping:
 * v8_Base.<Dokumenty>.<SchetNaOplatuPostavshchika>.<NaytiPoNomeru>(...),
 * v8_dst.<Pustaya>(), v8_Base.<Spravochniki>.<Nomenklatura>.<NaytiPoKodu>(...),
 * NM.<PoluchitObyekt>().<Zapisat>() -- <...> = the Cyrillic name, transliterated. */
static const char *PAS_CYRILLIC_MEMBERS =
    "unit Demo;\n"
    "interface\n"
    "procedure Demo1C;\n"
    "implementation\n"
    "procedure Demo1C;\n"
    "var\n"
    "  v8_Base, v8_dst, NM: Variant;\n"
    "begin\n"
    "  v8_dst := "
    "v8_Base.\xd0\x94\xd0\xbe\xd0\xba\xd1\x83\xd0\xbc\xd0\xb5\xd0\xbd\xd1\x82\xd1\x8b."
    "\xd0\xa1\xd1\x87\xd0\xb5\xd1\x82\xd0\x9d\xd0\xb0\xd0\x9e\xd0\xbf\xd0\xbb\xd0\xb0\xd1\x82\xd1"
    "\x83\xd0\x9f\xd0\xbe\xd1\x81\xd1\x82\xd0\xb0\xd0\xb2\xd1\x89\xd0\xb8\xd0\xba\xd0\xb0."
    "\xd0\x9d\xd0\xb0\xd0\xb9\xd1\x82\xd0\xb8\xd0\x9f\xd0\xbe\xd0\x9d\xd0\xbe\xd0\xbc\xd0\xb5\xd1"
    "\x80\xd1\x83('1', Now);\n"
    "  if v8_dst.\xd0\x9f\xd1\x83\xd1\x81\xd1\x82\xd0\xb0\xd1\x8f() then Exit;\n"
    "  NM := "
    "v8_Base.\xd0\xa1\xd0\xbf\xd1\x80\xd0\xb0\xd0\xb2\xd0\xbe\xd1\x87\xd0\xbd\xd0\xb8\xd0\xba\xd0"
    "\xb8.\xd0\x9d\xd0\xbe\xd0\xbc\xd0\xb5\xd0\xbd\xd0\xba\xd0\xbb\xd0\xb0\xd1\x82\xd1\x83\xd1\x80"
    "\xd0\xb0.\xd0\x9d\xd0\xb0\xd0\xb9\xd1\x82\xd0\xb8\xd0\x9f\xd0\xbe\xd0\x9a\xd0\xbe\xd0\xb4\xd1"
    "\x83('123', 0);\n"
    "  if not NM.\xd0\x9f\xd1\x83\xd1\x81\xd1\x82\xd0\xb0\xd1\x8f() then\n"
    "    "
    "NM."
    "\xd0\x9f\xd0\xbe\xd0\xbb\xd1\x83\xd1\x87\xd0\xb8\xd1\x82\xd1\x8c\xd0\x9e\xd0\xb1\xd1\x8a\xd0"
    "\xb5\xd0\xba\xd1\x82().\xd0\x97\xd0\xb0\xd0\xbf\xd0\xb8\xd1\x81\xd0\xb0\xd1\x82\xd1\x8c();\n"
    "end;\n"
    "end.\n";

/* A procedure whose own name, parameter and locals are Cyrillic (<ObrabotatDokument>,
 * <Imya>, <Schyotchik>2), plus the keyword-boundary cases the wider identifier token must
 * not swallow: `begin<Znachenie>` is ONE identifier, `&begin` is an escaped
 * identifier, and upper-case BEGIN/END still open and close a block. An ASCII
 * neighbour follows, so a keyword lost to the identifier token would surface as
 * a missing definition as well as an ERROR. */
#define PAS_CYR_PROC_NAME                                                                          \
    "\xd0\x9e\xd0\xb1\xd1\x80\xd0\xb0\xd0\xb1\xd0\xbe\xd1\x82\xd0\xb0\xd1\x82\xd1\x8c\xd0\x94\xd0" \
    "\xbe\xd0\xba\xd1\x83\xd0\xbc\xd0\xb5\xd0\xbd\xd1\x82"
#define PAS_CYR_COUNTER "\xd0\xa1\xd1\x87\xd1\x91\xd1\x82\xd1\x87\xd0\xb8\xd0\xba"
#define PAS_CYR_VALUE "begin\xd0\x97\xd0\xbd\xd0\xb0\xd1\x87\xd0\xb5\xd0\xbd\xd0\xb8\xd0\xb5"
static const char *PAS_CYRILLIC_PROC =
    "unit Kw;\n"
    "interface\n"
    "implementation\n"
    "procedure " PAS_CYR_PROC_NAME "(const \xd0\x98\xd0\xbc\xd1\x8f: string);\n"
    "var\n"
    "  " PAS_CYR_VALUE ", &begin: Integer;\n"
    "  " PAS_CYR_COUNTER "2: Integer;\n"
    "begin\n"
    "  BEGIN " PAS_CYR_COUNTER "2 := 1; END;\n"
    "  " PAS_CYR_VALUE " := " PAS_CYR_COUNTER "2;\n"
    "end;\n"
    "procedure AfterIt;\n"
    "begin\n"
    "end;\n"
    "end.\n";

/* ASCII control: the same shapes with ASCII names parsed before the fork and
 * must still parse identically. */
static const char *PAS_ASCII_CONTROL = "unit Plain;\n"
                                       "interface\n"
                                       "procedure Run;\n"
                                       "implementation\n"
                                       "procedure Run;\n"
                                       "var\n"
                                       "  Base, Doc: Variant;\n"
                                       "begin\n"
                                       "  Doc := Base.Documents.Invoice.FindByNumber('1', Now);\n"
                                       "  if Doc.IsEmpty() then Exit;\n"
                                       "  Doc.GetObject().Write();\n"
                                       "end;\n"
                                       "end.\n";

/* Genuinely broken Pascal (a doubled `:=` and stray parens) must stay flagged:
 * the wider identifier token must not make the parser accept garbage. */
static const char *PAS_BROKEN = "unit Broken;\n"
                                "interface\n"
                                "implementation\n"
                                "procedure Bad;\n"
                                "begin\n"
                                "  x := := 1 )) ;\n"
                                "end;\n"
                                "procedure Good;\n"
                                "begin\n"
                                "end;\n"
                                "end.\n";

TEST(pascal_cyrillic_member_calls_not_partial_issue2211) {
    CBMFileResult *r = do_extract(PAS_CYRILLIC_MEMBERS, CBM_LANG_PASCAL, "Demo.pas");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_NULL(r->error_ranges);
    ASSERT_TRUE(has_def(r, "Demo1C"));
    cbm_free_result(r);
    PASS();
}

TEST(pascal_cyrillic_procedure_name_extracted_issue2211) {
    CBMFileResult *r = do_extract(PAS_CYRILLIC_PROC, CBM_LANG_PASCAL, "Kw.pas");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_TRUE(has_def(r, PAS_CYR_PROC_NAME));
    ASSERT_TRUE(has_def(r, "AfterIt"));
    cbm_free_result(r);
    PASS();
}

TEST(pascal_ascii_control_still_clean_issue2211) {
    CBMFileResult *r = do_extract(PAS_ASCII_CONTROL, CBM_LANG_PASCAL, "Plain.pas");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_TRUE(has_def(r, "Run"));
    cbm_free_result(r);
    PASS();
}

TEST(pascal_broken_source_still_flagged_issue2211) {
    CBMFileResult *r = do_extract(PAS_BROKEN, CBM_LANG_PASCAL, "Broken.pas");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_GTE(r->error_region_count, 1);
    ASSERT_TRUE(has_def(r, "Good"));
    cbm_free_result(r);
    PASS();
}

TEST(java_final_record_pattern_instanceof_issue1409) {
    const char *src = "import java.util.Arrays;\n"
                      "record Bazz(byte[] content) {\n"
                      "  @Override public boolean equals(final Object o) {\n"
                      "    if (!(o instanceof Bazz(final byte[] otherContent))) return false;\n"
                      "    return Arrays.equals(content, otherContent);\n"
                      "  }\n"
                      "}\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_JAVA, "Bazz.java");
    ASSERT_NOT_NULL(r);
    bool partial = r->parse_incomplete;
    bool method = has_def(r, "equals");
    bool call = has_call_named(r, "equals");
    cbm_free_result(r);
    ASSERT_FALSE(partial);
    ASSERT_TRUE(method);
    ASSERT_TRUE(call);
    PASS();
}

TEST(java_final_record_pattern_switch_issue1409) {
    const char *src = "record Point(int x, int y) {}\n"
                      "record Box(Point p) {\n"
                      "  int sum(Object o) {\n"
                      "    return switch (o) {\n"
                      "      case Box(Point(\n"
                      "          int x, final var y)) -> x + y;\n"
                      "      default -> 0;\n"
                      "    };\n"
                      "  }\n"
                      "}\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_JAVA, "Box.java");
    ASSERT_NOT_NULL(r);
    bool partial = r->parse_incomplete;
    bool method = has_def(r, "sum");
    cbm_free_result(r);
    ASSERT_FALSE(partial);
    ASSERT_TRUE(method);
    PASS();
}

TEST(java_final_record_pattern_missing_binding_issue1409) {
    const char *src = "record Bazz(byte[] content) {\n"
                      "  boolean test(Object o) { return o instanceof Bazz(final byte[]); }\n"
                      "}\n";
    CBMFileResult *r = do_extract(src, CBM_LANG_JAVA, "Bazz.java");
    ASSERT_NOT_NULL(r);
    bool partial = r->parse_incomplete;
    bool has_ranges = r->error_ranges != NULL;
    cbm_free_result(r);
    ASSERT_TRUE(partial);
    ASSERT_TRUE(has_ranges);
    PASS();
}

/* ── VB.NET: the vendored grammar parses real VB.NET (#1178, #1179) ────────
 * tools/tree-sitter-vbnet (tree-sitter-vbnet + CodeGraph's real-world patch)
 * is vendored ahead of VB.NET extraction: no CBMLanguage routes to it yet, so
 * these cases parse through tree_sitter_vbnet() directly. The sample is the
 * shape extraction must index -- Imports, a WinForms Designer partial class,
 * Handles, Namespace, Inherits/Implements, MustOverride, #Region, Sub New,
 * Property, Function -- plus names that begin with a keyword. It is RED on the
 * alternatives: unpatched upstream leaves ERROR nodes at the Designer's Single
 * literals (8.25!, 6.0!) and at MustOverride, and the patch revision before
 * 2026-10-06 turns `Sub NewItem()` into an ERROR and `Public SharedCache` into
 * a Shared field named Cache. */
extern const TSLanguage *tree_sitter_vbnet(void);

static const char VB_REAL_SOURCE[] =
    "Imports System\n"
    "Imports System.Collections.Generic\n"
    "Imports System.Windows.Forms\n"
    "\n"
    "<Global.Microsoft.VisualBasic.CompilerServices.DesignerGenerated()> _\n"
    "Partial Class MainForm\n"
    "    Inherits System.Windows.Forms.Form\n"
    "\n"
    "    <System.Diagnostics.DebuggerStepThrough()> _\n"
    "    Private Sub InitializeComponent()\n"
    "        Me.btnSave = New System.Windows.Forms.Button()\n"
    "        Me.SuspendLayout()\n"
    "        Me.btnSave.Font = New System.Drawing.Font(\"Segoe UI\", 8.25!)\n"
    "        Me.btnSave.Text = \"Save\"\n"
    "        Me.AutoScaleDimensions = New System.Drawing.SizeF(6.0!, 13.0!)\n"
    "        Me.Controls.Add(Me.btnSave)\n"
    "        Me.ResumeLayout(False)\n"
    "    End Sub\n"
    "\n"
    "    Friend WithEvents btnSave As System.Windows.Forms.Button\n"
    "End Class\n"
    "\n"
    "Partial Class MainForm\n"
    "    Private Sub btnSave_Click(sender As Object, e As EventArgs) Handles btnSave.Click\n"
    "        MessageBox.Show(\"Saved\")\n"
    "    End Sub\n"
    "End Class\n"
    "\n"
    "Namespace Contoso.Billing\n"
    "    Public MustInherit Class EntityBase\n"
    "        Public MustOverride Function Describe() As String\n"
    "    End Class\n"
    "\n"
    "    Public Class Customer\n"
    "        Inherits EntityBase\n"
    "        Implements IComparable(Of Customer), IDisposable\n"
    "\n"
    "#Region \"Fields\"\n"
    "        Private _name As String\n"
    "        Public SharedCache As Integer\n"
    "        Public Dimension As Integer\n"
    "#End Region\n"
    "\n"
    "        Public Sub New(name As String)\n"
    "            _name = name\n"
    "        End Sub\n"
    "\n"
    "        Public Sub NewItem()\n"
    "            Dimension = 0\n"
    "        End Sub\n"
    "\n"
    "        Public Property Name As String\n"
    "            Get\n"
    "                Return _name\n"
    "            End Get\n"
    "            Set(value As String)\n"
    "                _name = value\n"
    "            End Set\n"
    "        End Property\n"
    "\n"
    "        Public Overrides Function Describe() As String\n"
    "            Return _name\n"
    "        End Function\n"
    "\n"
    "        Public Sub Dispose() Implements IDisposable.Dispose\n"
    "            _name = Nothing\n"
    "        End Sub\n"
    "\n"
    "        Public Function CompareTo(o As Customer) As Integer _\n"
    "            Implements IComparable(Of Customer).CompareTo\n"
    "            Return String.Compare(_name, o.Name)\n"
    "        End Function\n"
    "    End Class\n"
    "End Namespace\n";

/* Counts the `identifier` nodes under `node` whose text is exactly `text`. */
static int vb_identifier_count(TSNode node, const char *src, const char *text) {
    int hits = 0;
    if (strcmp(ts_node_type(node), "identifier") == 0) {
        uint32_t start = ts_node_start_byte(node);
        uint32_t len = ts_node_end_byte(node) - start;
        if (strlen(text) == len && memcmp(src + start, text, len) == 0) {
            hits++;
        }
    }
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        hits += vb_identifier_count(ts_node_child(node, i), src, text);
    }
    return hits;
}

TEST(vbnet_vendored_grammar_parses_real_vb_clean) {
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    /* The vendored runtime accepts the generated ABI (15). */
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_vbnet()));
    TSTree *tree =
        ts_parser_parse_string(parser, NULL, VB_REAL_SOURCE, (uint32_t)strlen(VB_REAL_SOURCE));
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_STR_EQ(ts_node_type(root), "source_file");
    ASSERT_FALSE(ts_node_has_error(root));
    /* Names that begin with a keyword stay whole identifiers. */
    ASSERT_GTE(vb_identifier_count(root, VB_REAL_SOURCE, "SharedCache"), 1);
    ASSERT_GTE(vb_identifier_count(root, VB_REAL_SOURCE, "Dimension"), 1);
    ASSERT_GTE(vb_identifier_count(root, VB_REAL_SOURCE, "NewItem"), 1);
    ASSERT_EQ(vb_identifier_count(root, VB_REAL_SOURCE, "Cache"), 0);
    ASSERT_EQ(vb_identifier_count(root, VB_REAL_SOURCE, "ension"), 0);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(vbnet_vendored_grammar_parses_repeated_target_assembly_block) {
    static const char src[] =
        "<Assembly: System.Reflection.AssemblyVersionAttribute(\"2.9.0.0\"),  _\n"
        " Assembly: System.Reflection.AssemblyFileVersionAttribute(\"2.8.0.16\"),  _\n"
        " Assembly: System.Reflection.AssemblyInformationalVersionAttribute(\"2.9.0.0\")>\n"
        "\n"
        "Namespace Repro\n"
        "    Public Class Thing\n"
        "        Public Function Describe() As String\n"
        "            Return \"ok\"\n"
        "        End Function\n"
        "    End Class\n"
        "End Namespace\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_vbnet()));
    TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)strlen(src));
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(vbnet_vendored_grammar_parses_generated_code_quirks) {
    static const char src[] =
        "Module Quirks\n"
        "    Sub Work()\n"
        "        PostTask(\"Bill\", 10, invoiceIndex: = invoiceIndex)\n"
        "        taxRateTotal + = tax.Data.Rate.Value\n"
        "    End Sub\n"
        "    Public ReadOnly Default Property Instance(name As String) As Object\n"
        "        Get\n"
        "            Return Nothing\n"
        "        End Get\n"
        "    End Property\n"
        "    Public Property Cache() As Object\n"
        "        Set(ByVal value As Object)\n"
        "            _cache = value\n"
        "        End Set\n"
        "        Get\n"
        "            Return _cache\n"
        "        End Get\n"
        "    End Property\n"
        "    Sub WithNbspIndent()\n"
        "        Dim a = 1\n"
        "\xC2\xA0\xC2\xA0\xC2\xA0 Dim b = 2\n"
        "    End Sub\n"
        "End Module\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_vbnet()));
    TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)strlen(src));
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(vbnet_vendored_grammar_still_flags_broken_source) {
    static const char broken[] = "Public Class Broken\n    Public Sub (\nEnd Class\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_vbnet()));
    TSTree *tree = ts_parser_parse_string(parser, NULL, broken, (uint32_t)strlen(broken));
    ASSERT_NOT_NULL(tree);
    ASSERT_TRUE(ts_node_has_error(ts_tree_root_node(tree)));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

/* Generated-code statement forms from the 3E corpus (2026-12-14 audit): a
 * column-0 `Return` (the REM comment extra used to merge the newline into an
 * R-initial word), a REM line itself, `ReDim Preserve` of a member, a
 * null-conditional `?` split from its `.` by a line continuation, `Group By`
 * without an element list, `Group ... Into` followed by `Select`, the
 * contextual keyword Aggregate used as a plain called method, a contextual
 * keyword as an ordinary variable (`Dim x = From.UOMClass`, `From = addr`),
 * and a relational operator split by whitespace (`< =`). */
TEST(vbnet_vendored_grammar_parses_statement_and_query_forms) {
    static const char src[] =
        "Public Class C\n"
        "    Public Sub M()\n"
        "        ReDim Preserve calcSrc.seg(9)\n"
        "        Dim y = xs.Where(Function(o) o.X = 1) _\n"
        "            .FirstOrDefault()? _\n"
        "            .Foo\n"
        "        REM legacy comment\n"
        "Return\n"
        "    End Sub\n"
        "    Public Sub New(Aggregates As Integer)\n"
        "        Aggregate(Aggregates)\n"
        "    End Sub\n"
        "    Public Sub Q(items As List(Of Integer))\n"
        "        Dim a = From m In items\n"
        "                Group By m\n"
        "                Into Items = Group\n"
        "        Dim b = From m In items\n"
        "                Group m By K = m\n"
        "                Into Items = Group\n"
        "                Select Items.Count()\n"
        "    End Sub\n"
        "    Public Sub R()\n"
        "        Dim x = From.UOMClass\n"
        "        From = addr\n"
        "        f(From, other)\n"
        "        If 1 < = 2 Then\n"
        "        End If\n"
        "    End Sub\n"
        "End Class\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_vbnet()));
    TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)strlen(src));
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

/* REM is a comment, valid everywhere a `'` comment is: at the top of a file,
 * between two methods of a class, and between Case clauses of a Select — not
 * only where a statement is allowed. */
TEST(vbnet_vendored_grammar_parses_rem_comment_positions) {
    static const char src[] =
        "REM top of file\n"
        "Public Class C\n"
        "    Public Sub A()\n"
        "    End Sub\n"
        "REM between methods\n"
        "    Public Sub M(x As Integer)\n"
        "        Select Case x\n"
        "            Case 1\n"
        "                Foo()\n"
        "REM between cases\n"
        "            Case 2\n"
        "                Bar()\n"
        "        End Select\n"
        "    End Sub\n"
        "End Class\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_vbnet()));
    TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)strlen(src));
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

/* ── VB6 / VBA: the vendored grammar parses real VB6 and VBA (#2564, #721) ──
 * tools/tree-sitter-vba (harumiWeb/tree-sitter-vba v0.14.5, vba dialect) is
 * vendored ahead of VB6/VBA extraction: no CBMLanguage routes to it yet, so
 * these cases parse through tree_sitter_vba() directly. The class module is
 * dual-target VB6 the way real control libraries write it: the VB6 IDE class
 * header and Attribute lines, a Declare kept in both #If VBA7 branches
 * (PtrSafe, LongPtr) plus the LongPtr shim enum VB6 needs, Implements, an
 * Event, Property Get/Let/Set, a label, and bare calls with plain and member
 * callees. It is RED on the alternatives: upstream's vb6 dialect rejects
 * PtrSafe, and the vba dialect at v0.13.0 (the pin PR #2564 carried) leaves
 * an ERROR at `Case Target Is Nothing` and turns `Err.Raise a, b, c` after
 * the label into an expression_statement, losing the callee. The form is CRLF,
 * as the VB6 IDE writes it. */
extern const TSLanguage *tree_sitter_vba(void);

static const char VBA_CLASS_SOURCE[] =
    "VERSION 1.0 CLASS\n"
    "BEGIN\n"
    "  MultiUse = -1  'True\n"
    "  Persistable = 0  'NotPersistable\n"
    "  DataBindingBehavior = 0  'vbNone\n"
    "  DataSourceBehavior  = 0  'vbNone\n"
    "  MTSTransactionMode  = 0  'NotAnMTSObject\n"
    "END\n"
    "Attribute VB_Name = \"Account\"\n"
    "Attribute VB_GlobalNameSpace = False\n"
    "Attribute VB_Creatable = True\n"
    "Attribute VB_PredeclaredId = False\n"
    "Attribute VB_Exposed = True\n"
    "Option Explicit\n"
    "Implements IComparable\n"
    "\n"
    "#If VBA7 Then\n"
    "Private Declare PtrSafe Sub CopyMemory Lib \"kernel32\" Alias \"RtlMoveMemory\" "
        "(ByRef Destination As Any, ByRef Source As Any, ByVal Length As LongPtr)\n"
    "#Else\n"
    "Private Declare Sub CopyMemory Lib \"kernel32\" Alias \"RtlMoveMemory\" (ByRef "
        "Destination As Any, ByRef Source As Any, ByVal Length As Long)\n"
    "#End If\n"
    "\n"
    "#If (VBA7 = 0) Then\n"
    "Private Enum LongPtr\n"
    "    [_]\n"
    "End Enum\n"
    "#End If\n"
    "\n"
    "Public Event Changed(ByVal OldValue As Currency)\n"
    "\n"
    "Private Type BalanceInfo\n"
    "    Amount As Currency\n"
    "    Stamp As Date\n"
    "End Type\n"
    "\n"
    "Private mOwner As String\n"
    "Private mInfo As BalanceInfo\n"
    "Private mHistory As Collection\n"
    "\n"
    "Private Sub Class_Initialize()\n"
    "    Set mHistory = New Collection\n"
    "End Sub\n"
    "\n"
    "Public Property Get Owner() As String\n"
    "    Owner = mOwner\n"
    "End Property\n"
    "\n"
    "Public Property Let Owner(ByVal Value As String)\n"
    "    mOwner = Value\n"
    "End Property\n"
    "\n"
    "Public Property Set History(ByVal Value As Collection)\n"
    "    Set mHistory = Value\n"
    "End Property\n"
    "\n"
    "Public Function Deposit(ByVal Amount As Currency) As Boolean\n"
    "    On Error GoTo Fail\n"
    "    Dim Old As Currency\n"
    "    Old = mInfo.Amount\n"
    "    mInfo.Amount = mInfo.Amount + Amount\n"
    "    mHistory.Add Amount\n"
    "    ' audit trail\n"
    "    LogLine Format$(Amount, \"0.00\"), True\n"
    "    RaiseEvent Changed(Old)\n"
    "    Deposit = True\n"
    "    Exit Function\n"
    "Fail:\n"
    "    Err.Raise vbObjectError + 513, \"Account.Deposit\", \"deposit failed\"\n"
    "End Function\n"
    "\n"
    "Public Sub Apply(ByVal Target As Object)\n"
    "    Dim Entry As Variant\n"
    "    For Each Entry In mHistory\n"
    "        CallByName Target, \"Owner\", VbLet, mOwner\n"
    "    Next\n"
    "    Select Case True\n"
    "    Case Target Is Nothing\n"
    "        Exit Sub\n"
    "    Case Else\n"
    "        With Target\n"
    "            .Refresh\n"
    "        End With\n"
    "    End Select\n"
    "End Sub\n"
    "\n"
    "Private Function IComparable_CompareTo(ByVal Other As Object) As Long\n"
    "    IComparable_CompareTo = StrComp(mOwner, Other.Owner, vbTextCompare)\n"
    "End Function\n";

static const char VBA_FORM_SOURCE[] =
    "VERSION 5.00\r\n"
    "Begin VB.Form frmMain\r\n"
    "   Caption         =   \"Accounts\"\r\n"
    "   ClientHeight    =   3090\r\n"
    "   ClientLeft      =   60\r\n"
    "   ClientTop       =   450\r\n"
    "   ClientWidth     =   4680\r\n"
    "   LinkTopic       =   \"Form1\"\r\n"
    "   ScaleHeight     =   3090\r\n"
    "   ScaleWidth      =   4680\r\n"
    "   StartUpPosition =   3  'Windows Default\r\n"
    "   Begin VB.CommandButton cmdDeposit\r\n"
    "      Caption         =   \"Deposit\"\r\n"
    "      Height          =   495\r\n"
    "      Left            =   1680\r\n"
    "      TabIndex        =   0\r\n"
    "      Top             =   1200\r\n"
    "      Width           =   1215\r\n"
    "   End\r\n"
    "End\r\n"
    "Attribute VB_Name = \"frmMain\"\r\n"
    "Attribute VB_GlobalNameSpace = False\r\n"
    "Attribute VB_Creatable = False\r\n"
    "Attribute VB_PredeclaredId = True\r\n"
    "Attribute VB_Exposed = False\r\n"
    "Option Explicit\r\n"
    "\r\n"
    "Private WithEvents mAccount As Account\r\n"
    "\r\n"
    "Private Sub cmdDeposit_Click()\r\n"
    "    If mAccount.Deposit(100) Then MsgBox \"Done\", vbInformation, Me.Caption\r\n"
    "End Sub\r\n"
    "\r\n"
    "Private Sub mAccount_Changed(ByVal OldValue As Currency)\r\n"
    "    Debug.Print \"was \"; OldValue\r\n"
    "End Sub\r\n";

/* Counts the nodes of `type` under `node`. */
static int vba_type_count(TSNode node, const char *type) {
    int hits = strcmp(ts_node_type(node), type) == 0 ? 1 : 0;
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        hits += vba_type_count(ts_node_child(node, i), type);
    }
    return hits;
}

/* Counts the call_statement nodes under `node` whose callee text is exactly
 * `callee`. */
static int vba_callee_count(TSNode node, const char *src, const char *callee) {
    int hits = 0;
    if (strcmp(ts_node_type(node), "call_statement") == 0) {
        TSNode target = ts_node_child_by_field_name(node, "callee", 6);
        if (!ts_node_is_null(target)) {
            uint32_t start = ts_node_start_byte(target);
            uint32_t len = ts_node_end_byte(target) - start;
            if (strlen(callee) == len && memcmp(src + start, callee, len) == 0) {
                hits++;
            }
        }
    }
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; i++) {
        hits += vba_callee_count(ts_node_child(node, i), src, callee);
    }
    return hits;
}

TEST(vba_vendored_grammar_parses_dual_target_vb6_class_clean) {
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    /* The vendored runtime accepts the generated ABI (15). */
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_vba()));
    TSTree *tree = ts_parser_parse_string(parser, NULL, VBA_CLASS_SOURCE,
                                          (uint32_t)strlen(VBA_CLASS_SOURCE));
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_STR_EQ(ts_node_type(root), "source_file");
    ASSERT_FALSE(ts_node_has_error(root));
    /* Every procedure is a declaration node an extractor can index. */
    ASSERT_EQ(vba_type_count(root, "sub_declaration"), 2);
    ASSERT_EQ(vba_type_count(root, "function_declaration"), 2);
    ASSERT_EQ(vba_type_count(root, "property_get_declaration"), 1);
    ASSERT_EQ(vba_type_count(root, "property_let_declaration"), 1);
    ASSERT_EQ(vba_type_count(root, "property_set_declaration"), 1);
    ASSERT_EQ(vba_type_count(root, "declare_sub_statement"), 2);
    /* Bare calls keep their callee; none is split into an expression. */
    ASSERT_EQ(vba_type_count(root, "expression_statement"), 0);
    ASSERT_EQ(vba_callee_count(root, VBA_CLASS_SOURCE, "Err.Raise"), 1);
    ASSERT_EQ(vba_callee_count(root, VBA_CLASS_SOURCE, "CallByName"), 1);
    ASSERT_EQ(vba_callee_count(root, VBA_CLASS_SOURCE, "LogLine"), 1);
    ASSERT_EQ(vba_callee_count(root, VBA_CLASS_SOURCE, "mHistory.Add"), 1);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(vba_vendored_grammar_parses_vb6_form_clean) {
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_vba()));
    TSTree *tree = ts_parser_parse_string(parser, NULL, VBA_FORM_SOURCE,
                                          (uint32_t)strlen(VBA_FORM_SOURCE));
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    /* The designer header is structure, not code: the form and its button
     * are two nested begin blocks ahead of the two event handlers. */
    ASSERT_STR_EQ(ts_node_type(ts_node_named_child(root, 0)), "frm_version_statement");
    ASSERT_EQ(vba_type_count(root, "frm_begin_block"), 2);
    ASSERT_EQ(vba_type_count(root, "sub_declaration"), 2);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(vba_vendored_grammar_still_flags_broken_source) {
    static const char broken[] = "Public Sub Broken(\n    x = \nEnd Sub\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_vba()));
    TSTree *tree = ts_parser_parse_string(parser, NULL, broken, (uint32_t)strlen(broken));
    ASSERT_NOT_NULL(tree);
    ASSERT_TRUE(ts_node_has_error(ts_tree_root_node(tree)));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

/* ── SQLite migrations (#2246) ───────────────────────────────────────────────
 * The vendored SQL grammar is a self-maintained fork of DerekStride/tree-sitter-sql
 * (tools/tree-sitter-sql + patches/sqlite-dialect.patch). Upstream rejected
 * forms that valid SQLite migrations use, so those files were reported
 * parse_partial. The first two tests and their inputs are Kerf's, from #2246,
 * carried over as written; the others pin the remaining forms seen in real
 * SQLite migration sets (vaultwarden, atuin), plus controls that keep "fixed"
 * from meaning "stopped reporting errors". */
static const char *SQLITE_VALID_MIGRATION =
    "PRAGMA foreign_keys = ON;\n"
    "CREATE TABLE IF NOT EXISTS registrations (\n"
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,\n"
    "  name TEXT NOT NULL\n"
    ");\n"
    "CREATE TRIGGER IF NOT EXISTS registrations_guard\n"
    "BEFORE UPDATE ON registrations\n"
    "BEGIN\n"
    "  SELECT RAISE(ABORT, 'registrations are immutable');\n"
    "END;\n"
    "CREATE UNIQUE INDEX IF NOT EXISTS registrations_name ON registrations(name)\n"
    "  WHERE name IS NOT NULL;\n";

static const char *SQLITE_MALFORMED =
    "CREATE TABLE broken ???;\n";

TEST(sqlite_valid_migration_not_flagged) {
    CBMFileResult *r = do_extract(SQLITE_VALID_MIGRATION, CBM_LANG_SQL, "migration.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_NULL(r->error_ranges);
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_explain_query_plan_preserves_statement) {
    const char *valid = "CREATE TABLE items (id INTEGER);\n"
                        "ExPlAiN QuErY /* plan */ PlAn SELECT abs(id) FROM items;\n";
    CBMFileResult *parsed = do_extract(valid, CBM_LANG_SQL, "explain.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->has_error);
    ASSERT_FALSE(parsed->parse_incomplete);
    ASSERT_EQ(parsed->error_region_count, 0);
    ASSERT_TRUE(has_def(parsed, "items"));
    bool abs_found = false;
    for (int i = 0; i < parsed->calls.count; i++) {
        const char *name = parsed->calls.items[i].callee_name;
        if (name && strcmp(name, "abs") == 0) {
            abs_found = true;
        }
    }
    ASSERT_TRUE(abs_found);
    cbm_free_result(parsed);

    parsed = do_extract("EXPLAIN QUERY SELECT 1;", CBM_LANG_SQL, "incomplete-explain.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_TRUE(parsed->parse_incomplete);
    ASSERT_TRUE(parsed->error_region_count > 0);
    cbm_free_result(parsed);
    PASS();
}

TEST(sqlite_upsert_conflict_target_preserves_calls_and_replay_boundary) {
    static const char source[] =
        "CREATE TABLE settings (key TEXT PRIMARY KEY, value TEXT);\n"
        "INSERT INTO settings (key, value) VALUES ('app', ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value;\n"
        "INSERT INTO settings VALUES ('app', 'updated') ON CONFLICT(key) DO UPDATE "
        "SET value = excluded.value WHERE length(excluded.value) > 0;\n";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "upsert.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete);
    ASSERT_FALSE(parsed->has_error);
    ASSERT_EQ(parsed->error_region_count, 0);
    ASSERT_TRUE(has_def(parsed, "settings"));
    int calls = 0;
    for (int i = 0; i < parsed->calls.count; i++) {
        const CBMCall *call = &parsed->calls.items[i];
        calls += call->callee_name && strcmp(call->callee_name, "length") == 0;
    }
    ASSERT_EQ(calls, 1);
    cbm_free_result(parsed);

    static const char invalid[] = "INSERT INTO settings VALUES ('app', 1) ON CONFLICT() DO NOTHING;";
    parsed = do_extract(invalid, CBM_LANG_SQL, "invalid_upsert.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_TRUE(parsed->parse_incomplete);
    ASSERT_TRUE(parsed->error_region_count > 0);
    cbm_free_result(parsed);

    const char *inserts[] = {"INSERT INTO parent VALUES (1);",
                             "INSERT INTO parent VALUES (1) ON CONFLICT(id) DO NOTHING;",
                             "INSERT INTO parent VALUES (1) ON CONFLICT DO NOTHING;"};
    for (size_t i = 0; i < sizeof(inserts) / sizeof(inserts[0]); i++) {
        char migration[400];
        int len = snprintf(migration, sizeof(migration),
                           "PRAGMA foreign_keys=ON; BEGIN; "
                           "CREATE TABLE parent (id INTEGER PRIMARY KEY); "
                           "CREATE TABLE child (pid REFERENCES parent); %s COMMIT;", inserts[i]);
        ASSERT_TRUE(len > 0 && (size_t)len < sizeof(migration));
        ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, migration, NULL, NULL, NULL), SQLITE_OK);
        ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
        parsed = do_extract(migration, CBM_LANG_SQL, "upsert_migration.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
        int replays = 0;
        for (int j = 0; j < parsed->usages.count; j++)
            replays += parsed->usages.items[j].kind == CBM_USAGE_SQL_FOREIGN_IMPLICIT_COLUMN;
        ASSERT_EQ(replays, i == 0 ? 1 : 0);
        cbm_free_result(parsed);
    }
    PASS();
}

TEST(sqlite_from_index_selection_preserves_calls_and_errors) {
    static const char setup[] = "CREATE TABLE items (id INTEGER PRIMARY KEY, value TEXT);\n"
                                "CREATE INDEX items_value ON items(value);\n";
    static const char query[] = "SELECT length(a.value) FROM main.items AS a "
                                "INDEXED /* index choice */ BY items_value WHERE a.id = 1;\n"
                                "SELECT a.value FROM items a NOT INDEXED "
                                "JOIN items AS b INDEXED BY items_value ON a.id = b.id;\n";
    static const char *invalid[] = {
        "SELECT value FROM items INDEXED BY;",
        "SELECT * FROM (SELECT * FROM items) AS a NOT INDEXED;",
        ("CREATE TRIGGER tr AFTER INSERT ON items BEGIN "
         "UPDATE items INDEXED BY items_value SET value = 'x'; END;"),
        "CREATE TRIGGER tr AFTER INSERT ON items BEGIN DELETE FROM items NOT INDEXED; END;",
    };

    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, setup, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, query, NULL, NULL, NULL), SQLITE_OK);

    CBMFileResult *parsed = do_extract(query, CBM_LANG_SQL, "index-selection.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_EQ(parsed->error_region_count, 0);
    ASSERT_EQ(parsed->calls.count, 1);
    const CBMCall *call = &parsed->calls.items[0];
    ASSERT_STR_EQ(call->callee_name, "length");
    uint32_t call_start = (uint32_t)(strstr(query, "length(a.value)") - query);
    ASSERT_EQ(call->site_start_byte, call_start);
    ASSERT_EQ(call->site_end_byte, call_start + strlen("length(a.value)"));
    cbm_free_result(parsed);

    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        ASSERT_EQ(sqlite3_exec(db, invalid[i], NULL, NULL, NULL), SQLITE_ERROR);
        parsed = do_extract(invalid[i], CBM_LANG_SQL, "invalid-index-selection.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_TRUE(parsed->parse_incomplete);
        ASSERT_TRUE(parsed->error_region_count > 0);
        cbm_free_result(parsed);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_single_quoted_index_hints_preserve_table_and_call_sites) {
    static const char setup[] =
        "CREATE TABLE [items](id INTEGER PRIMARY KEY, value TEXT);"
        "CREATE INDEX \"i'x\" ON [items](value);";
    static const char valid[] =
        "CREATE VIEW item_view AS SELECT length(value) FROM [items] INDEXED BY 'i''x';\n"
        "UPDATE [items] AS i INDEXED BY 'i''x' SET value='any' WHERE i.id=1;\n"
        "DELETE FROM [items] INDEXED BY 'i''x' WHERE id=1;\n"
        "CREATE TRIGGER item_trigger AFTER INSERT ON [items] BEGIN "
        "SELECT value FROM [items] INDEXED BY 'i''x'; END;\n"
        "SELECT * FROM item_view;\n";
    static const char *const invalid[] = {
        "SELECT * FROM [items] INDEXED BY main.'i''x';",
        "SELECT * FROM [items] INDEXED BY X'69';",
        "UPDATE [items] INDEXED BY 'i''x' 'alias' SET value='any';",
        "CREATE TRIGGER tr AFTER INSERT ON [items] BEGIN UPDATE [items] INDEXED BY 'i''x' SET value='any'; END;",
        "CREATE TRIGGER tr AFTER INSERT ON [items] BEGIN DELETE FROM [items] INDEXED BY 'i''x'; END;",
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, setup, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, valid, NULL, NULL, NULL), SQLITE_OK);

    char source[sizeof(setup) + sizeof(valid)];
    snprintf(source, sizeof(source), "%s%s", setup, valid);
    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "quoted-index.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_EQ(parsed->calls.count, 1);
    const CBMCall *call = &parsed->calls.items[0];
    ASSERT_STR_EQ(call->callee_name, "length");
    ASSERT_EQ(call->site_start_byte, (uint32_t)(strstr(source, "length(value)") - source));
    uint32_t table_start = (uint32_t)(strstr(source, "[items] INDEXED") - source);
    int view_table_sites = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        if (usage->site_start_byte >= strlen(setup))
            ASSERT_FALSE(strcmp(usage->ref_name, "'i''x'") == 0);
        if (usage->kind == CBM_USAGE_SQL_TABLE_TARGET && usage->site_start_byte == table_start) {
            ASSERT_STR_EQ(usage->ref_name, "covproj.quoted-index.[items]");
            ASSERT_EQ(usage->site_end_byte, table_start + strlen("[items]"));
            view_table_sites++;
        }
    }
    ASSERT_EQ(view_table_sites, 1);
    cbm_free_result(parsed);

    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        ASSERT_EQ(sqlite3_exec(db, invalid[i], NULL, NULL, NULL), SQLITE_ERROR);
        parsed = do_extract(invalid[i], CBM_LANG_SQL, "invalid-quoted-index.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_TRUE(parsed->parse_incomplete && parsed->error_region_count > 0);
        cbm_free_result(parsed);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_parenthesized_relations_preserve_view_lineage) {
    static const char source[] =
        "CREATE TABLE [items] (id INTEGER PRIMARY KEY, value TEXT);\n"
        "CREATE INDEX items_value ON [items](value);\n"
        "CREATE TABLE extra (id INTEGER PRIMARY KEY);\n"
        "CREATE VIEW grouped AS SELECT length(a.value) FROM "
        "([main].[items] INDEXED BY items_value) AS [a] JOIN (extra) ON a.id = extra.id;\n"
        "SELECT * FROM grouped;\n"
        "SELECT * FROM ((SELECT id, value FROM items) sub JOIN extra USING (id));\n";
    static const char *const invalid[] = {
        "SELECT * FROM (items) INDEXED BY items_value;",
        "SELECT * FROM (1);",
        "UPDATE (items) SET value = 'x';",
        "DELETE FROM (items);",
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "relation-groups.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "grouped"));
    ASSERT_EQ(parsed->calls.count, 1);
    const CBMCall *call = &parsed->calls.items[0];
    uint32_t call_start = (uint32_t)(strstr(source, "length(a.value)") - source);
    ASSERT_STR_EQ(call->callee_name, "length");
    ASSERT_EQ(call->site_start_byte, call_start);
    ASSERT_EQ(call->site_end_byte, call_start + strlen("length(a.value)"));

    uint32_t table_start = (uint32_t)(strstr(source, "[main].[items]") - source) + strlen("[main].");
    uint32_t alias_start = (uint32_t)(strstr(source, "[a]") - source);
    int table_uses = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        ASSERT_TRUE(usage->site_start_byte != alias_start);
        if (usage->site_start_byte == table_start && usage->kind == CBM_USAGE_SQL_TABLE_TARGET) {
            ASSERT_STR_EQ(usage->ref_name, "covproj.relation-groups.[items]");
            ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.relation-groups.grouped");
            ASSERT_EQ(usage->site_end_byte, table_start + strlen("[items]"));
            table_uses++;
        }
    }
    ASSERT_EQ(table_uses, 1);
    cbm_free_result(parsed);

    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        ASSERT_EQ(sqlite3_exec(db, invalid[i], NULL, NULL, NULL), SQLITE_ERROR);
        parsed = do_extract(invalid[i], CBM_LANG_SQL, "invalid-relation-group.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_TRUE(parsed->parse_incomplete);
        ASSERT_TRUE(parsed->error_region_count > 0);
        cbm_free_result(parsed);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_joins_without_explicit_constraints) {
    static const char source[] =
        "CREATE TABLE [items] (id INTEGER PRIMARY KEY, value TEXT);\n"
        "CREATE TABLE extra (id INTEGER PRIMARY KEY);\n"
        "CREATE VIEW joined AS SELECT length(items.value) FROM [items] NATURAL JOIN extra;\n"
        "SELECT * FROM items JOIN (extra);\n"
        "INSERT INTO items SELECT items.id, value FROM items INNER JOIN extra "
        "WHERE true ON CONFLICT(id) DO NOTHING;\n";
    static const char *const invalid[] = {
        "SELECT * FROM items JOIN extra ON;",
        "SELECT * FROM items NATURAL JOIN;",
        ("INSERT INTO items SELECT items.id, value FROM items INNER JOIN extra "
         "ON CONFLICT(id) DO NOTHING;"),
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "join-without-constraint.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "joined"));
    ASSERT_EQ(parsed->calls.count, 1);
    const CBMCall *call = &parsed->calls.items[0];
    ASSERT_STR_EQ(call->callee_name, "length");
    uint32_t call_start = (uint32_t)(strstr(source, "length(items.value)") - source);
    ASSERT_EQ(call->site_start_byte, call_start);
    ASSERT_EQ(call->site_end_byte, call_start + strlen("length(items.value)"));

    uint32_t table_start = (uint32_t)(strstr(source, "[items] NATURAL") - source);
    int usages = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        if (usage->kind == CBM_USAGE_SQL_TABLE_TARGET && usage->site_start_byte == table_start) {
            ASSERT_STR_EQ(usage->ref_name, "covproj.join-without-constraint.[items]");
            ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.join-without-constraint.joined");
            ASSERT_EQ(usage->site_end_byte, table_start + strlen("[items]"));
            usages++;
        }
    }
    ASSERT_EQ(usages, 1);
    cbm_free_result(parsed);

    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        ASSERT_EQ(sqlite3_exec(db, invalid[i], NULL, NULL, NULL), SQLITE_ERROR);
        parsed = do_extract(invalid[i], CBM_LANG_SQL, "invalid-join-without-constraint.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_TRUE(parsed->parse_incomplete);
        ASSERT_TRUE(parsed->error_region_count > 0);
        cbm_free_result(parsed);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_outer_join_index_selection_preserves_view_sites) {
    static const char source[] =
        "CREATE TABLE [items] (id INTEGER PRIMARY KEY, value TEXT);\n"
        "CREATE INDEX items_value ON [items](value);\n"
        "CREATE TABLE extra (id INTEGER PRIMARY KEY);\n"
        "CREATE VIEW joined AS SELECT length(i.value) FROM extra FULL OUTER JOIN "
        "[main].[items] AS i INDEXED BY items_value;\n"
        "SELECT * FROM extra NATURAL CROSS JOIN [items];\n"
        "SELECT * FROM extra RIGHT JOIN [items] NOT INDEXED WHERE extra.id = items.id;\n";
    static const char malformed[] =
        "INSERT OR IGNORE INTO items SELECT [items].id, value FROM extra LEFT JOIN "
        "[items] NOT INDEXED ON CONFLICT(id) DO NOTHING;";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, malformed, NULL, NULL, NULL), SQLITE_ERROR);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "outer-join-index-selection.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "joined"));
    ASSERT_EQ(parsed->calls.count, 1);
    const CBMCall *call = &parsed->calls.items[0];
    uint32_t call_start = (uint32_t)(strstr(source, "length(i.value)") - source);
    ASSERT_STR_EQ(call->callee_name, "length");
    ASSERT_EQ(call->site_start_byte, call_start);
    ASSERT_EQ(call->site_end_byte, call_start + strlen("length(i.value)"));
    uint32_t table_start = (uint32_t)(strstr(source, "[items] AS i") - source);
    uint32_t hint_start = (uint32_t)(strstr(source, "INDEXED BY items_value") - source);
    int uses = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_TABLE_TARGET)
            continue;
        ASSERT_FALSE(usage->site_start_byte >= hint_start &&
                     usage->site_start_byte < hint_start + strlen("INDEXED BY items_value"));
        if (usage->site_start_byte == table_start) {
            ASSERT_STR_EQ(usage->ref_name, "covproj.outer-join-index-selection.[items]");
            ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.outer-join-index-selection.joined");
            ASSERT_EQ(usage->site_end_byte, table_start + strlen("[items]"));
            uses++;
        }
    }
    ASSERT_EQ(uses, 1);
    cbm_free_result(parsed);

    parsed = do_extract(malformed, CBM_LANG_SQL, "invalid-outer-join-upsert.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_TRUE(parsed->parse_incomplete);
    ASSERT_TRUE(parsed->error_region_count > 0);
    cbm_free_result(parsed);
    PASS();
}

TEST(sqlite_unhinted_outer_joins_preserve_view_sites_and_upsert_diagnostics) {
    static const char source[] =
        "CREATE TABLE [items](id INTEGER PRIMARY KEY);\n"
        "CREATE TABLE extra(id INTEGER);\n"
        "CREATE TABLE more(id INTEGER);\n"
        "CREATE VIEW joined AS SELECT length(i.id) FROM extra LEFT JOIN [items] AS i "
        "INNER JOIN more ON i.id = more.id;\n"
        "SELECT * FROM items RIGHT OUTER JOIN extra;\n"
        "SELECT * FROM items FULL JOIN extra;\n"
        "INSERT INTO items SELECT items.id FROM items LEFT JOIN extra "
        "WHERE true ON CONFLICT(id) DO NOTHING;\n";
    static const struct {
        const char *sql;
        bool valid_sqlite, indexed;
    } controls[] = {
        {"INSERT INTO items SELECT items.id FROM items LEFT JOIN extra "
         "ON CONFLICT(id) DO NOTHING;", false, false},
        {"PRAGMA foreign_keys=ON;\n"
         "INSERT OR IGNORE INTO items SELECT items.id FROM items RIGHT JOIN extra\n"
         "/* sqlite */ ON CONFLICT(id) DO NOTHING;", false, false},
        {"INSERT INTO items SELECT items.id FROM items LEFT JOIN extra "
         "NOT INDEXED ON CONFLICT(id) DO NOTHING;", false, false},
        {"INSERT INTO items SELECT items.id FROM items LEFT JOIN extra "
         "ON items.id=extra.id ON CONFLICT(id) DO NOTHING;", true, true},
        {"INSERT INTO items SELECT id FROM items FULL JOIN extra USING(id) "
         "ON CONFLICT(id) DO NOTHING;", true, true},
        {"INSERT INTO items SELECT items.id FROM items CROSS JOIN extra "
         "ON CONFLICT(id) DO NOTHING;", false, true},
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "outer-join-unhinted.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "joined"));
    ASSERT_EQ(parsed->calls.count, 1);
    uint32_t call_start = (uint32_t)(strstr(source, "length(i.id)") - source);
    ASSERT_EQ(parsed->calls.items[0].site_start_byte, call_start);
    ASSERT_EQ(parsed->calls.items[0].site_end_byte, call_start + strlen("length(i.id)"));
    uint32_t table_start = (uint32_t)(strstr(source, "[items] AS i") - source);
    int uses = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        if (usage->kind == CBM_USAGE_SQL_TABLE_TARGET && usage->site_start_byte == table_start) {
            ASSERT_STR_EQ(usage->ref_name, "covproj.outer-join-unhinted.[items]");
            ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.outer-join-unhinted.joined");
            ASSERT_EQ(usage->site_end_byte, table_start + strlen("[items]"));
            uses++;
        }
    }
    ASSERT_EQ(uses, 1);
    cbm_free_result(parsed);
    for (size_t i = 0; i < sizeof(controls) / sizeof(controls[0]); i++) {
        ASSERT_EQ(sqlite3_exec(db, controls[i].sql, NULL, NULL, NULL),
                  controls[i].valid_sqlite ? SQLITE_OK : SQLITE_ERROR);
        parsed = do_extract(controls[i].sql, CBM_LANG_SQL, "outer-join-upsert.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_EQ(parsed->parse_incomplete, !controls[i].indexed);
        cbm_free_result(parsed);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_insert_select_reports_ambiguous_upsert_with_dialect_evidence) {
    static const char setup[] =
        "CREATE TABLE items(id INTEGER PRIMARY KEY); CREATE TABLE extra(id INTEGER);";
    static const struct {
        const char *statement;
        bool sqlite_valid, indexed;
    } cases[] = {
        {"INSERT OR IGNORE INTO items SELECT items.id FROM items", false, false},
        {"INSERT OR REPLACE INTO items SELECT items.id FROM items, extra", false, false},
        {"INSERT OR FAIL INTO items SELECT items.id FROM items NATURAL JOIN extra", false, false},
        {"PRAGMA foreign_keys=ON; INSERT INTO items SELECT items.id FROM items CROSS JOIN extra",
         false, false},
        {"INSERT OR ABORT INTO items SELECT items.id FROM items CROSS JOIN extra NOT INDEXED",
         false, false},
        {"INSERT OR IGNORE INTO items SELECT items.id FROM (items CROSS JOIN extra)", false, false},
        {"INSERT OR IGNORE INTO items WITH src AS (SELECT id FROM extra) "
         "SELECT src.id FROM src UNION ALL SELECT items.id FROM items CROSS JOIN src",
         false, false},
        {"INSERT OR IGNORE INTO items SELECT items.id FROM items CROSS JOIN extra /* ON */ WHERE true",
         true, true},
        {"INSERT OR IGNORE INTO items SELECT items.id FROM items CROSS JOIN extra ON items.id=extra.id",
         true, true},
        {"INSERT OR IGNORE INTO items SELECT id FROM items CROSS JOIN extra USING(id)", true, true},
        {"INSERT OR IGNORE INTO items SELECT 1", true, true},
        {"INSERT INTO items SELECT items.id FROM items CROSS JOIN extra", false, true},
        {"INSERT INTO items SELECT items.id FROM items", false, true},
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, setup, NULL, NULL, NULL), SQLITE_OK);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char sql[512];
        int len = snprintf(sql, sizeof(sql), "%s\n/* conflict */ ON CONFLICT(id) DO NOTHING;",
                           cases[i].statement);
        ASSERT_TRUE(len > 0 && (size_t)len < sizeof(sql));
        ASSERT_EQ(sqlite3_exec(db, sql, NULL, NULL, NULL),
                  cases[i].sqlite_valid ? SQLITE_OK : SQLITE_ERROR);
        CBMFileResult *parsed = do_extract(sql, CBM_LANG_SQL, "insert-select-upsert.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_EQ(parsed->parse_incomplete, !cases[i].indexed);
        cbm_free_result(parsed);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_cross_join_constraints_preserve_upsert_and_view_sites) {
    static const char source[] =
        "CREATE TABLE [items] (id INTEGER PRIMARY KEY, value TEXT);\n"
        "CREATE TABLE extra (id INTEGER PRIMARY KEY, note TEXT);\n"
        "CREATE VIEW crossed AS SELECT i.id FROM extra CROSS JOIN [main].[items] AS i "
        "ON i.id = length(extra.note);\n"
        "INSERT INTO items SELECT extra.id, note FROM extra CROSS JOIN items "
        "USING (id) ON CONFLICT(id) DO NOTHING;\n";
    static const char shared_upsert[] =
        "INSERT INTO items SELECT extra.id, note FROM extra CROSS JOIN items "
        "ON CONFLICT(id) DO NOTHING;";
    static const char malformed[] =
        "SELECT * FROM extra CROSS JOIN items USING (id) ON items.id = extra.id;";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, shared_upsert, NULL, NULL, NULL), SQLITE_ERROR);
    ASSERT_EQ(sqlite3_exec(db, malformed, NULL, NULL, NULL), SQLITE_ERROR);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "cross-join-constraints.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "crossed"));
    ASSERT_EQ(parsed->calls.count, 1);
    const CBMCall *call = &parsed->calls.items[0];
    uint32_t call_start = (uint32_t)(strstr(source, "length(extra.note)") - source);
    ASSERT_STR_EQ(call->callee_name, "length");
    ASSERT_EQ(call->site_start_byte, call_start);
    ASSERT_EQ(call->site_end_byte, call_start + strlen("length(extra.note)"));
    uint32_t table_start = (uint32_t)(strstr(source, "[items] AS i") - source);
    int uses = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        if (usage->kind == CBM_USAGE_SQL_TABLE_TARGET && usage->site_start_byte == table_start) {
            ASSERT_STR_EQ(usage->ref_name, "covproj.cross-join-constraints.[items]");
            ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.cross-join-constraints.crossed");
            ASSERT_EQ(usage->site_end_byte, table_start + strlen("[items]"));
            uses++;
        }
    }
    ASSERT_EQ(uses, 1);
    cbm_free_result(parsed);

    parsed = do_extract(shared_upsert, CBM_LANG_SQL, "postgres-cross-join-upsert.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    cbm_free_result(parsed);

    parsed = do_extract(malformed, CBM_LANG_SQL, "invalid-cross-join-constraints.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_TRUE(parsed->parse_incomplete && parsed->error_region_count > 0);
    cbm_free_result(parsed);
    PASS();
}

TEST(sqlite_single_quoted_projection_aliases_keep_expression_sites) {
    static const char source[] =
        "CREATE TABLE [items] (id INTEGER); INSERT INTO [items] VALUES(3);\n"
        "CREATE VIEW quoted AS SELECT abs(id) AS 'x''y', -7 'number', "
        "(id) 'grouped', true 'bool' FROM [items];";
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT * FROM quoted", -1, &stmt, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_STR_EQ(sqlite3_column_name(stmt, 0), "x'y");
    ASSERT_STR_EQ(sqlite3_column_name(stmt, 1), "number");
    ASSERT_STR_EQ(sqlite3_column_name(stmt, 2), "grouped");
    ASSERT_STR_EQ(sqlite3_column_name(stmt, 3), "bool");
    ASSERT_EQ(sqlite3_column_int(stmt, 0), 3);
    ASSERT_EQ(sqlite3_column_int(stmt, 1), -7);
    ASSERT_EQ(sqlite3_column_int(stmt, 2), 3);
    ASSERT_EQ(sqlite3_column_int(stmt, 3), 1);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "projection-alias.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "quoted"));
    ASSERT_EQ(parsed->calls.count, 1);
    ASSERT_STR_EQ(parsed->calls.items[0].callee_name, "abs");
    uint32_t start = (uint32_t)(strstr(source, "abs(id)") - source);
    ASSERT_EQ(parsed->calls.items[0].site_start_byte, start);
    ASSERT_EQ(parsed->calls.items[0].site_end_byte, start + sizeof("abs(id)") - 1);
    cbm_free_result(parsed);

    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    start = (uint32_t)(strstr(source, "'x''y'") - source);
    ASSERT_TRUE(sqlite_corpus_span(root, "identifier", start, start + sizeof("'x''y'") - 1));
    start = (uint32_t)(strstr(source, "-7") - source);
    ASSERT_TRUE(sqlite_corpus_span(root, "literal", start, start + sizeof("-7") - 1));
    ts_tree_delete(tree);
    ts_parser_delete(parser);

    static const char *const malformed[] = {
        "SELECT * AS 'x' FROM items;",
        "SELECT items.* 'x' FROM items;",
        "SELECT abs(id AS 'x') FROM items;",
        "SELECT 1 AS 'x' 'y';",
    };
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); i++) {
        parsed = do_extract(malformed[i], CBM_LANG_SQL, "invalid-projection-alias.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_TRUE(parsed->parse_incomplete || parsed->has_error);
        cbm_free_result(parsed);
    }
    PASS();
}

TEST(sqlite_single_quoted_relation_aliases_preserve_view_sites) {
    static const char source[] =
        "CREATE TABLE [items] (id INTEGER PRIMARY KEY, value TEXT);\n"
        "CREATE INDEX items_value ON [items](value);\n"
        "CREATE VIEW quoted AS SELECT length(\"a'b\".value) FROM "
        "([items] 'inner' INDEXED BY items_value) AS 'a''b';\n"
        "SELECT * FROM quoted;\n";
    static const char malformed[] = "SELECT * FROM items AS 'a' 'b' INDEXED BY items_value;";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, malformed, NULL, NULL, NULL), SQLITE_ERROR);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "string-alias.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "quoted"));
    ASSERT_EQ(parsed->calls.count, 1);
    ASSERT_STR_EQ(parsed->calls.items[0].callee_name, "length");

    uint32_t table_start = (uint32_t)(strstr(source, "[items] 'inner'") - source);
    uint32_t inner_alias_start = (uint32_t)(strstr(source, "'inner'") - source);
    uint32_t outer_alias_start = (uint32_t)(strstr(source, "'a''b'") - source);
    int view_table_uses = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_TABLE_TARGET)
            continue;
        ASSERT_TRUE(usage->site_start_byte != inner_alias_start);
        ASSERT_TRUE(usage->site_start_byte != outer_alias_start);
        if (usage->site_start_byte == table_start) {
            ASSERT_STR_EQ(usage->ref_name, "covproj.string-alias.[items]");
            ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.string-alias.quoted");
            ASSERT_EQ(usage->site_end_byte, table_start + strlen("[items]"));
            view_table_uses++;
        }
    }
    ASSERT_EQ(view_table_uses, 1);
    cbm_free_result(parsed);

    parsed = do_extract(malformed, CBM_LANG_SQL, "invalid-string-alias.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_TRUE(parsed->parse_incomplete);
    cbm_free_result(parsed);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_single_quoted_table_relations_preserve_local_view_sites) {
    static const char source[] =
        "CREATE TABLE items (id INTEGER);\n"
        "CREATE TABLE 'a''B' (id INTEGER);\n"
        "CREATE VIEW grouped AS SELECT a.id FROM (items 'inside') 'a';\n"
        "CREATE VIEW quoted AS SELECT q.id FROM 'ITEMS' 'q';\n"
        "CREATE VIEW escaped AS SELECT * FROM 'a''b';\n"
        "CREATE VIEW qualified AS WITH items AS (SELECT 1 AS id)"
        " SELECT id FROM 'MAIN'.'items';\n"
        "CREATE VIEW shadowed AS WITH items AS (SELECT 1 AS id)"
        " SELECT id FROM 'ITEMS';\n"
        "SELECT * FROM grouped; SELECT * FROM quoted; SELECT * FROM escaped;"
        " SELECT * FROM qualified; SELECT * FROM shadowed;";
    static const char restricted[] =
        "CREATE TABLE 'items' (id INTEGER);"
        " CREATE VIEW attached AS SELECT * FROM aux.'items';"
        " CREATE TABLE Items (id INTEGER);"
        " CREATE VIEW ambiguous AS SELECT * FROM 'items';";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "string-relation.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    unsigned found = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        const char *owner = usage->enclosing_func_qn;
        if (usage->kind != CBM_USAGE_SQL_TABLE_TARGET) {
            ASSERT_FALSE(owner && strcmp(owner, "covproj.string-relation.shadowed") == 0);
            continue;
        }
        const char *site = NULL, *target = "covproj.string-relation.items";
        if (strcmp(owner, "covproj.string-relation.quoted") == 0)
            site = "'ITEMS'";
        else if (strcmp(owner, "covproj.string-relation.qualified") == 0)
            site = "'items'";
        else if (strcmp(owner, "covproj.string-relation.escaped") == 0) {
            site = "'a''b'";
            target = "covproj.string-relation.'a''B'";
        }
        ASSERT_NOT_NULL(site);
        ASSERT_STR_EQ(usage->ref_name, target);
        ASSERT_EQ(usage->site_end_byte - usage->site_start_byte, strlen(site));
        ASSERT_EQ(memcmp(source + usage->site_start_byte, site, strlen(site)), 0);
        found++;
    }
    ASSERT_EQ(found, 3);
    cbm_free_result(parsed);

    parsed = do_extract(restricted, CBM_LANG_SQL, "restricted-string-relation.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_EQ(parsed->usages.count, 2);
    ASSERT_STR_EQ(parsed->usages.items[0].ref_name, "attached");
    ASSERT_STR_EQ(parsed->usages.items[1].ref_name, "ambiguous");
    cbm_free_result(parsed);
    PASS();
}

TEST(sqlite_qualified_single_quoted_create_preserves_main_view_sites) {
    static const char source[] =
        "CREATE TABLE [main].'P''ARENT' (id INTEGER);\n"
        "CREATE TABLE 'main'.items (id INTEGER);\n"
        "CREATE TABLE aux.'p''arent' (id INTEGER);\n"
        "CREATE TEMP TABLE 'temp'.'items' (id INTEGER);\n"
        "CREATE VIEW 'MAIN'.'chosen' AS SELECT * FROM main.'p''arent';\n"
        "CREATE VIEW main.'ordinary' AS SELECT * FROM items;\n"
        "CREATE VIEW 'main'.'shadowed' AS WITH ITEMS AS (SELECT 1) SELECT * FROM items;\n"
        "CREATE VIEW aux.'attached' AS SELECT * FROM items;\n"
        "CREATE TEMP VIEW 'temp'.'temporary' AS SELECT * FROM main.items;\n"
        "CREATE TABLE aux.'copy' AS SELECT * FROM main.items;\n"
        "CREATE VIEW 'literal' AS SELECT 'items', X'78';\n";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "ATTACH ':memory:' AS aux;", NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "SELECT * FROM main.chosen; SELECT * FROM main.ordinary;", NULL,
                           NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "qualified-string-ddl.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    int tables = 0, views = 0, targets = 0;
    for (int i = 0; i < result->defs.count; i++) {
        const char *label = result->defs.items[i].label;
        tables += strcmp(label, "Table") == 0;
        views += strcmp(label, "View") == 0;
    }
    ASSERT_EQ(tables, 5);
    ASSERT_EQ(views, 6);
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_TABLE_TARGET)
            continue;
        bool chosen = strcmp(usage->enclosing_func_qn, "covproj.qualified-string-ddl.'chosen'") == 0;
        if (!chosen)
            ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.qualified-string-ddl.'ordinary'");
        const char *site = chosen ? "'p''arent'" : "items";
        const char *target = chosen ? "covproj.qualified-string-ddl.'P''ARENT'"
                                    : "covproj.qualified-string-ddl.items";
        ASSERT_STR_EQ(usage->ref_name, target);
        ASSERT_EQ(usage->site_end_byte - usage->site_start_byte, strlen(site));
        ASSERT_EQ(memcmp(source + usage->site_start_byte, site, strlen(site)), 0);
        targets++;
    }
    ASSERT_EQ(targets, 2);
    cbm_free_result(result);

    result = do_extract("CREATE TABLE main.'dup' (id); CREATE TABLE aux.'dup' (id);"
                        "CREATE VIEW main.'v' AS SELECT * FROM main.'dup';",
                        CBM_LANG_SQL, "ambiguous-string-ddl.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    for (int i = 0; i < result->usages.count; i++)
        ASSERT_TRUE(result->usages.items[i].kind != CBM_USAGE_SQL_TABLE_TARGET);
    cbm_free_result(result);
    PASS();
}

TEST(sqlite_single_quoted_field_tail_preserves_trigger_column_spans) {
    static const char source[] =
        "CREATE TABLE t(\"i'd\" INTEGER); CREATE TABLE audit(value);\n"
        "CREATE TABLE 'i''d'(decoy);\n"
        "CREATE TRIGGER tr AFTER UPDATE ON t WHEN NEW.'i''d' > 0 BEGIN\n"
        "  INSERT INTO audit VALUES (OLD.'I''D');\n"
        "  INSERT INTO audit SELECT OLD.'i''d' FROM t AS OLD;\n"
        "END;\n"
        "INSERT INTO t VALUES (1); UPDATE t SET \"i'd\"=2;\n"
        "SELECT main.t.'i''d', t /* comment */ . 'I''D' FROM t;\n";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    sqlite3_stmt *stmt = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT value FROM audit ORDER BY value;", -1, &stmt, NULL),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(stmt, 0), 1);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(stmt, 0), 2);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "quoted-field.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    uint32_t when = (uint32_t)(strstr(source, "NEW.'i''d'") - source);
    uint32_t body = (uint32_t)(strstr(source, "OLD.'I''D'") - source);
    int when_refs = 0, body_refs = 0;
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_TRIGGER_COLUMN) {
            ASSERT_FALSE(usage->site_start_byte == when + sizeof("NEW.") - 1);
            ASSERT_FALSE(usage->site_start_byte == body + sizeof("OLD.") - 1);
            continue;
        }
        ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.quoted-field.main.tr");
        ASSERT_STR_EQ(usage->ref_name, "covproj.quoted-field.t.\"i'd\"");
        ASSERT_TRUE(usage->site_start_byte == when || usage->site_start_byte == body);
        ASSERT_EQ(usage->site_end_byte, usage->site_start_byte + sizeof("NEW.'i''d'") - 1);
        when_refs += usage->site_start_byte == when;
        body_refs += usage->site_start_byte == body;
    }
    ASSERT_EQ(when_refs, 1);
    ASSERT_EQ(body_refs, 1);
    cbm_free_result(result);
    PASS();
}

TEST(sqlite_single_quoted_qualifiers_preserve_trigger_column_spans) {
    static const char source[] =
        "CREATE TABLE t(id INTEGER, \"i'd\" INTEGER); CREATE TABLE audit(value);\n"
        "CREATE TABLE id(decoy); CREATE TABLE 'i''d'(decoy);\n"
        "CREATE TRIGGER tr AFTER UPDATE ON t WHEN 'NeW' /* gap */ . id > 0 BEGIN\n"
        "  INSERT INTO audit VALUES ('OLD'.'I''D');\n"
        "  INSERT INTO audit SELECT 'old'.id FROM t AS 'old';\n"
        "END;\n"
        "INSERT INTO t VALUES (13, 11); UPDATE t SET id=41, \"i'd\"=24;\n"
        "SELECT 'main'.t.id, main.'t'.id, 'MAIN'.'T'.'ID', 't'.* FROM t;\n";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    sqlite3_stmt *stmt = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT value FROM audit ORDER BY value;", -1, &stmt, NULL),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(stmt, 0), 11);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(stmt, 0), 41);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "quoted-qualifier.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    static const char *const expressions[] = {
        "'NeW' /* gap */ . id", "'OLD'.'I''D'", "'old'.id", "'main'.t.id", "main.'t'.id",
        "'MAIN'.'T'.'ID'", "'t'.*",
    };
    uint32_t starts[sizeof(expressions) / sizeof(expressions[0])];
    for (size_t i = 0; i < sizeof(starts) / sizeof(starts[0]); i++)
        starts[i] = (uint32_t)(strstr(source, expressions[i]) - source);
    int when_refs = 0, body_refs = 0;
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_TRIGGER_COLUMN) {
            for (size_t j = 0; j < sizeof(starts) / sizeof(starts[0]); j++) {
                ASSERT_FALSE(usage->site_start_byte >= starts[j] &&
                             usage->site_start_byte < starts[j] + strlen(expressions[j]));
            }
            continue;
        }
        ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.quoted-qualifier.main.tr");
        if (usage->site_start_byte == starts[0]) {
            ASSERT_STR_EQ(usage->ref_name, "covproj.quoted-qualifier.t.id");
            ASSERT_EQ(usage->site_end_byte, starts[0] + strlen(expressions[0]));
            when_refs++;
        } else {
            ASSERT_EQ(usage->site_start_byte, starts[1]);
            ASSERT_STR_EQ(usage->ref_name, "covproj.quoted-qualifier.t.\"i'd\"");
            ASSERT_EQ(usage->site_end_byte, starts[1] + strlen(expressions[1]));
            body_refs++;
        }
    }
    ASSERT_EQ(when_refs, 1);
    ASSERT_EQ(body_refs, 1);
    cbm_free_result(result);
    PASS();
}

TEST(sqlite_bracket_qualifiers_preserve_trigger_column_spans) {
    static const char source[] =
        "CREATE TABLE t(id INTEGER, \"i'd\" INTEGER); CREATE TABLE audit(value);\n"
        "CREATE TABLE id(decoy); CREATE TABLE 'i''d'(decoy);\n"
        "CREATE TRIGGER tr AFTER UPDATE ON t WHEN [NeW] /* gap */ . id > 0 BEGIN\n"
        "  INSERT INTO audit VALUES ([OLD].'I''D');\n"
        "  INSERT INTO audit SELECT [old].id FROM t AS [old];\n"
        "END;\n"
        "INSERT INTO t VALUES (13, 11); UPDATE t SET id=41, \"i'd\"=24;\n"
        "SELECT [t].id, [t].'i''d', [main].'t'.id, [main].[t].[id], [t].* FROM t;\n";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *result = do_extract(source, CBM_LANG_SQL, "bracket-qualifier.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->has_error || result->parse_incomplete);
    static const char *const expressions[] = {
        "[NeW] /* gap */ . id", "[OLD].'I''D'", "[old].id", "[t].id", "[t].'i''d'",
        "[main].'t'.id", "[main].[t].[id]", "[t].*",
    };
    uint32_t starts[sizeof(expressions) / sizeof(expressions[0])];
    for (size_t i = 0; i < sizeof(starts) / sizeof(starts[0]); i++)
        starts[i] = (uint32_t)(strstr(source, expressions[i]) - source);
    int when_refs = 0, body_refs = 0;
    for (int i = 0; i < result->usages.count; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_TRIGGER_COLUMN) {
            for (size_t j = 0; j < sizeof(starts) / sizeof(starts[0]); j++) {
                ASSERT_FALSE(usage->site_start_byte >= starts[j] &&
                             usage->site_start_byte < starts[j] + strlen(expressions[j]));
            }
            continue;
        }
        ASSERT_STR_EQ(usage->enclosing_func_qn, "covproj.bracket-qualifier.main.tr");
        if (usage->site_start_byte == starts[0]) {
            ASSERT_STR_EQ(usage->ref_name, "covproj.bracket-qualifier.t.id");
            ASSERT_EQ(usage->site_end_byte, starts[0] + strlen(expressions[0]));
            when_refs++;
        } else {
            ASSERT_EQ(usage->site_start_byte, starts[1]);
            ASSERT_STR_EQ(usage->ref_name, "covproj.bracket-qualifier.t.\"i'd\"");
            ASSERT_EQ(usage->site_end_byte, starts[1] + strlen(expressions[1]));
            body_refs++;
        }
    }
    ASSERT_EQ(when_refs, 1);
    ASSERT_EQ(body_refs, 1);
    cbm_free_result(result);
    PASS();
}

#define SQL_OPEN_15 "[[[[[[[[[[[[[[["
#define SQL_OPEN_16 SQL_OPEN_15 "["
#define SQL_OPEN_64 SQL_OPEN_16 SQL_OPEN_16 SQL_OPEN_16 SQL_OPEN_16
#define SQL_SHORT_BRACKET "[short" SQL_OPEN_15 "end]"
#define SQL_LONG_BRACKET "[col" SQL_OPEN_16 "\xe5\x90\x8d\n.tail]"
#define SQL_WIDE_BRACKET "[wide" SQL_OPEN_64 "end]"

TEST(sqlite_long_bracket_qualifiers_keep_original_spans) {
    static const struct {
        const char *sql, *expression, *qualifier, *kind;
        int value;
    } cases[] = {
        {"SELECT " SQL_SHORT_BRACKET ".[x] FROM t AS " SQL_SHORT_BRACKET ";",
         SQL_SHORT_BRACKET ".[x]", SQL_SHORT_BRACKET, "field", 42},
        {"SELECT " SQL_LONG_BRACKET " /* gap */ . -- next\n [x] FROM t AS " SQL_LONG_BRACKET,
         SQL_LONG_BRACKET " /* gap */ . -- next\n [x]", SQL_LONG_BRACKET, "field", 42},
        {"SELECT " SQL_WIDE_BRACKET ".* FROM " SQL_LONG_BRACKET " AS " SQL_WIDE_BRACKET ";",
         SQL_WIDE_BRACKET ".*", SQL_WIDE_BRACKET, "all_fields", 73},
        {"SELECT main." SQL_LONG_BRACKET ".[x] FROM " SQL_LONG_BRACKET ";",
         "main." SQL_LONG_BRACKET ".[x]", SQL_LONG_BRACKET, "field", 73},
        {"SELECT " SQL_WIDE_BRACKET "." SQL_LONG_BRACKET " FROM t AS " SQL_WIDE_BRACKET ";",
         SQL_WIDE_BRACKET "." SQL_LONG_BRACKET, SQL_WIDE_BRACKET, "field", 81},
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE t(x," SQL_LONG_BRACKET ");"
                              "INSERT INTO t VALUES(42,81);"
                              "CREATE TABLE " SQL_LONG_BRACKET "(x);"
                              "INSERT INTO " SQL_LONG_BRACKET " VALUES (73);",
                           NULL, NULL, NULL), SQLITE_OK);
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *sql = cases[i].sql;
        uint32_t len = (uint32_t)strlen(sql);
        sqlite3_stmt *stmt = NULL;
        ASSERT_EQ(sqlite3_prepare_v2(db, sql, -1, &stmt, NULL), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
        ASSERT_EQ(sqlite3_column_int(stmt, 0), cases[i].value);
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
        ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);

        TSTree *tree = cbm_parse_source(parser, sql, len, (TSParseOptions){0});
        ASSERT_NOT_NULL(tree);
        TSNode root = ts_tree_root_node(tree);
        ASSERT_FALSE(ts_node_has_error(root));
        ASSERT_EQ(ts_node_end_byte(root), len);
        uint32_t at = (uint32_t)(strstr(sql, cases[i].expression) - sql);
        ASSERT_TRUE(sqlite_corpus_span(root, cases[i].kind, at, at + strlen(cases[i].expression)));
        at = (uint32_t)(strstr(sql, cases[i].qualifier) - sql);
        ASSERT_TRUE(sqlite_corpus_span(root, "identifier", at, at + strlen(cases[i].qualifier)));
        ts_tree_delete(tree);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    ts_parser_delete(parser);

    static const char trigger[] =
        "CREATE TABLE t(x);\nCREATE TABLE audit(value);\n"
        "CREATE TRIGGER tr AFTER INSERT ON t BEGIN\n"
        "  INSERT INTO audit SELECT length(" SQL_WIDE_BRACKET ".[x]) FROM t AS " SQL_WIDE_BRACKET ";\n"
        "END;\n";
    CBMFileResult *result = do_extract(trigger, CBM_LANG_SQL, "long_bracket_trigger.sql");
    ASSERT_NOT_NULL(result);
    ASSERT_FALSE(result->parse_incomplete || result->has_error);
    ASSERT_EQ(result->calls.count, 1);
    ASSERT_STR_EQ(result->calls.items[0].callee_name, "length");
    ASSERT_STR_EQ(result->calls.items[0].enclosing_func_qn, "covproj.long_bracket_trigger.main.tr");
    uint32_t at = (uint32_t)(strstr(trigger, "length(") - trigger);
    ASSERT_EQ(result->calls.items[0].site_start_byte, at);
    ASSERT_EQ(result->calls.items[0].site_end_byte, at + sizeof("length(" SQL_WIDE_BRACKET ".[x])") - 1);
    cbm_free_result(result);
    PASS();
}

TEST(sqlite_long_bracket_qualifiers_keep_unproven_trees) {
    /* The first three lists are valid DuckDB, including the -- in strings. */
    static const struct {
        const char *sql;
        size_t len;
    } cases[] = {
        {"SELECT ['" SQL_OPEN_16 "].[x] -- '];\n", sizeof("SELECT ['" SQL_OPEN_16 "].[x] -- '];\n") - 1},
        {"SELECT ['" SQL_OPEN_16 "].* -- '];\n", sizeof("SELECT ['" SQL_OPEN_16 "].* -- '];\n") - 1},
        {"SELECT ['it''s " SQL_OPEN_16 "].[x] -- '];\n",
         sizeof("SELECT ['it''s " SQL_OPEN_16 "].[x] -- '];\n") - 1},
        {"SELECT ([" SQL_OPEN_16 "7]]]]]]]]]]]]]]]]])[1], ([1,2,3][1:2])[1];\n", 0},
        {"SELECT x /* /* nested */ , [" SQL_OPEN_16 "].[x] -- */ FROM t;\n", 0},
        {"SELECT " SQL_WIDE_BRACKET ".x FROM t;\n", 0},
        {"SELECT [wide" SQL_OPEN_64 ".[x FROM t;\n", 0},
        {"SELECT catalog.main." SQL_WIDE_BRACKET ".[x] FROM t;\n", 0},
        {"SELECT main." SQL_WIDE_BRACKET ".* FROM t;\n", 0},
        {"SELECT " SQL_WIDE_BRACKET ".[x](1) FROM t;\n", 0},
        {"SELECT " SQL_WIDE_BRACKET ".[x] FROM t;\0\n",
         sizeof("SELECT " SQL_WIDE_BRACKET ".[x] FROM t;\0\n") - 1},
        {"SELECT " SQL_WIDE_BRACKET ".[x] FROM t; /*\0*/ SELECT after_nul FROM t;\n",
         sizeof("SELECT " SQL_WIDE_BRACKET ".[x] FROM t; /*\0*/ SELECT after_nul FROM t;\n") - 1},
        {"SELECT " SQL_WIDE_BRACKET ".[x] FROM t;\nSELECT (1;\n", 0},
    };
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *source = cases[i].sql;
        uint32_t len = (uint32_t)(cases[i].len ? cases[i].len : strlen(source));
        /* Compare bracket recovery against the lexer's input. The shared
         * reader serves NUL as one non-EOF control byte (#3249). Keep the
         * original bytes for cbm_parse_source and its SQL safety checks. */
        char *view = malloc(len);
        ASSERT_NOT_NULL(view);
        for (uint32_t j = 0; j < len; j++)
            view[j] = source[j] ? source[j] : '\x01';
        TSTree *raw = ts_parser_parse_string(parser, NULL, view, len);
        free(view);
        TSTree *result = cbm_parse_source(parser, source, len, (TSParseOptions){0});
        ASSERT_NOT_NULL(raw);
        ASSERT_NOT_NULL(result);
        char *expected = ts_node_string(ts_tree_root_node(raw));
        char *actual = ts_node_string(ts_tree_root_node(result));
        ASSERT_STR_EQ(actual, expected);
        const char *nul = memchr(source, '\0', len);
        if (nul) {
            TSNode root = ts_tree_root_node(result);
            ASSERT_TRUE(ts_node_has_error(root));
            ASSERT_EQ(ts_node_end_byte(root), len);
            const char *tail = strstr(nul + 1, "after_nul");
            if (tail) {
                uint32_t at = (uint32_t)(tail - source);
                ASSERT_TRUE(sqlite_corpus_span(root, "identifier", at, at + strlen("after_nul")));
            }
        }
        free(expected);
        free(actual);
        ts_tree_delete(raw);
        ts_tree_delete(result);
    }
    ts_parser_delete(parser);
    PASS();
}

#undef SQL_WIDE_BRACKET
#undef SQL_LONG_BRACKET
#undef SQL_SHORT_BRACKET
#undef SQL_OPEN_64
#undef SQL_OPEN_16
#undef SQL_OPEN_15

TEST(sqlite_adjacent_blob_alias_remains_partial) {
    static const char valid[] =
        "CREATE TABLE x(id INTEGER); CREATE TABLE t(id INTEGER);"
        " SELECT id FROM x '74'; SELECT id FROM t'a'; SELECT X'74';";
    static const char invalid[] =
        "CREATE TABLE x(id INTEGER);\nCREATE VIEW bad AS SELECT * FROM x'74';";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, valid, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, invalid, NULL, NULL, NULL), SQLITE_ERROR);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *parsed = do_extract(valid, CBM_LANG_SQL, "separate-blob.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    cbm_free_result(parsed);

    parsed = do_extract(invalid, CBM_LANG_SQL, "adjacent-blob.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_TRUE(parsed->parse_incomplete);
    ASSERT_EQ(parsed->error_region_count, 1);
    ASSERT_EQ(parsed->usages.count, 1);
    ASSERT_STR_EQ(parsed->usages.items[0].ref_name, "bad");
    cbm_free_result(parsed);
    PASS();
}

TEST(sqlite_single_quoted_dml_targets_preserve_table_sites) {
    static const char setup[] =
        "CREATE TABLE items(id INTEGER PRIMARY KEY, value TEXT);"
        "CREATE TABLE alias_only(id INTEGER);"
        "CREATE INDEX items_value ON items(value);"
        "ATTACH DATABASE ':memory:' AS aux; CREATE TABLE aux.items(id INTEGER);";
    static const char source[] =
        "CREATE TABLE items(id INTEGER PRIMARY KEY, value TEXT);\n"
        "CREATE TABLE 'alias_only'(id INTEGER);\n"
        "INSERT INTO 'ITEMS' AS 'alias_only' VALUES(1, 'one')"
        " ON CONFLICT(id) DO UPDATE SET value=length(excluded.value);\n"
        "DELETE FROM 'items' AS 'alias_only' WHERE alias_only.id=1;\n"
        "INSERT INTO 'aux'.'items'(id) VALUES(2);\n"
        "DELETE FROM aux.'items' WHERE id=2;\n";
    static const char *const rejects[] = {
        "INSERT 'items' VALUES(2,'two');",
        "DELETE FROM 'items' 'a' WHERE a.id=1;",
        "INSERT INTO x'74'(id) VALUES(1);",
        "DELETE FROM x'74';",
        "CREATE TRIGGER tr AFTER INSERT ON items BEGIN INSERT INTO main.'items' VALUES(2,'two'); END;",
        "CREATE TRIGGER tr AFTER INSERT ON items BEGIN DELETE FROM 'main'.items WHERE id=1; END;",
        "CREATE TRIGGER tr AFTER INSERT ON items BEGIN DELETE FROM 'items' NOT INDEXED; END;",
        "INSERT OR IGNORE INTO 'items' SELECT id,value FROM items ON CONFLICT(id) DO NOTHING;",
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, setup, NULL, NULL, NULL), SQLITE_OK);
    const char *writes = strstr(source, "INSERT INTO");
    ASSERT_EQ(sqlite3_exec(db, writes, NULL, NULL, NULL), SQLITE_OK);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "quoted-dml.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_EQ(parsed->calls.count, 1);
    ASSERT_STR_EQ(parsed->calls.items[0].callee_name, "length");
    uint32_t insert_start = (uint32_t)(strstr(source, "'ITEMS'") - source);
    uint32_t delete_start = (uint32_t)(strstr(source, "'items' AS") - source);
    int tables = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_TABLE_TARGET)
            continue;
        ASSERT_STR_EQ(usage->ref_name, "covproj.quoted-dml.items");
        ASSERT_TRUE(usage->site_start_byte == insert_start || usage->site_start_byte == delete_start);
        ASSERT_EQ(usage->site_end_byte - usage->site_start_byte, strlen("'items'"));
        tables++;
    }
    ASSERT_EQ(tables, 2);
    cbm_free_result(parsed);

    for (size_t i = 0; i < sizeof(rejects) / sizeof(rejects[0]); i++) {
        ASSERT_EQ(sqlite3_exec(db, rejects[i], NULL, NULL, NULL), SQLITE_ERROR);
        parsed = do_extract(rejects[i], CBM_LANG_SQL, "invalid-quoted-dml.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_TRUE(parsed->parse_incomplete && parsed->error_region_count > 0);
        cbm_free_result(parsed);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_insert_default_values_preserves_sites_and_dialect) {
    static const char setup[] =
        "CREATE TABLE items(id INTEGER PRIMARY KEY, value TEXT DEFAULT 'fallback');\n";
    static const char writes[] =
        "INSERT INTO 'ITEMS' DEFAULT /* source */ VALUES RETURNING length(value);\n"
        "REPLACE INTO items DEFAULT VALUES;\n"
        "WITH q AS (SELECT 1) INSERT OR IGNORE INTO main.items AS 'dst' DEFAULT VALUES;\n";
    static const char *const rejected[] = {
        "INSERT OR IGNORE INTO items DEFAULT VALUES ON CONFLICT(id) DO NOTHING;",
        "INSERT INTO 'items' DEFAULT VALUES ON CONFLICT(id) DO NOTHING;",
        "PRAGMA foreign_keys=ON; INSERT INTO items(value) DEFAULT VALUES;",
        "INSERT OR IGNORE items DEFAULT VALUES;",
        "INSERT INTO items DEFAULT VALUES ON DUPLICATE KEY UPDATE value='x';",
        "CREATE TRIGGER tr AFTER INSERT ON items BEGIN INSERT INTO items DEFAULT VALUES; END;",
        "CREATE TRIGGER tr AFTER INSERT ON items BEGIN REPLACE INTO 'items' AS 'dst' DEFAULT VALUES; END;",
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, setup, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, writes, NULL, NULL, NULL), SQLITE_OK);
    char source[sizeof(setup) + sizeof(writes)];
    snprintf(source, sizeof(source), "%s%s", setup, writes);
    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "default-insert.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_EQ(parsed->calls.count, 1);
    ASSERT_STR_EQ(parsed->calls.items[0].callee_name, "length");
    ASSERT_EQ(parsed->calls.items[0].site_start_byte, (uint32_t)(strstr(source, "length(value)") - source));
    int targets = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        if (usage->kind == CBM_USAGE_SQL_TABLE_TARGET) {
            ASSERT_STR_EQ(usage->ref_name, "covproj.default-insert.items");
            ASSERT_EQ(usage->site_start_byte, (uint32_t)(strstr(source, "'ITEMS'") - source));
            ASSERT_EQ(usage->site_end_byte, usage->site_start_byte + strlen("'ITEMS'"));
            targets++;
        }
    }
    ASSERT_EQ(targets, 1);
    cbm_free_result(parsed);

    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
        ASSERT_EQ(sqlite3_exec(db, rejected[i], NULL, NULL, NULL), SQLITE_ERROR);
        parsed = do_extract(rejected[i], CBM_LANG_SQL, "invalid-default-insert.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_TRUE(parsed->parse_incomplete && parsed->error_region_count > 0);
        cbm_free_result(parsed);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    const char postgres[] = "INSERT INTO public.items DEFAULT VALUES "
                            "ON CONFLICT(id) DO NOTHING RETURNING id;";
    parsed = do_extract(postgres, CBM_LANG_SQL, "postgres-default-insert.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    cbm_free_result(parsed);
    PASS();
}

TEST(sqlite_quoted_view_reads_fold_ascii_only) {
    static const char source[] =
        "PRAGMA foreign_keys=ON;\n"
        "CREATE TABLE \"Camel Name\" (id INTEGER);\n"
        "CREATE TABLE \"QU\"\"OTE\" (id INTEGER);\n"
        "CREATE TABLE \"\xc3\x84\" (id INTEGER);\n"
        "CREATE TABLE \"\xc3\xa4\" (id INTEGER);\n"
        "CREATE VIEW folded AS SELECT * FROM \"camel name\";\n"
        "CREATE VIEW escaped AS SELECT * FROM `qu\"ote`;\n"
        "CREATE VIEW exact_unicode AS SELECT * FROM \"\xc3\xa4\";\n"
        "CREATE VIEW shadowed AS WITH \"Camel Name\" AS (SELECT 1 AS id)"
        " SELECT * FROM \"camel name\";\n"
        "CREATE VIEW qualified AS WITH \"Camel Name\" AS (SELECT 1 AS id)"
        " SELECT * FROM MAIN.\"camel name\";\n"
        "SELECT * FROM folded; SELECT * FROM escaped; SELECT * FROM exact_unicode;"
        " SELECT * FROM shadowed; SELECT * FROM qualified;\n";
    static const char ambiguous[] =
        "PRAGMA foreign_keys=ON; CREATE TABLE \"Camel Name\" (id INTEGER);"
        " CREATE TABLE \"camel name\" (id INTEGER);"
        " CREATE VIEW folded AS SELECT * FROM \"camel name\";";
    static const char generic[] =
        "CREATE TABLE \"Camel Name\" (id INTEGER);"
        " CREATE VIEW folded AS SELECT * FROM \"camel name\";";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, ambiguous, NULL, NULL, NULL), SQLITE_ERROR);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    const char *sources[] = {source, ambiguous, generic};
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        CBMFileResult *parsed = do_extract(sources[i], CBM_LANG_SQL, "folded.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
        unsigned found = 0;
        for (int j = 0; j < parsed->usages.count; j++) {
            const CBMUsage *usage = &parsed->usages.items[j];
            if (usage->kind != CBM_USAGE_SQL_TABLE_TARGET) {
                if (i == 1 && usage->enclosing_func_qn)
                    ASSERT_FALSE(strcmp(usage->enclosing_func_qn, "covproj.folded.folded") == 0);
                continue;
            }
            const char *owner = usage->enclosing_func_qn;
            const char *target = NULL, *site = NULL;
            if (strcmp(owner, "covproj.folded.folded") == 0 ||
                strcmp(owner, "covproj.folded.qualified") == 0) {
                target = "\"Camel Name\"";
                site = "\"camel name\"";
            } else if (strcmp(owner, "covproj.folded.escaped") == 0) {
                target = "\"QU\"\"OTE\"";
                site = "`qu\"ote`";
            } else if (strcmp(owner, "covproj.folded.exact_unicode") == 0) {
                target = "\"\xc3\xa4\"";
                site = target;
            }
            ASSERT_NOT_NULL(target);
            ASSERT_NOT_NULL(site);
            ASSERT_EQ(usage->site_end_byte - usage->site_start_byte, strlen(site));
            ASSERT_EQ(memcmp(sources[i] + usage->site_start_byte, site, strlen(site)), 0);
            bool matched = false;
            for (int k = 0; k < parsed->defs.count; k++) {
                const CBMDefinition *def = &parsed->defs.items[k];
                if (strcmp(def->name, target) == 0 && strcmp(def->label, "Table") == 0)
                    matched = strcmp(usage->ref_name, def->qualified_name) == 0;
            }
            ASSERT_TRUE(matched);
            found++;
        }
        ASSERT_EQ(found, i == 0 ? 4 : 0);
        cbm_free_result(parsed);
    }
    PASS();
}

TEST(sqlite_glob_expression_preserves_bindings_and_scope) {
    static const char setup[] = "CREATE TABLE docs(id INTEGER, path TEXT, glob INTEGER);\n"
                                "INSERT INTO docs VALUES(1,'readme.md',3);\n";
    static const char source[] =
        "CREATE TABLE docs(id INTEGER, path TEXT, glob INTEGER); CREATE TABLE audit(id INTEGER);\n"
        "CREATE VIEW matching AS SELECT id FROM docs WHERE docs.path GLOB '*.md';\n"
        "CREATE TRIGGER writes AFTER UPDATE ON docs WHEN NEW.path NOT GLOB '*.txt' BEGIN\n"
        "  INSERT INTO audit VALUES (length(NEW.path));\n"
        "END;\n"
        "UPDATE docs SET path = 'readme.md';\n";
    static const struct {
        const char *sql;
        int value;
        bool partial;
    } cases[] = {
        {"SELECT docs.path gLoB '*.md' FROM docs;", 1, false},
        {"SELECT NOT (docs.path GLOB '*.md') FROM docs;", 0, false},
        {"SELECT docs.path NOT GLOB '*.txt' AND (4 GLOB 2 + 2) FROM docs;", 1, false},
        {"SELECT 2 GLOB 2 IN (1);", 1, false},
        {"SELECT 2 IN (2) GLOB 1;", 1, false},
        {"SELECT 2 GLOB 2 GLOB 1;", 1, false},
        {"SELECT 2 GLOB 2 = 1;", 1, false},
        {"SELECT (2 = 2) GLOB 1;", 1, false},
        {"SELECT 1 GLOB NOT 0;", 1, false},
        {"SELECT 1 GLOB NOT 0 AND 0;", 0, false},
        {"SELECT 2 BETWEEN 2 GLOB 2 AND 2;", 1, false},
        {"SELECT 'x' GLOB (NOT 0) = 0;", 1, false},
        {"SELECT NOT 2 GLOB 3;", 1, true},
        {"SELECT NOT 2 + 2 GLOB 3;", 1, true},
        {"SELECT 2 = 2 GLOB 1;", 1, true},
        {"SELECT 2 GLOB 2 IS 1;", 1, true},
        {"SELECT 2 BETWEEN 1 AND 3 GLOB 1;", 1, true},
        {"SELECT 2 LIKE '2' GLOB 1;", 1, true},
        {"SELECT 'x' GLOB NOT 0 = 0;", 0, true},
        {"SELECT 'x' GLOB NULL ISNULL;", 1, false},
        {"SELECT 'x' GLOB (NULL ISNULL);", 0, false},
        {"SELECT ('x' GLOB 'x') NOTNULL;", 1, false},
        {"SELECT NULL ISNULL GLOB '1';", 1, false},
        {"SELECT 'x' GLOB NULL ISNULL = 0;", 0, false},
        {"SELECT '1' GLOB NOT 0 ISNULL;", 1, true},
        {"SELECT '1' GLOB (NOT (0 ISNULL));", 1, false},
        {"SELECT 0 = NULL ISNULL;", 1, false},
        {"SELECT NULL ISNULL > 0;", 1, false},
        {"SELECT NOT 0 ISNULL;", 1, true},
        {"SELECT NOT (0 ISNULL);", 1, false},
        {"SELECT glob FROM docs AS glob;", 3, false},
        {"SELECT path AS glob FROM docs;", 0, false},
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, setup, NULL, NULL, NULL), SQLITE_OK);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        sqlite3_stmt *query = NULL;
        ASSERT_EQ(sqlite3_prepare_v2(db, cases[i].sql, -1, &query, NULL), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(query), SQLITE_ROW);
        ASSERT_EQ(sqlite3_column_int(query, 0), cases[i].value);
        ASSERT_EQ(sqlite3_finalize(query), SQLITE_OK);
        CBMFileResult *parsed = do_extract(cases[i].sql, CBM_LANG_SQL, "glob.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_EQ(parsed->parse_incomplete, cases[i].partial);
        cbm_free_result(parsed);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "glob.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "matching"));
    ASSERT_TRUE(has_def(parsed, "writes"));
    ASSERT_EQ(parsed->calls.count, 1);
    const CBMCall *call = &parsed->calls.items[0];
    ASSERT_STR_EQ(call->callee_name, "length");
    ASSERT_STR_EQ(call->enclosing_func_qn, "covproj.glob.main.writes");
    ASSERT_EQ(call->site_start_byte, (uint32_t)(strstr(source, "length(NEW.path)") - source));
    ASSERT_EQ(call->site_end_byte - call->site_start_byte, strlen("length(NEW.path)"));
    cbm_free_result(parsed);
    PASS();
}

TEST(sqlite_postfix_null_keeps_ranges_aliases_and_invocations) {
    static const char source[] =
        "CREATE TABLE t(a CHECK(a NOTNULL), b);\n"
        "SELECT a GLOB b /* keep */ IsNuLl, a GLOB (b NOTNULL) FROM t;\n"
        "SELECT a AS ISNULL, b AS NOTNULL, isnull(a,b), a NOTNULL suffix,\n"
        "       t.\"ISNULL\", a NOTNULLsuffix, a IS NULL, b IS NOT NULL FROM t;\n";
    static const struct {
        const char *kind;
        const char *span;
    } spans[] = {
        {"postfix_null_expression", "a NOTNULL"},
        {"postfix_null_expression", "a GLOB b /* keep */ IsNuLl"},
        {"binary_expression", "a GLOB b"},
        {"binary_expression", "a GLOB (b NOTNULL)"},
        {"postfix_null_expression", "b NOTNULL"},
        {"keyword_isnull", "IsNuLl"},
        {"invocation", "isnull(a,b)"},
        {"identifier", "NOTNULLsuffix"},
        {"binary_expression", "a IS NULL"},
        {"binary_expression", "b IS NOT NULL"},
    };
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    for (size_t i = 0; i < sizeof(spans) / sizeof(spans[0]); i++) {
        uint32_t start = (uint32_t)(strstr(source, spans[i].span) - source);
        ASSERT_TRUE(sqlite_corpus_span(root, spans[i].kind, start, start + strlen(spans[i].span)));
    }
    uint32_t isnull_alias = (uint32_t)(strstr(source, "AS ISNULL") - source) + 3;
    uint32_t notnull_alias = (uint32_t)(strstr(source, "AS NOTNULL") - source) + 3;
    ASSERT_TRUE(sqlite_corpus_span(root, "identifier", isnull_alias, isnull_alias + 6));
    ASSERT_TRUE(sqlite_corpus_span(root, "identifier", notnull_alias, notnull_alias + 7));
    ts_tree_delete(tree);

    static const char *const damaged[] = {
        "SELECT ISNULL);",
        "SELECT a ISNULL (b) FROM t;",
        "SELECT a NOTNULL 1 FROM t;",
    };
    for (size_t i = 0; i < sizeof(damaged) / sizeof(damaged[0]); i++) {
        tree = cbm_parse_source(parser, damaged[i], strlen(damaged[i]), (TSParseOptions){0});
        ASSERT_NOT_NULL(tree);
        ASSERT_TRUE(ts_node_has_error(ts_tree_root_node(tree)));
        ts_tree_delete(tree);
    }
    ts_parser_delete(parser);
    PASS();
}

TEST(sqlite_like_escape_keeps_operand_boundaries) {
    static const struct {
        const char *sql;
        bool partial;
    } cases[] = {
        {"SELECT a LIKE b ESCAPE c FROM t;", false},
        {"SELECT a NOT /* gap */ LIKE b ESCAPE c FROM t;", false},
        {"SELECT a LIKE b ESCAPE c < d FROM t;", true},
        {"SELECT (a LIKE b ESCAPE c) < d FROM t;", false},
        {"SELECT a LIKE b ESCAPE (c < d) FROM t;", false},
        {"SELECT NOT a LIKE b ESCAPE c FROM t;", true},
        {"SELECT NOT (a LIKE b ESCAPE c) FROM t;", false},
        {"SELECT a LIKE b ESCAPE c = d FROM t;", false},
        {"SELECT a = b LIKE c ESCAPE d FROM t;", true},
        {"SELECT a < b LIKE c ESCAPE d FROM t;", true},
        {"SELECT a IS DISTINCT FROM b LIKE c ESCAPE d FROM t;", true},
        {"SELECT a IN (b,c) LIKE d ESCAPE e FROM t;", true},
        {"SELECT a LIKE b ESCAPE c = d LIKE e FROM t;", true},
        {"SELECT (a = b) LIKE c ESCAPE d FROM t;", false},
        {"PRAGMA user_version; SELECT a = b LIKE c ESCAPE d FROM t;", false},
        {"SELECT a LIKE b ESCAPE c IS NULL FROM t;", true},
        {"SELECT (a LIKE b ESCAPE c) IS NULL FROM t;", false},
        {"SELECT a LIKE b ESCAPE NOT c = d FROM t;", true},
        {"SELECT a LIKE NOT b ESCAPE c = d FROM t;", false},
        {"SELECT a LIKE b ESCAPE (NOT (c = d)) FROM t;", false},
        {"SELECT a LIKE b < d ESCAPE c FROM t;", false},
        {"SELECT a LIKE b = d ESCAPE c FROM t;", true},
        {"SELECT a LIKE (b = d) ESCAPE c FROM t;", false},
        {"SELECT a LIKE b IN (c,d) ESCAPE e FROM t;", true},
        {"SELECT a LIKE b ESCAPE c AND d FROM t;", false},
        {"SELECT a LIKE b ESCAPE c OR d FROM t;", false},
        {"SELECT a LIKE b ESCAPE c || d FROM t;", false},
        {"SELECT a LIKE b ESCAPE c GLOB d FROM t;", false},
        {"SELECT (a LIKE b ESCAPE c) LIKE d ESCAPE e FROM t;", false},
        {"SELECT a LIKE b ESCAPE (c LIKE d ESCAPE e) FROM t;", false},
        {"SELECT a LIKE b GLOB c ESCAPE d FROM t;", true},
        {"SELECT a ILIKE b ESCAPE c FROM t;", false},
        {"SELECT a ILIKE b ESCAPE c AND d FROM t;", false},
        {"SELECT NOT a ILIKE b ESCAPE c FROM t;", true},
        {"SELECT NOT (a ILIKE b ESCAPE c) FROM t;", false},
        {"SELECT a ILIKE b ESCAPE c IS NULL FROM t;", true},
        {"SELECT (a ILIKE b ESCAPE c) IS NULL FROM t;", false},
        {"PRAGMA user_version; SELECT a ILIKE b ESCAPE c FROM t;", true},
        {"SELECT a LIKE b AS escape, escape(a), a escape, t.escape FROM t;", false},
        {"SELECT a LIKE b ESCAPE FROM t;", true},
        {"SELECT a LIKE b ESCAPE (FROM) FROM t;", true},
        {"SELECT a LIKE b ESCAPE NOT FROM FROM t;", true},
        {"SELECT a LIKE b ESCAPE FROM.t FROM t;", true},
        {"SELECT a LIKE b ESCAPE FROM(d) FROM t;", true},
        {"SELECT a LIKE b ESCAPE FROM 'x' FROM t;", true},
        {"SELECT a LIKE b ESCAPE WHERE d;", true},
        {"SELECT a LIKE b ESCAPE AS d;", true},
        {"SELECT a LIKE b ESCAPE IS NULL;", true},
        {"SELECT a LIKE b ESCAPE HAVING d;", true},
        {"SELECT a LIKE b ESCAPE JOIN FROM t;", true},
        {"SELECT a LIKE b ESCAPE INTO FROM t;", true},
        {"SELECT a LIKE b ESCAPE ELSE FROM t;", true},
        {"SELECT a LIKE b ESCAPE RETURNING FROM t;", false},
        {"SELECT a LIKE FROM ESCAPE c FROM t;", true},
        {"SELECT FROM LIKE b ESCAPE c FROM t;", true},
        {"SELECT a LIKE b ESCAPE t.FROM FROM t;", false},
        {"SELECT a LIKE b ESCAPE (CASE WHEN c THEN '!' END) FROM t;", false},
        {"SELECT a LIKE b ESCAPE CROSS FROM t;", false},
        {"SELECT a LIKE b ESCAPE escape(c) FROM t;", false},
        {"SELECT a LIKE b ESCAPE DATE '2024-01-01' FROM t;", false},
        {"SELECT a LIKE b ESCAPE IS('!'), a LIKE b ESCAPE JOIN('!') FROM t;", false},
        {"SELECT a LIKE b ESCAPE IS '!', a LIKE b ESCAPE JOIN '!' FROM t;", false},
        {"SELECT a LIKE b ESCAPE (SELECT c FROM t);", false},
        {"SELECT a LIKE b ESCAPE \"FROM\" FROM t;", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *parsed = do_extract(cases[i].sql, CBM_LANG_SQL, "like.sql");
        ASSERT_NOT_NULL(parsed);
        if ((parsed->parse_incomplete || parsed->has_error) != cases[i].partial)
            fprintf(stderr, "unexpected coverage for %s\n", cases[i].sql);
        ASSERT_EQ(parsed->parse_incomplete || parsed->has_error, cases[i].partial);
        cbm_free_result(parsed);
    }
    CBMFileResult *parsed = do_extract("SELECT a LIKE b ESCAPE FROM(d) FROM t; "
                                      "SELECT a LIKE b ESCAPE INTO(d) FROM t; "
                                      "SELECT a LIKE b ESCAPE (SELECT helper(c) FROM t); "
                                      "SELECT ordinary(c) FROM t;", CBM_LANG_SQL, "like.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_TRUE(parsed->parse_incomplete);
    ASSERT_EQ(parsed->calls.count, 2);
    ASSERT_STR_EQ(parsed->calls.items[0].callee_name, "helper");
    ASSERT_STR_EQ(parsed->calls.items[1].callee_name, "ordinary");
    cbm_free_result(parsed);
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    const char *bindings = "SELECT 'x%' LIKE 'x!%' ESCAPE '!' < 2, "
                           "('x%' LIKE 'x!%' ESCAPE '!') < 2, "
                           "'x%' LIKE 'x!%' ESCAPE ('!' < 2);";
    ASSERT_EQ(sqlite3_prepare_v2(db, bindings, -1, &stmt, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(stmt, 0), 0);
    ASSERT_EQ(sqlite3_column_int(stmt, 1), 1);
    ASSERT_EQ(sqlite3_column_int(stmt, 2), 0);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_match_expression_preserves_bindings_names_and_table_ranges) {
    static const char source[] =
        "CREATE VIRTUAL TABLE docs USING fts5(body);\n"
        "INSERT INTO docs VALUES ('note'), ('other');\n"
        "CREATE TABLE catalog(id INTEGER); INSERT INTO catalog VALUES (1), (2);\n"
        "CREATE VIEW found AS SELECT body FROM [docs]\n"
        "JOIN [catalog] ON docs.rowid = catalog.id\n"
        "WHERE docs mAtCh 'note' AND body GLOB 'n*';\n";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    sqlite3_stmt *stmt = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT body FROM found;", -1, &stmt, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_STR_EQ((const char *)sqlite3_column_text(stmt, 0), "note");
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "match.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "found"));
    ASSERT_EQ(parsed->calls.count, 0);
    const uint32_t docs_start = (uint32_t)(strstr(source, "[docs]") - source);
    const uint32_t catalog_start = (uint32_t)(strstr(source, "[catalog]") - source);
    unsigned docs_reads = 0, catalog_reads = 0;
    for (int i = 0; i < parsed->usages.count; i++) {
        const CBMUsage *usage = &parsed->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_TABLE_TARGET || !usage->enclosing_func_qn ||
            strcmp(usage->enclosing_func_qn, "covproj.match.found") != 0)
            continue;
        if (usage->site_start_byte == docs_start) {
            ASSERT_EQ(usage->site_end_byte, docs_start + sizeof("[docs]") - 1);
            ASSERT_STR_EQ(usage->ref_name, "covproj.match.docs");
            docs_reads++;
        } else {
            ASSERT_EQ(usage->site_start_byte, catalog_start);
            ASSERT_EQ(usage->site_end_byte, catalog_start + sizeof("[catalog]") - 1);
            ASSERT_STR_EQ(usage->ref_name, "covproj.match.catalog");
            catalog_reads++;
        }
    }
    ASSERT_EQ(docs_reads, 1);
    ASSERT_EQ(catalog_reads, 1);
    cbm_free_result(parsed);

    static const struct {
        const char *sql;
        bool partial;
    } cases[] = {
        {"SELECT a GLOB b MATCH c, a MATCH b GLOB c FROM t;", false},
        {"SELECT a NOT /* gap */ MATCH b, a GLOB b OR c MATCH d FROM t;", false},
        {"SELECT NOT a MATCH b FROM t;", true},
        {"SELECT NOT (a MATCH b) FROM t;", false},
        {"SELECT a = b MATCH c FROM t;", true},
        {"SELECT (a = b) MATCH c FROM t;", false},
        {"SELECT a = b NOT MATCH c FROM t;", false},
        {"SELECT (a = b) NOT MATCH c FROM t;", false},
        {"SELECT a FROM t WHERE a MATCH;", true},
        {"SELECT a MATCH, a AS MATCH, match(a,b), t.match FROM t;", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        parsed = do_extract(cases[i].sql, CBM_LANG_SQL, "match.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_EQ(parsed->parse_incomplete || parsed->has_error, cases[i].partial);
        cbm_free_result(parsed);
    }
    PASS();
}

TEST(sqlite_fts5_view_reads_respect_schema_shadowing_and_ambiguity) {
    static const struct {
        const char *sql;
        unsigned reads;
    } cases[] = {
        {"CREATE VIRTUAL TABLE main.docs USING FTS5(body);"
         "CREATE VIEW found AS SELECT * FROM main.[DOCS];", 1},
        {"CREATE VIRTUAL TABLE docs USING fts5(body);"
         "CREATE VIEW found AS WITH DOCS AS (SELECT 1) SELECT * FROM [docs];", 0},
        {"CREATE VIRTUAL TABLE docs USING fts5(body); CREATE TABLE DOCS(body);"
         "CREATE VIEW found AS SELECT * FROM [docs];", 0},
        {"CREATE VIRTUAL TABLE temp.docs USING fts5(body);"
         "CREATE VIEW found AS SELECT * FROM [docs];", 0},
        {"CREATE VIRTUAL TABLE docs USING custom_module(body);"
         "CREATE VIEW found AS SELECT * FROM [docs];", 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *parsed = do_extract(cases[i].sql, CBM_LANG_SQL, "virtual.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
        unsigned reads = 0;
        for (int j = 0; j < parsed->usages.count; j++) {
            const CBMUsage *usage = &parsed->usages.items[j];
            if (usage->kind == CBM_USAGE_SQL_TABLE_TARGET && usage->enclosing_func_qn &&
                strcmp(usage->enclosing_func_qn, "covproj.virtual.found") == 0) {
                const char *site = strstr(cases[i].sql, "[DOCS]");
                ASSERT_NOT_NULL(site);
                ASSERT_EQ(usage->site_start_byte, (uint32_t)(site - cases[i].sql));
                ASSERT_EQ(usage->site_end_byte - usage->site_start_byte, sizeof("[DOCS]") - 1);
                ASSERT_STR_EQ(usage->ref_name, "covproj.virtual.docs");
                reads++;
            }
        }
        ASSERT_EQ(reads, cases[i].reads);
        cbm_free_result(parsed);
    }
    PASS();
}

TEST(sqlite_expression_collate_keeps_bindings_and_scope) {
    static const struct {
        const char *sql;
        int value;
        bool partial;
    } cases[] = {
        {"SELECT 'a' COLLATE nocase GLOB 'A';", 0, false},
        {"SELECT 'a' GLOB 'A' COLLATE \"nocase\";", 0, false},
        {"SELECT 'a' COLLATE [nocase] NOT GLOB 'A' COLLATE rtrim;", 1, false},
        {"SELECT ('a' GLOB 'a') COLLATE nocase;", 1, false},
        {"SELECT 'a' GLOB ('A' COLLATE nocase);", 0, false},
        {"SELECT 'a' COLLATE binary COLLATE nocase = 'A';", 1, false},
        {"SELECT ('a' = ('A' COLLATE nocase)) GLOB '1';", 1, false},
        {"SELECT (('a' = 'A') COLLATE nocase) GLOB '1';", 0, false},
        {"SELECT 'a' = 'A' COLLATE nocase GLOB '1';", 1, true},
        {"SELECT NOT 'a' COLLATE nocase GLOB 'A';", 1, true},
        {"SELECT ~1 COLLATE binary GLOB '-2';", 1, true},
        {"SELECT (~1) COLLATE binary GLOB '-2';", 1, false},
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        sqlite3_stmt *stmt = NULL;
        ASSERT_EQ(sqlite3_prepare_v2(db, cases[i].sql, -1, &stmt, NULL), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
        ASSERT_EQ(sqlite3_column_int(stmt, 0), cases[i].value);
        ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
        CBMFileResult *parsed = do_extract(cases[i].sql, CBM_LANG_SQL, "collate.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_EQ(parsed->parse_incomplete || parsed->has_error, cases[i].partial);
        cbm_free_result(parsed);
    }

    static const char source[] =
        "CREATE TABLE docs(id INTEGER, path TEXT COLLATE binary); CREATE TABLE audit(id);\n"
        "CREATE VIEW matching AS SELECT id FROM docs WHERE docs.path COLLATE nocase GLOB '*.md';\n"
        "CREATE TRIGGER writes AFTER UPDATE ON docs WHEN NEW.path NOT GLOB '*.txt' COLLATE binary BEGIN\n"
        "  INSERT INTO audit VALUES (length(NEW.path));\n"
        "END;\n"
        "INSERT INTO docs VALUES (1, 'draft'); UPDATE docs SET path='readme.md';\n";
    ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "collate.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "matching"));
    ASSERT_TRUE(has_def(parsed, "writes"));
    ASSERT_EQ(parsed->calls.count, 1);
    const CBMCall *call = &parsed->calls.items[0];
    ASSERT_STR_EQ(call->callee_name, "length");
    ASSERT_STR_EQ(call->enclosing_func_qn, "covproj.collate.main.writes");
    uint32_t call_at = (uint32_t)(strstr(source, "length(NEW.path)") - source);
    ASSERT_EQ(call->site_start_byte, call_at);
    ASSERT_EQ(call->site_end_byte, call_at + sizeof("length(NEW.path)") - 1);
    cbm_free_result(parsed);
    PASS();
}

TEST(sqlite_expression_collate_keeps_ast_and_shared_aliases) {
    static const char source[] =
        "SELECT a COLLATE /* keep */ \"nocase\" NOT GLOB b COLLATE rtrim FROM t;\n"
        "SELECT a COLLATE FROM t;\n"
        "SELECT a AS COLLATE FROM t;\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    static const char *const postfix[] = {"a COLLATE /* keep */ \"nocase\"", "b COLLATE rtrim"};
    for (size_t i = 0; i < sizeof(postfix) / sizeof(postfix[0]); i++) {
        uint32_t at = (uint32_t)(strstr(source, postfix[i]) - source);
        ASSERT_TRUE(sqlite_corpus_span(root, "collate_expression", at, at + strlen(postfix[i])));
    }
    static const char *const alias[] = {"a COLLATE FROM t", "AS COLLATE FROM t"};
    for (size_t i = 0; i < sizeof(alias) / sizeof(alias[0]); i++) {
        uint32_t at = (uint32_t)(strstr(source, alias[i]) - source);
        uint32_t offset = (uint32_t)(strstr(alias[i], "COLLATE") - alias[i]);
        ASSERT_TRUE(sqlite_corpus_span(root, "identifier", at + offset, at + offset + 7));
        uint32_t from = (uint32_t)(strstr(alias[i], "FROM") - alias[i]);
        ASSERT_TRUE(sqlite_corpus_span(root, "from", at + from, at + strlen(alias[i])));
    }
    ts_tree_delete(tree);
    static const char generic[] =
        "SELECT ~a COLLATE nocase, a COLLATE nocase::text FROM t;";
    tree = cbm_parse_source(parser, generic, sizeof(generic) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    ASSERT_TRUE(sqlite_corpus_span(root, "unary_expression", 7, 24));
    ASSERT_TRUE(sqlite_corpus_span(root, "collate_expression", 8, 24));
    ASSERT_TRUE(sqlite_corpus_span(root, "cast", 26, 48));
    ASSERT_TRUE(sqlite_corpus_span(root, "collate_expression", 26, 42));
    ts_tree_delete(tree);
    static const char damaged[] = "SELECT a COLLATE nocase(1) GLOB b FROM t;";
    tree = cbm_parse_source(parser, damaged, sizeof(damaged) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    ASSERT_TRUE(ts_node_has_error(ts_tree_root_node(tree)));
    ts_tree_delete(tree);
    ts_parser_delete(parser);

    CBMFileResult *parsed = do_extract(generic, CBM_LANG_SQL, "postgres_collate.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    cbm_free_result(parsed);
    parsed = do_extract("PRAGMA foreign_keys=ON;\n"
                        "SELECT ~a COLLATE nocase FROM t;\n"
                        "SELECT (~a) COLLATE nocase, ~(a COLLATE nocase) FROM t;\n",
                        CBM_LANG_SQL, "sqlite_collate.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_TRUE(parsed->parse_incomplete);
    ASSERT_EQ(parsed->error_region_count, 1);
    ASSERT_STR_EQ(parsed->error_ranges, "2-2");
    cbm_free_result(parsed);
    PASS();
}

TEST(sqlite_single_quoted_collation_names_preserve_context) {
    static const char source[] =
        "CREATE TABLE words(name TEXT COLLATE 'nocase', value INTEGER,\n"
        "  UNIQUE(name COLLATE 'nocase'));\n"
        "CREATE INDEX ordered ON words(name COLLATE '[special]' DESC);\n"
        "INSERT INTO words VALUES('a',1);\n"
        "INSERT INTO words VALUES('A',2) ON CONFLICT(name COLLATE 'nocase')\n"
        "  DO UPDATE SET value=excluded.value;\n"
        "CREATE VIEW selected AS SELECT value FROM [words] WHERE lower(name) COLLATE 'qu''ote' = 'A';";
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "CREATE TABLE q(name); CREATE INDEX ix ON q(name COLLATE 'nocase');", NULL,
                          NULL, NULL), SQLITE_OK);
    sqlite3_stmt *stmt = NULL;
    ASSERT_EQ(sqlite3_prepare_v2(db,
        "SELECT 'a' COLLATE 'nocase' = 'A', 'a' COLLATE 'nocase' GLOB 'A';",
        -1, &stmt, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(stmt, 0), 1);
    ASSERT_EQ(sqlite3_column_int(stmt, 1), 0);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
        "CREATE TABLE u(name UNIQUE COLLATE 'nocase', value); INSERT INTO u VALUES('a',1);"
        "INSERT INTO u VALUES('A',2) ON CONFLICT(name COLLATE 'nocase') DO UPDATE SET value=excluded.value;",
        NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT value FROM u;", -1, &stmt, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(stmt, 0), 2);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, source, sizeof(source) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    static const char expr[] = "lower(name) COLLATE 'qu''ote'";
    uint32_t start = (uint32_t)(strstr(source, expr) - source);
    ASSERT_TRUE(sqlite_corpus_span(root, "collate_expression", start, start + sizeof(expr) - 1));
    uint32_t name = start + sizeof("lower(name) COLLATE ") - 1;
    ASSERT_TRUE(sqlite_corpus_span(root, "identifier", name, start + sizeof(expr) - 1));
    ts_tree_delete(tree);

    static const char alias[] = "SELECT name COLLATE FROM words;";
    tree = cbm_parse_source(parser, alias, sizeof(alias) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    ASSERT_TRUE(sqlite_corpus_span(root, "identifier", 12, 19));
    ASSERT_TRUE(sqlite_corpus_span(root, "from", 20, 30));
    ts_tree_delete(tree);

    static const char invalid[] = "SELECT name COLLATE 'meta'.'nocase' FROM words;";
    tree = cbm_parse_source(parser, invalid, sizeof(invalid) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    ASSERT_TRUE(ts_node_has_error(ts_tree_root_node(tree)));
    ts_tree_delete(tree);
    ts_parser_delete(parser);

    CBMFileResult *parsed = do_extract(source, CBM_LANG_SQL, "single_collation.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "selected"));
    ASSERT_EQ(parsed->calls.count, 1);
    ASSERT_STR_EQ(parsed->calls.items[0].callee_name, "lower");
    cbm_free_result(parsed);
    PASS();
}

TEST(sqlite_signed_expressions_keep_values_and_literal_shapes) {
    static const char setup[] = "CREATE TABLE t(a,b); INSERT INTO t VALUES(2,4);";
    static const char signed_query[] = "SELECT -a * b, a - -b, +abs(a), "
                                       "-a COLLATE binary GLOB '-2' FROM t;";
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, setup, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_prepare_v2(db, signed_query, -1, &stmt, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    ASSERT_EQ(sqlite3_column_int(stmt, 0), -8);
    ASSERT_EQ(sqlite3_column_int(stmt, 1), 6);
    ASSERT_EQ(sqlite3_column_int(stmt, 2), 2);
    ASSERT_EQ(sqlite3_column_int(stmt, 3), 1);
    ASSERT_EQ(sqlite3_finalize(stmt), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);

    CBMFileResult *parsed = do_extract(signed_query, CBM_LANG_SQL, "signed.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_EQ(parsed->calls.count, 1);
    ASSERT_STR_EQ(parsed->calls.items[0].callee_name, "abs");
    uint32_t call = (uint32_t)(strstr(signed_query, "abs(a)") - signed_query);
    ASSERT_EQ(parsed->calls.items[0].site_start_byte, call);
    ASSERT_EQ(parsed->calls.items[0].site_end_byte, call + sizeof("abs(a)") - 1);
    cbm_free_result(parsed);

    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_SQL)));
    TSTree *tree = cbm_parse_source(parser, signed_query, sizeof(signed_query) - 1,
                                  (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    ASSERT_TRUE(sqlite_corpus_span(root, "unary_expression", 7, 9));
    ASSERT_TRUE(sqlite_corpus_span(root, "binary_expression", 7, 13));
    uint32_t collate = (uint32_t)(strstr(signed_query, "-a COLLATE") - signed_query);
    ASSERT_TRUE(sqlite_corpus_span(root, "unary_expression", collate, collate + 2));
    ASSERT_TRUE(sqlite_corpus_span(root, "collate_expression", collate,
                                   collate + sizeof("-a COLLATE binary") - 1));
    ts_tree_delete(tree);

    static const char values[] = "SELECT -1, +1, -.5, -9223372036854775808;";
    tree = cbm_parse_source(parser, values, sizeof(values) - 1, (TSParseOptions){0});
    ASSERT_NOT_NULL(tree);
    root = ts_tree_root_node(tree);
    ASSERT_FALSE(ts_node_has_error(root));
    ASSERT_TRUE(sqlite_corpus_span(root, "literal", 7, 9));
    ASSERT_TRUE(sqlite_corpus_span(root, "literal", 11, 13));
    ASSERT_TRUE(sqlite_corpus_span(root, "literal", 15, 18));
    ASSERT_TRUE(sqlite_corpus_span(root, "literal", 20, sizeof(values) - 2));
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    PASS();
}

TEST(sqlite_signed_expressions_keep_ambiguous_cases_partial) {
    static const struct {
        const char *sql;
        bool partial;
    } cases[] = {
        {"SELECT a+- FROM t;", true},
        {"SELECT -() FROM t;", true},
        {"SELECT - (/* gap */) FROM t;", true},
        {"SELECT -(1, /* gap */ 2) FROM t;", true},
        {"SELECT -(ARRAY[1,2])[1];", true},
        {"SELECT -(a[1]) FROM t;", false},
        {"SELECT -a::int FROM t;", false},
        {"SELECT -\"from\" FROM t;", false},
        {"SELECT -t.\"returning\" FROM t;", false},
        {"SELECT -CASE WHEN a THEN 1 ELSE 2 END, +CAST(a AS INT) FROM t;", false},
        {"SELECT - RETURNING;", true},
        {"SELECT a + + cHeCk FROM t;", true},
        {"INSERT INTO t(a) VALUES (- USING);", true},
        {"SELECT -WINDOW, +END FROM t;", true},
        {"PRAGMA foreign_keys=ON;\nSELECT -WINDOW, +END FROM t;", false},
        {"PRAGMA foreign_keys=ON;\nSELECT -RETURNING FROM t;", true},
        {"SELECT ~+a FROM t;", true},
        {"SELECT -~a FROM t;", true},
        {"SELECT - ~a, a - -b FROM t;", false},
        {"SELECT +!a FROM t;", true},
        {"SELECT !+a FROM t;", true},
        {"PRAGMA foreign_keys=ON;\nSELECT - !a FROM t;", true},
        {"PRAGMA foreign_keys=ON;\nSELECT ~+a, -~a FROM t;", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *parsed = do_extract(cases[i].sql, CBM_LANG_SQL, "signed.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_EQ(parsed->parse_incomplete || parsed->has_error, cases[i].partial);
        cbm_free_result(parsed);
    }
    PASS();
}

TEST(sqlite_update_tuple_preserves_values_and_scope) {
    static const char setup[] = "CREATE TABLE t(id PRIMARY KEY,a,b); INSERT INTO t VALUES(1,2,3);"
                                "CREATE TABLE src(id,a,b); INSERT INTO src VALUES(1,6,7);";
    static const struct {
        const char *sql;
        int a;
        int b;
        bool valid;
    } cases[] = {
        {"UPDATE t SET (a,b)=(b,a);", 3, 2, true},
        {"UPDATE t SET (a,b)=(6 /* a */,7);", 6, 7, true},
        {"UPDATE t SET (a,b)=(SELECT a,b FROM src WHERE t.id=src.id);", 6, 7, true},
        {"UPDATE t SET (a,b)=(SELECT src.* FROM (SELECT a,b FROM src) src);", 6, 7, true},
        {"UPDATE t SET (a,b)=(VALUES(8,9),(10,11));", 8, 9, true},
        {"UPDATE OR FAIL main.[t] AS dst SET ('a',[b])=(dst.b,dst.a);", 3, 2, true},
        {"UPDATE t SET (a)=6, b=7;", 6, 7, true},
        {"INSERT INTO t VALUES(1,8,9) ON CONFLICT DO UPDATE SET (a,b)=(excluded.a,excluded.b);", 8,
         9, true},
        {"CREATE TRIGGER sync AFTER INSERT ON src BEGIN\n"
         "  UPDATE OR FAIL [t] SET (a,b)=(length(NEW.a),NEW.b) WHERE id=NEW.id;\n"
         "END; INSERT INTO src VALUES(1,88,9);",
         2, 9, true},
        {"UPDATE t SET (a,b)=(SELECT 1,2 UNION ALL SELECT 3,4);", 1, 2, true},
        {"UPDATE t SET (a,b)=1;", 0, 0, false},
        {"UPDATE t SET (a)=(2,3);", 0, 0, false},
        {"UPDATE t SET (a,b)=(SELECT a FROM src);", 0, 0, false},
        {"UPDATE t SET (a,b)=(SELECT 1,2 UNION ALL SELECT 3);", 0, 0, false},
        {"UPDATE t SET (a,b)=(WITH pairs AS (SELECT a,b FROM src) "
         "SELECT pairs.* FROM pairs UNION ALL SELECT 3);",
         0, 0, false},
        {"UPDATE t SET (a,b)=(VALUES(1,2),(3));", 0, 0, false},
        {"UPDATE t SET (a,b)=(t.a,2,3);", 0, 0, false},
        {"UPDATE t SET (t.a,b)=(1,2);", 0, 0, false},
        {"UPDATE t SET (a)=();", 0, 0, false},
        {"UPDATE OR FAIL t SET (a,b)=(DEFAULT,7);", 0, 0, false},
        {"PRAGMA foreign_keys=ON; UPDATE t SET (a,b)=ROW(1,2);", 0, 0, false},
        {"INSERT INTO t VALUES(1,8,9) ON CONFLICT DO UPDATE SET (a,b)=(8,9,10);", 0, 0, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        sqlite3 *db = NULL;
        ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, setup, NULL, NULL, NULL), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, cases[i].sql, NULL, NULL, NULL) == SQLITE_OK, cases[i].valid);
        if (cases[i].valid) {
            sqlite3_stmt *query = NULL;
            ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT a,b FROM t", -1, &query, NULL), SQLITE_OK);
            ASSERT_EQ(sqlite3_step(query), SQLITE_ROW);
            ASSERT_EQ(sqlite3_column_int(query, 0), cases[i].a);
            ASSERT_EQ(sqlite3_column_int(query, 1), cases[i].b);
            ASSERT_EQ(sqlite3_finalize(query), SQLITE_OK);
        }
        ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
        CBMFileResult *parsed = do_extract(cases[i].sql, CBM_LANG_SQL, "tuple.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_EQ(parsed->parse_incomplete, !cases[i].valid);
        if (i == 8) {
            ASSERT_EQ(parsed->calls.count, 1);
            ASSERT_STR_EQ(parsed->calls.items[0].callee_name, "length");
            ASSERT_STR_EQ(parsed->calls.items[0].enclosing_func_qn, "covproj.tuple.main.sync");
        }
        cbm_free_result(parsed);
    }
    CBMFileResult *postgres =
        do_extract("UPDATE t SET (a,b)=ROW(DEFAULT,2);", CBM_LANG_SQL, "tuple-pg.sql");
    ASSERT_NOT_NULL(postgres);
    ASSERT_FALSE(postgres->parse_incomplete);
    cbm_free_result(postgres);
    PASS();
}

TEST(sqlite_update_conflict_preserves_trigger_scope) {
    static const char setup[] = "CREATE TABLE items(id INTEGER PRIMARY KEY, value UNIQUE);\n"
                                "CREATE TABLE incoming(id INTEGER PRIMARY KEY);\n"
                                "CREATE INDEX items_value ON items(value);\n";
    static const char writes[] =
        "UPDATE OR IGNORE 'main'.'ITEMS' AS 'dst' SET value=length(dst.value) RETURNING id;\n"
        "CREATE TRIGGER changed AFTER INSERT ON incoming BEGIN\n"
        "  UPDATE OR FAIL [items] SET value=length(NEW.id) WHERE id=NEW.id;\n"
        "END;\n";
    static const char *const invalid[] = {
        "UPDATE OR IGNORE main.items SET value=1",
        "UPDATE OR IGNORE [main].[items] SET value=1",
        "UPDATE OR IGNORE items AS a SET value=1",
        "UPDATE OR IGNORE items INDEXED BY items_value SET value=1",
        "UPDATE OR IGNORE items NOT INDEXED SET value=1",
        "UPDATE OR IGNORE items SET value=1 RETURNING id",
        "UPDATE OR IGNORE items SET items.value=1",
        "UPDATE OR IGNORE items SET value=DEFAULT",
        "UPDATE OR IGNORE items SET value=1 FROM incoming ORDER BY items.id LIMIT 1",
        "UPDATE OR IGNORE items SET value=1 FROM incoming LIMIT 1",
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, setup, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, writes, NULL, NULL, NULL), SQLITE_OK);
    char source[sizeof(setup) + sizeof(writes)];
    snprintf(source, sizeof(source), "%s%s", setup, writes);
    CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "update-conflict.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->parse_incomplete || r->has_error);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_TRUE(has_def(r, "changed"));
    ASSERT_EQ(r->calls.count, 2);
    unsigned seen = 0;
    for (int i = 0; i < r->calls.count; i++) {
        const CBMCall *call = &r->calls.items[i];
        ASSERT_STR_EQ(call->callee_name, "length");
        const bool in_trigger =
            call->site_start_byte == (uint32_t)(strstr(source, "length(NEW.id)") - source);
        const char *text = in_trigger ? "length(NEW.id)" : "length(dst.value)";
        ASSERT_EQ(call->site_start_byte, (uint32_t)(strstr(source, text) - source));
        ASSERT_EQ(call->site_end_byte - call->site_start_byte, strlen(text));
        if (in_trigger)
            ASSERT_STR_EQ(call->enclosing_func_qn, "covproj.update-conflict.main.changed");
        seen |= in_trigger ? 1U : 2U;
    }
    ASSERT_EQ(seen, 3U);
    seen = 0;
    const uint32_t first_write = (uint32_t)(strstr(source, "UPDATE OR") - source);
    for (int i = 0; i < r->usages.count; i++) {
        const CBMUsage *usage = &r->usages.items[i];
        if (usage->kind != CBM_USAGE_SQL_TABLE_TARGET || usage->site_start_byte < first_write)
            continue;
        ASSERT_STR_EQ(usage->ref_name, "covproj.update-conflict.items");
        bool in_trigger = strcmp(usage->enclosing_func_qn, "covproj.update-conflict.main.changed") == 0;
        const char *text = in_trigger ? "[items]" : "'ITEMS'";
        ASSERT_EQ(usage->site_start_byte, (uint32_t)(strstr(source, text) - source));
        ASSERT_EQ(usage->site_end_byte - usage->site_start_byte, strlen(text));
        seen |= in_trigger ? 1U : 2U;
    }
    ASSERT_EQ(seen, 3U);
    cbm_free_result(r);
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        char trigger[256];
        snprintf(trigger, sizeof(trigger),
                 "CREATE TRIGGER invalid AFTER INSERT ON incoming BEGIN %s; END;", invalid[i]);
        ASSERT_EQ(sqlite3_exec(db, trigger, NULL, NULL, NULL), SQLITE_ERROR);
        char source_with_tables[sizeof(setup) + sizeof(trigger)];
        snprintf(source_with_tables, sizeof(source_with_tables), "%s%s", setup, trigger);
        r = do_extract(source_with_tables, CBM_LANG_SQL, "invalid.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(r->parse_incomplete && r->error_region_count > 0);
        for (int j = 0; j < r->usages.count; j++) {
            const CBMUsage *usage = &r->usages.items[j];
            ASSERT_FALSE(usage->site_start_byte >= sizeof(setup) - 1 &&
                         usage->kind == CBM_USAGE_SQL_TABLE_TARGET);
        }
        cbm_free_result(r);
    }
    static const char *const bad_assignments[] = {
        "UPDATE OR IGNORE items SET items.value=1;",
        "UPDATE OR IGNORE items SET value=DEFAULT;",
    };
    for (size_t i = 0; i < sizeof(bad_assignments) / sizeof(bad_assignments[0]); i++) {
        char bad_source[sizeof(setup) + 128];
        snprintf(bad_source, sizeof(bad_source), "%s%s", setup, bad_assignments[i]);
        ASSERT_EQ(sqlite3_exec(db, bad_assignments[i], NULL, NULL, NULL), SQLITE_ERROR);
        r = do_extract(bad_source, CBM_LANG_SQL, "invalid-update.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_TRUE(r->parse_incomplete && r->error_region_count > 0);
        for (int j = 0; j < r->usages.count; j++) {
            const CBMUsage *usage = &r->usages.items[j];
            ASSERT_FALSE(usage->site_start_byte >= sizeof(setup) - 1 &&
                         usage->kind == CBM_USAGE_SQL_TABLE_TARGET);
        }
        cbm_free_result(r);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_dml_index_selection_stays_outside_trigger_targets) {
    static const char setup[] = "CREATE TABLE items (id INTEGER PRIMARY KEY, value TEXT);\n"
                                "CREATE INDEX items_value ON items(value);\n";
    static const char writes[] = "BEGIN;\n"
                                 "UPDATE main.items INDEXED BY items_value SET value = length(value);\n"
                                 "DELETE FROM [items] AS a NOT INDEXED WHERE length(a.value) > 0;\n"
                                 "END;\n";
    static const char *const rejected[] = {
        ("CREATE TRIGGER tr AFTER INSERT ON items BEGIN "
         "UPDATE items INDEXED BY items_value SET value = 'x'; END;"),
        "CREATE TRIGGER tr AFTER INSERT ON items BEGIN DELETE FROM items NOT INDEXED; END;",
        "UPDATE db.main.items INDEXED BY items_value SET value = 'x';",
        "DELETE FROM items a INDEXED BY items_value;",
    };
    sqlite3 *db = NULL;
    ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, setup, NULL, NULL, NULL), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, writes, NULL, NULL, NULL), SQLITE_OK);

    CBMFileResult *parsed = do_extract(writes, CBM_LANG_SQL, "dml-index-selection.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_EQ(parsed->error_region_count, 0);
    ASSERT_EQ(parsed->calls.count, 2);
    uint32_t found = 0;
    static const char *const calls[] = {"length(value)", "length(a.value)"};
    for (int i = 0; i < parsed->calls.count; i++) {
        const CBMCall *call = &parsed->calls.items[i];
        ASSERT_STR_EQ(call->callee_name, "length");
        for (size_t j = 0; j < sizeof(calls) / sizeof(calls[0]); j++) {
            uint32_t start = (uint32_t)(strstr(writes, calls[j]) - writes);
            if (call->site_start_byte == start) {
                ASSERT_EQ(call->site_end_byte, start + strlen(calls[j]));
                found |= 1U << j;
            }
        }
    }
    ASSERT_EQ(found, 3U);
    cbm_free_result(parsed);

    static const char trigger_reads[] =
        "CREATE TRIGGER tr_reads AFTER INSERT ON items WHEN length(NEW.value) > 0 BEGIN "
        "UPDATE items SET value = length(src.value) FROM items AS src NOT INDEXED "
        "WHERE items.id = src.id; "
        "SELECT length(value) FROM items INDEXED BY items_value; END;";
    ASSERT_EQ(sqlite3_exec(db, trigger_reads, NULL, NULL, NULL), SQLITE_OK);
    parsed = do_extract(trigger_reads, CBM_LANG_SQL, "trigger-index-selection.sql");
    ASSERT_NOT_NULL(parsed);
    ASSERT_FALSE(parsed->parse_incomplete || parsed->has_error);
    ASSERT_TRUE(has_def(parsed, "tr_reads"));
    ASSERT_EQ(parsed->calls.count, 3);
    for (int i = 0; i < parsed->calls.count; i++) {
        ASSERT_STR_EQ(parsed->calls.items[i].callee_name, "length");
        ASSERT_NOT_NULL(strstr(parsed->calls.items[i].enclosing_func_qn, ".tr_reads"));
    }
    cbm_free_result(parsed);

    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
        ASSERT_EQ(sqlite3_exec(db, rejected[i], NULL, NULL, NULL), SQLITE_ERROR);
        parsed = do_extract(rejected[i], CBM_LANG_SQL, "invalid-dml-index-selection.sql");
        ASSERT_NOT_NULL(parsed);
        ASSERT_TRUE(parsed->parse_incomplete);
        ASSERT_TRUE(parsed->error_region_count > 0);
        cbm_free_result(parsed);
    }
    ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    PASS();
}

TEST(sqlite_conflict_update_keeps_real_table_references) {
    static const char setup[] =
        "CREATE TABLE target(id INTEGER, value); CREATE TABLE decoy(id INTEGER);\n"
        "CREATE TABLE physical(id INTEGER); CREATE TABLE source_alias(id INTEGER);\n";
    static const struct {
        const char *sql;
        const char *read_table;
    } cases[] = {
        {"UPDATE OR IGNORE target AS decoy SET value=(SELECT decoy.id);", NULL},
        {"UPDATE OR IGNORE target AS decoy SET value=(SELECT decoy.id FROM physical AS decoy);",
         "physical"},
        {"UPDATE OR IGNORE target AS decoy SET value=(SELECT decoy.id FROM decoy);", "decoy"},
        {"UPDATE OR IGNORE target SET value='DEFAULT' WHERE \"value\"!='DEFAULT';", NULL},
        {"UPDATE OR IGNORE target AS decoy SET value=(SELECT (SELECT decoy.id) FROM physical);",
         "physical"},
        {"UPDATE OR IGNORE target AS decoy SET value=source_alias.id FROM physical AS source_alias "
         "WHERE decoy.id=source_alias.id;", "physical"},
        {"WITH decoy AS (SELECT id FROM physical) UPDATE OR IGNORE target SET value=source_alias.id "
         "FROM DECOY AS source_alias WHERE target.id=source_alias.id;", "physical"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", setup, cases[i].sql);
        sqlite3 *db = NULL;
        ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, source, NULL, NULL, NULL), SQLITE_OK);
        ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
        CBMFileResult *r = do_extract(source, CBM_LANG_SQL, "update-scope.sql");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->parse_incomplete || r->has_error);
        int reads = 0;
        for (int j = 0; j < r->usages.count; j++) {
            const CBMUsage *usage = &r->usages.items[j];
            if (usage->site_start_byte < sizeof(setup) - 1)
                continue;
            if (strcmp(usage->ref_name, "decoy") != 0 && strcmp(usage->ref_name, "DECOY") != 0 &&
                strcmp(usage->ref_name, "physical") != 0 && strcmp(usage->ref_name, "source_alias") != 0)
                continue;
            ASSERT_NOT_NULL(cases[i].read_table);
            ASSERT_STR_EQ(usage->ref_name, cases[i].read_table);
            const char *from = strstr(strstr(source, cases[i].sql), "FROM ");
            ASSERT_NOT_NULL(from);
            const char *name = from + strlen("FROM ");
            ASSERT_EQ(usage->site_start_byte, (uint32_t)(name - source));
            ASSERT_EQ(usage->site_end_byte - usage->site_start_byte, strlen(cases[i].read_table));
            reads++;
        }
        ASSERT_EQ(reads, cases[i].read_table ? 1 : 0);
        cbm_free_result(r);
    }
    PASS();
}

TEST(sqlite_malformed_still_flagged) {
    CBMFileResult *r = do_extract(SQLITE_MALFORMED, CBM_LANG_SQL, "broken.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_TRUE(r->error_region_count > 0);
    cbm_free_result(r);
    PASS();
}

/* `key` is not reserved in SQLite, so it is a common column name. After the
 * first column the grammar also accepts MySQL's `KEY name (cols)` index there,
 * which took `key TEXT NOT NULL` for a malformed index (vaultwarden, atuin-kv). */
static const char *SQLITE_KEY_COLUMN = "CREATE TABLE kv (\n"
                                       "  namespace TEXT NOT NULL,\n"
                                       "  key TEXT NOT NULL,\n"
                                       "  value TEXT NOT NULL\n"
                                       ");\n"
                                       "CREATE UNIQUE INDEX idx_kv ON kv (namespace, key);\n";

/* Control: MySQL's KEY index inside CREATE TABLE still parses as an index. */
static const char *MYSQL_KEY_INDEX = "CREATE TABLE t (\n"
                                     "  id INT NOT NULL,\n"
                                     "  KEY idx_id (id)\n"
                                     ");\n";

static const char *SQLITE_WITHOUT_ROWID = "CREATE TABLE history_uploads (\n"
                                          "  user_id TEXT NOT NULL,\n"
                                          "  history_id TEXT NOT NULL,\n"
                                          "  PRIMARY KEY (user_id, history_id)\n"
                                          ") WITHOUT ROWID;\n";

/* atuin's ai_session schema: a trigger with an unparenthesized WHEN condition
 * and an INSERT OR IGNORE body, then an fts5 virtual table. */
static const char *SQLITE_TRIGGER_WHEN_AND_FTS5 =
    "CREATE TABLE sessions (id INTEGER PRIMARY KEY, root_harness INTEGER);\n"
    "CREATE TABLE regrouped (session INTEGER PRIMARY KEY);\n"
    "CREATE TRIGGER sessions_regrouped AFTER UPDATE OF root_harness ON sessions\n"
    "WHEN OLD.root_harness IS NOT NEW.root_harness\n"
    "BEGIN\n"
    "    INSERT OR IGNORE INTO regrouped (session) VALUES (NEW.id);\n"
    "END;\n"
    "CREATE VIRTUAL TABLE messages_fts USING fts5(\n"
    "    title,\n"
    "    body,\n"
    "    tokenize = 'unicode61',\n"
    "    content = '',\n"
    "    contentless_delete = 1\n"
    ");\n";

static const char *SQLITE_PRAGMA_FORMS = "PRAGMA journal_mode = WAL;\n"
                                         "PRAGMA main.cache_size = -2000;\n"
                                         "PRAGMA table_info(registrations);\n"
                                         "PRAGMA optimize;\n";

/* Invalid SQLite (its ALTER TABLE has no DROP INDEX), shipped in a real down
 * migration (atuin-scripts): it must stay flagged. */
static const char *SQLITE_ALTER_DROP_INDEX = "alter table scripts drop index name_uniq_idx;\n";

static int sqlite_has_labeled_def(CBMFileResult *r, const char *label, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *d = &r->defs.items[i];
        if (d->label && d->name && strcmp(d->label, label) == 0 && strcmp(d->name, name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* 0 when the file parsed without any error region; the ASSERTs return 1. */
static int sqlite_check_clean(CBMFileResult *r) {
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_FALSE(r->parse_incomplete);
    ASSERT_EQ(r->error_region_count, 0);
    ASSERT_NULL(r->error_ranges);
    return 0;
}

TEST(sqlite_key_column_not_flagged_issue2246) {
    CBMFileResult *r = do_extract(SQLITE_KEY_COLUMN, CBM_LANG_SQL, "create_kv_db.up.sql");
    ASSERT_EQ(sqlite_check_clean(r), 0);
    ASSERT_TRUE(sqlite_has_labeled_def(r, "Table", "kv"));
    cbm_free_result(r);
    PASS();
}

TEST(mysql_key_index_in_create_table_still_clean_issue2246) {
    CBMFileResult *r = do_extract(MYSQL_KEY_INDEX, CBM_LANG_SQL, "mysql_schema.sql");
    ASSERT_EQ(sqlite_check_clean(r), 0);
    ASSERT_TRUE(sqlite_has_labeled_def(r, "Table", "t"));
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_without_rowid_not_flagged_issue2246) {
    CBMFileResult *r = do_extract(SQLITE_WITHOUT_ROWID, CBM_LANG_SQL, "0003_queue_owners.sql");
    ASSERT_EQ(sqlite_check_clean(r), 0);
    ASSERT_TRUE(sqlite_has_labeled_def(r, "Table", "history_uploads"));
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_trigger_when_body_and_fts5_not_flagged_issue2246) {
    CBMFileResult *r = do_extract(SQLITE_TRIGGER_WHEN_AND_FTS5, CBM_LANG_SQL, "0001_init.sql");
    ASSERT_EQ(sqlite_check_clean(r), 0);
    ASSERT_TRUE(sqlite_has_labeled_def(r, "Table", "regrouped"));
    /* The virtual table is a table: it is extracted like one. */
    ASSERT_TRUE(sqlite_has_labeled_def(r, "Table", "messages_fts"));
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_pragma_forms_not_flagged_issue2246) {
    CBMFileResult *r = do_extract(SQLITE_PRAGMA_FORMS, CBM_LANG_SQL, "pragmas.sql");
    ASSERT_EQ(sqlite_check_clean(r), 0);
    cbm_free_result(r);
    PASS();
}

TEST(sqlite_alter_table_drop_index_still_flagged_issue2246) {
    CBMFileResult *r = do_extract(SQLITE_ALTER_DROP_INDEX, CBM_LANG_SQL, "unique_names.down.sql");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_TRUE(r->error_region_count > 0);
    cbm_free_result(r);
    PASS();
}

/* ── jsonnet: the external scanner's state belongs to one parser ─────────────
 * Upstream's jsonnet scanner kept its state (inside a string? which quote?) in
 * process globals, so every worker's parser shared it: on go/grafana__loki a
 * different set of jsonnet files came back parse_partial on every index, with
 * their definitions and edges, and none does when parsed one at a time. The
 * local patch moves the state into the per-parser payload and resets it on
 * every deserialize (grammars/MANIFEST.md, "Local source patches").
 *
 * No threads here: the input callback hands parser A one byte per call, and
 * when A first reads the byte after its opening quote -- A's scanner is then
 * inside scan_string_start -- the callback runs a complete parse of `)'` on
 * parser B. That parse ends on a string end, which clears B's state; with
 * shared globals it cleared A's too, mid-scan, and A's string broke. The
 * second test pins the other half: a parse that ends inside a string must not
 * leave that state to the next parse. */
extern const TSLanguage *tree_sitter_jsonnet(void);

typedef struct {
    const char *src;
    uint32_t len;
    uint32_t trigger; /* byte at which parser B runs */
    bool fired;
    TSParser *other;
} jsonnet_interleave_t;

static const char *jsonnet_read_one_byte(void *payload, uint32_t byte_index, TSPoint position,
                                         uint32_t *bytes_read) {
    (void)position;
    jsonnet_interleave_t *x = (jsonnet_interleave_t *)payload;
    if (byte_index >= x->len) {
        *bytes_read = 0;
        return "";
    }
    if (!x->fired && byte_index == x->trigger) {
        static const char resets_on_string_end[] = ")'\n";
        x->fired = true;
        TSTree *other = ts_parser_parse_string(x->other, NULL, resets_on_string_end,
                                               (uint32_t)strlen(resets_on_string_end));
        ts_tree_delete(other);
    }
    *bytes_read = 1;
    return x->src + byte_index;
}

TEST(jsonnet_scanner_state_is_per_parser) {
    static const char src[] = "{\n  name: 'query-scheduler-discovery',\n  port: 9095,\n}\n";
    TSParser *a = ts_parser_new();
    TSParser *b = ts_parser_new();
    ASSERT_NOT_NULL(a);
    ASSERT_NOT_NULL(b);
    ASSERT_TRUE(ts_parser_set_language(a, tree_sitter_jsonnet()));
    ASSERT_TRUE(ts_parser_set_language(b, tree_sitter_jsonnet()));

    /* Control: on its own the source parses clean. */
    TSTree *alone = ts_parser_parse_string(a, NULL, src, (uint32_t)strlen(src));
    ASSERT_NOT_NULL(alone);
    ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(alone)));
    ts_tree_delete(alone);

    jsonnet_interleave_t x = {src, (uint32_t)strlen(src), 0, false, b};
    x.trigger = (uint32_t)(strchr(src, '\'') - src) + 1;
    TSInput input = {&x, jsonnet_read_one_byte, TSInputEncodingUTF8, NULL};
    TSTree *tree = ts_parser_parse(a, NULL, input);
    ASSERT_NOT_NULL(tree);
    ASSERT_TRUE(x.fired); /* B really ran inside A's string */
    /* has_error covers ERROR and MISSING nodes alike. */
    ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(tree)));
    ts_tree_delete(tree);
    ts_parser_delete(b);
    ts_parser_delete(a);
    PASS();
}

TEST(jsonnet_scanner_state_not_carried_between_parses) {
    static const char unterminated[] = "local s = 'unterminated\n";
    static const char text_block[] = "local doc = |||\n  a text block\n|||;\ndoc\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, tree_sitter_jsonnet()));

    /* A parse that ends inside a string... */
    TSTree *first =
        ts_parser_parse_string(parser, NULL, unterminated, (uint32_t)strlen(unterminated));
    ASSERT_NOT_NULL(first);
    ASSERT_TRUE(ts_node_has_error(ts_tree_root_node(first)));
    ts_tree_delete(first);

    /* ...must not decide how the next file lexes: ||| blocks are lexed only by
     * the external scanner, which a carried-over "inside a string" disabled. */
    TSTree *next = ts_parser_parse_string(parser, NULL, text_block, (uint32_t)strlen(text_block));
    ASSERT_NOT_NULL(next);
    ASSERT_FALSE(ts_node_has_error(ts_tree_root_node(next)));
    ts_tree_delete(next);
    ts_parser_delete(parser);
    PASS();
}

#include "test_c_branch_recovery.h"
#include "test_c_iterator_headers.h"

TEST(c_file_variables_in_conditional_branches) {
    static const char source[] =
        "#include \"foundation/compat.h\"\n"
        "#ifndef VARS_H\n"
        "#define VARS_H\n"
        "int ordinary;\n"
        "#if WINDOWS\n"
        "static int platform_state;\n"
        "static CBM_TLS int *tls_state;\n"
        "__attribute__((used)) static void (*detach)(void);\n"
        "#elif 0\n"
        "static int inactive_elif;\n"
        "#else\n"
        "static long platform_state;\n"
        "#endif\n"
        "#if 0 /* Dead even without a build configuration. */\n"
        "#ifdef WINDOWS\nstatic int inactive_nested;\n#endif\n"
        "#elif 1\n"
        "static int fallback;\n"
        "#else\n"
        "static int inactive_else;\n"
        "#endif\n"
        "void callback(void) {\n"
        "#ifdef WINDOWS\nstatic int local;\n#endif\n"
        "}\n"
        "#ifdef WINDOWS\n"
        "struct holder { int member; };\n"
        "static void prototype(void);\n"
        "extern int provided_elsewhere;\n"
        "extern int broken = ;\n"
        "extern int defined_here = 2, not_defined;\n"
        "#endif\n"
        "#endif\n";
    static const struct {
        const char *name;
        uint32_t line;
    } expected[] = {{"ordinary", 4}, {"platform_state", 6}, {"tls_state", 7},
                    {"detach", 8}, {"platform_state", 12}, {"fallback", 19},
                    {"defined_here", 33}};
    CBMFileResult *r = do_extract(source, CBM_LANG_C, "vars.h");
    ASSERT_NOT_NULL(r);
    int variables = 0;
    for (int i = 0; i < r->defs.count; ++i) {
        const CBMDefinition *d = &r->defs.items[i];
        if (strcmp(d->label, "Variable") != 0)
            continue;
        ASSERT_TRUE(variables < (int)(sizeof(expected) / sizeof(expected[0])));
        ASSERT_STR_EQ(d->name, expected[variables].name);
        ASSERT_EQ(d->start_line, expected[variables].line);
        ASSERT_EQ(d->end_line, d->start_line);
        char qn[256];
        snprintf(qn, sizeof(qn), "%s.%s", r->module_qn, d->name);
        ASSERT_STR_EQ(d->qualified_name, qn);
        ASSERT_NULL(d->parent_class);
        /* Native header byte spans are optional outside cgo extraction. */
        if (d->name_end_byte) {
            ASSERT_EQ(d->name_source_origin, CBM_SOURCE_ORIGIN_RAW);
            ASSERT_EQ(d->name_end_byte - d->name_start_byte, strlen(d->name));
            ASSERT_EQ(memcmp(source + d->name_start_byte, d->name, strlen(d->name)), 0);
        }
        ++variables;
    }
    ASSERT_EQ(variables, (int)(sizeof(expected) / sizeof(expected[0])));
    cbm_free_result(r);

    r = do_extract("#ifdef WINDOWS\nstatic int *state;\nextern int other;\n"
                   "int read_state();\nvoid work() { int local; }\n#endif\n",
                   CBM_LANG_CPP, "vars.cpp");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(has_def(r, "state"));
    ASSERT_FALSE(has_def(r, "other"));
    for (int i = 0; i < r->defs.count; ++i)
        if (!strcmp(r->defs.items[i].label, "Variable"))
            ASSERT_STR_EQ(r->defs.items[i].name, "state");
    cbm_free_result(r);
    PASS();
}

TEST(c_xmacro_enum_preserves_source_names_and_scope) {
    static const char source[] =
        "#define STATUS_LIST(X) \\\n"
        "    X(STATUS_READY, 1) \\\n"
        "    X(STATUS_BUSY, 2)\n"
        "typedef enum {\n"
        "    STATUS_NONE = 0,\n"
        "#define STATUS_ENTRY(name, value) name = value,\n"
        "    STATUS_LIST(STATUS_ENTRY)\n"
        "#undef STATUS_ENTRY\n"
        "    STATUS_COUNT\n"
        "} status_t;\n";
    static const struct {
        const char *name;
        uint32_t line;
        bool from_macro;
    } expected[] = {
        {"STATUS_READY", 2, true},
        {"STATUS_BUSY", 3, true},
        {"STATUS_NONE", 5, false},
        {"STATUS_COUNT", 9, false},
    };
    const CBMLanguage languages[] = {CBM_LANG_C, CBM_LANG_CPP};
    for (size_t lang = 0; lang < sizeof(languages) / sizeof(languages[0]); ++lang) {
        CBMFileResult *r = do_extract(source, languages[lang], lang == 0 ? "status.c" : "status.h");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        char parent[256];
        snprintf(parent, sizeof(parent), "%s.status_t", r->module_qn);
        for (size_t e = 0; e < sizeof(expected) / sizeof(expected[0]); ++e) {
            const char *name = expected[e].name;
            char qn[256];
            snprintf(qn, sizeof(qn), "%s.%s", r->module_qn, name);
            int matches = 0;
            for (int i = 0; i < r->defs.count; ++i) {
                const CBMDefinition *d = &r->defs.items[i];
                if (!d->name || strcmp(d->name, name) != 0)
                    continue;
                ASSERT_STR_EQ(d->label, "Variable");
                ASSERT_STR_EQ(d->qualified_name, qn);
                ASSERT_STR_EQ(d->parent_class, parent);
                ASSERT_EQ(d->start_line, expected[e].line);
                ASSERT_EQ(d->end_line, expected[e].line);
                if (expected[e].from_macro) {
                    const char *spelling = strstr(source, name);
                    ASSERT_NOT_NULL(spelling);
                    ASSERT_EQ(d->name_source_origin, CBM_SOURCE_ORIGIN_RAW);
                    ASSERT_EQ(d->name_start_byte, (uint32_t)(spelling - source));
                    ASSERT_EQ(d->name_end_byte, d->name_start_byte + strlen(name));
                }
                ++matches;
            }
            ASSERT_EQ(matches, 1);
        }
        cbm_free_result(r);
    }
    PASS();
}

TEST(c_xmacro_enum_rejects_unproven_names) {
    static const struct {
        const char *name;
        const char *source;
    } cases[] = {
        {"ENUM_CHOSEN", "#if FLAG\n#define LIST(X) X(ENUM_OTHER)\n"
                        "#else\n#define LIST(X) X(ENUM_CHOSEN)\n#endif\n"
                        "#define ENTRY(name) name,\nenum value {\n  LIST(ENTRY)\n  LAST\n};\n"},
        {"ENUM_PASTED", "#define LIST(X) X(PASTED)\n#define ENTRY(name) ENUM_##name,\n"
                        "enum value {\n  LIST(ENTRY)\n  LAST\n};\n"},
        {"ENUM_DAMAGED", "#define LIST(X) X(ENUM_DAMAGED)\n#define ENTRY(name) name = ,\n"
                         "enum value {\n  LIST(ENTRY)\n  LAST\n};\n"},
        {"ENUM_RELOCATED", "#line 50 \"relocated.c\"\n#define LIST(X) X(ENUM_RELOCATED)\n"
                           "#define ENTRY(name) name,\nenum value {\n  LIST(ENTRY)\n  LAST\n};\n"},
        {"Second", "#define ROWS(X) X(First) }; enum Other { X(Second)\n"
                   "#define VALUE(name) name,\nenum Original { ROWS(VALUE) LAST };\n"},
        {"CROSSED", "#define OPEN_OTHER }; enum { OTHER\n#define ROWS(X) X(CROSSED)\n"
                    "#define VALUE(name) name,\nenum { FIRST, OPEN_OTHER, ROWS(VALUE) LAST };\n"},
        {"ENUM_COMPUTED", "#define LIST(X) X(ENUM_COMPUTED)\n#define ENTRY(name) name,\n"
                          "#include HEADER\nenum value {\n  LIST(ENTRY)\n  LAST\n};\n"},
        {"ENUM_RENAMED", "#define TAG Other\n#define LIST(X) X(ENUM_RENAMED)\n"
                         "#define ENTRY(name) name,\nenum TAG {\n  LIST(ENTRY)\n  LAST\n};\n"},
        {"ENUM_ALIAS", "#define TAG other_t\n#define LIST(X) X(ENUM_ALIAS)\n"
                       "#define ENTRY(name) name,\ntypedef enum {\n  LIST(ENTRY)\n  LAST\n} TAG;\n"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        CBMFileResult *r = do_extract(cases[i].source, CBM_LANG_C, "enum.c");
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_FALSE(has_def(r, cases[i].name));
        if (i == 2) {
            ASSERT_TRUE(r->parse_incomplete);
            ASSERT_TRUE(ranges_cover_line(r->error_ranges, 4));
        }
        ASSERT_TRUE(has_def(r, "LAST"));
        cbm_free_result(r);
    }

    const char *source = "#define LIST(X) X(ENUM_FALLBACK)\n#define ENTRY(name) name,\n"
                         "#include \"bridge.h\"\nenum value {\n  LIST(ENTRY)\n  LAST\n};\n";
    const char *headers[] = {"#error discard\n", "#undef LIST\nint caf\xc3\xa9;\n",
                             "#include \"bridge.h\"\n"};
    for (size_t i = 0; i < sizeof(headers) / sizeof(headers[0]); ++i) {
        CBMFileResult *r = iterator_extract_with_bridge(source, headers[i], iterator_paths, NULL);
        ASSERT_NOT_NULL(r);
        ASSERT_FALSE(r->has_error);
        ASSERT_TRUE(iterator_includes(r, "src/mod/bridge.h"));
        ASSERT_FALSE(has_def(r, "ENUM_FALLBACK"));
        ASSERT_TRUE(has_def(r, "LAST"));
        cbm_free_result(r);
    }
    PASS();
}

TEST(c_string_macros_require_retained_pure_expansions) {
    const char *unproved[] = {
        "#define PART(x) 42\nchar *bad = PART(0) \"suffix\";\n",
        "#define WORD \"word\"\nchar *bad = \"prefix\" WORD(0);\n",
        "#define PART(x) \"p\" x\n#undef PART\nchar *bad = PART(0) \"suffix\";\n",
        "#define PART(x) \"p\" x\n#if 0\nchar *bad = PART(\"a\") \"b\";\n#endif\n",
        "#define PART(x) \"p\" x\nchar *bad = PART(\"a\") \"b\";\n#error discard\n",
        "#define PASS_ARG(x) x\n#define N(x) 123\nint n = PASS_ARG(N(x) \"tail\");\n",
        ("#define OPEN (\n#define CLOSE(...) __VA_ARGS__)\n#define ID(x) x\n"
         "int f(void) { return ID((OPEN 0, CLOSE())); }\n"),
    };
    for (size_t i = 0; i < sizeof(unproved) / sizeof(unproved[0]); i++) {
        CBMPreprocessedSource *pp = cbm_preprocess_c_recovery(
            unproved[i], (int)strlen(unproved[i]), "bad.c", NULL, NULL);
        ASSERT_NOT_NULL(pp);
        ASSERT_EQ(pp->string_join_count, 0);
        cbm_preprocessed_source_free(pp);
    }
    const char *mixed = "#define A \"a\"\n#define B \"b\"\n#define PART(s) A s\n"
                        "char *text = A B;\nchar *more = PART(\"x\") \"z\";\n"
                        "void broken(void) { int lost = ; }\n";
    CBMFileResult *r = do_extract(mixed, CBM_LANG_C, "mixed.c");
    ASSERT_NOT_NULL(r);
    ASSERT_TRUE(r->parse_incomplete);
    ASSERT_TRUE(ranges_cover_line(r->error_ranges, 6));
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 4));
    ASSERT_FALSE(ranges_cover_line(r->error_ranges, 5));
    cbm_free_result(r);
    PASS();
}

SUITE(parse_coverage) {
    RUN_TEST(source_line_count_one_convention);
    RUN_TEST(c_ifdef_split_brace_sets_parse_incomplete);
    RUN_TEST(c_ifdef_split_brace_neighbors_still_extracted);
    RUN_TEST(c_error_range_points_at_failed_region);
    RUN_TEST(c_clean_file_not_flagged);
    RUN_TEST(py_unrecovered_garbage_sets_parse_incomplete);
    RUN_TEST(py_recovered_def_not_flagged);
    RUN_TEST(py_clean_file_not_flagged);
    RUN_TEST(error_region_cap_is_honored);
    RUN_TEST(error_region_cap_reports_what_it_dropped);
    RUN_TEST(uncapped_ranges_carry_no_marker);
    RUN_TEST(python_whole_file_error_is_unusable);
    RUN_TEST(local_error_stays_partial_not_unusable);
    RUN_TEST(clean_file_is_neither_partial_nor_unusable);
    RUN_TEST(c_ifdef_split_is_partial_never_unusable);
    RUN_TEST(c_trailing_recovered_defs_keep_flag);
    RUN_TEST(dockerfile_missing_final_newline_not_flagged_issue1610);
    RUN_TEST(dockerfile_with_final_newline_still_clean_issue1610);
    RUN_TEST(dockerfile_trailing_space_at_eof_not_flagged_issue1746);
    RUN_TEST(dockerfile_trailing_space_with_final_newline_clean_issue1746);
    RUN_TEST(dockerfile_without_trailing_space_at_eof_clean_issue1746);
    RUN_TEST(dockerfile_crlf_trailing_space_at_eof_not_flagged_issue1746);
    RUN_TEST(missing_final_newline_not_flagged_across_grammars_issue1610);
    RUN_TEST(real_error_before_eof_still_flagged_without_final_newline_issue1610);
    RUN_TEST(width_bearing_error_at_eof_still_flagged_issue1610);
    RUN_TEST(makefile_unterminated_recipe_is_parsed_issue2078);
    RUN_TEST(c_ifdef_split_range_narrows_to_dropped_branch);
    RUN_TEST(c_ifdef_split_range_excludes_lines_the_preprocessor_explained);
    RUN_TEST(c_ifdef_split_range_never_starts_on_a_directive);
    RUN_TEST(c_refinement_does_not_suppress_real_garbage);
    RUN_TEST(c_clean_file_stays_unflagged_after_refinement);
    RUN_TEST(perl_format_followed_by_named_sub_is_complete_issue1838);
    RUN_TEST(perl_malformed_source_remains_partial_issue1838);
    RUN_TEST(objectscript_python_body_braces_parse_completely_issue1261);
    RUN_TEST(objectscript_unclosed_python_body_remains_partial_issue1261);
    RUN_TEST(dockerfile_trailing_blank_at_eof_not_flagged_issue1746);
    RUN_TEST(real_error_before_eof_still_flagged_with_trailing_blank_issue1746);
    RUN_TEST(width_bearing_error_at_eof_still_flagged_with_trailing_blank_issue1746);
    RUN_TEST(c_thread_local_declarators_issue963);
    RUN_TEST(c_storage_and_function_pointer_macros);
    RUN_TEST(c_postfix_attributes_preserve_variable_spelling);
    RUN_TEST(c_declaration_recovery_keeps_real_errors);
    RUN_TEST(c_modifier_requires_unambiguous_header);
    RUN_TEST(c_foreach_macro_keeps_calls_and_scopes);
    RUN_TEST(c_foreach_macro_preserves_unrelated_errors);
    RUN_TEST(c_foreach_macro_follows_indexed_wrapper);
    RUN_TEST(c_foreach_macro_rejects_unproven_wrapper);
    RUN_TEST(c_split_branches_keep_call_spans_and_scope);
    RUN_TEST(c_split_branches_preserve_unrelated_and_unproven_errors);
    RUN_TEST(c_string_macros_require_retained_pure_expansions);
    RUN_TEST(c_file_variables_in_conditional_branches);
    RUN_TEST(c_xmacro_enum_preserves_source_names_and_scope);
    RUN_TEST(c_xmacro_enum_rejects_unproven_names);
    RUN_TEST(coverage_repeated_error_line_reports_one_range_issue963);
    RUN_TEST(coverage_range_never_ends_past_the_last_line_issue963);
    RUN_TEST(coverage_range_never_covers_an_extracted_definition);
    RUN_TEST(coverage_gap_of_only_comments_is_not_a_miss);
    RUN_TEST(grammar_dialect_extensions_are_not_parse_gaps);
    RUN_TEST(html_paragraph_end_tag_at_eof_is_optional);
    RUN_TEST(html_required_closing_tags_stay_partial);
    RUN_TEST(go_new_expression_arguments_are_complete);
    RUN_TEST(go_new_expression_keeps_nested_calls_and_spans);
    RUN_TEST(go_new_type_arguments_and_literal_controls_stay_complete);
    RUN_TEST(go_new_malformed_expression_stays_partial);
    RUN_TEST(sqlite_schema_extensions_keep_columns_and_calls);
    RUN_TEST(sqlite_corpus_schema_keeps_ddl_columns_references_and_spans);
    RUN_TEST(sqlite_strict_options_preserve_calls_and_real_errors);
    RUN_TEST(sqlite_foreign_key_compat_preserves_reference_and_call_spans);
    RUN_TEST(sql_named_foreign_key_recovery_preserves_later_tables);
    RUN_TEST(sql_foreign_key_diagnoses_unequal_explicit_column_lists);
    RUN_TEST(sql_foreign_key_diagnoses_missing_child_columns);
    RUN_TEST(sql_foreign_key_keeps_uncertain_child_column_names);
    RUN_TEST(sqlite_migration_replay_proves_cross_file_foreign_key_spans);
    RUN_TEST(sqlite_migration_replay_rejects_incomplete_databases);
    RUN_TEST(sqlite_conflict_clauses_preserve_constraint_calls);
    RUN_TEST(sqlite_unique_conflict_without_dialect_hint);
    RUN_TEST(sqlite_table_unique_conflict_preserves_neighboring_statements);
    RUN_TEST(sqlite_generated_columns_keep_call_spans_and_report_errors);
    RUN_TEST(sqlite_typeless_columns_keep_constraints_and_spans);
    RUN_TEST(sqlite_typeless_alter_keeps_collation_calls_and_errors);
    RUN_TEST(sqlite_unique_column_collation_preserves_calls);
    RUN_TEST(sqlite_doubled_identifier_quotes_preserve_foreign_key_spans);
    RUN_TEST(sqlite_explicit_end_transactions_preserve_foreign_key_spans);
    RUN_TEST(sqlite_transaction_modes_accept_standalone_commands);
    RUN_TEST(sqlite_bracketed_schema_names_preserve_foreign_key_spans);
    RUN_TEST(sqlite_single_quoted_ddl_names_preserve_foreign_key_spans);
    RUN_TEST(sqlite_bracketed_qualified_fields_preserve_trigger_column_spans);
    RUN_TEST(sqlite_explicit_index_and_insert_targets_match_local_spelling);
    RUN_TEST(sqlite_corpus_trigger_entities_relations_and_spans);
    RUN_TEST(sqlite_corpus_damage_preserves_adjacent_entities_and_scopes);
    RUN_TEST(sqlite_corpus_prepare_is_a_syntax_reference_without_execution);
    RUN_TEST(sqlite_triggers_keep_calls_tables_and_exact_scope);
    RUN_TEST(sqlite_trigger_text_inside_literals_does_not_define_triggers);
    RUN_TEST(sqlite_trigger_schema_identity_and_builtin_call_are_preserved);
    RUN_TEST(sqlite_trigger_multiline_create_preserves_call_lines);
    RUN_TEST(sqlite_default_syntax_errors_are_reported_without_changing_spans);
    RUN_TEST(sqlite_valid_default_expressions_stay_clean);
    RUN_TEST(sqlite_bare_defaults_preserve_columns_literals_and_call_spans);
    RUN_TEST(sqlite_cross_column_checks_preserve_default_and_call_spans);
    RUN_TEST(sqlite_add_column_checks_require_prior_table_columns);
    RUN_TEST(sqlite_main_add_column_checks_reject_other_schema_columns);
    RUN_TEST(sqlite_invalid_sibling_checks_do_not_project_autoincrement);
    RUN_TEST(sql_table_definitions_do_not_hide_inner_parser_errors);
    RUN_TEST(sqlite_bare_default_recovery_keeps_invalid_columns_partial);
    RUN_TEST(sqlite_bare_default_recovery_requires_real_dialect_evidence);
    RUN_TEST(generic_sql_defaults_do_not_use_sqlite_diagnostics_without_dialect_evidence);
    RUN_TEST(sqlite_extensions_do_not_hide_malformed_source_or_triggers);
    RUN_TEST(sql_values_scanner_excludes_only_literal_rows_issue1735);
    RUN_TEST(sql_values_scanner_keeps_positions_of_kept_text_issue1735);
    RUN_TEST(sql_dump_literal_rows_leave_the_graph_unchanged_issue1735);
    RUN_TEST(sql_dump_tuple_with_subquery_or_call_is_still_parsed_issue1735);
    RUN_TEST(sql_dump_parse_does_not_grow_with_the_row_count_issue1735);
    RUN_TEST(sql_dump_of_many_megabytes_is_indexed_not_timed_out_issue1735);
    RUN_TEST(jsx_lone_ampersand_is_not_parse_partial_issue1736);
    RUN_TEST(jsx_broken_markup_still_parse_partial_issue1736);
    RUN_TEST(ts_generic_tagged_template_parses_issue1975);
    RUN_TEST(ts_typeof_import_type_argument_parses_issue3248);
    RUN_TEST(ts_import_type_array_in_type_argument_parses_issue2576);
    RUN_TEST(ts_import_type_array_broken_still_parse_partial_issue2576);
    RUN_TEST(json_plus_signed_exponent_parses_issue3235);
    RUN_TEST(rust_attribute_on_tuple_element_parses_issue3237);
    RUN_TEST(cpp_class_explicit_instantiation_parses_issue3233);
    RUN_TEST(cpp_empty_brace_default_argument_parses_issue2482);
    RUN_TEST(cpp_empty_brace_default_keeps_broken_file_issue2482);
    RUN_TEST(cpp_nonempty_brace_default_keeps_class_issue2482);
    RUN_TEST(cpp_godot_gdclass_line_stays_flagged_issue3233);
    RUN_TEST(css_named_container_query_parses_issue3234);
    RUN_TEST(css_custom_variant_selector_parses_issue3234);
    RUN_TEST(css_block_declarations_and_pseudo_classes_unchanged_issue3234);
    RUN_TEST(powershell_native_arguments_and_comma_list_parse_issue3236);
    RUN_TEST(powershell_case_set_operators_parse_issue3236);
    RUN_TEST(cs_collection_expression_in_conditional_is_complete_issue1748);
    RUN_TEST(cs_calls_inside_collection_expression_extracted_issue1748);
    RUN_TEST(cs_malformed_conditional_remains_partial_issue1748);
    RUN_TEST(markdown_unterminated_last_line_is_clean_issue2078);
    RUN_TEST(markdown_terminated_last_line_controls_unchanged_issue2078);
    RUN_TEST(code_without_final_newline_extracts_identically_issue2078);
    RUN_TEST(virtual_newline_adds_no_phantom_line_or_text_issue2078);
    RUN_TEST(empty_and_newline_only_files_unchanged_issue2078);

    RUN_TEST(pascal_cyrillic_member_calls_not_partial_issue2211);
    RUN_TEST(pascal_cyrillic_procedure_name_extracted_issue2211);
    RUN_TEST(pascal_ascii_control_still_clean_issue2211);
    RUN_TEST(pascal_broken_source_still_flagged_issue2211);

    RUN_TEST(java_final_record_pattern_instanceof_issue1409);
    RUN_TEST(java_final_record_pattern_switch_issue1409);
    RUN_TEST(java_final_record_pattern_missing_binding_issue1409);

    RUN_TEST(vbnet_vendored_grammar_parses_real_vb_clean);
    RUN_TEST(vbnet_vendored_grammar_parses_repeated_target_assembly_block);
    RUN_TEST(vbnet_vendored_grammar_parses_generated_code_quirks);
    RUN_TEST(vbnet_vendored_grammar_parses_statement_and_query_forms);
    RUN_TEST(vbnet_vendored_grammar_parses_rem_comment_positions);
    RUN_TEST(vbnet_vendored_grammar_still_flags_broken_source);
    RUN_TEST(vba_vendored_grammar_parses_dual_target_vb6_class_clean);
    RUN_TEST(vba_vendored_grammar_parses_vb6_form_clean);
    RUN_TEST(vba_vendored_grammar_still_flags_broken_source);

    RUN_TEST(sqlite_valid_migration_not_flagged);
    RUN_TEST(sqlite_explain_query_plan_preserves_statement);
    RUN_TEST(sqlite_upsert_conflict_target_preserves_calls_and_replay_boundary);
    RUN_TEST(sqlite_from_index_selection_preserves_calls_and_errors);
    RUN_TEST(sqlite_single_quoted_index_hints_preserve_table_and_call_sites);
    RUN_TEST(sqlite_parenthesized_relations_preserve_view_lineage);
    RUN_TEST(sqlite_joins_without_explicit_constraints);
    RUN_TEST(sqlite_outer_join_index_selection_preserves_view_sites);
    RUN_TEST(sqlite_unhinted_outer_joins_preserve_view_sites_and_upsert_diagnostics);
    RUN_TEST(sqlite_insert_select_reports_ambiguous_upsert_with_dialect_evidence);
    RUN_TEST(sqlite_cross_join_constraints_preserve_upsert_and_view_sites);
    RUN_TEST(sqlite_single_quoted_projection_aliases_keep_expression_sites);
    RUN_TEST(sqlite_single_quoted_relation_aliases_preserve_view_sites);
    RUN_TEST(sqlite_single_quoted_table_relations_preserve_local_view_sites);
    RUN_TEST(sqlite_qualified_single_quoted_create_preserves_main_view_sites);
    RUN_TEST(sqlite_single_quoted_field_tail_preserves_trigger_column_spans);
    RUN_TEST(sqlite_single_quoted_qualifiers_preserve_trigger_column_spans);
    RUN_TEST(sqlite_bracket_qualifiers_preserve_trigger_column_spans);
    RUN_TEST(sqlite_long_bracket_qualifiers_keep_original_spans);
    RUN_TEST(sqlite_long_bracket_qualifiers_keep_unproven_trees);
    RUN_TEST(sqlite_adjacent_blob_alias_remains_partial);
    RUN_TEST(sqlite_single_quoted_dml_targets_preserve_table_sites);
    RUN_TEST(sqlite_insert_default_values_preserves_sites_and_dialect);
    RUN_TEST(sqlite_quoted_view_reads_fold_ascii_only);
    RUN_TEST(sqlite_glob_expression_preserves_bindings_and_scope);
    RUN_TEST(sqlite_postfix_null_keeps_ranges_aliases_and_invocations);
    RUN_TEST(sqlite_match_expression_preserves_bindings_names_and_table_ranges);
    RUN_TEST(sqlite_like_escape_keeps_operand_boundaries);
    RUN_TEST(sqlite_fts5_view_reads_respect_schema_shadowing_and_ambiguity);
    RUN_TEST(sqlite_expression_collate_keeps_bindings_and_scope);
    RUN_TEST(sqlite_expression_collate_keeps_ast_and_shared_aliases);
    RUN_TEST(sqlite_single_quoted_collation_names_preserve_context);
    RUN_TEST(sqlite_signed_expressions_keep_values_and_literal_shapes);
    RUN_TEST(sqlite_signed_expressions_keep_ambiguous_cases_partial);
    RUN_TEST(sqlite_update_tuple_preserves_values_and_scope);
    RUN_TEST(sqlite_update_conflict_preserves_trigger_scope);
    RUN_TEST(sqlite_conflict_update_keeps_real_table_references);
    RUN_TEST(sqlite_dml_index_selection_stays_outside_trigger_targets);
    RUN_TEST(sqlite_malformed_still_flagged);
    RUN_TEST(sqlite_key_column_not_flagged_issue2246);
    RUN_TEST(mysql_key_index_in_create_table_still_clean_issue2246);
    RUN_TEST(sqlite_without_rowid_not_flagged_issue2246);
    RUN_TEST(sqlite_trigger_when_body_and_fts5_not_flagged_issue2246);
    RUN_TEST(sqlite_pragma_forms_not_flagged_issue2246);
    RUN_TEST(sqlite_alter_table_drop_index_still_flagged_issue2246);
    /* Per-parser first: on the unpatched scanner, the carried-over state the
     * second test leaves behind would hide the first one's defect. */
    RUN_TEST(jsonnet_scanner_state_is_per_parser);
    RUN_TEST(jsonnet_scanner_state_not_carried_between_parses);
}
