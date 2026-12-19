# Probe the actual VM with the requested mode. Only an explicit production
# reply (status 1) lets a mixed suite continue with ordinary pacing.
gc_stress_available() {
    local vm=$1 mode=${2:-1} reply
    if [[ $mode == 1 || $mode == 2 ]] && reply=$(TV_GC_STRESS="$mode" "$vm" --diagnostics); then
        case "$(printf '%s\n' "$reply" | sed -n 's/^gc-stress=//p' | tr -d '\r')" in
            "$mode") return 0 ;;
            unsupported)
                echo "$vm lacks GC stress support (build with -DTV_TESTING=ON)" >&2
                return 1 ;;
        esac
    fi
    echo "Cannot confirm TV_GC_STRESS=$mode with $vm --diagnostics" >&2
    return 2
}

vm_require_diagnostic() {
    local vm=$1 key=$2 reply line match=
    if reply=$("$vm" --diagnostics); then
        while IFS= read -r line; do
            line=${line%$'\r'}
            [[ $line == "$key="* ]] || continue
            if [[ -n $match ]]; then match=duplicate; break; fi
            match=$line
        done <<< "$reply"
        case "$match" in
            "$key=available") return 0 ;;
            "$key=unsupported")
                echo "$vm lacks $key support (build with -DTV_TESTING=ON)" >&2
                return 1 ;;
        esac
    fi
    echo "Cannot confirm $key with $vm --diagnostics" >&2
    return 2
}

# Both guard suites already checked exit 73. On kqueue the release fixture
# returns it itself because the receive buffer was never lent by io_uring.
vm_guard_refusal() {
    local name=$1 log=$2
    case "$name" in
        share_guard_release_stops.tc)
            if [[ $(uname -s) == Darwin ]] && ! grep -q '^SHARE-GUARD:' "$log"; then
                grep -Fxq 'typev: exit code 73' "$log" || return 1
                echo "  SKIP io_uring release guard on macOS, checked the guest fallback"
            else
                grep -q '^SHARE-GUARD:.*(release)' "$log"
            fi ;;
        share_guard_push_num_*) grep -q '^SHARE-GUARD:.*(push)' "$log" ;;
        *) grep -q '^SHARE-GUARD:' "$log" ;;
    esac
}
