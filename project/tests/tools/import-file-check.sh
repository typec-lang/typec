#!/usr/bin/env bash
# An unknown imported name is reported at the importing file, not at the root:
# root.tc imports a.tc, which imports a name b.tc does not declare.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
build="${BUILD_DIR:-$here/../build}"
out="$("$build/bin/typec" --check "$here/tools/import-file/root.tc" 2>&1)"
if printf '%s\n' "$out" | grep -q 'import-file/a.tc:1:1: TCE01002'; then
    echo "import-file-check: OK"
    exit 0
fi
echo "import-file-check: FAILED (expected TCE01002 at a.tc:1:1)"
printf '%s\n' "$out"
exit 1
