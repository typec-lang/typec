#!/usr/bin/env bash
# FFI blocking-flag gate: pins the known-blocking rows, sweeps for new
# unflagged blocking primitives. tests/README.md carries the why.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
FFI="$ROOT/src/vm/ffi"
ALLOW="$ROOT/tests/tools/ffi-blocking-allowlist.txt"

fail=0

# ---- PIN: required blocking methods ---------------------------------------
pin() { # file, pattern, label
  if ! grep -qE "$2" "$FFI/$1"; then
    echo "PIN MISSING: $3 ($1)" >&2
    fail=1
  fi
}
pin ffi_libterm.c   'TVFFI_SIG_FLAG_BLOCKING,[[:space:]]*/\* read_byte \*/'         "libterm read_byte flag"
pin ffi_libterm.c   'TVFFI_SIG_FLAG_BLOCKING,[[:space:]]*/\* read_bytes \*/'        "libterm read_bytes flag"
pin ffi_libterm.c   'TVFFI_SIG_FLAG_BLOCKING,[[:space:]]*/\* read_byte_timeout \*/' "libterm read_byte_timeout flag"
pin ffi_stdsocket.c '"socket_sendfile",.*TVFFI_SIG_FLAG_BLOCKING'                   "stdsocket sendfile flag"
pin ffi_stdio.c     '"read_line",.*TVFFI_SIG_FLAG_BLOCKING'                         "stdio read_line flag"
pin ffi_stdio.c     '"read_line_checked",.*TVFFI_SIG_FLAG_BLOCKING'                 "stdio read_line_checked flag"
pin ffi_stdproc.c   '"proc_read_output",.*TVFFI_SIG_FLAG_BLOCKING'                  "stdproc read_output flag"

# ---- SWEEP: new blocking primitives in unflagged, unlisted functions ------
# Track the enclosing static function; report fn names whose bodies call a
# blocking primitive. poll with an explicit 0 timeout is a non-blocking drain
# and is excluded.
candidates="$(awk '
  /^static[[:space:]].*\(/ {
    fn = $0
    sub(/\(.*/, "", fn); sub(/.*[[:space:]*]/, "", fn)
  }
  /WaitForSingleObject|WaitForMultipleObjects|ReadConsoleInput|[^a-z_]sendfile\(|[^a-z_]poll\(|[^a-z_]select\(|read\(STDIN_FILENO|fgets\(|fread\(|getline\(|nanosleep|[^a-z_]usleep\(|[^a-z_]sleep\(/ {
    if ($0 ~ /poll\(.*,[[:space:]]*0[[:space:]]*\)/) next
    if (fn != "") print FILENAME ":" fn
  }
' "$FFI"/ffi_*.c | sort -u)"

n=0; [ -n "$candidates" ] && n="$(printf '%s\n' "$candidates" | wc -l | tr -d ' ')"
if [ "$n" -eq 0 ]; then
  echo "ffi-blocking-check: swept 0 candidate functions — the parser cannot see the bindings" >&2
  exit 3
fi

[ -f "$ALLOW" ] || { echo "ffi-blocking-check: missing allowlist $ALLOW" >&2; exit 3; }

new=""
while IFS= read -r c; do
  base="$(basename "${c%%:*}")"; fname="${c##*:}"
  # a candidate is settled if allowlisted, or if its own file flags it by name
  if grep -q "^${base}:${fname}$" "$ALLOW"; then continue; fi
  if grep -qE "TVFFI_SIG_FLAG_BLOCKING.*[^a-zA-Z0-9_]${fname}([^a-zA-Z0-9_]|\$)|[^a-zA-Z0-9_]${fname}[^a-zA-Z0-9_].*TVFFI_SIG_FLAG_BLOCKING" "$FFI/$base"; then continue; fi
  # loop-built libterm: rows are matched by the flags-array comment instead
  short="${fname#ffi_term_}"
  if [ "$base" = "ffi_libterm.c" ] && grep -qE "TVFFI_SIG_FLAG_BLOCKING,[[:space:]]*/\* ${short} \*/" "$FFI/$base"; then continue; fi
  new="${new}${c}\n"
done <<EOF
$candidates
EOF

if [ -n "$new" ]; then
  printf 'NEW UNFLAGGED BLOCKING CANDIDATE(S):\n%b' "$new" >&2
  echo "either set TVFFI_SIG_FLAG_BLOCKING on the method's row, or add file:function to $ALLOW with a reason in the commit" >&2
  fail=1
fi

if [ "$fail" -ne 0 ]; then
  echo "ffi-blocking-check: FAILED" >&2
  exit 1
fi
echo "ffi-blocking-check: OK — pins present, $n candidate(s) all settled"
exit 0