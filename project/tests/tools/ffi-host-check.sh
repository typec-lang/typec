#!/usr/bin/env bash
set -eu
root="$(cd "$(dirname "$0")/../.." && pwd)"
vm="$root/src/vm"
build="${BUILD_DIR:-$root/build}"
case "$(uname -s)" in
    Darwin) ext=dylib; imports=(nm -u); exports=(nm -gU) ;;
    Linux)  ext=so; imports=(nm -D -u); exports=(nm -g --defined-only) ;;
    *) echo "ffi-host-check: needs macOS or Linux nm" >&2; exit 2 ;;
esac
if [ ! -f "$build/bin/stdsocket/libstdsocket.$ext" ]; then
    echo "ffi-host-check: rebuild the plugins in $build first" >&2
    exit 2
fi

fail=0
private='tv_gc|gc|arena_parent_gc|gc_saved_pc|safepoint_counter|cells_allocated|alloc_trip|TVGC_PHASE_[A-Z]+'
private+='|tv_worker|tv_scheduler|scheduler|workers|current_worker|main_worker'
private+='|tv_obj_header|tvgc_[[:alnum:]_]+|TVGC_TYPE_MASK|tv_array_is_ptr_array|tv_array_real_cap'
private+='|tv_guard_num_[[:alnum:]_]+|tv_guard_grow|TV_GUARD_SHAPE'
raw='(tv_)?gc_c?alloc_nogc|tv_gc_c?alloc|tv_ffi_struct_new|tvffi_gc_(alloc|calloc|charge)'
if grep -nE -e "(^|[^[:alnum:]_])($private|$raw)([^[:alnum:]_]|$)" \
        -e '(^|[.]|->)[[:space:]]*header([^[:alnum:]_]|$)' \
        "$vm/tvapi.h" "$vm/tcffi/tvffi_host.h" "$vm/ffi"/*.[ch] "$vm/tcffi/test/ffi_plugins"/*.c; then
    echo "ffi-host-check: use the host callbacks for GC and worker access" >&2
    fail=1
elif [ "$?" -ne 1 ]; then
    echo "ffi-host-check: cannot inspect plugin sources" >&2
    exit 2
fi

definitions="$(mktemp)" || exit 2
trap 'rm -f "$definitions"' EXIT
"${exports[@]}" "$build/src/vm/libtypev_lib.a" >"$definitions" || exit 2
if ! grep -Eq '[[:space:]]_?tv_ffi_host_table$' "$definitions"; then
    echo "ffi-host-check: cannot identify VM symbols in $build" >&2
    exit 2
fi

plugins=("$build"/bin/*/lib*."$ext")
for plugin in "${plugins[@]}"; do
    symbols="$("${imports[@]}" "$plugin")" || exit 2
    bad="$(awk '
        NR == FNR { if (NF == 3) vm[$NF] = 1; next }
        NF { sub(/@.*/, "", $NF); if ($NF in vm || $NF ~ /^_?(tv_|tvgc|tvffi_|typev_)/) print $NF }
    ' "$definitions" - <<<"$symbols")" || exit 2
    if [ -n "$bad" ]; then
        printf '%s\n' "$bad" >&2
        echo "ffi-host-check: $plugin imports a VM symbol" >&2
        fail=1
    fi
done
[ "$fail" -eq 0 ] && echo "ffi-host-check: ${#plugins[@]} plugins passed"
exit "$fail"
