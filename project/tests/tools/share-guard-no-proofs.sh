#!/usr/bin/env bash
# BUILD_DIR=build/bin bash tests/tools/share-guard-no-proofs.sh
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build/bin}"
DEV="$BUILD_DIR/typec-dev"
TYPEV="${TYPEV:-$BUILD_DIR/typev}"
CASES="$ROOT/tests/e2e"
unset TV_SHARE_SAN
export TYPEC_STDLIB="$ROOT/stdlib"

die() { echo "share-guard-no-proofs: $*" >&2; exit 2; }
for bin in "$DEV" "$TYPEV"; do
    [ -x "$bin" ] || die "missing executable $bin"
done
shopt -s nullglob
cases=("$CASES"/share_guard_*.tc)
[ "${#cases[@]}" -gt 0 ] || die "no guard tests under $CASES"
[ -f "$CASES/share_guard_wide_array.tc" ] || die "missing wide-array stack test"
for name in child_gives two_roots second_slot; do
    [ -f "$CASES/share_guard_push_num_$name.tc" ] || die "missing stamp test $name"
done

tmp="$(mktemp -d)"
trap 'rm -f "$tmp"/*.tvbc "$tmp/log"; rmdir "$tmp"' EXIT
runner=("$TYPEV")
for timer in timeout gtimeout; do
    if command -v "$timer" >/dev/null; then runner=("$timer" 60 "$TYPEV"); break; fi
done
failed() { echo "FAIL $name $*" >&2; cat "$tmp/log" >&2; exit 1; }
sanitizer='(Address|Thread|Leak|UndefinedBehavior|Memory)Sanitizer|runtime error:'
stats='^QUIET-STATS sites=[0-9]+ giving_objects=[0-9]+ one_step=[0-9]+ proven=0 of_them_no_await=0 plain_results=0$'
for src in "${cases[@]}"; do
    name="${src##*/}"
    bc="$tmp/$name.tvbc"
    want="$(sed -n 's|^//@exit[[:space:]]\{1,\}\([0-9][0-9]*\)[[:space:]]*$|\1|p' "$src")"
    [[ "$want" =~ ^[0-9]+$ ]] || die "$name needs one //@exit"
    TYPEC_QUIET_STATS=1 "$DEV" compile-no-spawn-proofs "$src" "$bc" >"$tmp/log" 2>&1 || failed "compile"
    grep -Eq "$stats" "$tmp/log" || failed "missing or unexpected proof counts"
    grep -Eq "$sanitizer" "$tmp/log" && failed "compiler sanitizer report"
    if [[ "$name" == share_guard_push_num_* ]]; then
        grep -Eq ' giving_objects=[1-9][0-9]* ' "$tmp/log" || failed "no object spawns"
    fi
    for interp in 0 1; do
        for stress in 0 1; do
            rc=0
            TV_SHARE_GUARD_STATS=1 TV_NO_ASM=$interp TV_GC_STRESS=$stress "${runner[@]}" "$bc" >"$tmp/log" 2>&1 || rc=$?
            mode="TV_NO_ASM=$interp TV_GC_STRESS=$stress"
            [ "$rc" -eq "$want" ] || failed "$mode expected $want, got $rc"
            if [ -n "${TV_CHAOS_DELAY_MS:-}" ]; then
                grep -Fxq "chaos delay: $TV_CHAOS_DELAY_MS ms" "$tmp/log" ||
                    failed "$mode missing requested chaos delay ($TV_CHAOS_DELAY_MS ms)"
            fi
            if [ "$name" = share_guard_wide_array.tc ]; then
                grep -Eq '^GUARD-STATS .* max=1000003 .* stack_words=256( |$)' "$tmp/log" ||
                    failed "$mode expected the full array walk on the initial stack"
            fi
            if [[ "$name" == share_guard_push_num_* && "$want" == 73 ]]; then
                grep -q '^SHARE-GUARD:.*(push)' "$tmp/log" || failed "$mode missing push stop"
            elif [ "$want" -eq 73 ]; then
                grep -q '^SHARE-GUARD:' "$tmp/log" || failed "$mode missing guard stop"
            fi
            grep -Eq "$sanitizer" "$tmp/log" && failed "$mode sanitizer report"
        done
    done
    echo "  ok $name = $want"
done
echo "share-guard-no-proofs: ${#cases[@]} programs passed on both engines with GC stress off and on"
