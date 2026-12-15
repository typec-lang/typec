#!/usr/bin/env bash
# gcmap-audit.sh — every typev opcode that sets `core->gc_saved_pc` MUST have a GC-map entry
# at its own word, or tv_gcmap_lookup returns NULL and tvgc skips the WHOLE frame, silently
# un-rooting everything live in it. That class has produced three separate holes and is
# invisible outside TV_GC_STRESS=1, so this checks it statically instead.
#
#   usage: bash tests/tools/audit/gcmap-audit.sh [file.tc ...]   (default: the whole e2e suite)
#
# How it works: derive the setter opcodes from the handlers in typev.c and vm_asm.c, compile each
# program, and read the image back with `tvdisasm --gcmaps`, which names each word by tvbc.h's enum
# and finds its map with the VM's own lookup. Exit 1 on any setter word without an entry.
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
TYPEC="${TYPEC:-$ROOT/build/bin/typec}"
VMSRC="${VMSRC:-$ROOT/src/vm}"
AUDIT_PY="$(cd "$(dirname "$0")" && pwd)/gcmap-audit.py"
TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
[ -r "$AUDIT_PY" ] || { echo "gcmap-audit: no gcmap-audit.py beside me" >&2; exit 2; }
# An empty file list, or a VM source we cannot read, would make this report "0 checked, 0 missing"
# and exit clean — success while inspecting nothing. Refuse instead.
[ -r "$VMSRC/typev.c" ] && [ -r "$VMSRC/vm_asm.c" ] || { echo "gcmap-audit: cannot read typev.c/vm_asm.c in $VMSRC" >&2; exit 2; }
python3 "$AUDIT_PY" --setters "$VMSRC/typev.c" "$VMSRC/vm_asm.c" > "$TMP/setters.txt" || exit 2
export SETTERS="$TMP/setters.txt"
[ -s "$SETTERS" ] || { echo "gcmap-audit: derived ZERO setter opcodes from $VMSRC" >&2; exit 2; }

files=("$@"); [ ${#files[@]} -eq 0 ] && files=("$ROOT"/tests/e2e/*.tc)
[ ${#files[@]} -gt 0 ] && [ -e "${files[0]}" ] || { echo "gcmap-audit: no programs to check" >&2; exit 2; }
tot=0; bad=0
for f in "${files[@]}"; do
    timeout 60 "$TYPEC" -c "$f" -o "$TMP/a.tvbc" >/dev/null 2>"$TMP/c.txt" || continue
    grep -q "(0 functions)" "$TMP/c.txt" && continue         # a library module: no code, nothing to load
    tot=$((tot+1))
    out=$(python3 "$AUDIT_PY" "$TMP/a.tvbc" "$(basename "$f")" 2>&1)
    n=$(printf '%s' "$out" | tail -1 | grep -oE '[0-9]+ setter' | grep -oE '^[0-9]+')
    # No parseable verdict means the checker itself failed. Swallowing that is how this
    # tool once reported "0 with a missing safepoint" while running nothing.
    [ -n "$n" ] || { echo "gcmap-audit: no verdict for $f:" >&2; printf '%s\n' "$out" >&2; exit 2; }
    if [ "$n" != "0" ]; then bad=$((bad+1)); printf '%s\n' "$out"; fi
done
[ "$tot" -gt 0 ] || { echo "gcmap-audit: no program compiled" >&2; exit 2; }
echo "gcmap-audit: $tot file(s) checked, $bad with a missing safepoint"
[ "$bad" -eq 0 ] || exit 1
