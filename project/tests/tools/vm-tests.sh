#!/bin/bash

# Script to run all test binaries and report results.
#
# Usage:
#   ./run_tests.sh             — default: the fast unit tests (<2s each)
#   ./run_tests.sh --stress    — adds 1 long/soak test (typev_io_soak_test)
#
# Default set excludes:
#   - 3 benchmarks (cas_bench, erlang_bench, spawn_bench).
#     Run separately via build-release/typev/typev_*_bench.
#
#   typev_integration_test was added to the default after a fix
#   (T27 was a test bug: PROC_SET_ARG copied raw process ptr before
#   PROC_START converted it to a wrapper; barrier-gated rewrite mirrors
#   Test 7b on the SEND side).
#
#   typev_completeness_test was added to the default once its fixes
#   landed (15/15 subtests pass deterministically on
#   both ARM64 ASM and TV_NO_ASM=1).
#
#   typev_select_ch_test was added to the default after a fix
#   (Test 6 reply channel stress; the loop-counter `i++` at lines
#   591/612 was encoded as make_ad for ADD_IU_RI, an ABC opcode.
#   Now 6/6 deterministically green).
#
#   typev_race_test was added to the default after the Test 4 fixture
#   init bug (37a5a7e), the Test 2 multi-sender CAS race / no-children
#   double-destroy fix (3895491), and the trivial-child refcount-leak
#   fix (8bf0e3a). All 8 race subtests now pass deterministically.

# Colors for output
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m' # No Color

# Parse args
STRESS_MODE=0
for arg in "$@"; do
    case "$arg" in
        --stress) STRESS_MODE=1 ;;
        --help|-h)
            echo "Usage: $0 [--stress]"
            echo "  --stress   Also run long-running soak tests"
            exit 0
            ;;
        *)
            echo -e "${RED}Unknown arg: $arg${NC}"
            exit 2
            ;;
    esac
done

# Find build directory.
# Priority: explicit BUILD_DIR env var > build-release > build > cmake-build-*
# (build-release first so a stale build/ doesn't shadow a fresh release build —
# the previous order silently ran Apr-22 binaries when build-release/ from
# Apr-28 was sitting next to it.)
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
if [ -z "${BUILD_DIR:-}" ]; then
    # The union puts every binary in build/bin. Refuse rather than "pass" with nothing to run:
    # this script reported "SUCCESS - All tests passed!" with Passed: 0 after the port.
    BUILD_DIR="$ROOT/build/bin"
fi
if [ -z "$(ls "$BUILD_DIR"/typev_* 2>/dev/null)" ]; then
    echo "vm-tests: no VM test binaries under $BUILD_DIR — build them first" >&2
    exit 2
fi
echo "Using build directory: $BUILD_DIR"
[ $STRESS_MODE -eq 1 ] && echo "Stress mode: ON"

# Poisoned allocators: fresh memory must not read as
# zero, or uninitialized-pointer bugs hide behind zero pages. Opt out with
# TV_NO_SCRIBBLE=1 (e.g. when timing).
# Sanitizer builds (ADDR_SAN): the VM installs its own SIGSEGV handler
# (illegal-access conversion), so ASan must not claim SEGV; GC arenas are
# intentionally alive at exit, so leak detection is off.
export ASAN_OPTIONS="${ASAN_OPTIONS:-handle_segv=0:allow_user_segv_handler=1:detect_leaks=0:abort_on_error=1}"

source "$ROOT/tests/tools/vm-diagnostics.sh" || exit 2
# GC stress and paranoid root scanning both require TVGC_VERIFY.
if gc_stress_available "$BUILD_DIR/typev"; then
    gc_stress=1
    root_modes=(0 1 2 4)
else
    [ "$?" -eq 1 ] && [ "${TV_GC_STRESS:-0}" = 0 ] || exit 2
    if [ "${TV_PARANOID_ROOTS:-0}" != 0 ]; then
        echo "vm-tests: TV_PARANOID_ROOTS requires -DTV_TESTING=ON" >&2
        exit 2
    fi
    echo "vm-tests: skipping GC stress modes 1 and 2, running ordinary collection checks"
    echo "vm-tests: skipping TV_PARANOID_ROOTS modes 1, 2 and 4, running ordinary root scans"
    gc_stress=0
    root_modes=(0)
fi

if [ -z "${TV_NO_SCRIBBLE:-}" ]; then
    if [ "$(uname)" = "Darwin" ]; then
        export MallocPreScribble=1 MallocScribble=1
        echo "Allocator scribble: ON (MallocPreScribble/MallocScribble)"
    else
        export MALLOC_PERTURB_=42
        echo "Allocator scribble: ON (MALLOC_PERTURB_=42)"
    fi
fi
echo "=========================================="

# Default test executables — fast (<2s each).
# Bug P closure: previously this list had 9 of 40 binaries; everything
# else was silently skipped. The expanded list below covers every fast
# unit test (concurrency, IO, FFI, ASM parity, BNT, GC) with the
# original 9 still included.
TEST_EXECUTABLES=(
    # GC
    "typevgc_sweep_law_test"
    "typevgc_geom_test"
    "typevgc_sizeclass_test"
    "typevgc_alloc_test"
    "typevgc_gray_test"
    "typevgc_barrier_test"
    "typevgc_cycle_test"
    "typevgc_cage_test"
    "typevgc_huge_test"
    "typevgc_verify_test"
    "typevgc_final_test"
    "typevgc_xfer_test"
    "typev_gc_roots_test"
    "typev_gc_stress_test"
    "typev_finalize_families_test"  # the four finalize families, and reclamation at heap death
    "typevgc_alloc_test_1m"   # same allocator, 1 MB arenas — guards width truncation
    "typevgc_gray_test_1m"    # same gray stack at 1 MB — the count meets 65536 there
    "typevgc_cage_race_test"  # value-level check every run; the races need the TSan lane
    # ASM parity and per-thread signal stack lifetime
    "typev_null_stack_test"
    "typev_null_load_test"    # a null field load gives the null-access code on both engines
    "typev_asm_parity_test"
    "typev_isel_equiv_test"        # compiler-selected immediate forms ≡ their register pairs, C and ASM
    "typev_asm_struct_parity_test"
    "typev_asm_bnt_lifecycle_test"
    "typev_asm_bnt_parity_test"
    "typev_asm_bnt_struct_parity_test"
    # BNT
    "typev_bnt_array_test"
    "typev_bnt_crossregfile_test"
    "typev_bnt_grow_cache_test"
    "typev_bnt_regression_test"
    # Shape descriptor loader integration
    "tvloader_shape_desc_test"
    # Concurrency danger-zone
    "typev_teardown_lsan_test"  # retained dead parents, final-child release and PID reuse
    "typev_concurrency_test"
    "typev_proc_set_arg_ptr_test"   # cross-process GC ptr anchoring (args)
    "typev_proc_get_ret_ptr_test"   # cross-process GC ptr return + adoption
    "typev_exit_pack_test"  # the notification value at the largest pid
    "typev_pid_gen_wrap_test"  # the entry generation wraps on one pid without a false match
    "typev_adoption_queue_test"  # death rows forward, strand-at-destroy reclaim
    "typev_globals_test"       # shared globals: publish atomics + publisher death
    "typev_channel_test"
    "typev_chan_thru_chan_test"
    "typev_select_test"
    "typev_packed_state_test"
    "typev_deque_growth_test"  # growth racing a thief
    "typev_export_credits_test"  # credit band under thief storms
    "typev_runnext_test"       # the runnext slot hands off at most three times in a row
    "typev_local_queue_test"   # the local queue: FIFO, bounded with overflow, no sleep with work queued, the main flush
    "typev_integration_test"
    "typev_completeness_test"
    "typev_select_ch_test"
    "typev_null_chan_panic_test"  # the abort a null channel handle must raise
    "typev_race_test"          # added post-Test-2/Test-4/leak closure
    # Export and process ID lifetime
    "typev_export_dir_test"    # dir growth vs cross-thread clear
    "typev_p10_visibility_m1"  # export routing across death+adoption
    "typev_p10_visibility_m2"  # pid-refcount balance, ordinary timing
    "typev_p10_visibility_m3"  # adopted-table emptiness at teardown
    # IO subsystem
    "typev_io_pool_test"
    "typev_io_stress_test"
    "typev_io_integration_test"
    "typev_uring_io_test"      # skips itself where the io_uring backend is not built
    "typev_epoll_close_test"   # epoll and kqueue; skips itself on io_uring and IOCP
    # FFI subsystem
    "typev_ffi_direct_test"
    "typev_ffi_blocking_test"
    "typev_file_ffi_test"
    "typev_proc_ffi_test"
    "tv_subprocess_test"
    "typev_signal_queue_test"
    "tvffi_runtime_test"
    # Runtime checks
    "typev_lifecycle_stress_test"
    "typev_teardown_lsan_test"   # LeakSanitizer judges it on a mimalloc-off ASan tree; here it must only pass
    "typev_str_ops_test"
    "typev_socket_test"
)

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) TEST_EXECUTABLES+=("typev_term_mode_test" "typev_term_input_test" "typev_signal_console_test") ;;
esac

# Platform-conditional: the kqueue backend test only builds on macOS (CMake if(APPLE)).
# Listing it elsewhere would count it as a missing-binary FAILURE on Linux.
if [ "$(uname)" = "Darwin" ]; then
    TEST_EXECUTABLES+=("typev_kqueue_io_test")
fi

# Stress-only tests — added when --stress is passed.
STRESS_EXECUTABLES=(
    "typev_io_soak_test"
)

if [ $STRESS_MODE -eq 1 ]; then
    TEST_EXECUTABLES+=("${STRESS_EXECUTABLES[@]}")
fi

# Tests that assert on behaviour the two engines are supposed to share, and so
# are run a second time under TV_NO_ASM=1. Add a test here when it checks a
# result rather than a mechanism — an error code reaching an awaiter, a value
# a program computes — not when it drives interpreter internals directly.
DUAL_ENGINE_TESTS=(
    "typev_completeness_test"
    "typev_ffi_blocking_test"
    "typev_ffi_direct_test"      # FFI_CALL_D's rare shapes take the C fallback on the asm engine
)

# Per-test timeout: a blocked test must fail the lane, not stall it.
TEST_TIMEOUT="${TV_TEST_TIMEOUT:-120}"
if command -v timeout >/dev/null 2>&1; then
    TIMEOUT_CMD=(timeout -s KILL "$TEST_TIMEOUT")
elif command -v gtimeout >/dev/null 2>&1; then
    TIMEOUT_CMD=(gtimeout -s KILL "$TEST_TIMEOUT")
else
    TIMEOUT_CMD=()
    echo "vm-tests: no timeout tool found; tests run unbounded" >&2
fi

# Track results
TOTAL_TESTS=0
PASSED_TESTS=0
FAILED_TESTS=0
FAILED_TEST_NAMES=()

# The native binary checks marking. Verify its mode and the report-only path too.
check_root_scan() {
    local binary=$1 mode=$2 output rc misses pattern
    output=$(TV_GC_STRESS=$gc_stress TV_PARANOID_ROOTS=$mode "${TIMEOUT_CMD[@]}" "$binary" 2>&1)
    rc=$?
    printf '%s\n' "$output"
    [ "$rc" -eq 0 ] || return "$rc"
    output=${output//$'\r'/}
    grep -Fxq "Root scan mode $mode passed" <<< "$output" || return 1
    misses=$(grep '^\[MAPMISS\]' <<< "$output")
    if [ "$mode" = 0 ] || [ "$mode" = 1 ]; then
        [ -z "$misses" ]
    else
        pattern='^\[MAPMISS\] fn_base=[^ ]+ reg=0 base=0 obj=[^ ]+ type=[0-9]+'
        [ "$mode" = 4 ] && pattern+=' \(not marked, mode 4\)'
        [[ $misses =~ ${pattern}$ ]]
    fi
}

# Run each test
for test_name in "${TEST_EXECUTABLES[@]}"; do
    test_path="$BUILD_DIR/$test_name"
    
    # A missing binary is a FAILURE, not a warning: a suite that lost binaries
    # must not print SUCCESS (an instrument that cannot do its job exits non-zero).
    if [ ! -f "$test_path" ]; then
        echo -e "${RED}✗ MISSING${NC}: $test_name (not built at $test_path)"
        TOTAL_TESTS=$((TOTAL_TESTS + 1))
        FAILED_TESTS=$((FAILED_TESTS + 1))
        FAILED_TEST_NAMES+=("$test_name (missing binary)")
        continue
    fi
    
    # The VM selects its share checker once per process. Exercise production
    # scheduling on both engines and sanitizer scheduling in a fresh VM.
    if [ "$test_name" = "typev_concurrency_test" ]; then
        for mode in default c sanitizer; do
            if [ "$mode" = sanitizer ]; then
                vm_require_diagnostic "$BUILD_DIR/typev" share-san
                san_rc=$?
                [ "$san_rc" -eq 2 ] && exit 2
                if [ "$san_rc" -eq 1 ]; then
                    echo "vm-tests: skipping $test_name sanitizer spawn paths"
                    continue
                fi
            fi
            TOTAL_TESTS=$((TOTAL_TESTS + 1))
            echo "Running: $test_name (spawn paths, $mode)"
            case "$mode" in
                default) TV_SHARE_SAN=0 TV_NO_ASM=0 "${TIMEOUT_CMD[@]}" "$test_path" --spawn-paths ;;
                c) TV_SHARE_SAN=0 TV_NO_ASM=1 "${TIMEOUT_CMD[@]}" "$test_path" --spawn-paths ;;
                sanitizer) TV_SHARE_SAN=1 "${TIMEOUT_CMD[@]}" "$test_path" --sanitized-spawn ;;
            esac
            EXIT_CODE=$?
            if [ $EXIT_CODE -eq 0 ]; then
                PASSED_TESTS=$((PASSED_TESTS + 1))
            else
                FAILED_TESTS=$((FAILED_TESTS + 1))
                FAILED_TEST_NAMES+=("$test_name (spawn paths, $mode, exit code: $EXIT_CODE)")
            fi
        done
    fi

    if [ "$test_name" = "typev_gc_roots_test" ]; then
        for root_mode in "${root_modes[@]}"; do
            TOTAL_TESTS=$((TOTAL_TESTS + 1))
            echo "Running: $test_name (TV_GC_STRESS=$gc_stress, TV_PARANOID_ROOTS=$root_mode)"
            check_root_scan "$test_path" "$root_mode"
            EXIT_CODE=$?
            if [ $EXIT_CODE -eq 0 ]; then
                echo -e "${GREEN}✓ PASSED${NC}: $test_name (mode $root_mode)"
                PASSED_TESTS=$((PASSED_TESTS + 1))
            else
                echo -e "${RED}✗ FAILED${NC}: $test_name (mode $root_mode, exit code: $EXIT_CODE)"
                FAILED_TESTS=$((FAILED_TESTS + 1))
                FAILED_TEST_NAMES+=("$test_name (mode $root_mode, exit code: $EXIT_CODE)")
            fi
        done
        continue
    fi

    TOTAL_TESTS=$((TOTAL_TESTS + 1))
    
    echo ""
    echo "Running: $test_name"
    echo "------------------------------------------"
    
    # Run the test and capture exit code
    "${TIMEOUT_CMD[@]}" "$test_path"
    EXIT_CODE=$?
    if [ "$test_name" = typev_gc_stress_test ] && [ "$gc_stress" = 1 ] && [ "$EXIT_CODE" = 0 ]; then
        for mode in 1 2; do
            "${TIMEOUT_CMD[@]}" "$test_path" "$mode" || { EXIT_CODE=$?; break; }
        done
    fi
    
    # Check exit code
    if [ $EXIT_CODE -eq 0 ]; then
        echo -e "${GREEN}✓ PASSED${NC}: $test_name"
        PASSED_TESTS=$((PASSED_TESTS + 1))
    elif [ $EXIT_CODE -eq 124 ] || [ $EXIT_CODE -eq 137 ]; then
        echo -e "${RED}✗ TIMED OUT${NC}: $test_name (killed after ${TEST_TIMEOUT}s)"
        FAILED_TESTS=$((FAILED_TESTS + 1))
        FAILED_TEST_NAMES+=("$test_name (timed out after ${TEST_TIMEOUT}s)")
    else
        echo -e "${RED}✗ FAILED${NC}: $test_name (exit code: $EXIT_CODE)"
        FAILED_TESTS=$((FAILED_TESTS + 1))
        FAILED_TEST_NAMES+=("$test_name (exit code: $EXIT_CODE)")
    fi

    # Some tests assert on behaviour both engines are supposed to share. A
    # single run only ever exercises the default engine, which is the
    # assembler — so a difference between the two is invisible to this suite
    # unless the test is run twice. tv_should_use_asm() caches getenv on its
    # first call, so the switch has to be a separate process, not a flag.
    for dual in "${DUAL_ENGINE_TESTS[@]}"; do
        [ "$dual" = "$test_name" ] || continue
        TOTAL_TESTS=$((TOTAL_TESTS + 1))
        echo ""
        echo "Running: $test_name (TV_NO_ASM=1)"
        echo "------------------------------------------"
        TV_NO_ASM=1 "${TIMEOUT_CMD[@]}" "$test_path"
        EXIT_CODE=$?
        if [ $EXIT_CODE -eq 0 ]; then
            echo -e "${GREEN}✓ PASSED${NC}: $test_name (TV_NO_ASM=1)"
            PASSED_TESTS=$((PASSED_TESTS + 1))
        else
            echo -e "${RED}✗ FAILED${NC}: $test_name (TV_NO_ASM=1, exit code: $EXIT_CODE)"
            FAILED_TESTS=$((FAILED_TESTS + 1))
            FAILED_TEST_NAMES+=("$test_name (TV_NO_ASM=1, exit code: $EXIT_CODE)")
        fi
    done
done

# Print summary
echo ""
# The start-up reservation check runs typev under an address-space limit; a shell lane
# rather than a binary because the limit must come from outside the process.
TOTAL_TESTS=$((TOTAL_TESTS + 1))
echo ""
echo "Running: reservation-check.sh"
echo "------------------------------------------"
if bash "$(dirname "$0")/reservation-check.sh" "$BUILD_DIR"; then
    echo -e "${GREEN}✓ PASSED${NC}: reservation-check.sh"
    PASSED_TESTS=$((PASSED_TESTS + 1))
else
    echo -e "${RED}✗ FAILED${NC}: reservation-check.sh"
    FAILED_TESTS=$((FAILED_TESTS + 1))
    FAILED_TEST_NAMES+=("reservation-check.sh")
fi

echo "=========================================="
echo "TEST SUMMARY"
echo "=========================================="
echo "Total tests run: $TOTAL_TESTS"
echo -e "${GREEN}Passed: $PASSED_TESTS${NC}"

if [ $FAILED_TESTS -gt 0 ]; then
    echo -e "${RED}Failed: $FAILED_TESTS${NC}"
    echo ""
    echo "Failed tests:"
    for failed in "${FAILED_TEST_NAMES[@]}"; do
        echo -e "  ${RED}✗${NC} $failed"
    done
    echo ""
    echo -e "${RED}OVERALL RESULT: FAILED${NC}"
    exit 1
else
    echo ""
    echo -e "${GREEN}OVERALL RESULT: SUCCESS - All tests passed!${NC}"
    exit 0
fi
