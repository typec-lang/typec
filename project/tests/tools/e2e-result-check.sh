#!/usr/bin/env bash
# Exercise typec-dev e2e with a fake VM so output and termination vary independently.
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
dev="${TYPEC:-${BUILD_DIR:-$here/../../build}/bin/typec-dev}"
[[ -x "$dev" ]] || { echo "Missing typec-dev at $dev" >&2; exit 2; }
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
unset TV_GC_STRESS TV_NO_ASM
ran=0
bad=0

check() {
    local name=$1 expect=$2 label=$3 body=$4 out status=0 want=1
    local probe=${5:-'printf "gc-stress=%s\r\n" "$TV_GC_STRESS"; exit 0'}
    printf '//@exit %s\n//@both\nfn main() -> int = %s\n' "$expect" "$expect" > "$tmp/main.tc"
    printf '#!/bin/sh\nif [ "$1" = --diagnostics ]; then %s; fi\n%s\n' "$probe" "$body" > "$tmp/typev"
    chmod +x "$tmp/typev"
    out="$(TYPEV="$tmp/typev" "$dev" e2e "$tmp" 2>&1)" || status=$?
    if [[ $label == ok ]]; then
        want=0
        label="e2e: 1/1 passed"
    elif [[ $label == skip ]]; then
        want=0
        label="skipping GC-stress reruns"
    else
        if [[ $label == GC-PROBE ]]; then want=2; fi
        label="[$label]"
    fi
    ran=$((ran + 1))
    if [[ $status != "$want" || $out != *"$label"* ]]; then
        printf 'FAIL %s wanted %s (exit %s), got exit %s\n%s\n' "$name" "$label" "$want" "$status" "$out"
        bad=$((bad + 1))
    fi
}

result='echo "typev: exit code 42"'
guard='echo "SHARE-GUARD: test" >&2'
check normal       42 ok              "$result; exit 42"
check guard        73 ok              "$guard; exit 73"
check fault       255 ok              'echo "typev: process crashed (exit code 255)"; exit 255'
check unrelated    42 NO-RESULT       'echo "no exit code 42"; exit 42'
check malformed     0 NO-RESULT       'echo "typev: exit code unknown"; exit 0'
check joined       42 ok              'echo "typev: exit code 7typev: exit code 42"; exit 42'
check joined-probe 42 ok              'echo "gc-stress=1typev: exit code 42"; exit 42'
check wrong-exit   42 EXIT-MISMATCH   "$result; exit 0"
check guard-exit   73 EXIT-MISMATCH   "$guard; exit 0"
check silent       42 NO-RESULT       'exit 42'
check wrong-output 42 OUTPUT-MISMATCH 'echo "typev: exit code 7"; exit 42'
check signal       42 SIGNAL          "$result; kill -TERM \$\$"
check guard-signal 73 SIGNAL          "$guard; kill -TERM \$\$"
# A shell wrapper could turn SIGTERM into a normal exit of 128 + 15.
check masked      143 SIGNAL          'echo "typev: exit code 143"; kill -TERM $$'
check gc           42 GC-EXIT-MISMATCH "$result; [ \"\$TV_GC_STRESS\" = 1 ] && exit 0; exit 42"
check both         42 INTERP-SIGNAL    "$result; [ \"\$TV_NO_ASM\" = 1 ] && kill -TERM \$\$; exit 42"
check production   42 skip             "$result; [ \"\$TV_GC_STRESS\" = 1 ] && exit 0; exit 42" 'echo gc-stress=unsupported; exit 0'
check prod-interp  42 INTERP-SIGNAL    "$result; [ \"\$TV_NO_ASM\" = 1 ] && kill -TERM \$\$; exit 42" 'echo gc-stress=unsupported; exit 0'
check broken       42 GC-PROBE         "$result; exit 42" 'echo gc-stress=1; exit 1'
check missing      42 GC-PROBE         "$result; exit 42" 'exit 0'
check wrong-mode   42 GC-PROBE         "$result; exit 42" 'echo gc-stress=2; exit 0'
check duplicate    42 GC-PROBE         "$result; exit 42" 'echo gc-stress=1; echo gc-stress=1; exit 0'

echo "e2e-result-check: $ran cases, $bad failed"
[[ $ran -gt 0 && $bad -eq 0 ]]
