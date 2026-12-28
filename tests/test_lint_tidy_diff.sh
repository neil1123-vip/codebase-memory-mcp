#!/usr/bin/env bash
# Exercise the staged line filter with real clang-tidy diagnostics.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
tidy="${1:-clang-tidy}"
tidy="$(command -v "$tidy")"
tidy="$(cd "$(dirname "$tidy")" && pwd)/${tidy##*/}"

parent="$(cd "${TMPDIR:-/tmp}" && pwd -P)"
fixture="$(mktemp -d "$parent/lint-tidy-diff.XXXXXX")"
case "$fixture" in
    "$parent"/lint-tidy-diff.*) trap 'rm -rf -- "$fixture"' EXIT ;;
    *) exit 1 ;;
esac

(
    # Git hooks export repository-local variables. The fixture needs its own index.
    while IFS= read -r name; do
        unset "$name"
    done < <(git rev-parse --local-env-vars)
    cd "$fixture"
    mkdir -p scripts a ba z/a
    files=(a/shared.c ba/shared.c z/a/shared.c)
    cp "$ROOT/scripts/lint-tidy-diff.sh" scripts/
    cat > .clang-tidy <<'EOF'
Checks: '-*,readability-magic-numbers'
WarningsAsErrors: '*'
EOF
    git init -q
    git config core.autocrlf false
    printf '%s\n' 'int changed_a(int x) { return x; }' 'int inherited_a(int x) { return x + 31; }' > a/shared.c
    printf '%s\n' 'int inherited_b(int x) { return x + 41; }' 'int changed_b(int x) { return x; }' > ba/shared.c
    printf '%s\n' 'int inherited_z(int x) { return x + 47; }' 'int changed_z(int x) { return x; }' > z/a/shared.c
    git add -- "${files[@]}"
    tree="$(git write-tree)"
    base="$(git -c user.name=Fixture -c user.email=fixture@example.invalid commit-tree "$tree" -m baseline)"
    git update-ref HEAD "$base"

    printf '%s\n' 'int changed_a(int x) { return x + 37; }' 'int inherited_a(int x) { return x + 31; }' > a/shared.c
    printf '%s\n' 'int inherited_b(int x) { return x + 41; }' 'int changed_b(int x) { return x + 43; }' > ba/shared.c
    printf '%s\n' 'int inherited_z(int x) { return x + 47; }' 'int changed_z(int x) { return x + 53; }' > z/a/shared.c
    git add -- "${files[@]}"
    if bash scripts/lint-tidy-diff.sh "$tidy" "${files[@]}" -- -std=c11 > output 2>&1; then
        cat output >&2
        echo 'FAIL: clang-tidy accepted all staged findings' >&2
        exit 1
    fi
    cat output
    grep -Eq '[/\\]a[/\\]shared\.c:1:[0-9]+: error: 37 is a magic number' output
    grep -Eq '[/\\]ba[/\\]shared\.c:2:[0-9]+: error: 43 is a magic number' output
    grep -Eq '[/\\]z[/\\]a[/\\]shared\.c:2:[0-9]+: error: 53 is a magic number' output
    test "$(grep -c ': error:' output)" -eq 3
)
