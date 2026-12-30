#!/usr/bin/env bash
# Offline contract for the trusted host cache.
set -euo pipefail
case "${OSTYPE:-}" in
    msys* | cygwin*) python=python ;;
    *) python=python3 ;;
esac
root="$(cd "$(dirname "$0")/.." && pwd)"
exec "$python" -I -B "$root/tests/test_test_impact_bundle.py" "$root/scripts/ci/test-impact-bundle.py"
