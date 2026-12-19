#!/usr/bin/env bash
# stdjson FFI ordinal gate: extern-block order must equal k_methods[] order.
# tests/README.md carries the why.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DECL="${DECL:-$ROOT/stdlib/src/_ffi/json.tc}"
BIND="${BIND:-$ROOT/src/vm/ffi/ffi_stdjson.c}"

for f in "$DECL" "$BIND"; do
  [ -f "$f" ] || { echo "stdjson-ordinal-check: missing $f" >&2; exit 3; }
done

# Guest side: `fn <name>(` headers inside `extern stdjson from "stdjson" = {`,
# in source order. Comments are stripped first so a commented-out `fn` cannot
# shift the count.
decl_names="$(sed 's://.*::' "$DECL" |
  awk '/^[[:space:]]*extern[[:space:]]+stdjson[[:space:]]+from/ { inblk = 1; next }
       inblk && /^[[:space:]]*\}/ { inblk = 0 }
       inblk && match($0, /^[[:space:]]*fn[[:space:]]+[A-Za-z_][A-Za-z_0-9]*[[:space:]]*\(/) {
           s = substr($0, RSTART)
           sub(/^[[:space:]]*fn/, "", s)
           sub(/^[[:space:]]+/, "", s)
           sub(/[[:space:]]*\(.*$/, "", s)
           print s }')"

# Host side: the name literal of each k_methods[] row, in source order.
bind_names="$(awk '/^static const tvffi_plugin_method_desc k_methods\[\]/ { inblk = 1; next }
                   inblk && /^\};/ { inblk = 0 }
                   inblk && match($0, /\{[[:space:]]*"[A-Za-z_][A-Za-z_0-9]*"/) {
                       s = substr($0, RSTART)
                       sub(/^[^"]*"/, "", s)
                       sub(/".*$/, "", s)
                       print s }' "$BIND")"

ndecl=0; [ -n "$decl_names" ] && ndecl="$(printf '%s\n' "$decl_names" | wc -l | tr -d ' ')"
nbind=0; [ -n "$bind_names" ] && nbind="$(printf '%s\n' "$bind_names" | wc -l | tr -d ' ')"

if [ "$ndecl" -eq 0 ]; then
  echo "stdjson-ordinal-check: parsed 0 methods from $DECL — the parser cannot see the extern block" >&2
  exit 3
fi
if [ "$nbind" -eq 0 ]; then
  echo "stdjson-ordinal-check: parsed 0 methods from $BIND — the parser cannot see k_methods[]" >&2
  exit 3
fi

echo "stdjson-ordinal-check: decl=$ndecl methods, bind=$nbind methods"
fail=0
if [ "$ndecl" -ne "$nbind" ]; then
  echo "MISMATCH: method count differs (decl=$ndecl, bind=$nbind)" >&2
  fail=1
fi

n="$ndecl"; [ "$nbind" -lt "$n" ] && n="$nbind"
i=1
while [ "$i" -le "$n" ]; do
  d="$(printf '%s\n' "$decl_names" | sed -n "${i}p")"
  b="$(printf '%s\n' "$bind_names" | sed -n "${i}p")"
  if [ "$d" != "$b" ]; then
    echo "MISMATCH at ordinal $((i - 1)): decl='$d' bind='$b'" >&2
    fail=1
  fi
  i=$((i + 1))
done

if [ "$fail" -ne 0 ]; then
  echo "stdjson-ordinal-check: FAILED" >&2
  exit 1
fi
echo "stdjson-ordinal-check: OK — $ndecl ordinals agree"
exit 0