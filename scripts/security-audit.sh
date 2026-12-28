#!/usr/bin/env bash
set -euo pipefail

# Layer 1: Static security audit — scans C source for dangerous calls.
# Every occurrence must be on the checked-in allow-list.
#
# Usage: scripts/security-audit.sh

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ALLOWLIST="$ROOT/scripts/security-allowlist.txt"

if [[ ! -f "$ALLOWLIST" ]]; then
    echo "FAIL: allow-list not found: $ALLOWLIST"
    exit 1
fi

# Use a flag file to communicate failures from subshells
FAIL_FLAG=$(mktemp)
echo "0" > "$FAIL_FLAG"
trap 'rm -f "$FAIL_FLAG"' EXIT

fail() {
    echo "1" > "$FAIL_FLAG"
}

# ── 1. Dangerous function calls ─────────────────────────────────

echo "=== Layer 1: Static Security Audit ==="
echo ""
echo "--- Scanning for dangerous function calls ---"

# For each file:function pair on the allow-list, the file is allowed to contain
# that function. Any file:function NOT on the list causes failure.
FUNC_LIST="system popen cbm_popen execl fork"

while IFS= read -r file; do
    relfile="${file#"$ROOT/"}"

    for func in $FUNC_LIST; do
        # Match complete C identifiers, including calls at column one and
        # whitespace before '('. Git wrappers use the existing cbm_popen key;
        # neither wrapper family may be mistaken for raw popen.
        case "$func" in
            cbm_popen) pattern='(^|[^[:alnum:]_])cbm_popen(_git)?[[:space:]]*\(' ;;
            *)         pattern="(^|[^[:alnum:]_])${func}[[:space:]]*\\(" ;;
        esac

        # Grep for pattern, excluding comments and #define lines
        if grep -nE "$pattern" "$file" 2>/dev/null | grep -v '^\s*//' | grep -v '^\s*\*' | grep -v '#define' > /dev/null 2>&1; then
            if ! grep -q "^${relfile}:${func}:" "$ALLOWLIST" 2>/dev/null; then
                echo "BLOCKED: ${relfile}: contains ${func}() — not on allow-list"
                grep -nE "$pattern" "$file" 2>/dev/null | grep -v '^\s*//' | grep -v '^\s*\*' | grep -v '#define' | head -3 | sed 's/^/  /'
                fail
            fi
        fi
    done
done < <(find "$ROOT/src" -name '*.c' -type f | sort)

# ── 1b. Raw network calls (count-bounded explicit exceptions) ───
#
# The graph-UI HTTP server (src/ui/httpd.c) is the one component that owns a
# listening socket. It is first-party, binds 127.0.0.1 only, and is audited
# separately by scripts/security-ui.sh (binding + CORS checks), so it is
# exempt from this scan. Coordination and authenticated UI readiness may use
# only explicitly count-bounded, helper-scoped AF_UNIX or loopback-v4 calls.

echo ""
echo "--- Scanning for raw network calls ---"

NETWORK_OK=true
if ! python3 "$ROOT/scripts/security-network-source-audit.py" "$ROOT" "$ALLOWLIST"; then
    fail
    NETWORK_OK=false
fi
if $NETWORK_OK; then
    echo "OK: Raw network calls are absent or explicitly count-bounded."
fi

# ── 2. Hardcoded URLs in string literals ─────────────────────────

echo ""
echo "--- Scanning for hardcoded URLs ---"

# Extract allowed URL prefixes from the allow-list
# Format: URL:<url>:<justification>
ALLOWED_URLS=()
while IFS= read -r line; do
    [[ "$line" =~ ^#.*$ ]] && continue
    [[ -z "$line" ]] && continue
    if [[ "$line" =~ ^URL: ]]; then
        rest="${line#URL:}"
        # Extract URL (scheme://host/path) — stop at first colon that follows a non-slash
        if [[ "$rest" =~ ^(https?://[^[:space:]]+) ]]; then
            # The URL part extends until the justification separator
            # Use the fact that justifications follow the pattern ":word word"
            url_part="${BASH_REMATCH[1]}"
            # Remove trailing justification after last colon that precedes a space
            url_part="${url_part%%:[A-Za-z]*}"
            ALLOWED_URLS+=("$url_part")
        fi
    fi
done < "$ALLOWLIST"

URL_OK=true

# Non-functional URL patterns to skip (comments, placeholders, comparisons, patterns)
is_placeholder_url() {
    local url="$1"
    case "$url" in
        # Placeholder/example URLs in comments and code
        https://host/*|http://host/*) return 0 ;;
        https://...*|http://...*) return 0 ;;
        # Protocol prefix comparisons (strncmp, mg_match)
        http://) return 0 ;;
        https://) return 0 ;;
        # mg_match glob patterns with wildcards
        http://localhost:*) return 0 ;;
        http://127.0.0.1:*) return 0 ;;
    esac
    return 1
}

while IFS= read -r file; do
    relfile="${file#"$ROOT/"}"

    # Find lines with URLs (excluding comments)
    while IFS= read -r match; do
        [[ -z "$match" ]] && continue

        # Skip lines that are clearly comments (/* ... */ or // ...)
        line_content="${match#*:}"  # Remove line number prefix
        # Skip if the URL appears only in a comment on this line
        if echo "$line_content" | grep -qE '^\s*/[/*]'; then
            continue
        fi
        # A reviewed source fixture grants no URL prefix to other code.
        literal="${line_content#"${line_content%%[![:space:]]*}"}"
        if grep -Fqx "URL_LITERAL:$relfile:$literal" "$ALLOWLIST"; then
            continue
        fi

        # Extract URLs using grep -oE (POSIX-compatible)
        while IFS= read -r url; do
            [[ -z "$url" ]] && continue

            # Skip non-functional placeholder URLs
            if is_placeholder_url "$url"; then
                continue
            fi

            allowed=false
            for aurl in "${ALLOWED_URLS[@]+"${ALLOWED_URLS[@]}"}"; do
                if [[ "$url" == "$aurl"* ]]; then
                    allowed=true
                    break
                fi
            done

            if ! $allowed; then
                echo "BLOCKED: ${relfile}: URL not on allow-list: $url"
                fail
                URL_OK=false
            fi
        done < <(echo "$match" | grep -oE 'https?://[A-Za-z0-9._/~:@!$&()*+,;=?#%-]+' || true)
    done < <(grep -n 'https\?://' "$file" 2>/dev/null | grep -v '^\s*//' | grep -v '^\s*\*' || true)
done < <(find "$ROOT/src" -name '*.c' -type f | sort)

if $URL_OK; then
    echo "OK: All URLs are on the allow-list."
fi

# ── 3. File writes outside expected paths ────────────────────────

echo ""
echo "--- Scanning for unexpected file writes in src/ ---"

FOPEN_FOUND=false
while IFS= read -r file; do
    relfile="${file#"$ROOT/"}"
    matches=$(grep -n 'fopen.*"w' "$file" 2>/dev/null \
        | grep -v '^\s*//' || true)
    [[ -z "$matches" ]] && continue
    case "$relfile" in
        src/cli/cli.c|src/store/store.c|src/pipeline/*.c|src/foundation/log.c|src/foundation/diagnostics.c|src/ui/http_server.c|src/ui/config.c|src/mcp/mcp.c)
            ;; # Known safe (diagnostics.c: atomic .tmp+rename metrics dump to configured path)
        *)
            actual_count=$(printf '%s\n' "$matches" | wc -l | tr -d ' ')
            allowance=$(grep -E "^WRITE:${relfile}:[0-9]+:" \
                "$ALLOWLIST" 2>/dev/null || true)
            allowance_count=$(printf '%s\n' "$allowance" | grep -c . || true)
            expected_count=$(printf '%s\n' "$allowance" | cut -d: -f3)
            if [[ "$allowance_count" != "1" ||
                  "$actual_count" != "$expected_count" ]]; then
                echo "REVIEW: ${relfile}: unexpected fopen(\"w\") surface"
                echo "  expected=${expected_count:-none} actual=${actual_count}"
                printf '%s\n' "$matches" | sed 's/^/  /'
                FOPEN_FOUND=true
            else
                echo "REVIEWED: ${relfile}: ${actual_count} count-bounded file write(s)"
            fi
            ;;
    esac
done < <(find "$ROOT/src" -name '*.c' -type f | sort)

if ! $FOPEN_FOUND; then
    echo "OK: All file writes are in expected locations."
fi

# ── 4. Time-bomb pattern detection ────────────────────────────────
# Scan for time/clock/sleep near dangerous calls — could indicate
# code that activates malicious behavior after a delay or date.

echo ""
echo "--- Scanning for time-bomb patterns ---"

TIMEBOMB_FOUND=false
while IFS= read -r file; do
    relfile="${file#"$ROOT/"}"

    # Extract line numbers of dangerous calls
    DANGER_LINES=$(grep -nE '(^|[^[:alnum:]_])(system|popen|cbm_popen(_git)?|connect|execl)[[:space:]]*\(' "$file" 2>/dev/null \
        | grep -v '^\s*//' | grep -v '^\s*\*' | grep -v '#define' \
        | cut -d: -f1 || true)

    [ -z "$DANGER_LINES" ] && continue

    # For each dangerous call, check if time/clock/sleep appears within 10 lines
    for dline in $DANGER_LINES; do
        start=$((dline > 10 ? dline - 10 : 1))
        end=$((dline + 10))
        NEARBY=$(sed -n "${start},${end}p" "$file" 2>/dev/null \
            | grep -E 'time\(|clock\(|sleep\(|nanosleep\(|usleep\(' \
            | grep -v '^\s*//' | grep -v '^\s*\*' | grep -v 'timeout' | grep -v 'elapsed' || true)
        if [ -n "$NEARBY" ]; then
            echo "REVIEW: ${relfile}:${dline}: time-related call near dangerous function"
            echo "  $NEARBY"
            TIMEBOMB_FOUND=true
        fi
    done
done < <(find "$ROOT/src" -name '*.c' -type f | sort)

if ! $TIMEBOMB_FOUND; then
    echo "OK: No suspicious time-bomb patterns found."
fi

# ── 5. MCP tool handler file I/O audit ──────────────────────────
# These reviewed uses are bounded per helper to catch growth outside the
# original context. This lexical check does not prove path containment.

echo ""
echo "--- Scanning MCP tool handlers for file reads ---"

MCP_FILE="$ROOT/src/mcp/mcp.c"
if [ -f "$MCP_FILE" ] &&
    ! python3 - "$MCP_FILE" "$ROOT/scripts/security-network-source-audit.py" <<'PY'
from collections import Counter
from pathlib import Path
import re
import runpy
import sys

reviewed = {
    # Declarations and reads of source and coverage evidence.
    "<file scope>": "mcp_read_file_bytes read_file_lines search_scan_read_file",
    "mcp_source_sha256_hex": "fread",
    "mcp_file_sha256_hex": "cbm_fopen",
    "mcp_read_file_bytes": "fread",
    "coverage_path_freshness_capture": "mcp_read_file_bytes",
    "coverage_source_frame_matches": "cbm_fopen_indexed_source",
    "coverage_source_matches": "cbm_fopen_indexed_source",
    "read_file_lines": "cbm_fopen fread",
    "resolve_snippet_source": "read_file_lines",
    "mcp_count_file_lines": "cbm_fopen fread",
    "attach_result_source": "read_file_lines",
    # Supervised index records and search file lists, reads and staging output.
    "write_skip_logfile": "cbm_fopen",
    "supervisor_read_suspects": "cbm_fopen",
    "supervisor_append_quarantine": "cbm_fopen",
    "index_run_supervised": "cbm_fopen",
    "search_scan_read_file": "cbm_fopen fread",
    "search_scan_in_process": "search_scan_read_file search_scan_read_file",
    "cbm_mcp_search_scan_for_test": "cbm_fopen",
    "handle_search_code": "cbm_fopen",
    "mcp_run_search_scan_argv": "cbm_fopen",
    # Git command captures, changed-file hashing, legacy ADR and MCP framing.
    "detect_git_first_line": "cbm_fopen",
    "detect_snapshot_add_changed_file": "cbm_fopen cbm_fopen fread",
    "detect_git_open": "cbm_fopen",  # Open the temporary Git command output.
    "detect_read_patch": "fread",  # Read the diff from that stream.
    "adr_read_legacy_file": "cbm_fopen_indexed_source fread",
    "cbm_mcp_read_message": "fread",
}
remaining = {scope: Counter(uses.split()) for scope, uses in reviewed.items()}
scanner = runpy.run_path(sys.argv[2])
code = scanner["_mask_non_code"](Path(sys.argv[1]).read_text(encoding="utf-8"))
scopes = scanner["_function_ranges"](code)
# Allow both openers only as alternatives in the same assignment.
for scope in scopes:
    if scope.name == "coverage_path_freshness_capture" and re.search(
        r"\b\w+\s*=\s*indexed\s*\?\s*cbm_fopen_indexed_source\s*\([^();]*\)\s*:"
        r"\s*cbm_fopen\s*\([^();]*\)\s*;",
        code[scope.body_start:scope.body_end],
    ):
        remaining[scope.name].update(("cbm_fopen_indexed_source", "cbm_fopen"))
        break
blocked = False
for token in re.finditer(r"\b\w*(?:fopen|fread|read_file)\w*\b", code):
    scope = next(
        (scope.name for scope in scopes if scope.body_start < token.start() < scope.body_end),
        "<file scope>",
    )
    name = token.group()
    allowance = remaining.get(scope)
    if allowance is not None and allowance[name] > 0:
        allowance[name] -= 1
    else:
        line = code.count("\n", 0, token.start()) + 1
        print(f"BLOCKED: src/mcp/mcp.c:{line}: unreviewed file I/O use of {name} in {scope}")
        blocked = True
sys.exit(1 if blocked else 0)
PY
then
    fail
else
    echo "OK: MCP tool handler file I/O is within reviewed counts."
fi

# ── 6. GitHub Actions pinned to SHA ───────────────────────────────
# Mutable tags (@v4) can be moved by compromised maintainers.
# All Actions must be pinned to full commit SHAs.

echo ""
echo "--- Scanning for unpinned GitHub Actions ---"

UNPINNED_FOUND=false
if [ -d "$ROOT/.github/workflows" ]; then
    while IFS= read -r file; do
        relfile="${file#"$ROOT/"}"
        # Only check files tracked by git (skip stale untracked files)
        git ls-files --error-unmatch "$file" > /dev/null 2>&1 || continue
        while IFS= read -r match; do
            [[ -z "$match" ]] && continue
            echo "BLOCKED: ${relfile}: ${match}"
            echo "  -> Pin to SHA: uses: owner/action@<commit-sha> # version"
            fail
            UNPINNED_FOUND=true
        done < <(grep -nE 'uses:.*@v[0-9]' "$file" 2>/dev/null || true)
    done < <(find "$ROOT/.github/workflows" -name '*.yml' -type f | sort)
fi

if ! $UNPINNED_FOUND; then
    echo "OK: All GitHub Actions pinned to commit SHAs."
fi

# ── Summary ──────────────────────────────────────────────────────

echo ""
RESULT=$(cat "$FAIL_FLAG")
if [[ "$RESULT" != "0" ]]; then
    echo "=== SECURITY AUDIT FAILED ==="
    echo "Fix the issues above or add entries to scripts/security-allowlist.txt with justifications."
    exit 1
fi

echo "=== Security audit passed ==="
