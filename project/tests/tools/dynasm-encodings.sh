#!/usr/bin/env bash
# Every instruction form the vendored DynASM tables accept must assemble to the
# word llvm-mc gives, and every form llvm-mc rejects must be rejected. The forms
# live in tests/dynasm/<arch>-accept.txt and <arch>-reject.txt, one per line.
#
#   tests/tools/dynasm-encodings.sh [arm64|x86_64 ...]   default: both
#   BUILD_DIR (default build): where minilua was built.  LLVM_MC: the assembler.
#   On macOS without llvm-mc (Xcode has none), clang's own assembler is used.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BUILD_DIR=${BUILD_DIR:-$ROOT/build}
MINILUA=$(find "$BUILD_DIR" -name minilua -type f | head -1)
LLVM_MC=${LLVM_MC:-$(command -v llvm-mc-21 || command -v llvm-mc || true)}
clang_mc() {  # the llvm-mc flags this script uses, on clang's assembler
    local triple=aarch64
    for a in "$@"; do case $a in --triple=*) triple=${a#--triple=};; esac; done
    clang -cc1as -triple "$triple" -filetype asm -show-encoding - -o -
}
if [ -z "$LLVM_MC" ] && [ "$(uname -s)" = Darwin ] && command -v clang >/dev/null; then LLVM_MC=clang_mc; fi
DYNASM=$ROOT/src/vm/dynasm/dynasm.lua
[ -x "$MINILUA" ] || { echo "dynasm-encodings: no minilua under $BUILD_DIR" >&2; exit 2; }
[ -n "$LLVM_MC" ] || { echo "dynasm-encodings: no llvm-mc on PATH (set LLVM_MC)" >&2; exit 2; }
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0
arches=("$@"); [ ${#arches[@]} -gt 0 ] || arches=(arm64 x86_64)

preprocess() {  # arch dasc out -> 0 on success
    local flags=""; [ "$1" = x86_64 ] && flags="-D X64"
    "$MINILUA" "$DYNASM" $flags -o "$3" "$2" >"$TMP/pp.err" 2>&1
}

for arch in "${arches[@]}"; do
    case $arch in
        arm64)  dasm_arch=arm64;  triple=aarch64; syntax="";;
        x86_64) dasm_arch=x64;    triple=x86_64;  syntax=".intel_syntax noprefix";;
        *) echo "dynasm-encodings: unknown arch $arch" >&2; exit 2;;
    esac
    accept=$ROOT/tests/dynasm/$arch-accept.txt
    reject=$ROOT/tests/dynasm/$arch-reject.txt
    if [ -f "$accept" ]; then
        { echo "|.arch $dasm_arch"; echo "|.actionlist actions"; echo "static void probe(dasm_State** Dst) {"
          sed 's/^/|  /' "$accept"; echo "}"; } > "$TMP/$arch.dasc"
        if ! preprocess "$arch" "$TMP/$arch.dasc" "$TMP/$arch.h"; then
            echo "FAIL $arch: an accepted form was refused:"; cat "$TMP/pp.err"; fail=1; continue
        fi
        { [ -n "$syntax" ] && echo "$syntax"; cat "$accept"; } | "$LLVM_MC" --triple="$triple" --show-encoding > "$TMP/$arch.mc" 2>"$TMP/mc.err" \
            || { echo "FAIL $arch: llvm-mc refused an accepted form:"; cat "$TMP/mc.err"; fail=1; continue; }
        python3 - "$TMP/$arch.h" "$TMP/$arch.mc" "$accept" "$arch" <<'PY' || fail=1
import re,sys
h=open(sys.argv[1]).read(); mc=open(sys.argv[2]).read(); forms=[l for l in open(sys.argv[3]).read().splitlines() if l.strip()]
arch=sys.argv[4]
m=re.search(r'actions\[\d+\] = \{(.*?)\};', h, re.S)
toks=re.findall(r'0x[0-9a-fA-F]+|\d+', m.group(1))
nums=[int(t,16) if t.startswith('0x') else int(t) for t in toks]
refs=[[int(x,16) for x in g.split(',')] for g in re.findall(r'encoding: \[(.*?)\]', mc)]
if arch=='arm64':
    got=[n for n in nums[:len(forms)]]
    want=[b[0]|b[1]<<8|b[2]<<16|b[3]<<24 for b in refs]
    rows=[(f,'%08x'%g,'%08x'%w) for f,g,w in zip(forms,got,want)]
else:
    got_bytes=nums[:-1]   # the action list ends with the stop byte 255
    pos=0; rows=[]
    for f,b in zip(forms,refs):
        rows.append((f,' '.join('%02x'%x for x in got_bytes[pos:pos+len(b)]),' '.join('%02x'%x for x in b))); pos+=len(b)
bad=[r for r in rows if r[1]!=r[2]]
for f,g,w in rows: print(('ok   ' if g==w else 'BAD  ')+f.ljust(34)+' dynasm '+g+'  llvm '+w)
print(f"{arch}: {len(rows)} accepted forms, {len(bad)} mismatches")
sys.exit(1 if bad or len(refs)!=len(forms) else 0)
PY
    fi
    if [ -f "$reject" ]; then
        while IFS= read -r form; do
            [ -n "$form" ] || continue
            { echo "|.arch $dasm_arch"; echo "|.actionlist actions"; echo "static void probe(dasm_State** Dst) {"
              echo "|  $form"; echo "}"; } > "$TMP/r.dasc"
            if preprocess "$arch" "$TMP/r.dasc" "$TMP/r.h"; then
                echo "FAIL $arch: DynASM accepted a form it must refuse: $form"; fail=1
            fi
            if { [ -n "$syntax" ] && echo "$syntax"; echo "$form"; } | "$LLVM_MC" --triple="$triple" --show-encoding >/dev/null 2>&1; then
                echo "FAIL $arch: llvm-mc accepts a form on the reject list: $form"; fail=1
            fi
        done < "$reject"
        echo "$arch: $(grep -c . "$reject") rejected forms refused by both"
    fi
done
[ $fail -eq 0 ] && echo "dynasm-encodings: passed"
exit $fail
