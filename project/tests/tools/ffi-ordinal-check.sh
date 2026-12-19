#!/usr/bin/env bash
# FFI ordinal gate for the positional plugins: the extern block's `fn` order in
# the guest declaration must equal the host table's order. Covers all plugins
# except stdjson, which has its own check.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
fail=0

decl_names() { # file
  sed 's://.*::' "$1" |
  awk '/^[[:space:]]*extern[[:space:]]+[A-Za-z_][A-Za-z_0-9]*[[:space:]]+from/ { inblk = 1; next }
       inblk && /^[[:space:]]*\}/ { inblk = 0 }
       inblk && match($0, /^[[:space:]]*fn[[:space:]]+[A-Za-z_][A-Za-z_0-9]*[[:space:]]*\(/) {
           s = substr($0, RSTART)
           sub(/^[[:space:]]*fn/, "", s); sub(/^[[:space:]]+/, "", s); sub(/[[:space:]]*\(.*$/, "", s)
           print s }'
}

# Host side, two table shapes: rows `{ n, 0, { "name", ... } }` (stdsocket) and a
# plain array of string literals (string). Both: all quoted names per line
# between the array's opening line and its `};`. The start regex reaches awk through
# the environment: `-v` processes backslash escapes, so `\[` would become `[`.
bind_names() { # file, array-start regex
  START="$2" awk '$0 ~ ENVIRON["START"] { inblk = 1; next }
       inblk && /^\};/ { inblk = 0 }
       inblk { while (match($0, /"[A-Za-z_][A-Za-z_0-9]*"/)) {
           print substr($0, RSTART + 1, RLENGTH - 2)
           $0 = substr($0, RSTART + RLENGTH)
       } }' "$1"
}

check() { # label, decl file, bind file, array-start regex
  local label="$1" decl="$2" bind="$3" start="$4"
  for f in "$decl" "$bind"; do
    [ -f "$f" ] || { echo "ffi-ordinal-check: $label: missing $f" >&2; fail=1; return; }
  done
  local d b nd nb n i x y
  d="$(decl_names "$decl")"; b="$(bind_names "$bind" "$start")"
  nd=0; [ -n "$d" ] && nd="$(printf '%s\n' "$d" | wc -l | tr -d ' ')"
  nb=0; [ -n "$b" ] && nb="$(printf '%s\n' "$b" | wc -l | tr -d ' ')"
  if [ "$nd" -eq 0 ] || [ "$nb" -eq 0 ]; then
    echo "ffi-ordinal-check: $label: parsed decl=$nd bind=$nb — a parser cannot see its block" >&2
    fail=1; return
  fi
  echo "ffi-ordinal-check: $label: decl=$nd methods, bind=$nb methods"
  [ "$nd" -ne "$nb" ] && { echo "MISMATCH: $label: method count differs (decl=$nd, bind=$nb)" >&2; fail=1; }
  [ "$d" = "$b" ] && return 0
  n="$nd"; [ "$nb" -lt "$n" ] && n="$nb"
  i=1
  while [ "$i" -le "$n" ]; do
    x="$(printf '%s\n' "$d" | sed -n "${i}p")"; y="$(printf '%s\n' "$b" | sed -n "${i}p")"
    [ "$x" != "$y" ] && { echo "MISMATCH: $label: ordinal $((i - 1)) decl='$x' bind='$y'" >&2; fail=1; }
    i=$((i + 1))
  done
}

# SOCKET_DECL/SOCKET_BIND and STRING_DECL/STRING_BIND point the check at other
# files, so its failure mode can be exercised on a copy.
check stdsocket "${SOCKET_DECL:-$ROOT/stdlib/src/_ffi/stdsocket.tc}" "${SOCKET_BIND:-$ROOT/src/vm/ffi/ffi_stdsocket.c}" '^static const tvffi_plugin_method_desc k_methods\[\]'
check string    "${STRING_DECL:-$ROOT/stdlib/src/_ffi/string.tc}"    "${STRING_BIND:-$ROOT/src/vm/ffi/ffi_libstring.c}" '^static const char\* libstring_method_names\['

for plugin in stdcrypto stdenv stdfile stdfs stdio stdproc stdrandom stdsignal stdsys stdtime; do
  check "$plugin" "$ROOT/stdlib/src/_ffi/$plugin.tc" "$ROOT/src/vm/ffi/ffi_$plugin.c" '^static const tvffi_plugin_method_desc k_methods\[\]'
done
check stdmath "$ROOT/stdlib/src/_ffi/stdmath.tc" "$ROOT/src/vm/ffi/ffi_stdmath.c" '^static const char\* stdmath_method_names\['
check term "$ROOT/stdlib/src/_ffi/term.tc" "$ROOT/src/vm/ffi/ffi_libterm.c" '^static const char\* libterm_method_names\['

if [ "$fail" -ne 0 ]; then echo "ffi-ordinal-check: FAILED" >&2; exit 1; fi
echo "ffi-ordinal-check: OK"
exit 0
