#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
work=$(mktemp -d)
cd "$work"
work=$PWD
trap 'rm -rf "$work"' EXIT
mkdir -p dist src/ui scripts
# Linux resolves the output path relative to the embed script's repository.
cp "$root/scripts/embed-frontend.sh" scripts/
echo one > dist/index.html

# Both the Linux linker and the other platforms' compiler write to -o.
cat > tool <<'EOF'
#!/usr/bin/env bash
set -eu
if [[ $1 == --version ]]; then echo fixture; exit 0; fi
while [[ $1 != -o ]]; do shift; done
echo object > "$2"
echo built >> "$CBM_TEST_EMBED_CALLS"
EOF
chmod +x tool
export PATH="$work:$PATH" CC=tool LD=tool CBM_TEST_EMBED_CALLS="$work/calls"

check() {
    bash scripts/embed-frontend.sh dist objects > log
    if [[ $(wc -l < calls) -ne $1 ]]; then
        cat log >&2
        echo "Expected $1 asset compilations" >&2
        exit 1
    fi
}

check 1
check 1
echo two > dist/index.html
check 2
echo stale > src/ui/embedded_assets.c
check 3
rm objects/embed_index_html.o
check 4
check 4
