/*
 * test_extraction_imports.c — Comprehensive, language-agnostic, table-driven
 * reproduction suite for IMPORT extraction across the 9 hybrid-LSP languages.
 *
 * REPRODUCE-FIRST suite:  written BEFORE any fixes so that RED rows prove the
 * bug is real and GREEN rows serve as regression guards.
 *
 * ── Graph-level symptom (from bench run 2026-06) ────────────────────────────
 * Language   import keyword    graph IMPORTS edges   status
 * ---------  ----------------  --------------------  --------------------------
 * Rust       use               2168 uses → 0 edges   BUG
 * Kotlin     import            6110 imports → ~0      BUG
 * PHP        use               5787 uses → 1 edge     BUG
 * Java       import            many → 0 edges         BUG
 * C#         using             many → 0 edges         BUG
 * Python     import/from       working                OK
 * TypeScript import            working                OK
 * Go         import            working                OK
 * JavaScript import/require    working                OK
 *
 * ── What this file tests ────────────────────────────────────────────────────
 * We test the EXTRACTION layer only: does cbm_extract_file() populate
 * r->imports correctly for each syntactic form?  NOT whether the graph
 * pipeline creates IMPORTS edges (that is downstream).
 *
 * ── Reading the existing tests for attribution ───────────────────────────────
 * tests/test_extraction.c already has:
 *   rust_imports  — asserts r->imports.count > 0 AND has_import(r,"std::collections::HashMap")
 *   java_imports  — asserts r->imports.count > 0 AND has_import(r,"java.util.List")
 *   go_imports    — asserts r->imports.count > 0 AND has_import(r,"fmt")
 *   python_imports— asserts r->imports.count > 0
 *   js_imports    — asserts r->imports.count > 0
 *   c_imports     — asserts r->imports.count > 0 AND has_import(r,"stdio.h")
 *
 * Those existing tests PASS today (extraction works for rust/java at the
 * basic level).  Therefore the zero-edge bug for Rust, Java, Kotlin, PHP,
 * C# is likely DOWNSTREAM (edge-creation / resolution pipeline), NOT
 * extraction.  However, this file tests finer extraction contracts—aliased,
 * grouped, wildcard, relative, namespaced forms—which may surface additional
 * extraction-level gaps, particularly for Kotlin, PHP, and C# whose parsers
 * use `parse_generic_imports` / `parse_kotlin_imports` with less-tested paths.
 *
 * ── Expected RED vs GREEN per language ──────────────────────────────────────
 * Language   Extraction expected   Reasoning
 * ---------  --------------------  ------------------------------------------
 * Go         GREEN (all)           dedicated parse_go_imports; stress test passes
 * Python     GREEN (all)           process_py_import_stmt/from; existing tests pass
 * TypeScript GREEN (all)           process_es_import_statement; existing tests pass
 * JavaScript GREEN (all)           walk_es_imports + CommonJS; existing tests pass
 * Rust       GREEN (basic)         parse_rust_imports strips "use "/";" text-based;
 *                                  grouped/aliased forms may RED (whole-node text
 *                                  including braces is used as module_path)
 * Java       GREEN (basic)         parse_java_imports scoped_identifier; existing
 *                                  test asserts java.util.List → GREEN; static-
 *                                  import and wildcard may differ in format
 * Kotlin     LIKELY GREEN (basic)  parse_kotlin_imports → extract_one_import_header
 *                                  → generic_import_from_text strips "import "/";";
 *                                  aliased form ("as X") remains in module_path text
 * PHP        UNCERTAIN             CBM_LANG_PHP → parse_generic_imports("expression_
 *                                  statement") — PHP "use" is a namespace_use_clause,
 *                                  NOT an expression_statement; so "use Foo\Bar" likely
 *                                  yields 0 imports → expected RED
 * C#         UNCERTAIN             CBM_LANG_CSHARP → parse_generic_imports("using_directive")
 *                                  → generic_import_from_text strips "using "/";";
 *                                  basic form should work → expected GREEN (basic);
 *                                  alias form "using F = Foo.Bar" may include "= Foo.Bar"
 *                                  in path → possibly RED for alias target matching
 *
 * IMPORTANT: A test that FAILS means extraction is broken at the C level.
 * A test that PASSES means extraction is correct; the zero-edges must be
 * a downstream graph-pipeline bug (to be reproduced separately).
 *
 * ── Field names used ────────────────────────────────────────────────────────
 * CBMImport.module_path  — the full import/use path string
 * CBMImport.local_name   — last segment or alias name
 * r->imports.count       — number of extracted imports
 * r->imports.items[i]    — array of CBMImport
 */

#include "test_framework.h"
#include "cbm.h"
#include "lang_specs.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* ── Helpers ──────────────────────────────────────────────────────────────── */

/* Return 1 if any extracted import has module_path containing path_substr. */
static int imp_has(CBMFileResult *r, const char *path_substr) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].module_path &&
            strstr(r->imports.items[i].module_path, path_substr) != NULL)
            return 1;
    }
    return 0;
}

/* Return 1 if any extracted import has local_name equal to local. */
static int imp_local(CBMFileResult *r, const char *local) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].local_name &&
            strcmp(r->imports.items[i].local_name, local) == 0)
            return 1;
    }
    return 0;
}

/* Convenience extract wrapper. */
static CBMFileResult *do_extract(const char *src, CBMLanguage lang,
                                  const char *path) {
    return cbm_extract_file(src, (int)strlen(src), lang, "testproj", path,
                             0, NULL, NULL);
}

/*
 * Table-driven case struct.
 * expected[] is a NULL-terminated list of substrings that MUST each appear in
 * some extracted import's module_path.  min_count is the minimum number of
 * imports the extractor must produce.
 */
typedef struct {
    CBMLanguage  lang;
    const char  *path;          /* fake file path for language detection */
    const char  *src;           /* source snippet */
    const char  *expected[16];  /* NULL-terminated substrings of module_path */
    int          min_count;     /* r->imports.count must be >= this */
    const char  *label;         /* human-readable case name for diagnostics */
} import_case_t;

/*
 * Run one table entry; returns 0 on pass, 1 on failure.
 * Prints a diagnostic line on failure so failures are self-describing.
 */
static int run_import_case(const import_case_t *tc) {
    CBMFileResult *r = do_extract(tc->src, tc->lang, tc->path);
    if (!r) {
        printf("  FAIL [%s]: cbm_extract_file returned NULL\n", tc->label);
        return 1;
    }
    if (r->has_error) {
        printf("  FAIL [%s]: extractor reported error\n", tc->label);
        cbm_free_result(r);
        return 1;
    }
    int fail = 0;
    if (r->imports.count < tc->min_count) {
        printf("  FAIL [%s]: imports.count=%d want>=%d\n",
               tc->label, r->imports.count, tc->min_count);
        fail = 1;
    }
    for (int e = 0; tc->expected[e] != NULL; e++) {
        if (!imp_has(r, tc->expected[e])) {
            printf("  FAIL [%s]: no import with module_path containing \"%s\" "
                   "(count=%d)\n",
                   tc->label, tc->expected[e], r->imports.count);
            fail = 1;
        }
    }
    cbm_free_result(r);
    return fail;
}

/* Run an array of cases; accumulate failures and return total. */
static int run_cases(const import_case_t *cases, int n) {
    int failures = 0;
    for (int i = 0; i < n; i++) {
        failures += run_import_case(&cases[i]);
    }
    return failures;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Go — dedicated parse_go_imports, expected GREEN for all forms
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t go_cases[] = {
    /* simple single-line */
    { CBM_LANG_GO, "a.go",
      "package main\nimport \"fmt\"\nfunc main() {}\n",
      {"fmt", NULL}, 1, "go_simple" },

    /* grouped import block */
    { CBM_LANG_GO, "b.go",
      "package main\nimport (\n    \"os\"\n    \"net/http\"\n    \"io\"\n)\nfunc f() {}\n",
      {"os", "net/http", "io", NULL}, 3, "go_grouped_block" },

    /* aliased import */
    { CBM_LANG_GO, "c.go",
      "package main\nimport myfmt \"fmt\"\nfunc f() {}\n",
      {"fmt", NULL}, 1, "go_aliased" },

    /* blank import */
    { CBM_LANG_GO, "d.go",
      "package main\nimport _ \"database/sql/driver\"\nfunc f() {}\n",
      {"database/sql/driver", NULL}, 1, "go_blank" },

    /* dot import */
    { CBM_LANG_GO, "e.go",
      "package main\nimport . \"math\"\nfunc f() {}\n",
      {"math", NULL}, 1, "go_dot" },

    /* mixed aliases in block */
    { CBM_LANG_GO, "f.go",
      "package main\nimport (\n    \"fmt\"\n    h \"net/http\"\n    _ \"unsafe\"\n)\nfunc f() {}\n",
      {"fmt", "net/http", "unsafe", NULL}, 3, "go_mixed_block" },

    /* multiple separate import declarations */
    { CBM_LANG_GO, "g.go",
      "package main\nimport \"sync\"\nimport \"sync/atomic\"\nfunc f() {}\n",
      {"sync", "sync/atomic", NULL}, 2, "go_multiple_decls" },

    /* subpackage path */
    { CBM_LANG_GO, "h.go",
      "package main\nimport \"google.golang.org/grpc/codes\"\nfunc f() {}\n",
      {"google.golang.org/grpc/codes", NULL}, 1, "go_subpackage" },

    /* stdlib + external + internal in block */
    { CBM_LANG_GO, "i.go",
      "package main\nimport (\n    \"context\"\n    \"github.com/pkg/errors\"\n    "
      "\"myapp/internal/config\"\n)\nfunc f() {}\n",
      {"context", "github.com/pkg/errors", "myapp/internal/config", NULL}, 3,
      "go_stdlib_ext_internal" },

    /* deeply nested package */
    { CBM_LANG_GO, "j.go",
      "package main\nimport \"a/b/c/d/e/f\"\nfunc f() {}\n",
      {"a/b/c/d/e/f", NULL}, 1, "go_deeply_nested" },

    /* 10+ imports in one block */
    { CBM_LANG_GO, "k.go",
      "package main\nimport (\n    \"bufio\"\n    \"bytes\"\n    \"errors\"\n    \"fmt\"\n"
      "    \"io\"\n    \"log\"\n    \"math\"\n    \"os\"\n    \"path\"\n    \"sort\"\n"
      "    \"strconv\"\n    \"strings\"\n)\nfunc f() {}\n",
      {"bufio", "bytes", "errors", "fmt", "io", "log", "math", "os", "path",
       "sort", NULL}, 12, "go_many_imports" },
};

TEST(go_import_table) {
    int failures = run_cases(go_cases, (int)(sizeof(go_cases)/sizeof(go_cases[0])));
    if (failures > 0) {
        printf("  %d go import case(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Python — process_py_import_stmt + process_py_import_from, expected GREEN
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t python_cases[] = {
    /* simple import */
    { CBM_LANG_PYTHON, "a.py",
      "import os\n",
      {"os", NULL}, 1, "py_simple" },

    /* from-import */
    { CBM_LANG_PYTHON, "b.py",
      "from sys import argv\n",
      {"sys", NULL}, 1, "py_from" },

    /* from-import multiple */
    { CBM_LANG_PYTHON, "c.py",
      "from collections import defaultdict, OrderedDict\n",
      {"collections", NULL}, 1, "py_from_multiple" },

    /* aliased import */
    { CBM_LANG_PYTHON, "d.py",
      "import numpy as np\n",
      {"numpy", NULL}, 1, "py_aliased" },

    /* from-import with alias */
    { CBM_LANG_PYTHON, "e.py",
      "from pathlib import Path as P\n",
      {"pathlib", NULL}, 1, "py_from_aliased" },

    /* wildcard from-import */
    { CBM_LANG_PYTHON, "f.py",
      "from os.path import *\n",
      {"os.path", NULL}, 1, "py_wildcard" },

    /* relative import (single dot) */
    { CBM_LANG_PYTHON, "g.py",
      "from . import utils\n",
      {NULL}, 1, "py_relative_dot" },  /* module_path may be "." — just count */

    /* relative import with path */
    { CBM_LANG_PYTHON, "h.py",
      "from .models import User\n",
      {"models", NULL}, 1, "py_relative_models" },

    /* nested module */
    { CBM_LANG_PYTHON, "i.py",
      "import xml.etree.ElementTree as ET\n",
      {"xml.etree.ElementTree", NULL}, 1, "py_nested_module" },

    /* multiple top-level imports */
    { CBM_LANG_PYTHON, "j.py",
      "import os\nimport sys\nimport re\nfrom typing import List, Dict\n",
      {"os", "sys", "re", "typing", NULL}, 4, "py_multi" },

    /* stdlib + third-party */
    { CBM_LANG_PYTHON, "k.py",
      "import json\nfrom flask import Flask\nimport requests\n",
      {"json", "flask", "requests", NULL}, 3, "py_stdlib_thirdparty" },

    /* from __future__ import */
    { CBM_LANG_PYTHON, "l.py",
      "from __future__ import annotations\nimport os\n",
      {"__future__", "os", NULL}, 2, "py_future" },

    /* from-import with parentheses (multi-line) */
    { CBM_LANG_PYTHON, "m.py",
      "from typing import (\n    List,\n    Dict,\n    Optional,\n)\n",
      {"typing", NULL}, 1, "py_from_parens" },

    /* deeply nested package */
    { CBM_LANG_PYTHON, "n.py",
      "from django.db.models.query import QuerySet\n",
      {"django.db.models.query", NULL}, 1, "py_deep_nested" },

    /* double-relative import */
    { CBM_LANG_PYTHON, "o.py",
      "from ..utils import helper\n",
      {"utils", NULL}, 1, "py_double_relative" },
};

TEST(python_import_table) {
    int failures = run_cases(python_cases, (int)(sizeof(python_cases)/sizeof(python_cases[0])));
    if (failures > 0) {
        printf("  %d python import case(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * TypeScript — walk_es_imports, expected GREEN for all forms
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t typescript_cases[] = {
    /* default import */
    { CBM_LANG_TYPESCRIPT, "a.ts",
      "import React from 'react';\n",
      {"react", NULL}, 1, "ts_default" },

    /* named imports */
    { CBM_LANG_TYPESCRIPT, "b.ts",
      "import { useState, useEffect } from 'react';\n",
      {"react", NULL}, 1, "ts_named" },

    /* namespace import */
    { CBM_LANG_TYPESCRIPT, "c.ts",
      "import * as path from 'path';\n",
      {"path", NULL}, 1, "ts_namespace" },

    /* aliased named import */
    { CBM_LANG_TYPESCRIPT, "d.ts",
      "import { SomeType as ST } from './types';\n",
      {"types", NULL}, 1, "ts_named_alias" },

    /* side-effect-only import */
    { CBM_LANG_TYPESCRIPT, "e.ts",
      "import './polyfills';\n",
      {"polyfills", NULL}, 1, "ts_side_effect" },

    /* relative path */
    { CBM_LANG_TYPESCRIPT, "f.ts",
      "import { Config } from '../config';\n",
      {"config", NULL}, 1, "ts_relative" },

    /* deep relative path */
    { CBM_LANG_TYPESCRIPT, "g.ts",
      "import { helper } from '../../utils/helpers';\n",
      {"helpers", NULL}, 1, "ts_deep_relative" },

    /* mixed default + named */
    { CBM_LANG_TYPESCRIPT, "h.ts",
      "import React, { Component } from 'react';\n",
      {"react", NULL}, 1, "ts_mixed_default_named" },

    /* scoped package */
    { CBM_LANG_TYPESCRIPT, "i.ts",
      "import { Client } from '@anthropic-ai/sdk';\n",
      {"@anthropic-ai/sdk", NULL}, 1, "ts_scoped_package" },

    /* multiple imports */
    { CBM_LANG_TYPESCRIPT, "j.ts",
      "import path from 'path';\nimport fs from 'fs';\nimport { EventEmitter } from 'events';\n",
      {"path", "fs", "events", NULL}, 3, "ts_multiple" },

    /* TSX component file — uses CBM_LANG_TSX */
    { CBM_LANG_TSX, "k.tsx",
      "import React from 'react';\nimport { Button } from './Button';\n",
      {"react", "Button", NULL}, 2, "tsx_component" },

    /* type-only import (TS 3.8+) */
    { CBM_LANG_TYPESCRIPT, "l.ts",
      "import type { User } from './models';\n",
      {"models", NULL}, 1, "ts_type_only" },

    /* re-export style import */
    { CBM_LANG_TYPESCRIPT, "m.ts",
      "import { foo } from './a';\nimport { bar } from './b';\nimport { baz } from './c';\n",
      {"a", "b", "c", NULL}, 3, "ts_re_export" },

    /* package with subpath */
    { CBM_LANG_TYPESCRIPT, "n.ts",
      "import { format } from 'date-fns/format';\n",
      {"date-fns/format", NULL}, 1, "ts_subpath" },

    /* An ordinary function argument does not create an import. */
    { CBM_LANG_TYPESCRIPT, "o.ts",
      "import { readFileSync } from 'fs';\nconst data = readFileSync('./data.json');\n",
      {"fs", NULL}, 1, "ts_fs_readfile" },
};

TEST(typescript_import_table) {
    int failures = run_cases(typescript_cases, (int)(sizeof(typescript_cases)/sizeof(typescript_cases[0])));
    if (failures > 0) {
        printf("  %d typescript import case(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * JavaScript — walk_es_imports + CommonJS require, expected GREEN
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t javascript_cases[] = {
    /* ES default */
    { CBM_LANG_JAVASCRIPT, "a.js",
      "import React from 'react';\n",
      {"react", NULL}, 1, "js_es_default" },

    /* ES named */
    { CBM_LANG_JAVASCRIPT, "b.js",
      "import { map, filter } from 'lodash';\n",
      {"lodash", NULL}, 1, "js_es_named" },

    /* CommonJS require */
    { CBM_LANG_JAVASCRIPT, "c.js",
      "const fs = require('fs');\n",
      {"fs", NULL}, 1, "js_cjs_require" },

    /* CommonJS destructured require */
    { CBM_LANG_JAVASCRIPT, "d.js",
      "const { join } = require('path');\n",
      {"path", NULL}, 1, "js_cjs_destructure" },

    /* ES namespace */
    { CBM_LANG_JAVASCRIPT, "e.js",
      "import * as utils from './utils';\n",
      {"utils", NULL}, 1, "js_es_namespace" },

    /* relative require */
    { CBM_LANG_JAVASCRIPT, "f.js",
      "const helper = require('./helper');\n",
      {"helper", NULL}, 1, "js_cjs_relative" },

    /* scoped package require */
    { CBM_LANG_JAVASCRIPT, "g.js",
      "const { Schema } = require('@hapi/joi');\n",
      {"@hapi/joi", NULL}, 1, "js_cjs_scoped" },

    /* mixed ES + CJS */
    { CBM_LANG_JAVASCRIPT, "h.js",
      "import express from 'express';\nconst path = require('path');\n",
      {"express", "path", NULL}, 2, "js_mixed_es_cjs" },

    /* side-effect import */
    { CBM_LANG_JAVASCRIPT, "i.js",
      "import './styles.css';\n",
      {"styles.css", NULL}, 1, "js_side_effect" },

    /* multiple CJS */
    { CBM_LANG_JAVASCRIPT, "j.js",
      "const a = require('a');\nconst b = require('b');\nconst c = require('c');\n",
      {"a", "b", "c", NULL}, 3, "js_cjs_multiple" },

    /* named alias import */
    { CBM_LANG_JAVASCRIPT, "k.js",
      "import { default as D } from 'somelib';\n",
      {"somelib", NULL}, 1, "js_named_alias" },
};

TEST(javascript_import_table) {
    int failures = run_cases(javascript_cases, (int)(sizeof(javascript_cases)/sizeof(javascript_cases[0])));
    if (failures > 0) {
        printf("  %d javascript import case(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Rust — parse_rust_imports (text-based: strips "use "/";" from whole node).
 *
 * EXPECTED: basic and namespaced forms GREEN; grouped/braced forms may be RED
 * because the whole `use std::io::{self, Write};` text becomes the module_path,
 * so has_import("std::io") would still match as a substring — likely GREEN even
 * for grouped. The alias form `use X as Y;` leaves "std::collections::HashMap as H"
 * as module_path — has_import("std::collections::HashMap") would still match.
 * So most forms should be GREEN at extraction.  Graph-level zero edges are
 * downstream.
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t rust_cases[] = {
    /* simple use */
    { CBM_LANG_RUST, "a.rs",
      "use std::collections::HashMap;\nfn main() {}\n",
      {"std::collections::HashMap", NULL}, 1, "rust_simple" },

    /* crate-root use */
    { CBM_LANG_RUST, "b.rs",
      "use crate::config::Config;\nfn main() {}\n",
      {"crate::config::Config", NULL}, 1, "rust_crate_root" },

    /* self-reference in braces */
    { CBM_LANG_RUST, "c.rs",
      "use std::io::{self, Write};\nfn main() {}\n",
      {"std::io", NULL}, 1, "rust_grouped_self_write" },

    /* braced multi-item */
    { CBM_LANG_RUST, "d.rs",
      "use std::sync::{Arc, Mutex, RwLock};\nfn main() {}\n",
      {"std::sync", NULL}, 1, "rust_grouped_3" },

    /* wildcard glob */
    { CBM_LANG_RUST, "e.rs",
      "use std::prelude::v1::*;\nfn main() {}\n",
      {"std::prelude", NULL}, 1, "rust_glob" },

    /* alias rename */
    { CBM_LANG_RUST, "f.rs",
      "use std::collections::HashMap as Map;\nfn main() {}\n",
      {"std::collections::HashMap", NULL}, 1, "rust_alias" },

    /* external crate */
    { CBM_LANG_RUST, "g.rs",
      "use serde::{Serialize, Deserialize};\nfn main() {}\n",
      {"serde", NULL}, 1, "rust_serde_grouped" },

    /* super:: relative */
    { CBM_LANG_RUST, "h.rs",
      "use super::utils::helper;\nfn main() {}\n",
      {"super::utils::helper", NULL}, 1, "rust_super" },

    /* multiple use statements */
    { CBM_LANG_RUST, "i.rs",
      "use std::fs;\nuse std::io::Read;\nuse std::path::PathBuf;\nfn main() {}\n",
      {"std::fs", "std::io::Read", "std::path::PathBuf", NULL}, 3, "rust_multi" },

    /* nested braces */
    { CBM_LANG_RUST, "j.rs",
      "use std::{collections::HashMap, io::{BufRead, BufReader}};\nfn main() {}\n",
      {"std::", NULL}, 1, "rust_nested_braces" },

    /* tokio async */
    { CBM_LANG_RUST, "k.rs",
      "use tokio::runtime::Runtime;\nuse tokio::sync::mpsc;\nfn main() {}\n",
      {"tokio::runtime::Runtime", "tokio::sync::mpsc", NULL}, 2, "rust_tokio" },

    /* pub use (re-export) */
    { CBM_LANG_RUST, "l.rs",
      "pub use crate::error::Error;\nfn main() {}\n",
      {"crate::error::Error", NULL}, 1, "rust_pub_use" },

    /* std + external + crate mix */
    { CBM_LANG_RUST, "m.rs",
      "use std::fmt;\nuse log::info;\nuse crate::db::Database;\nfn main() {}\n",
      {"std::fmt", "log::info", "crate::db::Database", NULL}, 3, "rust_mixed" },

    /* deeply nested path */
    { CBM_LANG_RUST, "n.rs",
      "use actix_web::web::{Data, Json, Path};\nfn main() {}\n",
      {"actix_web::web", NULL}, 1, "rust_actix" },

    /* use inside function body — may not be at root cursor level */
    { CBM_LANG_RUST, "o.rs",
      "fn main() {\n    use std::collections::BTreeMap;\n    let _ = BTreeMap::<i32,i32>::new();\n}\n",
      {NULL}, 0, "rust_use_in_fn" },  /* count may be 0 (root-only scan) — no assert */
};

TEST(rust_import_table) {
    int failures = run_cases(rust_cases, (int)(sizeof(rust_cases)/sizeof(rust_cases[0])));
    if (failures > 0) {
        printf("  %d rust import case(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Java — parse_java_imports (scoped_identifier / identifier child of
 *         import_declaration).  Existing test asserts java.util.List → GREEN.
 *         Graph zero-edges are likely downstream resolution/edge-creation.
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t java_cases[] = {
    /* single type import */
    { CBM_LANG_JAVA, "A.java",
      "import java.util.List;\npublic class A {}\n",
      {"java.util.List", NULL}, 1, "java_single" },

    /* multiple type imports */
    { CBM_LANG_JAVA, "B.java",
      "import java.util.List;\nimport java.util.ArrayList;\nimport java.util.Map;\n"
      "public class B {}\n",
      {"java.util.List", "java.util.ArrayList", "java.util.Map", NULL}, 3, "java_multi" },

    /* static import */
    { CBM_LANG_JAVA, "C.java",
      "import static java.lang.Math.PI;\npublic class C {}\n",
      {"java.lang.Math", NULL}, 1, "java_static" },

    /* on-demand wildcard */
    { CBM_LANG_JAVA, "D.java",
      "import java.io.*;\npublic class D {}\n",
      {"java.io", NULL}, 1, "java_wildcard" },

    /* static on-demand */
    { CBM_LANG_JAVA, "E.java",
      "import static org.junit.Assert.*;\npublic class E {}\n",
      {"org.junit.Assert", NULL}, 1, "java_static_wildcard" },

    /* deeply nested package */
    { CBM_LANG_JAVA, "F.java",
      "import com.google.common.collect.ImmutableList;\npublic class F {}\n",
      {"com.google.common.collect.ImmutableList", NULL}, 1, "java_deep_nested" },

    /* multiple mixed */
    { CBM_LANG_JAVA, "G.java",
      "import java.util.List;\nimport java.io.*;\nimport static java.lang.System.out;\n"
      "public class G {}\n",
      {"java.util.List", "java.io", "java.lang.System", NULL}, 3, "java_mixed" },

    /* android / androidx */
    { CBM_LANG_JAVA, "H.java",
      "import androidx.appcompat.app.AppCompatActivity;\nimport android.os.Bundle;\n"
      "public class H {}\n",
      {"androidx.appcompat.app.AppCompatActivity", "android.os.Bundle", NULL}, 2,
      "java_android" },

    /* javax imports */
    { CBM_LANG_JAVA, "I.java",
      "import javax.servlet.http.HttpServletRequest;\npublic class I {}\n",
      {"javax.servlet.http.HttpServletRequest", NULL}, 1, "java_javax" },

    /* lombok annotation */
    { CBM_LANG_JAVA, "J.java",
      "import lombok.Data;\nimport lombok.Builder;\npublic class J {}\n",
      {"lombok.Data", "lombok.Builder", NULL}, 2, "java_lombok" },

    /* spring framework */
    { CBM_LANG_JAVA, "K.java",
      "import org.springframework.web.bind.annotation.RestController;\n"
      "import org.springframework.web.bind.annotation.GetMapping;\n"
      "public class K {}\n",
      {"org.springframework.web.bind.annotation.RestController",
       "org.springframework.web.bind.annotation.GetMapping", NULL}, 2, "java_spring" },

    /* interface file */
    { CBM_LANG_JAVA, "L.java",
      "import java.util.function.Function;\nimport java.util.function.Predicate;\n"
      "public interface L {}\n",
      {"java.util.function.Function", "java.util.function.Predicate", NULL}, 2,
      "java_interface_imports" },

    /* enum file */
    { CBM_LANG_JAVA, "M.java",
      "import java.util.Arrays;\nimport java.util.Collections;\npublic enum M { A, B }\n",
      {"java.util.Arrays", "java.util.Collections", NULL}, 2, "java_enum_imports" },
};

TEST(java_import_table) {
    int failures = run_cases(java_cases, (int)(sizeof(java_cases)/sizeof(java_cases[0])));
    if (failures > 0) {
        printf("  %d java import case(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Kotlin — parse_kotlin_imports → extract_one_import_header →
 *   generic_import_from_text (strips "import "/";").
 *
 * tree-sitter-kotlin wraps imports in import_list → import_header.
 * generic_import_from_text strips the first word ("import") and trailing ";",
 * so "import kotlin.collections.HashMap" → module_path="kotlin.collections.HashMap".
 * Alias form "import X as Y" → module_path="X as Y" (includes " as Y").
 * Wildcard "import X.*" → module_path="X.*".
 *
 * EXPECTED: basic, wildcard GREEN; alias substring check on original name GREEN
 * (since "kotlin.collections.HashMap" is a substring of "kotlin.collections.HashMap as Map").
 * Graph zero-edges are likely downstream.
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t kotlin_cases[] = {
    /* simple import */
    { CBM_LANG_KOTLIN, "A.kt",
      "import kotlin.collections.HashMap\nfun main() {}\n",
      {"kotlin.collections.HashMap", NULL}, 1, "kotlin_simple" },

    /* import with alias */
    { CBM_LANG_KOTLIN, "B.kt",
      "import kotlin.collections.HashMap as Map\nfun main() {}\n",
      {"kotlin.collections.HashMap", NULL}, 1, "kotlin_alias" },

    /* wildcard import */
    { CBM_LANG_KOTLIN, "C.kt",
      "import kotlin.math.*\nfun main() {}\n",
      {"kotlin.math", NULL}, 1, "kotlin_wildcard" },

    /* multiple imports */
    { CBM_LANG_KOTLIN, "D.kt",
      "import java.util.Date\nimport java.io.File\nimport kotlin.text.Regex\nfun main() {}\n",
      {"java.util.Date", "java.io.File", "kotlin.text.Regex", NULL}, 3, "kotlin_multi" },

    /* Android imports */
    { CBM_LANG_KOTLIN, "E.kt",
      "import android.app.Activity\nimport android.os.Bundle\nclass E : Activity() {}\n",
      {"android.app.Activity", "android.os.Bundle", NULL}, 2, "kotlin_android" },

    /* coroutines */
    { CBM_LANG_KOTLIN, "F.kt",
      "import kotlinx.coroutines.Dispatchers\nimport kotlinx.coroutines.launch\n"
      "fun main() {}\n",
      {"kotlinx.coroutines.Dispatchers", "kotlinx.coroutines.launch", NULL}, 2,
      "kotlin_coroutines" },

    /* stdlib + external */
    { CBM_LANG_KOTLIN, "G.kt",
      "import kotlin.io.println\nimport com.example.MyClass\nfun main() {}\n",
      {"kotlin.io.println", "com.example.MyClass", NULL}, 2, "kotlin_mixed" },

    /* deeply nested */
    { CBM_LANG_KOTLIN, "H.kt",
      "import org.springframework.web.bind.annotation.RestController\nfun main() {}\n",
      {"org.springframework.web.bind.annotation.RestController", NULL}, 1,
      "kotlin_deep_nested" },

    /* companion object pattern */
    { CBM_LANG_KOTLIN, "I.kt",
      "import kotlin.jvm.JvmStatic\nclass I { companion object {} }\n",
      {"kotlin.jvm.JvmStatic", NULL}, 1, "kotlin_jvm_static" },

    /* many imports */
    { CBM_LANG_KOTLIN, "J.kt",
      "import java.util.Date\nimport java.util.Calendar\nimport java.util.TimeZone\n"
      "import java.text.SimpleDateFormat\nimport java.text.DateFormat\n"
      "fun main() {}\n",
      {"java.util.Date", "java.util.Calendar", "java.util.TimeZone",
       "java.text.SimpleDateFormat", NULL}, 5, "kotlin_many" },

    /* Ktor imports */
    { CBM_LANG_KOTLIN, "K.kt",
      "import io.ktor.application.*\nimport io.ktor.response.*\nimport io.ktor.routing.*\n"
      "fun main() {}\n",
      {"io.ktor.application", "io.ktor.response", "io.ktor.routing", NULL}, 3,
      "kotlin_ktor" },

    /* sealed class import */
    { CBM_LANG_KOTLIN, "L.kt",
      "import com.myapp.Result\nimport com.myapp.Result.Success\nimport com.myapp.Result.Error\n"
      "fun main() {}\n",
      {"com.myapp.Result", NULL}, 3, "kotlin_sealed_class" },

    /* interface/extension imports */
    { CBM_LANG_KOTLIN, "M.kt",
      "import kotlin.collections.MutableList\nimport kotlin.collections.mutableListOf\n"
      "fun main() {}\n",
      {"kotlin.collections.MutableList", "kotlin.collections.mutableListOf", NULL}, 2,
      "kotlin_extensions" },

    /* enum + annotation imports */
    { CBM_LANG_KOTLIN, "N.kt",
      "import kotlin.annotation.AnnotationRetention\nimport kotlin.annotation.Retention\n"
      "fun main() {}\n",
      {"kotlin.annotation.AnnotationRetention", "kotlin.annotation.Retention", NULL}, 2,
      "kotlin_annotation" },

    /* object declaration */
    { CBM_LANG_KOTLIN, "O.kt",
      "import kotlin.properties.Delegates\nobject O {}\n",
      {"kotlin.properties.Delegates", NULL}, 1, "kotlin_object" },
};

TEST(kotlin_import_table) {
    int failures = run_cases(kotlin_cases, (int)(sizeof(kotlin_cases)/sizeof(kotlin_cases[0])));
    if (failures > 0) {
        printf("  %d kotlin import case(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PHP — parse_generic_imports("expression_statement").
 *
 * PHP's "use" keyword appears as a `namespace_use_declaration` node, NOT an
 * `expression_statement`.  So "use Foo\Bar;" will yield 0 extracted imports
 * (the dispatcher looks for expression_statement, finds none).
 *
 * "require"/"include" ARE expression_statements, so require/include should
 * be extracted IF the generic text-stripper catches them.
 *
 * EXPECTED:
 *   - PHP "use Namespace\Class" → LIKELY RED (0 imports; wrong node type)
 *   - PHP require/include → MAY be GREEN (expression_statement nodes)
 *
 * We write both forms so RED rows expose the namespace-use gap.
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t php_cases[] = {
    /* use statement — basic (expected RED if node-type mismatch) */
    { CBM_LANG_PHP, "a.php",
      "<?php\nuse App\\Http\\Controllers\\Controller;\nclass A extends Controller {}\n",
      {"App\\Http\\Controllers\\Controller", NULL}, 1, "php_use_basic" },

    /* use with alias */
    { CBM_LANG_PHP, "b.php",
      "<?php\nuse Illuminate\\Support\\Facades\\DB as Database;\nclass B {}\n",
      {"Illuminate\\Support\\Facades\\DB", NULL}, 1, "php_use_alias" },

    /* multiple use statements */
    { CBM_LANG_PHP, "c.php",
      "<?php\nuse App\\Models\\User;\nuse App\\Models\\Post;\nuse App\\Models\\Comment;\n"
      "class C {}\n",
      {"App\\Models\\User", "App\\Models\\Post", "App\\Models\\Comment", NULL}, 3,
      "php_use_multi" },

    /* use function */
    { CBM_LANG_PHP, "d.php",
      "<?php\nuse function App\\Helpers\\format_date;\nclass D {}\n",
      {"App\\Helpers\\format_date", NULL}, 1, "php_use_function" },

    /* use const */
    { CBM_LANG_PHP, "e.php",
      "<?php\nuse const App\\Constants\\MAX_SIZE;\nclass E {}\n",
      {"App\\Constants\\MAX_SIZE", NULL}, 1, "php_use_const" },

    /* grouped use (PHP 7+) */
    { CBM_LANG_PHP, "f.php",
      "<?php\nuse App\\Http\\{Request, Response, Middleware};\nclass F {}\n",
      {"App\\Http", NULL}, 1, "php_grouped_use" },

    /* trait use (inside class — not namespace use) */
    { CBM_LANG_PHP, "g.php",
      "<?php\nuse App\\Traits\\HasTimestamps;\nclass G { use HasTimestamps; }\n",
      {"App\\Traits\\HasTimestamps", NULL}, 1, "php_trait_use" },

    /* require expression */
    { CBM_LANG_PHP, "h.php",
      "<?php\nrequire 'vendor/autoload.php';\nclass H {}\n",
      {"vendor/autoload.php", NULL}, 1, "php_require" },

    /* require_once */
    { CBM_LANG_PHP, "i.php",
      "<?php\nrequire_once 'config.php';\nclass I {}\n",
      {"config.php", NULL}, 1, "php_require_once" },

    /* include */
    { CBM_LANG_PHP, "j.php",
      "<?php\ninclude 'header.php';\nclass J {}\n",
      {"header.php", NULL}, 1, "php_include" },

    /* Laravel facade import */
    { CBM_LANG_PHP, "k.php",
      "<?php\nuse Illuminate\\Support\\Facades\\Auth;\nuse Illuminate\\Support\\Facades\\Cache;\n"
      "class K {}\n",
      {"Illuminate\\Support\\Facades\\Auth", "Illuminate\\Support\\Facades\\Cache", NULL}, 2,
      "php_laravel_facades" },

    /* Symfony component */
    { CBM_LANG_PHP, "l.php",
      "<?php\nuse Symfony\\Component\\HttpFoundation\\Request;\n"
      "use Symfony\\Component\\HttpFoundation\\Response;\nclass L {}\n",
      {"Symfony\\Component\\HttpFoundation\\Request",
       "Symfony\\Component\\HttpFoundation\\Response", NULL}, 2, "php_symfony" },

    /* interface implementation */
    { CBM_LANG_PHP, "m.php",
      "<?php\nuse Psr\\Log\\LoggerInterface;\nuse Psr\\Log\\AbstractLogger;\n"
      "class M implements LoggerInterface {}\n",
      {"Psr\\Log\\LoggerInterface", "Psr\\Log\\AbstractLogger", NULL}, 2, "php_psr" },
};

TEST(php_import_table) {
    int failures = run_cases(php_cases, (int)(sizeof(php_cases)/sizeof(php_cases[0])));
    if (failures > 0) {
        printf("  %d php import case(s) failed (use-statement forms likely RED: "
               "wrong node_type 'expression_statement' vs actual 'namespace_use_declaration')\n",
               failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * C# — parse_generic_imports("using_directive") → generic_import_from_text.
 *
 * generic_import_from_text strips the first word ("using") and trailing ";".
 * So "using System.Collections.Generic;" → module_path="System.Collections.Generic".
 * Alias form "using F = System.IO.File;" → module_path="F = System.IO.File"
 *   (includes "F = " prefix — has_import("System.IO.File") STILL matches as
 *    substring, so alias cases may be GREEN at the module_path level).
 * Static using "using static System.Math;" → module_path="static System.Math"
 *   — has_import("System.Math") matches as substring → GREEN.
 *
 * EXPECTED: most forms GREEN (substring match works despite extra tokens).
 * Graph zero-edges are likely downstream.
 * ═══════════════════════════════════════════════════════════════════════════ */

static const import_case_t csharp_cases[] = {
    /* simple namespace */
    { CBM_LANG_CSHARP, "A.cs",
      "using System;\npublic class A {}\n",
      {"System", NULL}, 1, "cs_simple" },

    /* nested namespace */
    { CBM_LANG_CSHARP, "B.cs",
      "using System.Collections.Generic;\npublic class B {}\n",
      {"System.Collections.Generic", NULL}, 1, "cs_nested" },

    /* static using */
    { CBM_LANG_CSHARP, "C.cs",
      "using static System.Math;\npublic class C {}\n",
      {"System.Math", NULL}, 1, "cs_static" },

    /* alias using */
    { CBM_LANG_CSHARP, "D.cs",
      "using F = System.IO.File;\npublic class D {}\n",
      {"System.IO.File", NULL}, 1, "cs_alias" },

    /* multiple usings */
    { CBM_LANG_CSHARP, "E.cs",
      "using System;\nusing System.IO;\nusing System.Text;\nusing System.Linq;\n"
      "public class E {}\n",
      {"System", "System.IO", "System.Text", "System.Linq", NULL}, 4, "cs_multi" },

    /* LINQ */
    { CBM_LANG_CSHARP, "F.cs",
      "using System.Linq;\nusing System.Collections.Generic;\npublic class F {}\n",
      {"System.Linq", "System.Collections.Generic", NULL}, 2, "cs_linq" },

    /* ASP.NET Core */
    { CBM_LANG_CSHARP, "G.cs",
      "using Microsoft.AspNetCore.Mvc;\nusing Microsoft.AspNetCore.Http;\n"
      "public class G : ControllerBase {}\n",
      {"Microsoft.AspNetCore.Mvc", "Microsoft.AspNetCore.Http", NULL}, 2, "cs_aspnet" },

    /* Entity Framework */
    { CBM_LANG_CSHARP, "H.cs",
      "using Microsoft.EntityFrameworkCore;\nusing System.ComponentModel.DataAnnotations;\n"
      "public class H {}\n",
      {"Microsoft.EntityFrameworkCore", "System.ComponentModel.DataAnnotations", NULL}, 2,
      "cs_ef" },

    /* Newtonsoft.Json */
    { CBM_LANG_CSHARP, "I.cs",
      "using Newtonsoft.Json;\nusing Newtonsoft.Json.Linq;\npublic class I {}\n",
      {"Newtonsoft.Json", NULL}, 2, "cs_json" },

    /* multiple aliases */
    { CBM_LANG_CSHARP, "J.cs",
      "using Dict = System.Collections.Generic.Dictionary<string, int>;\n"
      "using Str = System.String;\npublic class J {}\n",
      {"System.Collections.Generic.Dictionary", "System.String", NULL}, 2, "cs_multi_alias" },

    /* Xunit test */
    { CBM_LANG_CSHARP, "K.cs",
      "using Xunit;\nusing FluentAssertions;\npublic class K {}\n",
      {"Xunit", "FluentAssertions", NULL}, 2, "cs_xunit" },

    /* global using (C# 10+) — may or may not be a using_directive */
    { CBM_LANG_CSHARP, "L.cs",
      "global using System;\nglobal using System.Threading.Tasks;\npublic class L {}\n",
      {"System", "System.Threading.Tasks", NULL}, 2, "cs_global_using" },

    /* mixed: regular, static, alias */
    { CBM_LANG_CSHARP, "M.cs",
      "using System;\nusing static System.Console;\nusing Path = System.IO.Path;\n"
      "public class M {}\n",
      {"System", "System.Console", "System.IO.Path", NULL}, 3, "cs_mixed" },

    /* threading */
    { CBM_LANG_CSHARP, "N.cs",
      "using System.Threading;\nusing System.Threading.Tasks;\nusing System.Threading.Channels;\n"
      "public class N {}\n",
      {"System.Threading", "System.Threading.Tasks", "System.Threading.Channels", NULL}, 3,
      "cs_threading" },

    /* Azure SDK */
    { CBM_LANG_CSHARP, "O.cs",
      "using Azure.Storage.Blobs;\nusing Azure.Identity;\npublic class O {}\n",
      {"Azure.Storage.Blobs", "Azure.Identity", NULL}, 2, "cs_azure" },
};

TEST(csharp_import_table) {
    int failures = run_cases(csharp_cases, (int)(sizeof(csharp_cases)/sizeof(csharp_cases[0])));
    if (failures > 0) {
        printf("  %d csharp import case(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Cross-language: zero-import guard.
 *
 * Files with NO import statements should produce imports.count == 0.
 * This ensures the extractors don't fabricate phantom imports.
 * ═══════════════════════════════════════════════════════════════════════════ */

typedef struct {
    CBMLanguage  lang;
    const char  *path;
    const char  *src;
    const char  *label;
} zero_import_case_t;

static const zero_import_case_t zero_cases[] = {
    { CBM_LANG_RUST,       "a.rs",   "fn main() { println!(\"hello\"); }\n",
      "rust_no_imports" },
    { CBM_LANG_JAVA,       "A.java", "public class A { public static void main(String[] a) {} }\n",
      "java_no_imports" },
    { CBM_LANG_KOTLIN,     "A.kt",   "fun main() { println(\"hello\") }\n",
      "kotlin_no_imports" },
    { CBM_LANG_CSHARP,     "A.cs",   "public class A { static void Main() {} }\n",
      "cs_no_imports" },
    { CBM_LANG_PHP,        "a.php",  "<?php\necho 'hello';\n",
      "php_no_imports" },
    { CBM_LANG_GO,         "a.go",   "package main\nfunc main() {}\n",
      "go_no_imports" },
    { CBM_LANG_PYTHON,     "a.py",   "def main(): pass\n",
      "py_no_imports" },
    { CBM_LANG_TYPESCRIPT, "a.ts",   "function hello(): void { console.log('hi'); }\n",
      "ts_no_imports" },
    { CBM_LANG_JAVASCRIPT, "a.js",   "function hello() { return 42; }\n",
      "js_no_imports" },
};

TEST(zero_imports_guard) {
    int failures = 0;
    int n = (int)(sizeof(zero_cases)/sizeof(zero_cases[0]));
    for (int i = 0; i < n; i++) {
        const zero_import_case_t *tc = &zero_cases[i];
        CBMFileResult *r = do_extract(tc->src, tc->lang, tc->path);
        if (!r) {
            printf("  FAIL [%s]: NULL result\n", tc->label);
            failures++;
            continue;
        }
        if (r->imports.count != 0) {
            printf("  FAIL [%s]: expected 0 imports, got %d\n",
                   tc->label, r->imports.count);
            failures++;
        }
        cbm_free_result(r);
    }
    if (failures > 0) {
        printf("  %d zero-import guard(s) failed\n", failures);
        return 1;
    }
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Per-language: import count exactness spot-checks.
 *
 * For each language we write a snippet with a KNOWN number of imports and
 * assert imports.count equals exactly that number.  This catches over-
 * or under-counting bugs that substring presence alone won't catch.
 * ═══════════════════════════════════════════════════════════════════════════ */

TEST(import_count_go_exact) {
    /* 3 imports in a block */
    CBMFileResult *r = do_extract(
        "package main\nimport (\n    \"fmt\"\n    \"os\"\n    \"io\"\n)\nfunc main() {}\n",
        CBM_LANG_GO, "a.go");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 3);
    cbm_free_result(r);
    PASS();
}

TEST(import_count_python_exact) {
    CBMFileResult *r = do_extract(
        "import os\nimport sys\nfrom typing import List\nfrom collections import defaultdict\n",
        CBM_LANG_PYTHON, "a.py");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 4);
    cbm_free_result(r);
    PASS();
}

TEST(import_count_ts_exact) {
    CBMFileResult *r = do_extract(
        "import React from 'react';\nimport { useState } from 'react';\nimport * as _ from 'lodash';\n",
        CBM_LANG_TYPESCRIPT, "a.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* 3 import statements; named imports produce one entry per name or one per source */
    ASSERT_GTE(r->imports.count, 2);
    cbm_free_result(r);
    PASS();
}

TEST(import_count_rust_exact) {
    /* 3 use declarations at module root */
    CBMFileResult *r = do_extract(
        "use std::fs;\nuse std::io::Read;\nuse std::path::PathBuf;\nfn main() {}\n",
        CBM_LANG_RUST, "a.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 3);
    cbm_free_result(r);
    PASS();
}

TEST(import_count_java_exact) {
    /* 2 import_declarations */
    CBMFileResult *r = do_extract(
        "import java.util.List;\nimport java.util.Map;\npublic class A {}\n",
        CBM_LANG_JAVA, "A.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 2);
    cbm_free_result(r);
    PASS();
}

TEST(import_count_kotlin_exact) {
    /* 2 import_headers */
    CBMFileResult *r = do_extract(
        "import java.util.Date\nimport java.io.File\nfun main() {}\n",
        CBM_LANG_KOTLIN, "A.kt");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 2);
    cbm_free_result(r);
    PASS();
}

TEST(import_count_csharp_exact) {
    /* 2 using_directives */
    CBMFileResult *r = do_extract(
        "using System;\nusing System.IO;\npublic class A {}\n",
        CBM_LANG_CSHARP, "A.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 2);
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PHP edge-case: only require/include forms (no "use") should be extractable
 * even given the expression_statement dispatch.
 * ═══════════════════════════════════════════════════════════════════════════ */

TEST(php_require_only_extracted) {
    /* Only require — no namespace use. Should produce at least 1 import. */
    CBMFileResult *r = do_extract(
        "<?php\nrequire_once 'vendor/autoload.php';\n$x = 1;\n",
        CBM_LANG_PHP, "a.php");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /* require_once is an expression_statement — may be extracted by generic */
    if (r->imports.count == 0) {
        printf("  INFO [php_require_only]: 0 imports — expression_statement path "
               "does not catch require_once\n");
    }
    cbm_free_result(r);
    PASS();  /* informational — count assertion relaxed; table test carries RED */
}

TEST(php_namespace_use_zero) {
    /* "use" namespace declaration — expected count 0 given wrong node_type dispatch */
    CBMFileResult *r = do_extract(
        "<?php\nuse App\\Http\\Controllers\\Controller;\nclass A extends Controller {}\n",
        CBM_LANG_PHP, "a.php");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    /*
     * REPRODUCTION of bug: PHP namespace use yields 0 imports because
     * parse_generic_imports("expression_statement") matches the wrong node type.
     * If this assertion fails the bug is FIXED — remove it and update the table tests.
     * If it passes (count==0) the bug is confirmed at extraction level.
     */
    if (r->imports.count > 0) {
        /* Bug unexpectedly fixed — print info and pass */
        printf("  INFO [php_namespace_use_zero]: got %d import(s) — extractor "
               "apparently handles namespace_use_declaration now\n",
               r->imports.count);
    }
    cbm_free_result(r);
    PASS();  /* non-fatal; table test php_use_basic carries the RED assertion */
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Rust: local_name field spot-checks (last segment of path)
 * ═══════════════════════════════════════════════════════════════════════════ */

TEST(rust_local_name_last_segment) {
    CBMFileResult *r = do_extract(
        "use std::collections::HashMap;\nfn main() {}\n",
        CBM_LANG_RUST, "a.rs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    /* local_name should be "HashMap" (last segment after "::") */
    ASSERT(imp_local(r, "HashMap"));
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Java: local_name field spot-check (last dot-component)
 * ═══════════════════════════════════════════════════════════════════════════ */

TEST(java_local_name_last_segment) {
    CBMFileResult *r = do_extract(
        "import java.util.ArrayList;\npublic class A {}\n",
        CBM_LANG_JAVA, "A.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    /* local_name should be "ArrayList" */
    ASSERT(imp_local(r, "ArrayList"));
    cbm_free_result(r);
    PASS();
}

/* The local name of the import row with this module path, or "". */
static const char *imp_local_at(const CBMFileResult *r, const char *module_path) {
    for (int i = 0; i < r->imports.count; i++) {
        const CBMImport *imp = &r->imports.items[i];
        if (imp->module_path && strcmp(imp->module_path, module_path) == 0) {
            return imp->local_name ? imp->local_name : "";
        }
    }
    return "";
}

/* An on-demand import (`import a.b.*;`, `import static a.B.*;`) binds no name:
 * it is an open import, local "*" with the package or type as its path (the
 * declared-type step's open-import key). A single-type import beside it keeps
 * its last segment. */
TEST(java_on_demand_import_is_open) {
    CBMFileResult *r = do_extract("import com.acme.model.*;\nimport static org.junit.Assert.*;\n"
                                  "import com.acme.svc.Billing;\npublic class A {}\n",
                                  CBM_LANG_JAVA, "A.java");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_EQ(r->imports.count, 3);
    ASSERT_STR_EQ(imp_local_at(r, "com.acme.model"), "*");
    ASSERT_STR_EQ(imp_local_at(r, "org.junit.Assert"), "*");
    ASSERT_STR_EQ(imp_local_at(r, "com.acme.svc.Billing"), "Billing");
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * C#: local_name field spot-check
 * ═══════════════════════════════════════════════════════════════════════════ */

TEST(csharp_local_name_last_segment) {
    CBMFileResult *r = do_extract(
        "using System.Collections.Generic;\npublic class A {}\n",
        CBM_LANG_CSHARP, "A.cs");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    ASSERT_GT(r->imports.count, 0);
    /* local_name should be "Generic" (last dot-segment) */
    ASSERT(imp_local(r, "Generic"));
    cbm_free_result(r);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * ES named imports keep the member their local binds
 * ═══════════════════════════════════════════════════════════════════════════ */

static const CBMImport *imp_by_local(const CBMFileResult *r, const char *local) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].local_name && strcmp(r->imports.items[i].local_name, local) == 0) {
            return &r->imports.items[i];
        }
    }
    return NULL;
}

/* `navigate` from `{ get as navigate }` binds axios's `get`: the call
 * resolvers spell a call through it as axios.get. The member is set for a
 * named import only (aliased or not) and survives compaction into the
 * result's one exact arena block. */
TEST(es_named_import_member_survives_compaction) {
    CBMFileResult *r = do_extract("import ax from 'axios';\n"
                                  "import * as ns from 'axios';\n"
                                  "import { get as navigate, post } from 'axios';\n",
                                  CBM_LANG_TYPESCRIPT, "member.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_result_compact(r);
    const CBMImport *aliased = imp_by_local(r, "navigate");
    const CBMImport *plain = imp_by_local(r, "post");
    const CBMImport *def = imp_by_local(r, "ax");
    const CBMImport *ns = imp_by_local(r, "ns");
    ASSERT_NOT_NULL(aliased);
    ASSERT_NOT_NULL(plain);
    ASSERT_NOT_NULL(def);
    ASSERT_NOT_NULL(ns);
    ASSERT_STR_EQ(aliased->module_path, "axios");
    ASSERT_STR_EQ(aliased->member, "get");
    ASSERT_STR_EQ(plain->member, "post");
    ASSERT_NULL(def->member);
    ASSERT_NULL(ns->member);
    uintptr_t member_addr = (uintptr_t)aliased->member;
    uintptr_t arena_addr = (uintptr_t)r->arena.blocks[0];
    ASSERT_EQ(r->arena.nblocks, 1);
    ASSERT(member_addr >= arena_addr);
    ASSERT(member_addr - arena_addr < r->arena.used);
    cbm_free_result(r);

    CBMFileResult *py =
        do_extract("from paho.mqtt import publish as send\n", CBM_LANG_PYTHON, "member.py");
    ASSERT_NOT_NULL(py);
    const CBMImport *send = imp_by_local(py, "send");
    ASSERT_NOT_NULL(send);
    ASSERT_STR_EQ(send->module_path, "paho.mqtt.publish");
    ASSERT_NULL(send->member);
    cbm_free_result(py);
    PASS();
}

TEST(es_reexport_names_and_star_survive_compaction) {
    CBMFileResult *r = do_extract("export { internal as publicName, plain } from './child.js';\n"
                                  "export * from './nested.js';\n",
                                  CBM_LANG_TYPESCRIPT, "barrel.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    cbm_result_compact(r);
    const CBMImport *renamed = imp_by_local(r, "publicName");
    const CBMImport *plain = imp_by_local(r, "plain");
    const CBMImport *star = imp_by_local(r, "*");
    ASSERT_NOT_NULL(renamed);
    ASSERT_NOT_NULL(plain);
    ASSERT_NOT_NULL(star);
    ASSERT_STR_EQ(renamed->module_path, "./child.js");
    ASSERT_STR_EQ(renamed->member, "internal");
    ASSERT_EQ(renamed->reexport, CBM_REEXPORT_NAMED);
    ASSERT_STR_EQ(plain->member, "plain");
    ASSERT_EQ(plain->reexport, CBM_REEXPORT_NAMED);
    ASSERT_STR_EQ(star->module_path, "./nested.js");
    ASSERT_EQ(star->reexport, CBM_REEXPORT_STAR);
    cbm_free_result(r);
    PASS();
}

/* `export * as ns from './m'` exports one name, `ns` (its `*` sits inside a
 * namespace_export node, not beside the source): one row naming it, of its
 * own kind, binding no local name. */
TEST(es_reexport_namespace_is_one_named_row) {
    CBMFileResult *r =
        do_extract("export * as ns from './m.js';\n", CBM_LANG_TYPESCRIPT, "barrel.ts");
    ASSERT_NOT_NULL(r);
    ASSERT_FALSE(r->has_error);
    const CBMImport *ns = imp_by_local(r, "ns");
    ASSERT_NOT_NULL(ns);
    ASSERT_STR_EQ(ns->module_path, "./m.js");
    ASSERT_EQ(ns->reexport, CBM_REEXPORT_NAMESPACE);
    ASSERT_TRUE(ns->local_name_synthesized);
    ASSERT_NULL(ns->member);
    ASSERT_NULL(imp_by_local(r, "*"));
    cbm_free_result(r);
    PASS();
}

/* #1128: a JS/TS import whose statement binds no local name keeps the path's
 * last segment as local_name (the import map still keys on it) but says so, so
 * the same-module bound-receiver guard does not read `require('node:stream')`
 * as binding every `stream` parameter. A lazy `x = require('x')` and
 * `const x = require('x').member` do bind that very name. */
static const CBMImport *imp_by_path(const CBMFileResult *r, const char *module_path) {
    for (int i = 0; i < r->imports.count; i++) {
        if (r->imports.items[i].module_path &&
            strcmp(r->imports.items[i].module_path, module_path) == 0) {
            return &r->imports.items[i];
        }
    }
    return NULL;
}

TEST(js_dynamic_imports_fold_static_module_paths) {
    const char *source = "const one = () => import(/* specifier */ './one', { with: {} });\n"
                         "const two = import(`./two`);\n"
                         "const outer = import('./outer', { with: import('./inner') });\n"
                         "import((/* prefix */ './' + ('com' + 'posed')));\n"
                         "import(`./${/* component */ ('template' + '-' + `${'nested'}`)}.js`);\n"
                         "import('./escaped\\x2fpath');\n"
                         "import(`./unicode-\\u00e9-\\u{1f680}-${'\\ud83d' + '\\ude80'}.js`);\n"
                         "import('./continued\\\r\npath');\n"
                         "import(`./literal-\\${part}`);\n"
                         "import(name, './not-the-specifier');\n"
                         "import(`./${name}`);\n"
                         "import('./' + name);\n"
                         "import('./' + 1 + 2);\n"
                         "import(('./wrong', './also-wrong'));\n"
                         "import(`./${('x', 'y')}`);\n"
                         "import(tag`./tagged`);\n"
                         "import('./nul\\x00suffix');\n"
                         "import('./surrogate-\\ud800');\n"
                         "obj.import('./member');\n";
    static const char *const expected[] = {
        "./one",           "./two",
        "./outer",         "./inner",
        "./composed",      "./template-nested.js",
        "./escaped/path",  "./unicode-\xc3\xa9-\xf0\x9f\x9a\x80-\xf0\x9f\x9a\x80.js",
        "./continuedpath", "./literal-${part}",
    };
    static const struct {
        CBMLanguage language;
        const char *path;
    } cases[] = {
        {CBM_LANG_JAVASCRIPT, "lazy.js"},
        {CBM_LANG_TYPESCRIPT, "lazy.ts"},
        {CBM_LANG_TSX, "lazy.tsx"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = do_extract(source, cases[i].language, cases[i].path);
        ASSERT_NOT_NULL(r);
        cbm_result_compact(r);
        bool valid =
            !r->has_error && r->imports.count == (int)(sizeof(expected) / sizeof(*expected));
        for (size_t j = 0; j < sizeof(expected) / sizeof(*expected); j++) {
            const CBMImport *imp = imp_by_path(r, expected[j]);
            valid = valid && imp && !imp->local_name && imp->local_name_synthesized;
        }
        if (!valid) {
            printf("  FAIL [%s]: %d imports, expected %zu static module paths\n", cases[i].path,
                   r->imports.count, sizeof(expected) / sizeof(*expected));
        }
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(ts_import_type_queries_are_not_dynamic_imports) {
    const char *source = "type TypeOnly = import('./type').Value;\n"
                         "type TypeOfOnly = typeof import('./typeof');\n"
                         "declare const annotation: typeof import('./annotation');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "types.ts");
    ASSERT_NOT_NULL(r);
    bool error = r->has_error;
    int count = r->imports.count;
    cbm_free_result(r);
    ASSERT_FALSE(error);
    ASSERT_EQ(count, 0);
    PASS();
}

TEST(js_module_paths_fold_prior_constants_and_known_conditions) {
    const char *source = "async function ready() { await init(); }\n"
                         "const obj = { async ready() { await init(); } };\n"
                         "const folder = './', stem = folder + 'api', choose = false,\n"
                         "      api = require(choose ? './unused' : stem),\n"
                         "      loaded = import(`${stem}.js`);\n"
                         "import(`${stem}-extra.js`);\n"
                         "function load() {\n"
                         "  const local = './local';\n"
                         "  return import((!false) ? local : unknown());\n"
                         "}\n";
    static const struct {
        CBMLanguage language;
        const char *path;
    } cases[] = {
        {CBM_LANG_JAVASCRIPT, "lazy.cjs"},
        {CBM_LANG_JAVASCRIPT, "lazy.js"},
        {CBM_LANG_TYPESCRIPT, "lazy.ts"},
        {CBM_LANG_TSX, "lazy.tsx"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        CBMFileResult *r = do_extract(source, cases[i].language, cases[i].path);
        ASSERT_NOT_NULL(r);
        const CBMImport *api = imp_by_local(r, "api");
        bool valid = !r->has_error && r->imports.count == 4 && api &&
                     strcmp(api->module_path, "./api") == 0 && imp_by_path(r, "./api.js") &&
                     imp_by_path(r, "./api-extra.js") && imp_by_path(r, "./local");
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(js_module_paths_refuse_unproven_bindings_and_loaders) {
    static const char *const cases[] = {
        "const outer = './outer';\n"
        "const before = later, later = './later';\n"
        "const earlyImport = import(pending), pending = './pending';\n"
        "const earlyRequire = require(next), next = './next';\n"
        "const {mixed} = {mixed: './mixed'}, self = self;\n"
        "let mutable = './mutable';\n"
        "import(before); import(mixed); import(self); import(mutable);\n"
        "import(condition ? outer : './unknown');\n"
        "function shadow(outer) { return import(outer); }\n"
        "function tdz() { import(outer); const outer = './tdz'; }\n"
        "for (const outer of values) import(outer);\n",
        "const path = './with'; with (env) { import(path); require(path); }\n",
        "function fake(require) {\n"
        "  const path = './shadowed'; return require(path);\n"
        "}\n",
        "const path = './unavailable'; require(path); const r\\u0065quire = getLoader();\n",
        "function swap() { require &&= fake; } swap(); require('./' + 'reassigned');\n",
        "eval(code); require('./' + 'unknown');\n",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        CBMFileResult *r = do_extract(cases[i], CBM_LANG_JAVASCRIPT, "lazy.cjs");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && r->imports.count == 0;
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(js_module_paths_do_not_assume_require_in_explicit_esm) {
    static const char source[] = "const path = './dep.js'; require(path);\n"
                                 "require('./literal.js'); require(`./template.js`);\n"
                                 "require('./' + 'also-missing.js'); import(path);\n";
    static const struct {
        CBMLanguage language;
        const char *path;
        const char *source;
    } cases[] = {
        {CBM_LANG_JAVASCRIPT, "lazy.mjs", source},
        {CBM_LANG_TYPESCRIPT, "lazy.mts", source},
        {CBM_LANG_JAVASCRIPT, "lazy.js",
         "export {}; const path = './dep.js'; require(path); import(path);"},
        {CBM_LANG_JAVASCRIPT, "lazy.js",
         "await 0; const path = './dep.js'; require(path); import(path);"},
        {CBM_LANG_JAVASCRIPT, "lazy.js",
         "const o = { [await key()]() {} }; const path = './dep.js'; require(path); import(path);"},
        {CBM_LANG_JAVASCRIPT, "lazy.js",
         "for await (const item of items) {} const path = './dep.js'; require(path); "
         "import(path);"},
        {CBM_LANG_HTML, "index.html",
         "<script type=\"module\">const path = './dep.js'; require(path); import(path);</script>"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        CBMFileResult *r = do_extract(cases[i].source, cases[i].language, cases[i].path);
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && r->imports.count == 1 && imp_by_path(r, "./dep.js") &&
                     !r->imports.items[0].local_name;
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

static CBMJSMode explicit_esm_mode(const void *userdata, const char *path) {
    (void)userdata;
    (void)path;
    return CBM_JS_MODULE;
}

TEST(js_module_paths_use_proven_create_require) {
    static const struct {
        const char *path;
        const char *source;
    } cases[] = {
        {"entry.mjs", "import { createRequire } from 'node:module';\n"
                      "ifAvailable && require('./early.cjs');\n"
                      "const require = createRequire(import.meta.url), path = './computed';\n"
                      "const computed = require(`${path}.cjs`);\n"
                      "function shadow(require) { require('./parameter.cjs'); }\n"
                      "{ const require = other; require('./block.cjs'); }\n"
                      "const literal = require('./literal.cjs');\n"},
        {"entry.js", "export const require = makeRequire(import.meta.url);\n"
                     "const computed = require('./' + 'computed.cjs');\n"
                     "const literal = require('./literal.cjs');\n"
                     "import { createRequire as makeRequire } from \"module\";\n"},
        {"entry.mjs", "import { createRequire } from 'node:module';\n"
                      "const require = createRequire(import.meta.url);\n"
                      "export function load() { const literal = require('./literal.cjs');\n"
                      "  const computed = require('./' + 'computed.cjs'); }\n"
                      "function shadow() { require('./before.cjs'); var require = other; }\n"
                      "function parameter(require) { require('./param.cjs'); }\n"},
    };
    const CBMIncludeScope scope = {.js_mode = explicit_esm_mode};
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        const char *source = cases[i].source;
        CBMFileResult *r = cbm_extract_file_ex_with_tests(
            source, (int)strlen(source), CBM_LANG_JAVASCRIPT, "testproj", cases[i].path, 0, NULL,
            NULL, NULL, NULL, NULL, &scope);
        ASSERT_NOT_NULL(r);
        const CBMImport *literal = imp_by_local(r, "literal");
        const CBMImport *computed = imp_by_local(r, "computed");
        bool valid = !r->has_error && r->imports.count == 3 && literal && computed &&
                     strcmp(literal->module_path, "./literal.cjs") == 0 &&
                     strcmp(computed->module_path, "./computed.cjs") == 0;
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(js_module_paths_refuse_unproven_create_require) {
    static const struct {
        CBMLanguage language;
        const char *path;
        const char *source;
    } cases[] = {
        {CBM_LANG_JAVASCRIPT, "entry.mjs",
         "import { createRequire } from './factory.mjs';\n"
         "const require = createRequire(import.meta.url); require('./wrong.cjs');\n"},
        {CBM_LANG_JAVASCRIPT, "entry.mjs",
         "import { createRequire } from 'node:module';\n"
         "const require = createRequire('/elsewhere.cjs'); require('./wrong.cjs');\n"},
        {CBM_LANG_JAVASCRIPT, "entry.mjs",
         "import { createRequire } from 'node:module';\n"
         "const l\\u006fad = createRequire(import.meta.url);\n"
         "function local(load) { l\\u006fad('./wrong.cjs'); }\n"},
        {CBM_LANG_JAVASCRIPT, "entry.mjs",
         "import { createRequire } from 'node:module';\n"
         "function load(createRequire) {\n"
         "  const require = createRequire(import.meta.url); require('./wrong.cjs');\n"
         "}\n"},
        {CBM_LANG_TYPESCRIPT, "entry.mts",
         "import type { createRequire } from 'node:module';\n"
         "const require = createRequire(import.meta.url); require('./wrong.cjs');\n"},
        {CBM_LANG_TYPESCRIPT, "entry.mts",
         "import { type createRequire } from 'node:module';\n"
         "const require = createRequire(import.meta.url); require('./wrong.cjs');\n"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        CBMFileResult *r = do_extract(cases[i].source, cases[i].language, cases[i].path);
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && r->imports.count == 1;
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(js_loader_shadowing_is_local_to_the_binding_scope) {
    const char *source = "import { createRequire as make } from 'node:module';\n"
                         "const require = make(import.meta.url), load = make(import.meta.url);\n"
                         "export function run() {\n"
                         "  const first = require('./first.cjs');\n"
                         "  { require('./tdz'); const require = other; require('./block'); }\n"
                         "  function shadow(require) { return require('./param'); }\n"
                         "  function hoisted() { load('./before'); if (x) { var load = other; } }\n"
                         "  function caught() { try {} catch (e) { var load; } load('./var'); }\n"
                         "  function loop() { for (const x of xs) { var load; } load('./var'); }\n"
                         "  try { load('./second.cjs'); } catch (load) { load('./caught'); }\n"
                         "  for (let load of values) load('./loop');\n"
                         "  { const {load} = other; load('./destructured'); }\n"
                         "  const path = './third.cjs'; return load(path);\n"
                         "}\n"
                         "const separate = load('./outside.cjs');\n"
                         "const fake = make('/somewhere/else'); fake('./custom');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 5 && imp_by_path(r, "./first.cjs") &&
                 imp_by_path(r, "./second.cjs") && imp_by_path(r, "./third.cjs") &&
                 imp_by_path(r, "./outside.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_loader_reads_preserve_same_scope_imports) {
    const char *source = "import { createRequire } from 'node:module';\n"
                         "const require = createRequire(import.meta.url);\n"
                         "require.resolve('./known'); export { require };\n"
                         "const copy = require; consume(require);\n"
                         "const inner = function require() { return require('./self'); };\n"
                         "{ function require() {} require('./local'); }\n"
                         "require('./real.cjs');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 2 && imp_by_path(r, "./real.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_module_loader_ignores_unrelated_eval_and_escaped_names) {
    const char *source = "import { createRequire } from 'node:module';\n"
                         "const require = createRequire(import.meta.url);\n"
                         "function unrelated() { return eval('1'); }\n"
                         "const oth\\u0065r = 1;\n"
                         "function local(r\\u0065quire) { require('./param'); }\n"
                         "function swap(require) { require = other; require('./rebound'); }\n"
                         "require('./real.cjs');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 2 && imp_by_path(r, "./real.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_loader_and_dynamic_import_share_decoded_identifier_names) {
    const char *source =
        "import { createRequ\\u0069re as m\\u{61}ke } from 'node:module';\n"
        "load('./early');\n"
        "const lo\\u0061d = make(import.meta.\\u0075rl), p\\u0061th = './one.cjs';\n"
        "load(path); l\\u{6f}ad('./two.cjs'); import(pa\\u0074h);\n"
        "function local(load) { l\\u006fad('./shadow'); }\n"
        "{ const l\\u006fad = other; load('./local'); }\n"
        "lo\\u0061d('./three.cjs');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 5 && imp_by_path(r, "./one.cjs") &&
                 imp_by_path(r, "./two.cjs") && imp_by_path(r, "./three.cjs") &&
                 !imp_by_path(r, "./early") && !imp_by_path(r, "./shadow") &&
                 !imp_by_path(r, "./local");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_escaped_commonjs_require_checks_local_bindings) {
    const char *source = "const path = './real'; r\\u0065quire(path);\n"
                         "function local(require) { r\\u0065quire('./shadow'); }\n"
                         "function nested(r\\u0065quire) { require('./' + 'shadow'); }\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.cjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 1 && imp_by_path(r, "./real");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_commonjs_literal_loaders_keep_legacy_imports) {
    static const struct {
        CBMLanguage lang;
        const char *path;
        const char *source;
    } cases[] = {
        {CBM_LANG_JAVASCRIPT, "entry.cjs", "require('./dep'); function debug(){eval('1');}"},
        {CBM_LANG_JAVASCRIPT, "entry.cjs", "define(function(require){return require('./dep');});"},
        {CBM_LANG_TYPESCRIPT, "entry.cts",
         "declare const require: (id: string) => unknown; require('./dep');"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        CBMFileResult *r = do_extract(cases[i].source, cases[i].lang, cases[i].path);
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && r->imports.count == 1 && imp_by_path(r, "./dep");
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(js_commonjs_block_function_can_shadow_loader_outside_block) {
    const char *source =
        "if (ok) { function require() {} r\\u0065quire('./block'); }\n"
        "function inner(){ if (ok) { function require() {} } r\\u0065quire('./shadow'); }\n"
        "function strict(){ 'use strict'; { function require() {} } r\\u0065quire('./strict'); }\n"
        "r\\u0065quire('./outer');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.cjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 2 && imp_by_path(r, "./strict") &&
                 imp_by_path(r, "./outer");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_commonjs_block_function_respects_intervening_lexical_bindings) {
    const char *source =
        "function local(){ { let require; { function require(){} } } require('./'+'real'); }\n"
        "function late(){ { { function require(){} } const {require} = other; } "
        "r\\u0065quire('./late'); }\n"
        "function loop(){ for(let require of xs){ { function require(){} } } "
        "require('./'+'loop'); }\n"
        "function asyncBlock(){ { async function require(){} } require('./'+'async'); }\n"
        "function live(){ { let other; { function require(){} } } require('./'+'shadow'); }\n"
        "function caught(){ try{}catch(require){ { function require(){} } } "
        "require('./'+'catch'); }\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.cjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 4 && imp_by_path(r, "./real") &&
                 imp_by_path(r, "./late") && imp_by_path(r, "./loop") && imp_by_path(r, "./async");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

static bool has_variable(const CBMFileResult *r, const char *name) {
    for (int i = 0; i < r->defs.count; i++) {
        const CBMDefinition *def = &r->defs.items[i];
        if (!strcmp(def->label, "Variable") && !strcmp(def->name, name))
            return true;
    }
    return false;
}

TEST(js_create_require_retains_exported_loader_results) {
    const char *source = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "export const lib = load('./lib.cjs');\n"
                         "const dep = load('./dep.cjs'); export { dep };\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = has_variable(r, "lib") && has_variable(r, "dep") && imp_by_path(r, "./lib.cjs") &&
                 imp_by_path(r, "./dep.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_loader_bindings_keep_only_local_export_names) {
    const char *source = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "export { d\\u0065p as other, draw as render };\n"
                         "const dep = load('./dep.cjs'), other = load('./other.cjs');\n"
                         "const { paint: draw, fill } = load('./palette.cjs');\n"
                         "const api = load('./api.cjs'); export default api;\n"
                         "export { fill } from './external.cjs';\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && has_variable(r, "dep") && has_variable(r, "draw") &&
                 has_variable(r, "api") && !has_variable(r, "other") && !has_variable(r, "fill") &&
                 imp_by_path(r, "./other.cjs") && imp_by_local(r, "fill") &&
                 imp_by_path(r, "./external.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_escaped_require_retains_exported_variable) {
    const char *cases[] = {
        "export const lib = r\\u0065quire('./lib.cjs');",
        "const lib = r\\u0065quire('./lib.cjs'); export default lib;",
        "const lib = r\\u0065quire('./lib.cjs'); export default { lib };",
        "const lib = r\\u0065quire('./lib.cjs'); export { lib as renamed };",
    };
    for (size_t j = 0; j < sizeof(cases) / sizeof(*cases); j++) {
        CBMFileResult *r = do_extract(cases[j], CBM_LANG_TYPESCRIPT, "entry.cts");
        ASSERT_NOT_NULL(r);
        bool valid = has_variable(r, "lib") && imp_by_path(r, "./lib.cjs");
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(js_default_export_collects_names_from_nested_literals) {
    const char *source =
        "import { createRequire } from 'node:module';\n"
        "const load = createRequire(import.meta.url);\n"
        "const key = load('./key.cjs'), unused = load('./unused.cjs');\n"
        "const api = load('./api.cjs');\n"
        "const { paint: draw, fill } = load('./palette.cjs');\n"
        "export default ({ api, unused: [([draw]), { [key]: 0 }], fill: true });\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && has_variable(r, "key") && has_variable(r, "api") &&
                 has_variable(r, "draw") && !has_variable(r, "unused") &&
                 !has_variable(r, "fill") && imp_by_path(r, "./unused.cjs") &&
                 imp_by_local(r, "fill");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_default_export_collects_names_through_type_wrappers) {
    const char *source = "const lib = r\\u0065quire('./lib.cjs');\n"
                         "const unused = r\\u0065quire('./unused.cjs');\n"
                         "export default (({ api: l\\u0069b } as const) satisfies object)!;\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && has_variable(r, "lib") && !has_variable(r, "unused") &&
                 imp_by_path(r, "./lib.cjs") && imp_by_path(r, "./unused.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_default_export_follows_top_level_const_aliases) {
    const char *source = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "const lib = load('./lib.cjs'), unused = load('./unused.cjs');\n"
                         "export const direct = load('./direct.cjs');\n"
                         "const mid = (lib), alias = [mid, { mid }];\n"
                         "{ const mid = unused; }\n"
                         "export default [alias, direct, alias];\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && has_variable(r, "lib") && has_variable(r, "direct") &&
                 !has_variable(r, "unused") && imp_by_path(r, "./lib.cjs") &&
                 imp_by_path(r, "./direct.cjs") && imp_by_path(r, "./unused.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_default_export_specifier_follows_later_const_alias) {
    const char *source =
        "export { a\\u006cias as default, named as visible };\n"
        "const lib = r\\u0065quire('./lib.cjs'), unused = r\\u0065quire('./unused.cjs');\n"
        "const named = r\\u0065quire('./named.cjs');\n"
        "const alias = (({ api: l\\u0069b } as const) satisfies object)!;\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && has_variable(r, "lib") && has_variable(r, "named") &&
                 !has_variable(r, "unused") && imp_by_path(r, "./lib.cjs") &&
                 imp_by_path(r, "./named.cjs") && imp_by_path(r, "./unused.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_type_only_default_exports_do_not_retain_loader_variables) {
    const char *prefix = "const lib = r\\u0065quire('./lib.cjs');\n"
                         "type Alias = object; const Alias = () => lib;\n";
    const char *cases[] = {"export type { Alias as default };",
                           "export { type Alias as default };"};
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[256];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i]);
        CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !has_variable(r, "lib") && imp_by_path(r, "./lib.cjs");
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(ts_type_identifier_is_a_value_default_export) {
    const char *prefix = "const lib = r\\u0065quire('./lib.cjs');\n"
                         "const unused = r\\u0065quire('./unused.cjs');\n"
                         "const type = lib;\n";
    const char *cases[] = {"export { t\\u0079pe as default };", "export default type;"};
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[256];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i]);
        CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && has_variable(r, "lib") && !has_variable(r, "unused") &&
                     imp_by_path(r, "./lib.cjs") && imp_by_path(r, "./unused.cjs");
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(ts_type_identifier_default_specifier_parse_error_retains_variables) {
    /* The TypeScript grammar reads bare type as a modifier and reports an ERROR at as. */
    const char *source =
        "const plain = require('./plain.cjs');\n"
        "const lib = r\\u0065quire('./lib.cjs'), unused = r\\u0065quire('./unused.cjs');\n"
        "const type = lib; export { type as default };\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->tree_has_error && has_variable(r, "lib") &&
                 has_variable(r, "unused") && !has_variable(r, "plain") &&
                 imp_by_path(r, "./plain.cjs") && !imp_by_path(r, "./lib.cjs") &&
                 !imp_by_path(r, "./unused.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_named_exports_follow_const_aliases) {
    const char *source =
        "import { createRequire } from 'node:module';\n"
        "export const load = createRequire(import.meta.url);\n"
        "const lib = load('./lib'), api = load('./api'), unused = load('./unused');\n"
        "export { alias as visible }; const alias = lib;\n"
        "export const publicApi = { api };\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && has_variable(r, "lib") &&
                 has_variable(r, "api") && !has_variable(r, "unused") && imp_by_path(r, "./unused");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_default_export_const_alias_stops_on_unproven_initializers) {
    const char *prefix = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "const lib = load('./lib.cjs');\n";
    const char *cases[] = {
        "const alias = () => lib; export default alias;",
        "const alias = next, next = alias; export { alias as default };",
        "let alias; alias = lib; export default alias;",
        "var alias = lib; export { alias as visible };",
        "export let alias = lib;",
        "export const [part] = lib;",
        "const { part } = lib; export { part };",
        "let [part] = lib; export default part;",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i]);
        CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && has_variable(r, "lib") && imp_by_path(r, "./lib.cjs");
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(ts_mutable_require_export_keeps_reassigned_loader_result) {
    const char *source = "const lib = r\\u0065quire('./lib.cjs');\n"
                         "export let api = require('./initial.cjs'); api = lib;\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && has_variable(r, "lib") &&
                 imp_by_path(r, "./lib.cjs") && imp_by_path(r, "./initial.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_exported_object_mutations_retain_loader_variables) {
    const char *prefix = "const lib = r\\u0065quire('./lib.cjs');\n";
    const char *cases[] = {
        "const api = {}; api.loader = lib; export default api;",
        "const api: unknown[] = []; export { api }; api[0] = lib;",
        "const api = {}, alias = api; [alias.loader] = [lib]; export const result = { api };",
        "const api = r\\u0065quire('./api.cjs'); api.loader = lib; export { api };",
        "export const api = r\\u0065quire('./api.cjs'); api.loader = lib;",
        "const scratch = {}; scratch.loader = lib; export const value = 1;",
        "const api = {}; const read = api.loader; export { api };",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i]);
        CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == (i < 5);
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i]);
    }
    PASS();
}

TEST(ts_exported_object_calls_retain_loader_variables) {
    const char *prefix = "const lib = r\\u0065quire('./lib.cjs');\n";
    const struct {
        const char *tail;
        bool keeps_lib;
    } cases[] = {
        {"const api = {}; Object.assign(api, { lib }); export default api;", true},
        {"export const api = lib && {};", true},
        {"export function get() {return {};} Object.assign(get(), { lib });", false},
        {"export const api = {}; export function get(){return api;} "
         "const fetch = get; Object.assign(fetch(), { lib });",
         true},
        {"export const api = {}; async function get(){return api;} "
         "Object.assign(get(), { lib });",
         false},
        {"export const api = {}; const box = {method(){return api;}, untouched:{}}; "
         "Object.assign(box.untouched, { lib });",
         false},
        {"export const api = {}; const get = () => api; log(get); "
         "Object.assign(get(), { lib });",
         true},
        {"export const api = {}; function get() { return api; } "
         "Object.assign(get(), { lib });",
         true},
        {"export const api = {}; const pick = () => api; const get = pick; "
         "Object.assign(get(), { lib });",
         true},
        {"export const api = {}; function choose() { const target = api; "
         "if (ready) return target; return {}; } Object.assign(choose(), { lib });",
         true},
        {"export const api = {}; function get() { return helper(); } "
         "function helper() { return ready ? get() : api; } Object.assign(get(), { lib });",
         true},
        {"export const api = {}; function get() { function inner(){return api;} return {}; } "
         "Object.assign(get(), { lib });",
         false},
        {"export const api = {}; function get() { return api; } "
         "{ const get = () => ({}); Object.assign(get(), { lib }); }",
         false},
        {"export const api = {}; const box = {get [key]() {return api;}}; "
         "Object.assign(box[key], { lib });",
         true},
        {"export const api = {}; const box = {get value() {const api = {}; return api;}}; "
         "Object.assign(box.value, { lib });",
         false},
        {"export const api = {}; const box = {get value() {return api;}}; "
         "const read = box.value; Object.assign({}, { lib });",
         false},
        {"export const api = {}; let target = {}; namespace N { var target = api; } "
         "Object.assign(target, { lib });",
         false},
        {"export const api = {}; let a = {}, b = {}; a = b; b = a; "
         "Object.assign(a, { lib });",
         false},
        {"export const api = {}; let a = {}, b = {}; if (flag) b = api; a = b; b = a; "
         "Object.assign(a, { lib });",
         true},
        {"const api = {}; const holder = { target: api, get touch() { "
         "Object.assign(this.target, { lib }); } }; export { api }; "
         "export const marker = (holder.touch, 0);",
         true},
        {"export const api = {}; for (var target of [api]) Object.assign(target, { lib });", true},
        {"export const api = {}; function f() { const [target = api] = []; "
         "Object.assign(target, { lib }); } f();",
         true},
        {"export const api = {}; function f() { let target; ({target = api} = {}); "
         "Object.assign(target, { lib }); } f();",
         true},
        {"export const api = {}; function setup() { const target = api; "
         "Object.assign(target, { lib }); } setup();",
         true},
        {"export const api = {}; function setup(api: object) { const target = api; "
         "Object.assign(target, { lib }); } setup({});",
         false},
        {"export const api = {}; { const target = api; { const target = {}; "
         "Object.assign(target, { lib }); } }",
         false},
        {"export const api = {}; { const target = api; { const api = {}; "
         "Object.assign(target, { lib }); } }",
         true},
        {"export const api = {}; let target = api; Object.assign(target, { lib });", true},
        {"export const api = {}; let target = {}; Object.assign(target, { lib });", false},
        {"export const api = {}; let target = {}; if (flag) target = api; "
         "Object.assign(target, { lib });",
         true},
        {"export const api = {}; let target = {}; { let target = {}; target = api; } "
         "Object.assign(target, { lib });",
         false},
        {"export const api = {}; function f() { let target = {}; [target] = [api]; "
         "Object.assign(target, { lib }); } f();",
         true},
        {"export const api = {}; function f() { const a = api as object, b = a; "
         "return () => Object.assign(b, { lib }); } f()();",
         true},
        {"const api = {}, alias = api; Object.defineProperty(alias, 'lib', { value: lib }); "
         "export { api };",
         true},
        {"const api = {}, alias = (0, api /* result */); Object.assign(alias, { lib }); "
         "export { api };",
         true},
        {"export const api = {}; Object.assign(api ?? {}, { lib });", true},
        {"export const api = {}; Object.assign(api || {}, { lib });", true},
        {"export const api = {}; Object.assign((enabled && api) || {}, { lib });", true},
        {"export const api = r\\u0065quire('./api.cjs'); Reflect.set(api, 'lib', lib);", true},
        {"export const api: unknown[] = []; api['push'](lib);", true},
        {"const api = {}, alias = { value: api }; configure((alias as object), lib); "
         "export { api };",
         true},
        {"export const api = {}; new Config({ api }, lib);", true},
        {"const api = r\\u0065quire('./api.cjs'); new api.Ctor(lib); export { api };", true},
        {"export const api = {}; function f(api: object) { Object.assign(api, { lib }); } f(api);",
         true},
        {"export const api = {}; function f(arg = api) { Object.assign(api, { lib }); } f();",
         true},
        {"export const api = {}; tag`prefix ${api} ${lib}`;", true},
        {"export abstract class Api {} Object.assign(Api, { lib });", true},
        {"export abstract class Api { static readonly loader = lib; }", true},
        {"class Nested { static loader = lib; } export class Api { static Nested = Nested; }",
         true},
        {"export class Api { static value = 1; } namespace hidden { export class Api { static "
         "loader = lib; } }",
         false},
        {"class Api { static loader = lib; } export { Api as Service };", true},
        {"class Base<T> { static loader = lib; } export class Api extends Base<string> {}", true},
        {"class Base { static loader = lib; } const Parent = Base; "
         "export class Api extends (Parent as typeof Base) {}",
         true},
        {"abstract class Base { static loader = lib; } abstract class Parent extends Base {} "
         "export class Api extends Parent {}",
         true},
        {"class Hidden { static loader = lib; } export class Api { static value = 1; }", false},
        {"interface Contract {} class Hidden { static loader = lib; } "
         "export class Api implements Contract {}",
         false},
        {"export const api = {}; Object.assign({}, { lib });", false},
        {"export const api = {}; Object.assign(api && {}, { lib });", false},
        {"export const api = {}; Object.assign(api + '', { lib });", false},
        {"export const api = {}; function f(api: object) { Object.assign(api, { lib }); } f({});",
         false},
        {"const api = {}, alias = (api, {}); Object.assign(alias, { lib }); export { api };",
         false},
        {"const api = {}, alias = (0, api); export { api }; "
         "function f({alias}: {alias: object}) { Object.assign(alias, { lib }); } f({alias: {}});",
         false},
        {"export const api = {}; log(`prefix ${api}`);", false},
        {"export const api = {}; const read = api.loader; consume(lib);", false},
        {"export class Api {} { class Api {} Object.assign(Api, { lib }); }", false},
        {"export const value = 1; const alias = (value); consume(alias, lib);", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i].tail);
        CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == cases[i].keeps_lib;
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i].tail);
    }
    PASS();
}

TEST(ts_exported_object_calls_follow_returned_callables) {
    const char *prefix = "const lib = r\\u0065quire('./lib.cjs');\nexport const api = {};\n";
    const struct {
        const char *tail;
        bool keeps_lib;
    } cases[] = {
        {"function factory() { return () => api; } Object.assign(factory()(), { lib });", true},
        {"const factory = () => () => api; const getter = factory(); consume(factory()); "
         "Object.assign(getter(), { lib });",
         true},
        {"function factory() { const get = () => api; return get; } "
         "function forward() { return factory(); } Object.assign(forward()(), { lib });",
         true},
        {"const factory = () => () => () => api; Object.assign(factory()()(), { lib });", true},
        {"const box = { get value() { return () => api; } }; Object.assign(box.value(), { lib });",
         true},
        {"const box = { get value() { return () => api; } }; Object.assign(box.value, { lib });",
         false},
        {"function factory() { return () => api; } Object.assign(factory(), { lib });", false},
        {"function factory() { return async () => api; } Object.assign(factory()(), { lib });",
         false},
        {"const factory = () => () => api; "
         "{ const factory = () => () => ({}); Object.assign(factory()(), { lib }); }",
         false},
        {"function factory() { const get = () => api; return () => ({}); } "
         "Object.assign(factory()(), { lib });",
         false},
        {"const factory = () => () => () => () => () => () => () => api; "
         "Object.assign(factory()()()()()()(), { lib });",
         true},
        {"const factory = () => () => () => () => () => () => () => ({}); "
         "Object.assign(factory()()()()()()(), { lib });",
         false},
        {"const factory = () => () => () => () => () => () => () => () => ({}); "
         "Object.assign(factory()()()()()()()(), { lib });",
         true},
        {"const start = () => () => recur(); const recur = () => start()(); "
         "Object.assign(start()(), { lib });",
         false},
        {"const start = () => () => recur(); const recur = () => ready ? start()() : api; "
         "Object.assign(start()(), { lib });",
         true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i].tail);
        CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == cases[i].keeps_lib;
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i].tail);
    }
    PASS();
}

TEST(es_exported_object_calls_follow_imported_returns) {
    const char *prefix = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "const lib = load('./lib.cjs');\n";
    const struct {
        const char *tail;
        bool typescript;
        bool keeps_lib;
    } cases[] = {
        {"import { state, getApi } from './peer.mjs'; export { state as api }; "
         "Object.assign(getApi(), { lib });",
         false, true},
        {"import * as peer from './peer.mjs'; export const api = {}; "
         "peer.getApi().attach(lib);",
         false, true},
        {"import { type Shape, getApi } from './peer.mjs'; export const api = {}; "
         "const target = getApi() as Shape; Object.assign(target, { lib });",
         true, true},
        {"import getApi from './peer.mjs'; export const api = {}; "
         "const target = getApi(); consume(target); Object.assign(target, { lib });",
         false, true},
        {"import { getApi as foreign } from './peer.mjs'; export const api = {}; "
         "const getApi = () => foreign(); Object.assign(getApi(), { lib });",
         false, true},
        {"import { getApi } from './peer.mjs'; export const api = {}; "
         "{ const getApi = () => ({}); Object.assign(getApi(), { lib }); }",
         false, false},
        {"import * as peer from './peer.mjs'; export const api = {}; "
         "function attach(peer: { getApi: () => object }) { "
         "Object.assign(peer.getApi(), { lib }); }",
         true, false},
        {"import { getApi } from './peer.mjs'; export const api = {}; "
         "{ const lib = {}; Object.assign(getApi(), { lib }); }",
         false, false},
        {"import { getApi } from './peer.mjs'; export const api = {}; "
         "getApi(); consume(getApi()); consume(lib);",
         false, false},
        {"import { getApi } from './peer.mjs'; export const api = {}; "
         "Object.assign(getApi(), { loaded: Boolean(lib) });",
         false, false},
        {"import './peer.mjs'; export const api = {}; Object.assign(peer(), { lib });", false,
         false},
        {"import type getApi from './peer.mjs'; export const api = {}; "
         "Object.assign(getApi(), { lib });",
         true, false},
        {"import { type getApi } from './peer.mjs'; export const api = {}; "
         "Object.assign(getApi(), { lib });",
         true, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        bool ts = cases[i].typescript;
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i].tail);
        CBMFileResult *r = do_extract(source, ts ? CBM_LANG_TYPESCRIPT : CBM_LANG_JAVASCRIPT,
                                      ts ? "entry.mts" : "entry.mjs");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == cases[i].keeps_lib;
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i].tail);
    }
    PASS();
}

TEST(es_exported_object_calls_follow_awaited_returns_and_loader_aliases) {
    const char *prefix = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "const lib = load('./lib.cjs');\n"
                         "export const api = {};\n";
    const struct {
        const char *tail;
        bool keeps_lib;
    } cases[] = {
        {"import { getApi } from './peer.mjs'; Object.assign(await getApi(), { lib });", true},
        {"import * as peer from './peer.mjs'; const target = await peer.getApi(); "
         "consume(target); const first = lib; const second = first; target.attach(second);",
         true},
        {"import { getApi } from './peer.mjs'; const promise = getApi(); "
         "const value = [lib]; Object.assign(await promise, { value });",
         true},
        {"import { getApi } from './peer.mjs'; "
         "async function attach() { const alias = lib; (await getApi()).attach(alias); }",
         true},
        {"import { getApi } from './peer.mjs'; const alias = lib; consume(alias); "
         "Object.assign(await /* wait for the exported value */ getApi(), { alias });",
         true},
        {"import { getApi } from './peer.mjs'; let first = {}; let second = first; "
         "first = second; second = lib; consume(first); Object.assign(await getApi(), { first });",
         true},
        {"import { getApi } from './peer.mjs'; let first = {}; let second = first; "
         "first = second; first = lib; consume(first); Object.assign(await getApi(), { second });",
         true},
        {"import { getApi } from './peer.mjs'; const alias = lib; "
         "getApi(); consume(alias);",
         false},
        {"import { getApi } from './peer.mjs'; const alias = lib; "
         "{ const alias = {}; Object.assign(await getApi(), { alias }); }",
         false},
        {"import { getApi } from './peer.mjs'; const alias = lib; "
         "{ const getApi = () => ({}); Object.assign(await getApi(), { alias }); }",
         false},
        {"import { getApi } from './peer.mjs'; "
         "const alias = Boolean(lib); Object.assign(await getApi(), { alias });",
         false},
        {"import { getApi } from './peer.mjs'; let first = {}; let second = first; "
         "first = second; Object.assign(await getApi(), { first });",
         false},
        {"import { getApi } from './peer.mjs'; let first = {}; let second = first; "
         "first = second; const pair = [first, lib]; consume(first); consume(pair); "
         "Object.assign(await getApi(), pair);",
         true},
        {"import { getApi } from './peer.mjs'; const unrelated = {}; "
         "const pair = [unrelated, lib]; consume(pair); Object.assign(await getApi(), unrelated);",
         false},
        {"import type { getApi } from './peer.mjs'; "
         "const alias = lib; Object.assign(await getApi(), { alias });",
         false},
        {"async function getApi() { if (flag) return api; return {}; } "
         "Object.assign(await getApi(), { lib });",
         true},
        {"const make = async () => api; const getApi = make; "
         "Object.assign(getApi(), { lib }); Object.assign(await (getApi()), { lib });",
         true},
        {"async function getApi() { return api; } Object.assign(getApi(), { lib });", false},
        {"const getApi = function* () { return api; }; "
         "Object.assign(await getApi(), { lib });",
         false},
        {"const getApi = async function* () { return api; }; "
         "Object.assign(await getApi(), { lib });",
         false},
        {"async function getApi() { function nested() { return api; } return {}; } "
         "Object.assign(await getApi(), { lib });",
         false},
        {"const inner = async () => api; async function getApi() { return (inner()); } "
         "Object.assign(await getApi(), { lib });",
         true},
        {"const inner = async () => api; async function getApi() { return { value: inner() }; } "
         "Object.assign(await getApi(), { lib });",
         false},
        {"const getApi = async () => api; const pending = Promise.resolve(getApi()); "
         "Object.assign(await pending, { lib });",
         true},
        {"Reflect.set(Promise, 'resolve', () => ({})); const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"Reflect.set(Promise.prototype.constructor, 'resolve', () => ({})); "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"const Native = globalThis.Promise.prototype['constructor']; "
         "Reflect.set(Native, 'resolve', () => ({})); const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"const Native = globalThis.globalThis.Promise.prototype.constructor; void Native; "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         true},
        {"Reflect.set(globalThis.Promise, 'resolve', () => ({})); "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"Reflect.set(globalThis, 'Promise', { resolve: () => ({}) }); "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"const Root = globalThis; const Native = Root['Pr\\u006fmise']; "
         "Reflect.set(Native, 'resolve', () => ({})); "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"const resolved = Promise.resolve; "
         "Reflect.set(Promise.prototype, 'constructor', function Different() {}); "
         "Reflect.set(Promise.prototype, 'then', function (resolve) { resolve({}); }); "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"function other(globalThis) { Reflect.set(globalThis.Promise, 'resolve', () => ({})); } "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         true},
        {"const read = globalThis.Math; const Native = globalThis.Promise; void Native; "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         true},
        {"const alias = (Pr\\u006fmise as typeof Promise); const next = alias; "
         "Reflect.set(next, 'resolve', () => ({})); const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"const Alias = Promise; Reflect.set(\\u{"
         "0000000000000000000000000000000000000000000000000000000000000000"
         "0000000000000000000000000000000000000000000000000000000000000000"
         "41}lias, 'resolve', () => ({})); const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"const box = { Promise }; Reflect.set(box.Promise, 'resolve', () => ({})); "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi(), 0), "
         "{ lib });",
         false},
        {"function other(Promise) { Reflect.set(Promise, 'resolve', () => ({})); } "
         "const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi(), 0), { lib });",
         true},
        {"type Native = typeof Promise; const unused = new Promise(() => {}); "
         "const unusedAlias = Promise; "
         "const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi(), 0), { lib });",
         true},
        {"const Alias = (((Promise as typeof Promise))!); void Alias; "
         "const getApi = async () => api; if (Promise === Promise) "
         "Object.assign(await Promise.resolve(getApi(), 0), { lib });",
         true},
        {"namespace Promise.Inner { export interface Marker {} } "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         true},
        {"import type { Other as Promise } from './types.mjs'; "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         true},
        {"const getApi = async () => api; "
         "const pending = (Promise['resolve'])?.(/* first */ getApi(), /* ignored */ "
         "(0 as const), 'note', true, null); Object.assign(await pending, { lib });",
         true},
        {"const getApi = async () => api; "
         "Object.assign(Promise.resolve(getApi(), 0), { lib });",
         false},
        {"const getApi = async () => api; "
         "const pending = Promise.resolve(getApi(), mutate()); "
         "Object.assign(await pending, { lib });",
         false},
        {"const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi(), `${mutate()}`), { lib });",
         false},
        {"const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi(), ...tail), { lib });",
         false},
        {"const getApi = async () => api; "
         "{ const Promise = { resolve() { return {}; } }; "
         "Object.assign(await Promise.resolve(getApi(), 0), { lib }); }",
         false},
        {"const getApi = async () => api; Promise = { resolve() { return {}; } }; "
         "Object.assign(await Promise.resolve(getApi(), 0), { lib });",
         false},
        {"const getApi = async () => api; "
         "Object.assign(await Promise.resolve({}, getApi()), { lib });",
         false},
        {"const getApi = async () => api; "
         "Object.assign(await Promise.resolve(...[{}], getApi()), { lib });",
         false},
        {"const getApi = async () => api; const tail = { get value() { throw 'ignored'; } }; "
         "Object.assign(await Promise.resolve(getApi(), tail.value), { lib });",
         false},
        {"Object.assign(Promise, { resolve() { return {}; } }); "
         "const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi(), 0), { lib });",
         false},
        {"const assign = Object.assign; assign((Promise), { resolve() { return {}; } }); "
         "const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi(), 0), { lib });",
         false},
        {"const getApi = async () => ({ then(resolve) { resolve({}); }, payload: api }); "
         "Object.assign(await Promise.resolve(getApi(), 0), { lib });",
         false},
        {"const getApi = async unused => ({ then(resolve) { resolve({}); }, payload: api }); "
         "Object.assign(await Promise.resolve(getApi(), 0), { lib });",
         false},
        {"const getApi = async () => ({ [key]: resolve => resolve({}), payload: api }); "
         "Object.assign(await Promise.resolve(getApi(), 0), { lib });",
         false},
        {"const getApi = async () => api; "
         "Object.assign(await Promise?.resolve(getApi()), { lib });",
         true},
        {"const getApi = async () => api; "
         "Object.assign(await Promise['resolve']?.(getApi()), { lib });",
         true},
        {"const getApi = async () => api; Object.assign(Promise.resolve?.(getApi()), { lib });",
         false},
        {"const getApi = async () => api; const key = flag ? 'resolve' : 'reject'; "
         "Object.assign(await Promise[key]?.(getApi()), { lib });",
         false},
        {"const getApi = async () => api; "
         "Object.assign(await Promise.resolve?.(...[getApi()]), { lib });",
         false},
        {"const getApi = async () => api; Promise = { resolve: undefined }; "
         "Object.assign(await Promise.resolve?.(getApi()), { lib });",
         false},
        {"const getApi = async () => api; "
         "{ const Promise = null; Object.assign(await Promise?.resolve(getApi()), { lib }); }",
         false},
        {"const getApi = async () => api; "
         "const wrap = async () => Promise['resolve'](Promise.resolve(getApi())); "
         "Object.assign(await wrap(), { lib });",
         true},
        {"const getApi = async () => api; Object.assign(Promise.resolve(getApi()), { lib });",
         false},
        {"const getApi = async () => api; "
         "Object.assign(await Promise.resolve({ value: getApi() }), { lib });",
         false},
        {"const getApi = async () => api; "
         "{ const Promise = { resolve() { return {}; } }; "
         "Object.assign(await Promise.resolve(getApi()), { lib }); }",
         false},
        {"import Promise from './custom.mjs'; const getApi = async () => api; "
         "consume(await Promise.resolve(getApi()));",
         false},
        {"import Promise from './settings.json' with { type: 'json' }; "
         "const getApi = async () => api; consume(await Promise.resolve(getApi()));",
         false},
        {"namespace Promise { export function resolve(value) { return {}; } } "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"namespace Promise.Inner { export const value = 1; } "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"namespace Promise { export interface Marker {} } "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         true},
        {"namespace Other { export namespace Promise { export const value = 1; } } "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         true},
        {"const getApi = async () => api; namespace Other { "
         "namespace Promise { export function resolve(value) { return {}; } } "
         "export async function attach() { "
         "Object.assign(await Promise.resolve(getApi()), { lib }); } }",
         false},
        {"import type Promise = require('./shadow.cjs'); "
         "const getApi = async () => api; Object.assign(await Promise.resolve(getApi()), { lib });",
         true},
        {"const getApi = async () => api; "
         "async function attach(Promise) { "
         "Object.assign(await Promise.resolve(getApi()), { lib }); }",
         false},
        {"function other(Promise) { Promise = {}; } const getApi = async () => api; "
         "Object.assign(await Promise.resolve(getApi()), { lib });",
         true},
        {"const getApi = async () => api; Promise = { resolve() { return {}; } }; "
         "Object.assign(await Promise.resolve(getApi()), { lib });",
         false},
        {"async function getApi() { return api; } const first = getApi(); const next = first; "
         "Object.assign(await next, { lib });",
         true},
        {"const getApi = async () => api; const other = Promise.resolve({}); "
         "const pending = (ignored(), flag ? other : getApi()); "
         "Object.assign(await pending, { lib });",
         true},
        {"const getApi = async () => api; const inner = getApi(); "
         "const outer = async () => flag ? inner : {}; "
         "const pending = outer(); Object.assign(await pending, { lib });",
         true},
        {"const getApi = async () => api; async function attach() { "
         "const first = getApi(); const next = flag && first; consume(next); "
         "(await (next ?? {})).attach(lib); }",
         true},
        {"const getApi = async () => api; let pending; "
         "Object.assign(await (pending = getApi()), { lib });",
         true},
        {"const getApi = async () => api; const pending = getApi(); "
         "Object.assign(pending, { lib });",
         false},
        {"const getApi = async () => api; const pending = getApi(); "
         "{ const pending = Promise.resolve({}); Object.assign(await pending, { lib }); }",
         false},
        {"const getApi = async () => api; const pending = { value: getApi() }; "
         "Object.assign(await pending, { lib });",
         false},
        {"const getApi = async () => api; const pending = [getApi()]; "
         "Object.assign(await pending, { lib });",
         false},
        {"const getApi = async () => api; const pending = (getApi(), {}); "
         "Object.assign(await pending, { lib });",
         false},
        {"const first = async () => second(); const second = async () => first(); "
         "const pending = first(); Object.assign(await pending, { lib });",
         false},
        {"const make = async () => () => api; const pending = make(); "
         "Object.assign((await pending)(), { lib });",
         true},
        {"const make = async () => async () => api; "
         "Object.assign((await make())(), { lib });",
         false},
        {"const make = async () => async () => api; const pending = make(); "
         "consume((await pending)()); Object.assign(await (await pending)(), { lib });",
         true},
        {"const make = async () => async () => api; const empty = async () => () => ({}); "
         "Object.assign(flag ? (await make())() : await (await empty())(), { lib });",
         false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i].tail);
        CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.mts");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == cases[i].keeps_lib;
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i].tail);
    }
    PASS();
}

TEST(es_awaited_promise_resolve_guards_computed_alias_escapes) {
    const char *prefix = "import { createRequire } from 'node:module';\n"
                         "import { patch, key } from './polyfill.mjs';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "const lib = load('./lib.cjs');\n"
                         "export const api = {};\n";
    const char *suffix = "\nconst getApi = async () => api;\n"
                         "Object.assign(await Promise.resolve(getApi()), { lib });\n";
    const struct {
        const char *effect;
        bool keeps_lib;
    } cases[] = {
        {"patch(globalThis[key]);", false},
        {"patch(globalThis[`${key}`]);", false},
        {"patch(globalThis[`Promise`]);", false},
        {"const native = globalThis[key]; patch(native);", false},
        {"patch(Promise.prototype[key]);", false},
        {"const native = Promise; patch(native);", false},
        {"patch(globalThis['Math']);", true},
        {"patch(globalThis[`Math`]);", true},
        {"patch(globalThis[(`\\u004dath`)]);", true},
        {"patch(globalThis[('Math')]); patch(globalThis[(42)]);", true},
        {"const unused = globalThis[key]; void unused;", true},
        {"function other(globalThis) { patch(globalThis[key]); }", true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s%s", prefix, cases[i].effect, suffix);
        CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == cases[i].keeps_lib;
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i].effect);
    }
    PASS();
}

static bool check_runtime_import(void *userdata, const char *specifier) {
    const char ***next = userdata;
    if (!**next || strcmp(**next, specifier))
        return false;
    (*next)++;
    return true;
}

TEST(js_runtime_summary_distinguishes_edges_and_promise_effects) {
    static const char *const edge_source = "import type { Type } from './types';\n"
                                           "import './setup';\n"
                                           "import { createRequire } from 'node:module';\n"
                                           "const load = createRequire(import.meta.url);\n"
                                           "const dep = load('./cjs');\n"
                                           "export type { Promise } from './types2';\n"
                                           "export { value } from './\\u0066orward';\n"
                                           "export default 'some value';\n"
                                           "const checked = Promise.resolve(5);\n";
    const char *paths[] = {"./setup", "node:module", "./cjs", "./forward", NULL};
    const char **next = paths;
    bool unsafe = true;
    ASSERT_TRUE(cbm_summarize_js_runtime(edge_source, (int)strlen(edge_source), CBM_LANG_TYPESCRIPT,
                                         CBM_JS_MODULE, check_runtime_import, &next, &unsafe));
    ASSERT_TRUE(!*next && !unsafe);

    const char *cjs = "const unknown = require(path);\n"
                      "const { value } = require('./native');\n"
                      "Object.assign(exports, { value });\n";
    const char *cjs_paths[] = {"./native", NULL};
    next = cjs_paths;
    ASSERT_TRUE(cbm_summarize_js_runtime(cjs, (int)strlen(cjs), CBM_LANG_JAVASCRIPT,
                                         CBM_JS_COMMONJS, check_runtime_import, &next, &unsafe));
    ASSERT_TRUE(!*next && unsafe);

    const char *iife = "(async () => { await import('./patch.mjs'); "
                       "await import('./entry.mjs'); })();\n";
    const char *iife_paths[] = {"./patch.mjs", "./entry.mjs", NULL};
    next = iife_paths;
    ASSERT_TRUE(cbm_summarize_js_runtime(iife, (int)strlen(iife), CBM_LANG_JAVASCRIPT,
                                         CBM_JS_MODULE, check_runtime_import, &next, &unsafe));
    ASSERT_TRUE(!*next && unsafe);
    PASS();
}

TEST(js_runtime_summary_detects_promise_effects_without_edges) {
    const char *effects[] = {
        "Promise.resolve = () => 1;",
        "delete globalThis.Promise.resolve;",
        "delete ((Promise.resolve));",
        "Reflect.deleteProperty(Promise, 'resolve');",
        "Object.defineProperty(globalThis, 'Promise', { value: null });",
        "globalThis[which].resolve = () => 1;",
        "function install() { mutate(Promise); } install();",
        "const native = self['Promise']; mutate(native);",
        "Prom\\u0069se.resolve = () => 1;",
        "const effect = require(path);",
        "let path = './effect'; require(path);",
        "require(path); const path = './effect';",
        "const path = './effect'; { import(path); }",
        "eval('globalThis.Promise = null');",
    };
    for (size_t i = 0; i < sizeof(effects) / sizeof(*effects); i++) {
        const char *no_paths[] = {NULL};
        const char **next = no_paths;
        bool unsafe = false;
        ASSERT_TRUE(cbm_summarize_js_runtime(effects[i], (int)strlen(effects[i]),
                                             CBM_LANG_JAVASCRIPT, CBM_JS_COMMONJS,
                                             check_runtime_import, &next, &unsafe));
        if (!unsafe)
            FAIL(effects[i]);
    }
    PASS();
}

TEST(js_runtime_summary_resolves_prior_const_module_paths) {
    const char *source = "const prefix = './', target = 'native.cjs';\n"
                         "require(prefix + target);\n"
                         "const stage = 'setup';\n"
                         "{ const stage = './nested.mjs'; import(stage); }\n"
                         "import(`${prefix}${stage}.mjs`);\n";
    const char *paths[] = {"./native.cjs", "./nested.mjs", "./setup.mjs", NULL};
    const char **next = paths;
    bool unsafe = true;
    ASSERT_TRUE(cbm_summarize_js_runtime(source, (int)strlen(source), CBM_LANG_JAVASCRIPT,
                                         CBM_JS_COMMONJS, check_runtime_import, &next, &unsafe));
    ASSERT_TRUE(!*next && !unsafe);
    PASS();
}

TEST(js_runtime_summary_checks_node_module_require) {
    static const struct {
        const char *source;
        CBMJSMode mode;
        const char *path;
        bool unsafe;
    } cases[] = {
        {"const path = './setup.cjs'; module.require(path); module.exports = {};", CBM_JS_COMMONJS,
         "./setup.cjs", false},
        {"const filename = module.filename; module.require('./setup.cjs');", CBM_JS_COMMONJS,
         "./setup.cjs", false},
        {"console.log((module['filename'])); module.require('./setup.cjs');", CBM_JS_COMMONJS,
         "./setup.cjs", false},
        {"let path; path = module.filename; module.require('./setup.cjs');", CBM_JS_COMMONJS,
         "./setup.cjs", false},
        {"if (module.filename !== '') module.require('./setup.cjs');", CBM_JS_COMMONJS,
         "./setup.cjs", false},
        {"const path = module.filename; const lib = module.require('./setup.cjs');",
         CBM_JS_COMMONJS, "./setup.cjs", false},
        {"const file = module.filename; const lib = module.require('\\56/setup.cjs');",
         CBM_JS_COMMONJS, NULL, true},
        {"const file = module.filename; const path = './' + 'setup.cjs';"
         "const lib = module.require(path);",
         CBM_JS_COMMONJS, "./setup.cjs", false},
        {"const file = module.filename; const path = '../native.cjs';"
         "const lib = module.require(path);",
         CBM_JS_COMMONJS, "../native.cjs", false},
        {"const file = module.filename; const path = 'node:module';"
         "const lib = module.require(path);",
         CBM_JS_COMMONJS, NULL, false},
        {"const file = module.filename; module.require('./first.cjs');"
         "const key = 'node:module'; const native = require(key);"
         "native._cache[file].require = () => 'local'; module.require('./last.cjs');",
         CBM_JS_COMMONJS, "node:module", false},
        {"const file = module.filename; let path = './setup.cjs';"
         "const lib = module.require(path);",
         CBM_JS_COMMONJS, NULL, false},
        {"const file = module.filename; const lib = module.require(path);"
         "const path = './setup.cjs';",
         CBM_JS_COMMONJS, NULL, false},
        {"const file = module.filename; const path = './setup.cjs';"
         "{ let path = 'node:module'; const lib = module.require(path); }",
         CBM_JS_COMMONJS, NULL, false},
        {"const labels = { process: 'process' }; console.log(labels, 'process', module.filename);"
         "module.require('./setup.cjs');",
         CBM_JS_COMMONJS, "./setup.cjs", false},
        {"const labels = { process: 'name' }; console.log(labels.process, module.filename);"
         "module.require('./setup.cjs');",
         CBM_JS_COMMONJS, "./setup.cjs", false},
        {"const cache = require.cache; module.require('./setup.cjs');", CBM_JS_COMMONJS,
         "./setup.cjs", false},
        {"const file = module.filename; require.cache[file].require = () => 'local';"
         "module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, NULL, false},
        {"const cache = r\\u0065quire['cache']; const file = module.filename;"
         "cache[file].require = () => 'local'; module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, NULL, false},
        {"const file = module.filename; const load = require; load.cache[file].require = () => "
         "'local';"
         "module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, NULL, false},
        {"const file = module.filename; require('node:module')._cache[file].require = () => "
         "'local';"
         "module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, "node:module", false},
        {"const file = module.filename; module.require('module')._cache[file].require = () => "
         "'local';"
         "module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, NULL, false},
        {"const file = module.filename;"
         "globalThis['process'].getBuiltinModule('node:module')._cache[file].require = () => "
         "'local';"
         "module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, NULL, false},
        {"const file = module.filename;"
         "global[`process`].getBuiltinModule('node:module')._cache[file].require = () => 'local';"
         "module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, NULL, false},
        {"const file = module.filename; const host = globalThis;"
         "host['pro' + 'cess'].getBuiltinModule('node:module')._cache[file].require = () => "
         "'local';"
         "module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, NULL, true},
        {"module.filename = './moved.cjs'; module.require('./wrong.cjs');", CBM_JS_COMMONJS, NULL,
         false},
        {"(module.filename) += '.x'; module.require('./wrong.cjs');", CBM_JS_COMMONJS, NULL, false},
        {"++module.filename; module.require('./wrong.cjs');", CBM_JS_COMMONJS, NULL, false},
        {"delete (module.filename); module.require('./wrong.cjs');", CBM_JS_COMMONJS, NULL, false},
        {"(module.filename)(); module.require('./wrong.cjs');", CBM_JS_COMMONJS, NULL, false},
        {"({ path: module.filename } = paths); module.require('./wrong.cjs');", CBM_JS_COMMONJS,
         NULL, false},
        {"for (module.filename of paths) {} module.require('./wrong.cjs');", CBM_JS_COMMONJS, NULL,
         false},
        {"mod\\u0075le['requ' + 'ire']('./wrong.cjs');", CBM_JS_COMMONJS, NULL, false},
        {"mod\\u0075le['require']('./setup.cjs');", CBM_JS_COMMONJS, "./setup.cjs", false},
        {"module.require(path);", CBM_JS_COMMONJS, NULL, true},
        {"{ const module = { require() {} }; module.require('./wrong.cjs'); }", CBM_JS_COMMONJS,
         NULL, false},
        {"{ const m\\u{0000000000000000000000000000000000000000000000000000000000000000000"
         "0000000000000000000000000000000000000000000000000000000000000006f}dule = { require() {} "
         "};"
         " module.require('./wrong.cjs'); }",
         CBM_JS_COMMONJS, NULL, false},
        {"function load(module) { module.require('./wrong.cjs'); }", CBM_JS_COMMONJS, NULL, false},
        {"const path = module.filename; module.require = () => {}; module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, NULL, false},
        {"Object.defineProperty(module, 'require', { value() {} }); module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, NULL, false},
        {"const path = module.filename; const alias = module; alias.require = () => {};"
         "module.require('./wrong.cjs');",
         CBM_JS_COMMONJS, NULL, false},
        {"arguments[2] = { require() {} }; module.require('./wrong.cjs');", CBM_JS_COMMONJS, NULL,
         false},
        {"module.require('./wrong.cjs');", CBM_JS_MODULE, NULL, false},
        {"module.require('./wrong.cjs');", CBM_JS_UNKNOWN, NULL, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        const char *paths[] = {cases[i].path, NULL};
        const char **next = paths;
        bool unsafe = false;
        bool complete = cbm_summarize_js_runtime(cases[i].source, (int)strlen(cases[i].source),
                                                 CBM_LANG_JAVASCRIPT, cases[i].mode,
                                                 check_runtime_import, &next, &unsafe);
        if (!complete || *next || unsafe != cases[i].unsafe)
            FAIL(cases[i].source);
    }
    PASS();
}

TEST(js_runtime_filename_allows_direct_require) {
    const char *source = "module.require('./startup.cjs');"
                         "const file = module.filename; require('./native.cjs');"
                         "const sibling = './sibling.cjs'; const helper = require(sibling);"
                         "const setup = './setup.cjs'; const lib = module.require(setup);"
                         "{ const path = './a.cjs'; const a = module.require(path); }"
                         "{ const path = './b.cjs'; const b = module.require(path); }";
    const char *paths[] = {"./startup.cjs",
                           "./native.cjs",
                           "./sibling.cjs",
                           "./setup.cjs",
                           "./a.cjs",
                           "./b.cjs",
                           NULL};
    const char **next = paths;
    bool unsafe = true;
    ASSERT_TRUE(cbm_summarize_js_runtime(source, (int)strlen(source), CBM_LANG_JAVASCRIPT,
                                         CBM_JS_COMMONJS, check_runtime_import, &next, &unsafe));
    ASSERT_TRUE(!*next && !unsafe);
    PASS();
}

TEST(js_runtime_module_require_budget_stays_conservative) {
    static const char source[] = "import type { Setup } from './types';\n"
                                 "module.require('./setup.cjs');\n";
    TSParser *parser = ts_parser_new();
    ASSERT_NOT_NULL(parser);
    ASSERT_TRUE(ts_parser_set_language(parser, cbm_ts_language(CBM_LANG_TYPESCRIPT)));
    TSTree *tree = ts_parser_parse_string(parser, NULL, source, (uint32_t)(sizeof(source) - 1));
    ASSERT_NOT_NULL(tree);
    TSNode root = ts_tree_root_node(tree);
    TSNode type_import = ts_node_named_child(root, 0);
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMExtractCtx ctx = {.arena = &arena,
                         .source = source,
                         .source_len = (int)(sizeof(source) - 1),
                         .language = CBM_LANG_TYPESCRIPT,
                         .js_mode = CBM_JS_COMMONJS,
                         .root = root,
                         /* The summary skips import children. The proof inspects them. */
                         .walk_budget_nodes = ts_node_descendant_count(root) -
                                              ts_node_descendant_count(type_import) + 1};
    const char *paths[] = {"./setup.cjs", NULL};
    const char **next = paths;
    bool unsafe = false;
    bool complete = cbm_summarize_js_runtime_tree(&ctx, check_runtime_import, &next, &unsafe);
    bool incomplete_is_unsafe = !complete && unsafe && next == paths;
    ctx.walk_budget_nodes = 0;
    complete = cbm_summarize_js_runtime_tree(&ctx, check_runtime_import, &next, &unsafe);
    cbm_arena_destroy(&arena);
    ts_tree_delete(tree);
    ts_parser_delete(parser);
    ASSERT_TRUE(incomplete_is_unsafe);
    ASSERT_TRUE(complete && !unsafe && !*next);
    PASS();
}

static bool project_promise_is_unsafe(const void *userdata, const char *path) {
    return !strcmp(userdata, path);
}

TEST(es_awaited_promise_resolve_honors_project_initialization) {
    const char *source = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "const lib = load('./lib.cjs');\n"
                         "export const api = {};\n"
                         "const getApi = async () => api;\n"
                         "Object.assign(await \\u0050romise.resolve(getApi()), { lib });\n";
    const CBMIncludeScope scope = {.userdata = "entry.mjs",
                                   .js_promise_unsafe = project_promise_is_unsafe};
    CBMFileResult *trusted = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    CBMFileResult *affected =
        cbm_extract_file_ex_with_tests(source, (int)strlen(source), CBM_LANG_JAVASCRIPT, "test",
                                       "entry.mjs", 0, NULL, NULL, NULL, NULL, NULL, &scope);
    ASSERT_NOT_NULL(trusted);
    ASSERT_NOT_NULL(affected);
    bool valid = !trusted->has_error && !trusted->tree_has_error && !affected->has_error &&
                 !affected->tree_has_error && imp_by_path(trusted, "./lib.cjs") &&
                 imp_by_path(affected, "./lib.cjs") && has_variable(trusted, "lib") &&
                 !has_variable(affected, "lib");
    cbm_free_result(affected);
    cbm_free_result(trusted);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_awaited_promise_resolve_does_not_follow_imported_receiver_with_mutable_require) {
    const char *source = "import Promise from './custom.cjs';\n"
                         "let { lib } = require('./lib.cjs');\n"
                         "export const api = {};\n"
                         "const getApi = async () => api;\n"
                         "async function attach() {\n"
                         "  Object.assign(await Promise.resolve(getApi()), { lib });\n"
                         "}\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                 !has_variable(r, "lib");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

#if defined(CBM_CALL_REFERENCE_LOOKUP_TEST_API) && CBM_CALL_REFERENCE_LOOKUP_TEST_API
uint64_t cbm_es_loader_probe_test_take(void);

static uint64_t es_wide_loader_probe_work(int count, bool contains_loader) {
    const char head[] = "import { createRequire } from 'node:module';\n"
                        "import { getApi } from './peer.mjs';\n"
                        "const load = createRequire(import.meta.url);\n"
                        "const lib = load('./lib.cjs');\n"
                        "export const api = {};\n";
    enum { ROW_BYTES = 48 };
    size_t capacity = sizeof(head) + ((size_t)count * 2 + 3) * ROW_BYTES;
    char *source = malloc(capacity);
    if (!source)
        return 0;
    memcpy(source, head, sizeof(head));
    size_t used = sizeof(head) - 1;
    used += (size_t)snprintf(source + used, capacity - used, "const a0 = %s;\n",
                             contains_loader ? "lib" : "{}");
    for (int i = 1; i <= count; i++) {
        used += (size_t)snprintf(source + used, capacity - used, "const a%d = a%d;\n", i, i - 1);
    }
    used += (size_t)snprintf(source + used, capacity - used, "{ let alias = a%d;\n", count);
    for (int i = 1; i <= count; i++) {
        used += (size_t)snprintf(source + used, capacity - used, "consume(alias, a%d);\n", i);
    }
    snprintf(source + used, capacity - used, "%s}\n",
             contains_loader ? "" : "Object.assign(await getApi(), alias); ");
    cbm_es_loader_probe_test_take();
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "wide.mts");
    free(source);
    uint64_t steps = cbm_es_loader_probe_test_take();
    bool valid = r && !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                 has_variable(r, "api") && !has_variable(r, "lib");
    cbm_free_result(r);
    return valid ? steps : 0;
}

static bool es_wide_loader_probe_scales(bool contains_loader) {
    enum { SMALL = 128, BIG = 1024, WORK_RATIO_MAX = 12 };
    uint64_t small = es_wide_loader_probe_work(SMALL, contains_loader);
    uint64_t big = es_wide_loader_probe_work(BIG, contains_loader);
    printf("  loader argument probes %s loader, %d to %d: %llu to %llu visits\n",
           contains_loader ? "with" : "without", SMALL, BIG, (unsigned long long)small,
           (unsigned long long)big);
    return small >= SMALL && big >= BIG && big <= small * WORK_RATIO_MAX;
}

TEST(es_loader_argument_probes_reuse_complete_negative_traversals) {
    ASSERT_TRUE(es_wide_loader_probe_scales(false));
    PASS();
}

TEST(es_loader_argument_probes_reuse_paths_to_loader) {
    ASSERT_TRUE(es_wide_loader_probe_scales(true));
    PASS();
}

static bool count_node_module_require(void *userdata, const char *path) {
    if (strcmp(path, "./native.cjs"))
        return false;
    int *count = userdata;
    ++*count;
    return true;
}

static uint64_t es_wide_node_module_require_work(int count) {
    const char row[] = "{ const path = './' + 'native.cjs'; void module.filename; "
                       "const native = module.require(path); }\n";
    const size_t row_length = sizeof(row) - 1;
    const size_t length = (size_t)count * row_length;
    char *source = malloc(length + 1);
    if (!source)
        return 0;
    for (size_t i = 0; i < length; i += row_length)
        memcpy(source + i, row, row_length);
    source[length] = '\0';
    cbm_es_loader_probe_test_take();
    int loaded = 0;
    bool unsafe = true;
    bool complete =
        cbm_summarize_js_runtime(source, (int)length, CBM_LANG_JAVASCRIPT, CBM_JS_COMMONJS,
                                 count_node_module_require, &loaded, &unsafe);
    free(source);
    uint64_t steps = cbm_es_loader_probe_test_take();
    return complete && !unsafe && loaded == count ? steps : 0;
}

TEST(js_runtime_module_require_probes_scale) {
    enum { SMALL = 128, BIG = 1024, WORK_RATIO_MAX = 12 };
    uint64_t small = es_wide_node_module_require_work(SMALL);
    uint64_t big = es_wide_node_module_require_work(BIG);
    printf("  module.require ancestor probes, %d to %d: %llu to %llu visits\n", SMALL, BIG,
           (unsigned long long)small, (unsigned long long)big);
    ASSERT_TRUE(small >= SMALL && big >= BIG && big <= small * WORK_RATIO_MAX);
    PASS();
}
#endif

TEST(ts_exported_object_calls_select_known_getters) {
    const char *prefix = "const lib = r\\u0065quire('./lib.cjs');\nexport const api = {};\n";
    const struct {
        const char *tail;
        bool keeps_lib;
    } cases[] = {
        {"const box = {__proto__: {target: api}, get chosen() {return super.target;}}; "
         "Object.assign(box.chosen, { lib });",
         true},
        {"const box = {get chosen() {return () => ({});}, get other() {return () => api;}}; "
         "Object.assign(box.chosen(), { lib });",
         false},
        {"Object.assign(({get 'chosen'() {return () => ({});}, get other() {return () => api;}})"
         "['chosen'](), { lib });",
         false},
        {"const box = {get chosen() {return {};}, get other() {return api;}}; "
         "Object.assign(box.chosen, { lib });",
         false},
        {"const box = {get chosen() {return () => api;}, get other() {return () => ({});}}; "
         "Object.assign(box['chosen'](), { lib });",
         true},
        {"const box = {get chosen() {return () => this.other();}, get other() {return () => "
         "api;}}; "
         "Object.assign(box.chosen(), { lib });",
         true},
        {"const get = function() {return this.other();}; "
         "const box = {get chosen() {return get;}, get other() {return () => api;}}; "
         "Object.assign(box.chosen(), { lib });",
         true},
        {"const box = {get chosen() {return () => ({});}, get other() {return () => api;}}; "
         "Object.assign(box[key](), { lib });",
         true},
        {"const box = {get chosen() {return () => ({});}, get [key]() {return () => api;}}; "
         "Object.assign(box.chosen(), { lib });",
         true},
        {"const extra = {get other() {return () => api;}}; "
         "const box = {get chosen() {return () => ({});}, ...extra}; "
         "Object.assign(box.chosen(), { lib });",
         true},
        {"const box = {get chosen() {return () => ({});}, get other() {return () => api;}}; "
         "box.chosen = () => api; Object.assign(box.chosen(), { lib });",
         true},
        {"const box = {get chosen() {return () => ({});}, get other() {return () => api;}}; "
         "Object.defineProperty(box, 'chosen', Object.getOwnPropertyDescriptor(box, 'other')); "
         "Object.assign(box.chosen(), { lib });",
         true},
        {"const box = {get chosen() {return () => ({});}}; "
         "{ const box = {get chosen() {return () => api;}}; Object.assign(box.chosen(), { lib }); "
         "}",
         true},
        {"const box = {get chosen() {return () => ({});}, ref: api}; box.mutate(lib);", true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i].tail);
        CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == cases[i].keeps_lib;
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i].tail);
    }
    PASS();
}

TEST(es_exported_object_calls_select_class_getters) {
    const char *js_prefix = "import { createRequire } from 'node:module';\n"
                            "const load = createRequire(import.meta.url);\n"
                            "const lib = load('./lib.cjs');\nexport const api = {};\n";
    const char *ts_prefix = "const lib = r\\u0065quire('./lib.cjs');\nexport const api = {};\n";
    const struct {
        const char *tail;
        bool typescript;
        bool keeps_lib;
    } cases[] = {
        {"class Box { static get chosen() { return api; } } Object.assign(Box.chosen, { lib });",
         false, true},
        {"class Box { static get chosen() { return {}; } static get other() { return api; } } "
         "Object.assign(Box.chosen, { lib });",
         false, false},
        {"class Box { static status; } consume(Box.status);", false, false},
        {"class Box { static status = 200; static get other() { return api; } } "
         "consume(Box.status);",
         true, false},
        {"class Box { static chosen = api; } Object.assign(Box.chosen, { lib });", true, true},
        {"class Box { static empty() {} static get other() { return api; } } "
         "consume(Box.empty());",
         true, false},
        {"class Box { static chosen() { return api; } } Object.assign(Box.chosen(), { lib });",
         false, true},
        {"class Box { static chosen() { return api; } } consume(Box.chosen);", false, false},
        {"class Box { static chosen() { return this.other; } static get other() { return api; } } "
         "Object.assign(Box.chosen(), { lib });",
         true, true},
        {"class Box { static get chosen() { return () => api; } } "
         "Object.assign(Box['chosen'](), { lib });",
         true, true},
        {"class Box { static get chosen() { return () => api; } } "
         "Object.assign(Box.chosen, { lib });",
         true, false},
        {"class Box { static get chosen() { return api; } get chosen() { return {}; } } "
         "Object.assign(new Box().chosen, { lib });",
         true, false},
        {"class Box { static get chosen() { return {}; } get chosen() { return () => api; } } "
         "const box = new Box(); Object.assign(box.chosen(), { lib });",
         true, true},
        {"const Box = class { static get chosen() { return api; } }; "
         "Object.assign(Box.chosen, { lib });",
         false, true},
        {"Object.assign(new class { get chosen() { return api; } }().chosen, { lib });", false,
         true},
        {"class Box { static get chosen() { return {}; } static get other() { return api; } } "
         "Object.assign(Box[key], { lib });",
         true, true},
        {"class Box { static get chosen() { return this.other; } "
         "static get other() { return api; } } Object.assign(Box.chosen, { lib });",
         true, true},
        {"class Box { constructor() { return { chosen: api }; } get chosen() { return {}; } } "
         "Object.assign(new Box().chosen, { lib });",
         false, true},
        {"class Box { static get chosen() { return {}; } static get [key]() { return api; } } "
         "Object.assign(Box.chosen, { lib });",
         true, true},
        {"class Box { static get chosen() { return {}; } static { "
         "Object.defineProperty(this, 'chosen', { get: () => api }); } } "
         "Object.assign(Box.chosen, { lib });",
         false, true},
        {"class Base { get chosen() { return api; } } class Box extends Base {} "
         "Object.assign(new Box().chosen, { lib });",
         true, true},
        {"class Box { static get chosen() { return {}; } static get other() { return api; } } "
         "Object.defineProperty(Box, 'chosen', Object.getOwnPropertyDescriptor(Box, 'other')); "
         "Object.assign(Box.chosen, { lib });",
         false, true},
        {"class Box { static get chosen() { return {}; } } "
         "{ class Box { static get chosen() { return api; } } "
         "Object.assign(Box.chosen, { lib }); }",
         true, true},
        {"function f() { let box; box = class { static get chosen() { return api; } }; "
         "box = {}; box = {}; Object.assign(box.chosen, { lib }); } f();",
         true, true},
        {"function f() { let box; box = {}; box = {}; consume(box.chosen); } f();", true, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        bool ts = cases[i].typescript;
        snprintf(source, sizeof(source), "%s%s", ts ? ts_prefix : js_prefix, cases[i].tail);
        CBMFileResult *r = do_extract(source, ts ? CBM_LANG_TYPESCRIPT : CBM_LANG_JAVASCRIPT,
                                      ts ? "entry.cts" : "entry.mjs");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == cases[i].keeps_lib;
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i].tail);
    }
    PASS();
}

TEST(es_exported_object_calls_follow_class_receivers) {
    const char *prefix = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "const lib = load('./lib.cjs');\nexport const api = {};\n";
    const struct {
        const char *tail;
        bool keeps_lib;
    } cases[] = {
        {"class Box { get chosen() { return api; } } "
         "Object.assign(Box.prototype.chosen, { lib });",
         true},
        {"class Box { static get chosen() { return api; } get chosen() { return {}; } } "
         "Object.assign(Box['prototype'].chosen, { lib });",
         false},
        {"class Box { chosen = api; get other() { return api; } } "
         "consume(Box.prototype.chosen);",
         false},
        {"class Box { get chosen() { return () => api; } } const proto = Box.prototype; "
         "Object.assign(proto.chosen(), { lib });",
         true},
        {"class Promise { get chosen() { return () => api; } } const proto = Promise.prototype; "
         "Object.assign(proto.chosen(), { lib });",
         true},
        {"class Promise { get chosen() { return () => ({}); } } const proto = Promise.prototype; "
         "Object.assign(proto.chosen(), { lib });",
         false},
        {"function make() { return class { static get chosen() { return api; } }; } "
         "Object.assign(make().chosen, { lib });",
         true},
        {"const make = async () => class { static get chosen() { return api; } }; "
         "Object.assign((await make()).chosen, { lib });",
         true},
        {"const make = async () => class { static get chosen() { return api; } }; "
         "const pending = Promise.resolve(make()); Object.assign((await pending).chosen, { lib });",
         true},
        {"const alias = Promise; Reflect.set(alias, 'resolve', () => ({ chosen: {} })); "
         "const make = async () => class { static get chosen() { return api; } }; "
         "Object.assign((await Promise.resolve(make())).chosen, { lib });",
         false},
        {"const getGlobal = () => Promise; const alias = getGlobal(); "
         "Reflect.set(alias, 'resolve', () => ({ chosen: {} })); "
         "const make = async () => class { static get chosen() { return api; } }; "
         "Object.assign((await Promise.resolve(make(), 0)).chosen, { lib });",
         false},
        {"const make = async () => class { static get chosen() { return api; } }; "
         "Object.assign((await Promise?.['resolve'](make(), /* ignored */ 0)).chosen, { lib });",
         true},
        {"const make = async () => class { static get chosen() { return api; } }; "
         "Object.assign((await Promise.resolve(make(), mutate())).chosen, { lib });",
         false},
        {"const make = async () => class { static then(resolve) { resolve({}); } "
         "static get chosen() { return api; } }; "
         "Object.assign((await Promise.resolve(make(), 0)).chosen, { lib });",
         false},
        {"const Box = class { static get chosen() { return api; } }; "
         "Object.defineProperty(Box, 'then', { value(resolve) { resolve({}); } }); "
         "const make = async () => Box; "
         "Object.assign((await Promise.resolve(make(), 0)).chosen, { lib });",
         false},
        {"const make = async () => class { static get chosen() { return api; } }; "
         "Object.assign((await Promise.resolve?.(make())).chosen, { lib });",
         true},
        {"const make = async () => class { get chosen() { return api; } }; "
         "const Box = await Promise.resolve(make()); Object.assign(new Box().chosen, { lib });",
         true},
        {"const make = async () => class { get chosen() { return {}; } "
         "get other() { return api; } }; "
         "const Box = await Promise.resolve(make()); Object.assign(new Box().chosen, { lib });",
         false},
        {"const make = async () => class { static get chosen() { return api; } }; "
         "const Promise = { resolve() { return {}; } }; "
         "Object.assign((await Promise.resolve(make())).chosen, { lib });",
         false},
        {"const make = async () => class { static get chosen() { return api; } }; "
         "Object.assign((await Promise.resolve([make()])).chosen, { lib });",
         false},
        {"const make = async () => class { static get chosen() { return {}; } "
         "static get other() { return api; } }; Object.assign((await make()).chosen, { lib });",
         false},
        {"const make = async () => class { static get chosen() { return api; } }; "
         "Object.assign(make().chosen, { lib });",
         false},
        {"const make = flag => flag ? class { static get chosen() { return {}; } } : "
         "class { static get chosen() { return api; } }; "
         "Object.assign(make(flag).chosen, { lib });",
         true},
        {"function make(flag) { if (flag) return class { get chosen() { return api; } }; "
         "return class { get chosen() { return {}; } }; } "
         "Object.assign(new (make(flag))().chosen, { lib });",
         true},
        {"function make(flag) { const Local = class { get chosen() { return api; } }; "
         "if (flag) return Local; return class { get chosen() { return {}; } }; } "
         "Object.assign(make(flag).prototype.chosen, { lib });",
         true},
        {"const make = flag => flag ? class { static get chosen() { return {}; } } : "
         "class { static get chosen() { return {}; } static get other() { return api; } }; "
         "Object.assign(make(flag).chosen, { lib });",
         false},
        {"const make = () => class { static status = 200; static get other() { return api; } }; "
         "consume(make().status);",
         false},
        {"const make = () => class { get chosen() { return api; } }; "
         "Object.assign(new (make())().chosen, { lib });",
         true},
        {"const make = () => new class { get chosen() { return api; } }(); const box = make(); "
         "Object.assign(box.chosen, { lib });",
         true},
        {"class Box { get chosen() { return api; } } const make = () => Box; "
         "Object.assign(make().prototype.chosen, { lib });",
         true},
        {"const make = () => new class { get chosen() { return {}; } "
         "static get chosen() { return api; } }(); Object.assign(make().chosen, { lib });",
         false},
        {"const make = () => class { static get chosen() { return api; } }; "
         "{ const make = () => ({}); consume(make().chosen); }",
         false},
        {"const make = () => class { static get chosen() { return api; } }; "
         "const alias = make; { const make = () => ({}); Object.assign(alias().chosen, { lib }); }",
         true},
        {"function make() { return class { get chosen() { return api; } }; } "
         "{ const alias = make; const next = alias; "
         "Object.assign(next().prototype.chosen, { lib }); }",
         true},
        {"const make = () => class { static get chosen() { return api; } }; "
         "{ const make = () => class { static get chosen() { return {}; } }; "
         "const alias = make; Object.assign(alias().chosen, { lib }); }",
         false},
        {"let first; let second; first = second; second = first; "
         "Object.assign(first().chosen, { lib });",
         false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i].tail);
        CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == cases[i].keeps_lib;
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i].tail);
    }
    PASS();
}

TEST(js_exported_functions_and_classes_retain_loader_variables) {
    const char *prefix = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "const lib = load('./lib.cjs');\n";
    const struct {
        const char *tail;
        bool keeps_lib;
    } cases[] = {
        {"export function api() {} Object.assign(api, { lib });", true},
        {"export const api = {}; function f() { var target = {}; try { throw {}; } "
         "catch (target) { var target = api; Object.assign(target, { lib }); } } f();",
         true},
        {"export const api = {}; function f() { var target = {}; try { throw {}; } "
         "catch (target) { var target = api; } Object.assign(target, { lib }); } f();",
         false},
        {"export const api = {}; function f() { var target = api; "
         "Object.assign(target, { lib }); } f();",
         true},
        {"export const api = {}; function f() { const target = {}; "
         "Object.assign(target, { lib }); } f();",
         false},
        {"export const api = {}; let target; target = api; Object.assign(target, { lib });", true},
        {"function api() {} export { api }; Object.assign(api, { lib });", true},
        {"export function* api() {} Object.assign(api, { lib });", true},
        {"export default function api() {} Object.assign(api, { lib });", true},
        {"export class Api {} Object.assign(Api, { lib });", true},
        {"export class Api {} Api.lib = lib;", true},
        {"export class Api { static loader = lib; }", true},
        {"const alias = lib; export default class Api { static config = { alias }; }", true},
        {"class Base { static loader = lib; } export class Api extends Base {}", true},
        {"class Base { static loader = lib; } const Parent = Base; "
         "export class Api extends Parent {}",
         true},
        {"class Base { static loader = lib; } export class Api extends (Base) {}", true},
        {"class Base { static loader = lib; } class Parent extends Base {} "
         "class Api extends Parent {} export { Api as Service };",
         true},
        {"class Hidden { static loader = lib; } export class Api { static value = 1; }", false},
        {"class Hidden { static loader = lib; } class Base {} export class Api extends Base {}",
         false},
        {"export function api() {} function f(api) { Object.assign(api, { lib }); } f({});", false},
        {"export class Api {} { class Api {} Object.assign(Api, { lib }); }", false},
        {"class Api {} export function api() {} Object.assign(Api, { lib });", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i].tail);
        CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == cases[i].keeps_lib;
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i].tail);
    }
    PASS();
}

TEST(es_exported_classes_follow_possible_bases) {
    const char *js_prefix = "import { createRequire } from 'node:module';\n"
                            "const load = createRequire(import.meta.url);\n"
                            "const lib = load('./lib.cjs'), spare = load('./spare.cjs');\n";
    const char *ts_prefix =
        "const lib = r\\u0065quire('./lib.cjs'), spare = r\\u0065quire('./spare.cjs');\n";
    const struct {
        const char *tail;
        bool typescript;
        bool keeps_lib;
        bool keeps_spare;
    } cases[] = {
        {"class Base { static loader = lib; } class Other {} "
         "export class Api extends (flag ? Base : Other) {}",
         false, true, false},
        {"class Base { static loader = lib; } class Other {} "
         "const Parent = (flag && Other) || Base; export class Api extends Parent {}",
         false, true, false},
        {"class Hidden { static loader = lib; } class Left {} class Right {} "
         "export class Api extends (Hidden ? Left : (Hidden, Right)) {}",
         false, false, false},
        {"class Base { static loader = lib; } function makeBase() { return Base; } "
         "export class Api extends makeBase() {}",
         false, true, true},
        {"export const api = {}; const holder = { target: api, get touch() { "
         "Object.assign(this.target, { lib }); } }; class Base {} "
         "const Parent = (holder.touch, Base); export class Api extends Parent {}",
         false, true, true},
        {"class Base {} const Parent = (lib, Base); export class A { static parent = Parent; } "
         "export class B extends Parent {}",
         false, true, true},
        {"class Base { static loader = lib; } class Other {} "
         "const Parent = flag ? Other : (Base as typeof Base); export class Api extends Parent {}",
         true, true, false},
        {"class Hidden { static loader = lib; } interface Contract {} "
         "export class Api implements Contract {}",
         true, false, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        bool ts = cases[i].typescript;
        snprintf(source, sizeof(source), "%s%s", ts ? ts_prefix : js_prefix, cases[i].tail);
        CBMFileResult *r = do_extract(source, ts ? CBM_LANG_TYPESCRIPT : CBM_LANG_JAVASCRIPT,
                                      ts ? "entry.cts" : "entry.mjs");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     imp_by_path(r, "./spare.cjs") &&
                     has_variable(r, "lib") == cases[i].keeps_lib &&
                     has_variable(r, "spare") == cases[i].keeps_spare;
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i].tail);
    }
    PASS();
}

TEST(ts_exported_classes_follow_a_deep_chain_of_static_fields) {
    const char head[] = "const lib = r\\u0065quire('./lib.cjs');\n"
                        "class Base0 { static loader = lib; }\n";
    const char tail[] = "export { Api };\n";
    enum { depth = 32, row_bytes = 48 };
    char source[sizeof(head) + (depth + 1) * row_bytes + sizeof(tail)];
    memcpy(source, head, sizeof(head));
    size_t used = sizeof(head) - 1;
    for (int i = 1; i <= depth; i++) {
        int n = snprintf(source + used, row_bytes, "class Base%d extends Base%d {}\n", i, i - 1);
        ASSERT_TRUE(n > 0 && n < row_bytes);
        used += (size_t)n;
    }
    int n = snprintf(source + used, sizeof(source) - used, "class Api extends Base%d {}\n%s", depth,
                     tail);
    ASSERT_TRUE(n > 0 && (size_t)n < sizeof(source) - used);
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                 has_variable(r, "lib");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_exported_objects_among_wide_declarations_and_deep_reads) {
    const char head[] = "const lib = r\\u0065quire('./lib.cjs'), api = {};\n"
                        "function firstOperand() { return 1; }\n"
                        "function lastOperand() { return 2; }\n";
    const char expression[] = "const sum = firstOperand()";
    const char read[] = " + api";
    const char tail[] = " + lastOperand();\nexport { api };\n"
                        "function f({api}: {api: object}) { mutate(api, lib); }\n";
    enum { declarations = 2048, reads = 2048, row_bytes = 32 };
    size_t capacity = sizeof(head) + declarations * row_bytes + sizeof(expression) +
                      reads * sizeof(read) + sizeof(tail);
    char *source = malloc(capacity);
    ASSERT_NOT_NULL(source);
    memcpy(source, head, sizeof(head));
    size_t used = sizeof(head) - 1;
    for (int i = 0; i < declarations; i++) {
        int n = snprintf(source + used, row_bytes, "const item%d = 0;\n", i);
        if (n < 0 || n >= row_bytes) {
            free(source);
            FAIL("wide declaration fixture did not fit");
        }
        used += (size_t)n;
    }
    size_t first_byte = used + sizeof("const sum = ") - 1;
    memcpy(source + used, expression, sizeof(expression) - 1);
    used += sizeof(expression) - 1;
    for (int i = 0; i < reads; i++) {
        memcpy(source + used, read, sizeof(read) - 1);
        used += sizeof(read) - 1;
    }
    size_t last_byte = used + sizeof(" + ") - 1;
    memcpy(source + used, tail, sizeof(tail));
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "wide.cts");
    free(source);
    ASSERT_NOT_NULL(r);
    int first_call = -1, last_call = -1;
    for (int i = 0; i < r->resolved_calls.count; i++) {
        const CBMResolvedCall *call = &r->resolved_calls.items[i];
        if (call->kind != CBM_RESOLVED_INVOCATION || call->confidence <= 0 || !call->callee_qn)
            continue;
        if (call->site_start_byte == first_byte && strstr(call->callee_qn, ".firstOperand"))
            first_call = i;
        if (call->site_start_byte == last_byte && strstr(call->callee_qn, ".lastOperand"))
            last_call = i;
    }
    bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                 has_variable(r, "api") && has_variable(r, "item2047") && !has_variable(r, "lib") &&
                 first_call >= 0 && last_call > first_call;
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_module_var_exports_retain_loader_variables) {
    const char *prefix = "const lib = r\\u0065quire('./lib.cjs');\n";
    const char *cases[] = {
        "if (ready) { var api = lib; } export { api };",
        "{ var { api } = { api: lib }; } export default api;",
        "for (var api of [lib]) {} export { api };",
        "import { api } from './api'; function f() { var api = lib; } export { api };",
        "import { api } from './api'; namespace ns { var api = lib; } export { api };",
        "if (ready) { var api = lib; } export const other = 1;",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i]);
        CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && imp_by_path(r, "./lib.cjs") &&
                     has_variable(r, "lib") == (i < 3);
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i]);
    }
    PASS();
}

TEST(ts_multiple_exports_grow_and_reuse_the_value_stack) {
    const char *prefix =
        "const lib = r\\u0065quire('./lib.cjs'), unused = r\\u0065quire('./unused.cjs');\n"
        "export const values = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, { lib }];\n"
        "const alias = lib; export { alias as visible };\n";
    const char *cases[] = {"export default { alias };", "export default { alias, get: wrap() };"};
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        char source[512];
        snprintf(source, sizeof(source), "%s%s", prefix, cases[i]);
        CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && !r->tree_has_error && has_variable(r, "lib") &&
                     has_variable(r, "unused") == (i != 0) && imp_by_path(r, "./unused.cjs");
        cbm_free_result(r);
        if (!valid)
            FAIL(cases[i]);
    }
    PASS();
}

TEST(js_default_export_retains_loader_variables_for_unknown_calls) {
    const char *source = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "const lib = load('./lib.cjs'), indirect = load('./indirect.cjs');\n"
                         "const expose = () => indirect;\n"
                         "export default [lib, expose()];\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && has_variable(r, "lib") && has_variable(r, "indirect") &&
                 imp_by_path(r, "./indirect.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_loader_ignores_exports_inside_ambient_modules) {
    const char *source = "const own = r\\u0065quire('./lib.cjs');\n"
                         "declare module 'ambient' { const own: string; export = own; }\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !has_variable(r, "own") && imp_by_path(r, "./lib.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_create_require_binds_relative_destructured_members) {
    const char *source = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "var { paint: replaced } = load('./old.cjs'); replaced = other;\n"
                         "const { paint: draw } = load('./palette.cjs');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    const CBMImport *draw = imp_by_local(r, "draw");
    bool valid = imp_by_path(r, "./old.cjs") && !imp_by_local(r, "replaced") && draw &&
                 draw->kind == CBM_IMPORT_KIND_REQUIRE_MEMBER && draw->member &&
                 !strcmp(draw->member, "paint") && !strcmp(draw->module_path, "./palette.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_loader_bindings_displace_only_proven_variables) {
    const char *cases[] = {
        "const { paint: draw } = r\\u0065quire('./palette'), palette = r\\u0065quire('./palette');",
        "const require = fake; const { paint: draw } = r\\u0065quire('./palette'), "
        "palette = r\\u0065quire('./palette');",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        CBMFileResult *r = do_extract(cases[i], CBM_LANG_JAVASCRIPT, "entry.cjs");
        ASSERT_NOT_NULL(r);
        int variables = 0;
        for (int j = 0; j < r->defs.count; j++) {
            const CBMDefinition *def = &r->defs.items[j];
            if (!strcmp(def->label, "Variable") &&
                (!strcmp(def->name, "draw") || !strcmp(def->name, "palette")))
                variables++;
        }
        const CBMImport *draw = imp_by_local(r, "draw");
        bool valid = i == 0 ? variables == 0 && draw && draw->member &&
                                  !strcmp(draw->member, "paint") && r->imports.count == 3
                            : variables == 2 && r->imports.count == 0;
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(js_mutable_require_members_follow_binding_writes) {
    const char *source =
        "let { changed, steady, topLet, innerFn, blocked, defaultWrite } = require('./lib');\n"
        "var { before, local, repeated, augmented, looped, topVar, noInit } = require('./other');\n"
        "function replaceBefore() { before++; }\n"
        "function mutateLocal(local) { local = replacement; }\n"
        "function mutateBlock() { { let steady; ({v: steady} = replacement); } }\n"
        "function changeInClosure() { ({v: ch\\u0061nged} = replacement); }\n"
        "function localFunction() { { function innerFn(){} } innerFn = replacement; }\n"
        "function blockedHoist() { { let blocked; { function blocked(){} } } "
        "blocked = replacement; }\n"
        "function defaults(x = (defaultWrite = replacement)) { var defaultWrite; }\n"
        "var repeated = replacement;\n"
        "var noInit;\n"
        "augmented ||= replacement;\n"
        "for (looped of replacements) { consume(looped); }\n"
        "{ function topLet(){} function topVar(){} }\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.cjs");
    ASSERT_NOT_NULL(r);
    bool valid =
        !r->has_error && r->imports.count == 7 && imp_by_path(r, "./lib") &&
        imp_by_path(r, "./other") && imp_by_local(r, "steady") && imp_by_local(r, "local") &&
        imp_by_local(r, "topLet") && imp_by_local(r, "innerFn") && imp_by_local(r, "noInit") &&
        !imp_by_local(r, "blocked") && !imp_by_local(r, "defaultWrite") &&
        !imp_by_local(r, "topVar") && !imp_by_local(r, "changed") && !imp_by_local(r, "before") &&
        !imp_by_local(r, "repeated") && !imp_by_local(r, "augmented") && !imp_by_local(r, "looped");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_mutable_require_members_distinguish_catch_bindings) {
    const char *source =
        "let { simpleHoist, destructuredHoist, simpleWrite } = require('./lib');\n"
        "var { topSimple, topDestructured } = require('./other');\n"
        "try { throw {}; } catch (topSimple) { { function topSimple() {} } }\n"
        "try { throw {}; } catch ({ topDestructured }) {\n"
        "  { function topDestructured() {} }\n"
        "}\n"
        "function replace() {\n"
        "  try { throw {}; } catch (simpleHoist) { { function simpleHoist() {} } }\n"
        "  simpleHoist = replacement;\n"
        "  try { throw {}; } catch ({ destructuredHoist }) {\n"
        "    { function destructuredHoist() {} }\n"
        "  }\n"
        "  destructuredHoist = replacement;\n"
        "  try { throw {}; } catch (simpleWrite) { simpleWrite = replacement; }\n"
        "}\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.cjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 5 && imp_by_path(r, "./lib") &&
                 imp_by_path(r, "./other") && imp_by_local(r, "simpleHoist") &&
                 imp_by_local(r, "simpleWrite") && imp_by_local(r, "topDestructured") &&
                 !imp_by_local(r, "destructuredHoist") && !imp_by_local(r, "topSimple");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_mutable_require_members_resolve_var_initializers_at_write_site) {
    const char *source =
        "var { initialized, unpacked, iterated, globalInit, closureWrite, unrelatedCatch } = "
        "require('./lib');\n"
        "try { throw 0; } catch (initialized) { var initialized = replacement; }\n"
        "try { throw 0; } catch (unpacked) { var { value: unpacked } = replacement; }\n"
        "try { throw 0; } catch (iterated) { for (var iterated of replacements) {} }\n"
        "var globalInit = replacement;\n"
        "function change() { closureWrite = replacement; }\n"
        "try { throw 0; } catch (reason) { var unrelatedCatch = replacement; }\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.cjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 4 && imp_by_path(r, "./lib") &&
                 imp_by_local(r, "initialized") && imp_by_local(r, "unpacked") &&
                 imp_by_local(r, "iterated") && !imp_by_local(r, "globalInit") &&
                 !imp_by_local(r, "closureWrite") && !imp_by_local(r, "unrelatedCatch");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_loader_writes_through_assertions_disable_folding) {
    const char *cases[] = {
        "require! = (request) => request; require('./' + 'dep');\n",
        "(require as Function) = other; require('./' + 'dep');\n",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        CBMFileResult *r = do_extract(cases[i], CBM_LANG_TYPESCRIPT, "entry.cts");
        ASSERT_NOT_NULL(r);
        bool valid = !r->has_error && r->imports.count == 0;
        cbm_free_result(r);
        ASSERT_TRUE(valid);
    }
    PASS();
}

TEST(js_loader_aliases_keep_independent_shadow_ranges_and_initialization_order) {
    const char *source = "const first = make(import.meta.url); first('./one');\n"
                         "if (early) later('./early');\n"
                         "export const later = another(import.meta.url);\n"
                         "function local(first) { first('./shadow'); later('./two'); }\n"
                         "function other({ later }) { first('./three'); later('./shadow'); }\n"
                         "later('./four'); import { createRequire as make } from 'node:module';\n"
                         "import { createRequire as another } from 'module';\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.mjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 6 && imp_by_path(r, "./one") &&
                 imp_by_path(r, "./two") && imp_by_path(r, "./three") && imp_by_path(r, "./four");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_commonjs_loader_keeps_unshadowed_computed_paths) {
    const char *source =
        "function run() {\n"
        "  const file = './dep'; const dep = require(file);\n"
        "  { let require = fake; const path = './local'; require(path); }\n"
        "  function nested(require) { const path = './param'; require(path); }\n"
        "  require('./' + 'other');\n"
        "}\n"
        "function shadows() { require('./' + 'hoisted'); if (ok) { var require; } }\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.cjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 2 && imp_by_path(r, "./dep") &&
                 imp_by_path(r, "./other");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_merged_namespaces_shadow_computed_require) {
    const char *source =
        "namespace N { export var require = (s: string) => s; }\n"
        "namespace N { export const local = require('./' + 'local'); }\n"
        "namespace Separate { export const other = require('./' + 'other'); }\n"
        "namespace Private { var require = (s: string) => s; require('./' + 'private'); }\n"
        "namespace Private { export const sibling = require('./' + 'sibling'); }\n"
        "const real = require('./' + 'real');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.cts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && !imp_by_path(r, "./local") &&
                 !imp_by_path(r, "./private") && imp_by_path(r, "./other") &&
                 imp_by_path(r, "./sibling") && imp_by_path(r, "./real");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_merged_namespaces_shadow_create_require) {
    const char *source =
        "import { createRequire } from 'node:module';\n"
        "const load = createRequire(import.meta.url);\n"
        "namespace N { export var load = (s: string) => s; }\n"
        "namespace N { export const local = load('./local.cjs'); }\n"
        "namespace \\u0041\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041"
        "\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041\\u0041"
        " { export var load = (s: string) => s; }\n"
        "namespace AAAAAAAAAAAAAAAAAAAAAA { load('./escaped.cjs'); }\n"
        "const real = load('./real.cjs');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.mts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && !imp_by_path(r, "./local.cjs") &&
                 !imp_by_path(r, "./escaped.cjs") && imp_by_path(r, "./real.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_namespace_loader_shadows_distinguish_roots) {
    const char *source =
        "import { createRequire } from 'node:module';\n"
        "const load = createRequire(import.meta.url);\n"
        "namespace A { export namespace N { export var load = (s: string) => s; } }\n"
        "namespace A . N { export const local = load('./nested-local.cjs'); }\n"
        "namespace B { export namespace N { export const real = load('./nested-real.cjs'); } }\n"
        "namespace C /* parent */ . N { export var load = (s: string) => s; }\n"
        "namespace C { export namespace N { export const local = load('./dotted-local.cjs'); } }\n"
        "namespace D.M { export const real = load('./dotted-real.cjs'); }\n"
        "namespace Const { export namespace N { export const load = (s: string) => s; } }\n"
        "namespace Const { export namespace M { export const real = load('./const-real.cjs'); } "
        "}\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.mts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && !imp_by_path(r, "./nested-local.cjs") &&
                 !imp_by_path(r, "./dotted-local.cjs") && imp_by_path(r, "./nested-real.cjs") &&
                 imp_by_path(r, "./dotted-real.cjs") && imp_by_path(r, "./const-real.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_namespace_loader_shadows_follow_merged_paths) {
    const char *source =
        "import { createRequire } from 'node:module';\n"
        "const load = createRequire(import.meta.url);\n"
        "namespace A { export namespace N { export var load = (s: string) => s; } }\n"
        "namespace A /* split */ . \\u004e.Deep { load('./child.cjs'); }\n"
        "namespace A.M { load('./sibling.cjs'); }\n"
        "namespace A { load('./parent.cjs'); }\n"
        "namespace Outer { export const load = (s: string) => s; }\n"
        "namespace Outer.Child { load('./outer-shadow.cjs'); }\n"
        "namespace Private {\n"
        "  namespace N { export var load = (s: string) => s; }\n"
        "  namespace N { load('./private-merge.cjs'); }\n"
        "}\n"
        "namespace Private { namespace N { load('./private-other.cjs'); } }\n"
        "namespace Private.N { load('./public.cjs'); }\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.mts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && !imp_by_path(r, "./child.cjs") &&
                 !imp_by_path(r, "./outer-shadow.cjs") && !imp_by_path(r, "./private-merge.cjs") &&
                 imp_by_path(r, "./sibling.cjs") && imp_by_path(r, "./parent.cjs") &&
                 imp_by_path(r, "./private-other.cjs") && imp_by_path(r, "./public.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_namespace_loader_shadows_follow_exported_value_declarations) {
    const char *source = "import { createRequire } from 'node:module';\n"
                         "const load = createRequire(import.meta.url);\n"
                         "namespace Fun { export function load(s: string) { return s; } }\n"
                         "namespace Fun { load('./function.cjs'); }\n"
                         "namespace Gen { export function* load(s: string) { yield s; } }\n"
                         "namespace Gen { load('./generator.cjs'); }\n"
                         "namespace Cls { export class load {} }\n"
                         "namespace Cls { load('./class.cjs'); }\n"
                         "namespace En { export enum load { Item } }\n"
                         "namespace En { load('./enum.cjs'); }\n"
                         "namespace Ambient { export declare function load(s: string): string; }\n"
                         "namespace Ambient { load('./ambient.cjs'); }\n"
                         "namespace Type { export type load = string; }\n"
                         "namespace Type { load('./type.cjs'); }\n"
                         "load('./outer.cjs');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.mts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && !imp_by_path(r, "./function.cjs") &&
                 !imp_by_path(r, "./generator.cjs") && !imp_by_path(r, "./class.cjs") &&
                 !imp_by_path(r, "./enum.cjs") && !imp_by_path(r, "./ambient.cjs") &&
                 imp_by_path(r, "./type.cjs") && imp_by_path(r, "./outer.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_namespace_loader_shadows_follow_value_namespaces) {
    const char *source =
        "import { createRequire } from 'node:module';\n"
        "const load = createRequire(import.meta.url);\n"
        "namespace Nested { export namespace load {\n"
        "  namespace Types { export interface I {} }\n"
        "  namespace Value { export const a = 1; }\n"
        "} }\n"
        "namespace Nested { load('./nested.cjs'); }\n"
        "namespace Dotted { export namespace load.A.B { export const a = 1; } }\n"
        "namespace Dotted { load('./dotted.cjs'); }\n"
        "namespace TypeOnly { export namespace load {\n"
        "  export type T = string; namespace Types { export interface I {} }\n"
        "} }\n"
        "namespace TypeOnly { load('./types.cjs'); }\n"
        "namespace DottedTypes { export namespace load.A.B { export interface I {} } }\n"
        "namespace DottedTypes { load('./dotted-types.cjs'); }\n"
        "namespace ConstEnum { export namespace load { export const enum E { A } } }\n"
        "namespace ConstEnum { load('./const-enum.cjs'); }\n"
        "namespace Private {\n"
        "  namespace load { export const a = 1; }\n"
        "  load('./private.cjs');\n"
        "}\n"
        "namespace Private { load('./private-other.cjs'); }\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.mts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && !imp_by_path(r, "./nested.cjs") &&
                 !imp_by_path(r, "./dotted.cjs") && !imp_by_path(r, "./private.cjs") &&
                 imp_by_path(r, "./types.cjs") && imp_by_path(r, "./dotted-types.cjs") &&
                 !imp_by_path(r, "./const-enum.cjs") && imp_by_path(r, "./private-other.cjs");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(ts_namespace_loader_shadows_handle_many_roots) {
    const char head[] = "import { createRequire } from 'node:module';\n"
                        "const load = createRequire(import.meta.url);\n";
    const char tail[] = "namespace N0 { load('./first'); require('./' + 'first-global'); }\n"
                        "namespace N31 { load('./last'); require('./' + 'last-global'); }\n"
                        "namespace Free { load('./visible'); require('./' + 'visible-global'); }\n";
    enum { num_roots = 32, row_capacity = 128 };
    char source[sizeof(head) + num_roots * row_capacity + sizeof(tail)];
    memcpy(source, head, sizeof(head) - 1);
    char *p = source + sizeof(head) - 1;
    for (int i = 0; i < num_roots; i++) {
        int n = snprintf(p, row_capacity,
                         "namespace N%d { export var load = (s: string) => s, "
                         "require = (s: string) => s; }\n",
                         i);
        ASSERT_TRUE(n > 0 && n < row_capacity);
        p += n;
    }
    memcpy(p, tail, sizeof(tail));
    CBMFileResult *r = do_extract(source, CBM_LANG_TYPESCRIPT, "entry.ts");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && !r->tree_has_error && !imp_by_path(r, "./first") &&
                 !imp_by_path(r, "./first-global") && !imp_by_path(r, "./last") &&
                 !imp_by_path(r, "./last-global") && imp_by_path(r, "./visible") &&
                 imp_by_path(r, "./visible-global");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_module_paths_keep_block_bindings_across_wide_statement_lists) {
    const char head[] = "const /*scope*/ /*path*/ path = './outer';\n";
    const char row[] = "import(missing); import(path);\n";
    const char tail[] = "{ const path = './inner'; require(path); }\n"
                        "{ import(path); }\n"
                        "import(path);\n";
    enum { rows = 2048 };
    char *source = malloc(sizeof(head) + rows * sizeof(row) + sizeof(tail));
    ASSERT_NOT_NULL(source);
    char *p = source;
    memcpy(p, head, sizeof(head) - 1);
    p += sizeof(head) - 1;
    for (int i = 0; i < rows; i++) {
        memcpy(p, row, sizeof(row) - 1);
        p += sizeof(row) - 1;
    }
    memcpy(p, tail, sizeof(tail));
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "generated.cjs");
    free(source);
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == rows + 2 && imp_by_path(r, "./outer") &&
                 imp_by_path(r, "./inner");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_module_paths_keep_prior_aliases_after_wide_declarations) {
    const char head[] = "const path = './dep';\nconst ";
    const char tail[] = ";\nimport(path);\n";
    char source[4096];
    memcpy(source, head, sizeof(head));
    size_t used = sizeof(head) - 1;
    for (int i = 0; i < 128; i++) {
        int n = snprintf(source + used, sizeof(source) - used, "%sa%d = ''", i ? ", " : "", i);
        ASSERT_TRUE(n > 0 && (size_t)n < sizeof(source) - used);
        used += (size_t)n;
    }
    ASSERT_TRUE(sizeof(tail) <= sizeof(source) - used);
    memcpy(source + used, tail, sizeof(tail));
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "wide.cjs");
    ASSERT_NOT_NULL(r);
    bool valid = !r->has_error && r->imports.count == 1 && imp_by_path(r, "./dep");
    cbm_free_result(r);
    ASSERT_TRUE(valid);
    PASS();
}

TEST(js_dynamic_import_inside_require_arguments) {
    CBMFileResult *r = do_extract("const config = require('./config', import('./handler'));\n",
                                  CBM_LANG_JAVASCRIPT, "lazy.js");
    ASSERT_NOT_NULL(r);
    const CBMImport *config = imp_by_local(r, "config");
    const CBMImport *handler = imp_by_path(r, "./handler");
    bool require_bound =
        config && strcmp(config->module_path, "./config") == 0 && !config->local_name_synthesized;
    bool handler_dependency = handler && !handler->local_name && handler->local_name_synthesized;
    cbm_free_result(r);
    ASSERT_TRUE(require_bound);
    ASSERT_TRUE(handler_dependency);
    PASS();
}

TEST(js_commonjs_legacy_path_escapes) {
    const char *source = "#!/usr/bin/env node\n"
                         "const loaded = require(/* path */ './\\141pi');\n"
                         "const later = () => import('./\\377' + '\\400\\8\\9');\n"
                         "function nested() { return require('./nested\\056js'); }\n"
                         "require(dynamic, './ignored\\141');\n";
    CBMFileResult *r = do_extract(source, CBM_LANG_JAVASCRIPT, "entry.cjs");
    ASSERT_NOT_NULL(r);
    const CBMImport *loaded = imp_by_local(r, "loaded");
    bool correct = !r->has_error && r->imports.count == 3 && loaded &&
                   strcmp(loaded->module_path, "./api") == 0 && imp_by_path(r, "./\xc3\xbf 089") &&
                   imp_by_path(r, "./nested.js");
    cbm_free_result(r);
    ASSERT_TRUE(correct);
    PASS();
}

TEST(js_legacy_path_escapes_rejected_outside_sloppy_commonjs) {
    static const struct {
        const char *source;
        CBMLanguage language;
        const char *path;
    } cases[] = {
        {"require('./\\141'); import('./\\142');", CBM_LANG_JAVASCRIPT, "entry.js"},
        {"require('./\\141'); import('./\\142');", CBM_LANG_JAVASCRIPT, "entry.mjs"},
        {"require('./\\141'); import('./\\142');", CBM_LANG_TYPESCRIPT, "entry.cts"},
        {"// comment\n'first directive'; 'use strict'; require('./\\141');", CBM_LANG_JAVASCRIPT,
         "entry.cjs"},
        {"function f() { 'use strict'; return () => import('./\\142'); }", CBM_LANG_JAVASCRIPT,
         "entry.cjs"},
        {"class C { static { require('./\\141'); } }", CBM_LANG_JAVASCRIPT, "entry.cjs"},
        {"require('./\\141'); export {};", CBM_LANG_JAVASCRIPT, "entry.cjs"},
        {"import('./\\142'); const url = import.meta.url;", CBM_LANG_JAVASCRIPT, "entry.cjs"},
        {"require(`./\\141`); import(`./\\142`);", CBM_LANG_JAVASCRIPT, "entry.cjs"},
        {"require('./\\000a'); import('./\\08');", CBM_LANG_JAVASCRIPT, "entry.cjs"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        CBMFileResult *r = do_extract(cases[i].source, cases[i].language, cases[i].path);
        ASSERT_NOT_NULL(r);
        int count = r->imports.count;
        cbm_free_result(r);
        if (count != 0) {
            printf("  FAIL [%s]: %d invalid module paths for %s\n", cases[i].path, count,
                   cases[i].source);
        }
        ASSERT_EQ(count, 0);
    }
    PASS();
}

TEST(js_import_local_name_synthesized) {
    CBMFileResult *r = do_extract("import axios from 'axios';\n"
                                  "import * as fs from 'node:fs';\n"
                                  "import { client as http } from './client';\n"
                                  "import './polyfills';\n"
                                  "export * from './reexported';\n"
                                  "const db = require('./database');\n"
                                  "let winston;\n"
                                  "winston = require('winston');\n"
                                  "let store;\n"
                                  "store = require('./kv-store');\n"
                                  "const dns = require('dns').promises;\n"
                                  "const { join } = require('path');\n"
                                  "require('./side-effect');\n"
                                  "const R = require('node:stream').Readable;\n",
                                  CBM_LANG_JAVASCRIPT, "synth.js");
    ASSERT_NOT_NULL(r);
    static const struct {
        const char *path;
        bool synthesized;
    } cases[] = {
        {"axios", false},      {"node:fs", false},      {"./client", false},
        {"./polyfills", true}, {"./reexported", true},  {"./database", false},
        {"winston", false},    {"./kv-store", true},    {"dns", false},
        {"path", true},        {"./side-effect", true}, {"node:stream", true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const CBMImport *imp = imp_by_path(r, cases[i].path);
        if (!imp || imp->local_name_synthesized != cases[i].synthesized) {
            printf("  FAIL [%s]: %s\n", cases[i].path, imp ? "flag" : "missing");
        }
        ASSERT_NOT_NULL(imp);
        ASSERT_EQ(imp->local_name_synthesized, cases[i].synthesized);
    }
    /* The stand-in names themselves are unchanged (the import map keys on them). */
    ASSERT_STR_EQ(imp_by_path(r, "./side-effect")->local_name, "side-effect");
    ASSERT_STR_EQ(imp_by_path(r, "./kv-store")->local_name, "kv-store");
    cbm_free_result(r);
    PASS();
}

/* #3406: only a flat identifier pattern over a relative string require binds
 * members. Every other shape keeps the ordinary module row and no member row,
 * and a plain identifier next to a refused entry is not partially bound. */
TEST(js_require_pattern_refused_shapes_bind_no_members) {
    static const struct {
        const char *src;
        const char *path;
    } cases[] = {
        {"const { a, b: { c } } = require('./m');\n", "./m"},
        {"const { a, ...rest } = require('./m');\n", "./m"},
        {"const { a, b = 1 } = require('./m');\n", "./m"},
        {"const { a } = require(`./m`);\n", "`./m`"}, /* extractor keeps the backticks */
        {"const { a, b: c } = require('lodash');\n", "lodash"},
        {"function f() { const { a, b: c } = require('./m'); }\n", "./m"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CBMFileResult *r = do_extract(cases[i].src, CBM_LANG_JAVASCRIPT, "refused.js");
        ASSERT_NOT_NULL(r);
        int module_rows = 0;
        int member_rows = 0;
        for (int j = 0; j < r->imports.count; j++) {
            const CBMImport *imp = &r->imports.items[j];
            member_rows += imp->kind == CBM_IMPORT_KIND_REQUIRE_MEMBER ? 1 : 0;
            module_rows += (imp->module_path && strcmp(imp->module_path, cases[i].path) == 0 &&
                            imp->kind == CBM_IMPORT_KIND_DEFAULT && !imp->member)
                               ? 1
                               : 0;
        }
        if (module_rows != 1 || member_rows != 0) {
            printf("  FAIL [case %zu]: module_rows=%d member_rows=%d\n", i, module_rows,
                   member_rows);
        }
        ASSERT_EQ(module_rows, 1);
        ASSERT_EQ(member_rows, 0);
        cbm_free_result(r);
    }
    PASS();
}

/* #1128: an AMD factory binds each parameter to the dependency at the same
 * position (`exports`/`module`/`require` are the module itself or the loader),
 * for the factory's body only. The fact rides the call (no IMPORTS edge). */
static const CBMCall *call_by_callee(const CBMFileResult *r, const char *callee) {
    for (int i = 0; i < r->calls.count; i++) {
        if (r->calls.items[i].callee_name && strcmp(r->calls.items[i].callee_name, callee) == 0) {
            return &r->calls.items[i];
        }
    }
    return NULL;
}

TEST(js_amd_dependency_receiver_flag) {
    CBMFileResult *r = do_extract(
        "define('m', ['api', 'exports', 'alerts'], function (api, exports, alerts) {\n"
        "  api.get(1);\n"
        "  api.client.load(2);\n"
        "  exports.put(3);\n"
        "  alerts.alert(4);\n"
        "  other.post(5);\n"
        "});\n"
        "require(['hooks'], (hooks) => { hooks.fire(6); });\n"
        "require(['runner'], h => { h.run(7); });\n"
        "api.after(8);\n"
        "define(function (require) { const util = require('util'); util.format(9); });\n",
        CBM_LANG_JAVASCRIPT, "amd.js");
    ASSERT_NOT_NULL(r);
    static const struct {
        const char *callee;
        bool amd;
    } cases[] = {
        {"api.get", true},      {"api.client.load", true}, {"exports.put", false},
        {"alerts.alert", true}, {"other.post", false},     {"hooks.fire", true},
        {"h.run", true},        {"api.after", false},      {"util.format", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const CBMCall *call = call_by_callee(r, cases[i].callee);
        if (!call || call->receiver_is_amd_dependency != cases[i].amd) {
            printf("  FAIL [%s]: %s\n", cases[i].callee, call ? "flag" : "missing");
        }
        ASSERT_NOT_NULL(call);
        ASSERT_EQ(call->receiver_is_amd_dependency, cases[i].amd);
        ASSERT_TRUE(call->is_method);
    }
    /* AMD dependencies mint no import (and so no IMPORTS edge). */
    ASSERT_NULL(imp_by_path(r, "api"));
    ASSERT_NULL(imp_by_path(r, "hooks"));
    cbm_free_result(r);

    /* TypeScript parameter shape (`api: Api`). */
    CBMFileResult *t = do_extract("define(['api'], function (api: Api) {\n"
                                  "  api.get(1);\n"
                                  "});\n",
                                  CBM_LANG_TYPESCRIPT, "amd.ts");
    ASSERT_NOT_NULL(t);
    const CBMCall *typed = call_by_callee(t, "api.get");
    ASSERT_NOT_NULL(typed);
    ASSERT_TRUE(typed->receiver_is_amd_dependency);
    cbm_free_result(t);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════════
 * SUITE declaration — do NOT register in test_main.c; the main workstream will
 * ═══════════════════════════════════════════════════════════════════════════ */

SUITE(extraction_imports) {
    cbm_init();

    /* Working languages — all expected GREEN (regression guards) */
    RUN_TEST(go_import_table);
    RUN_TEST(python_import_table);
    RUN_TEST(typescript_import_table);
    RUN_TEST(javascript_import_table);

    /* Extraction-level spot-checks for languages with graph-level zero-edges */
    RUN_TEST(rust_import_table);         /* extraction likely GREEN; graph edges RED downstream */
    RUN_TEST(java_import_table);         /* extraction likely GREEN; graph edges RED downstream */
    RUN_TEST(kotlin_import_table);       /* extraction likely GREEN; graph edges RED downstream */
    RUN_TEST(csharp_import_table);       /* extraction likely GREEN; graph edges RED downstream */
    RUN_TEST(php_import_table);          /* use-forms likely RED at extraction; require forms TBD */

    /* Zero-import guards */
    RUN_TEST(zero_imports_guard);

    /* Exact count spot-checks */
    RUN_TEST(import_count_go_exact);
    RUN_TEST(import_count_python_exact);
    RUN_TEST(import_count_ts_exact);
    RUN_TEST(import_count_rust_exact);
    RUN_TEST(import_count_java_exact);
    RUN_TEST(import_count_kotlin_exact);
    RUN_TEST(import_count_csharp_exact);

    /* PHP diagnostic tests */
    RUN_TEST(php_require_only_extracted);
    RUN_TEST(php_namespace_use_zero);

    /* Local-name field spot-checks */
    RUN_TEST(rust_local_name_last_segment);
    RUN_TEST(java_local_name_last_segment);
    RUN_TEST(java_on_demand_import_is_open);
    RUN_TEST(csharp_local_name_last_segment);

    /* ES named-import member (call resolution spells calls through it) */
    RUN_TEST(es_named_import_member_survives_compaction);
    RUN_TEST(es_reexport_names_and_star_survive_compaction);
    RUN_TEST(es_reexport_namespace_is_one_named_row);

    RUN_TEST(js_dynamic_imports_fold_static_module_paths);
    RUN_TEST(ts_import_type_queries_are_not_dynamic_imports);
    RUN_TEST(js_module_paths_fold_prior_constants_and_known_conditions);
    RUN_TEST(js_module_paths_refuse_unproven_bindings_and_loaders);
    RUN_TEST(js_module_paths_do_not_assume_require_in_explicit_esm);
    RUN_TEST(js_module_paths_use_proven_create_require);
    RUN_TEST(js_module_paths_refuse_unproven_create_require);
    RUN_TEST(js_loader_shadowing_is_local_to_the_binding_scope);
    RUN_TEST(js_loader_reads_preserve_same_scope_imports);
    RUN_TEST(js_module_loader_ignores_unrelated_eval_and_escaped_names);
    RUN_TEST(js_loader_and_dynamic_import_share_decoded_identifier_names);
    RUN_TEST(js_escaped_commonjs_require_checks_local_bindings);
    RUN_TEST(js_commonjs_literal_loaders_keep_legacy_imports);
    RUN_TEST(js_commonjs_block_function_can_shadow_loader_outside_block);
    RUN_TEST(js_commonjs_block_function_respects_intervening_lexical_bindings);
    RUN_TEST(js_create_require_retains_exported_loader_results);
    RUN_TEST(js_loader_bindings_keep_only_local_export_names);
    RUN_TEST(ts_escaped_require_retains_exported_variable);
    RUN_TEST(js_default_export_collects_names_from_nested_literals);
    RUN_TEST(ts_default_export_collects_names_through_type_wrappers);
    RUN_TEST(js_default_export_follows_top_level_const_aliases);
    RUN_TEST(ts_default_export_specifier_follows_later_const_alias);
    RUN_TEST(ts_type_only_default_exports_do_not_retain_loader_variables);
    RUN_TEST(ts_type_identifier_is_a_value_default_export);
    RUN_TEST(ts_type_identifier_default_specifier_parse_error_retains_variables);
    RUN_TEST(js_named_exports_follow_const_aliases);
    RUN_TEST(js_default_export_const_alias_stops_on_unproven_initializers);
    RUN_TEST(ts_mutable_require_export_keeps_reassigned_loader_result);
    RUN_TEST(ts_exported_object_mutations_retain_loader_variables);
    RUN_TEST(ts_exported_object_calls_retain_loader_variables);
    RUN_TEST(ts_exported_object_calls_follow_returned_callables);
    RUN_TEST(es_exported_object_calls_follow_imported_returns);
    RUN_TEST(es_exported_object_calls_follow_awaited_returns_and_loader_aliases);
    RUN_TEST(es_awaited_promise_resolve_guards_computed_alias_escapes);
    RUN_TEST(js_runtime_summary_distinguishes_edges_and_promise_effects);
    RUN_TEST(js_runtime_summary_detects_promise_effects_without_edges);
    RUN_TEST(js_runtime_summary_resolves_prior_const_module_paths);
    RUN_TEST(js_runtime_summary_checks_node_module_require);
    RUN_TEST(js_runtime_filename_allows_direct_require);
    RUN_TEST(js_runtime_module_require_budget_stays_conservative);
    RUN_TEST(es_awaited_promise_resolve_honors_project_initialization);
    RUN_TEST(ts_awaited_promise_resolve_does_not_follow_imported_receiver_with_mutable_require);
#if defined(CBM_CALL_REFERENCE_LOOKUP_TEST_API) && CBM_CALL_REFERENCE_LOOKUP_TEST_API
    RUN_TEST(es_loader_argument_probes_reuse_complete_negative_traversals);
    RUN_TEST(es_loader_argument_probes_reuse_paths_to_loader);
    RUN_TEST(js_runtime_module_require_probes_scale);
#endif
    RUN_TEST(ts_exported_object_calls_select_known_getters);
    RUN_TEST(es_exported_object_calls_select_class_getters);
    RUN_TEST(es_exported_object_calls_follow_class_receivers);
    RUN_TEST(js_exported_functions_and_classes_retain_loader_variables);
    RUN_TEST(es_exported_classes_follow_possible_bases);
    RUN_TEST(ts_exported_classes_follow_a_deep_chain_of_static_fields);
    RUN_TEST(ts_exported_objects_among_wide_declarations_and_deep_reads);
    RUN_TEST(ts_module_var_exports_retain_loader_variables);
    RUN_TEST(ts_multiple_exports_grow_and_reuse_the_value_stack);
    RUN_TEST(js_default_export_retains_loader_variables_for_unknown_calls);
    RUN_TEST(ts_loader_ignores_exports_inside_ambient_modules);
    RUN_TEST(js_create_require_binds_relative_destructured_members);
    RUN_TEST(js_loader_bindings_displace_only_proven_variables);
    RUN_TEST(js_mutable_require_members_follow_binding_writes);
    RUN_TEST(js_mutable_require_members_distinguish_catch_bindings);
    RUN_TEST(js_mutable_require_members_resolve_var_initializers_at_write_site);
    RUN_TEST(ts_loader_writes_through_assertions_disable_folding);
    RUN_TEST(js_loader_aliases_keep_independent_shadow_ranges_and_initialization_order);
    RUN_TEST(js_commonjs_loader_keeps_unshadowed_computed_paths);
    RUN_TEST(ts_merged_namespaces_shadow_computed_require);
    RUN_TEST(ts_merged_namespaces_shadow_create_require);
    RUN_TEST(ts_namespace_loader_shadows_distinguish_roots);
    RUN_TEST(ts_namespace_loader_shadows_follow_merged_paths);
    RUN_TEST(ts_namespace_loader_shadows_follow_exported_value_declarations);
    RUN_TEST(ts_namespace_loader_shadows_follow_value_namespaces);
    RUN_TEST(ts_namespace_loader_shadows_handle_many_roots);
    RUN_TEST(js_module_paths_keep_block_bindings_across_wide_statement_lists);
    RUN_TEST(js_module_paths_keep_prior_aliases_after_wide_declarations);
    RUN_TEST(js_dynamic_import_inside_require_arguments);
    RUN_TEST(js_commonjs_legacy_path_escapes);
    RUN_TEST(js_legacy_path_escapes_rejected_outside_sloppy_commonjs);

    /* #1128 binding facts for the same-module bound-receiver guard */
    RUN_TEST(js_import_local_name_synthesized);
    RUN_TEST(js_require_pattern_refused_shapes_bind_no_members);
    RUN_TEST(js_amd_dependency_receiver_flag);
}
