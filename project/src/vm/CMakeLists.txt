# The VM half. C standard, build type, -march and the release flags are set by
# the top-level CMakeLists so both halves of the toolchain are built alike.
#
# GNU extensions stay ON here: the interpreter dispatches through computed goto
# (`goto *dispatch_table[...]` in dispatch.h), which strict ISO C11 rejects.

set(TCFFI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tcffi")
set(TCFFI_TEST_DIR "${TCFFI_DIR}/test")

# libm is its own archive on POSIX. On Windows the math functions are in the CRT
# and there is no m.lib, so linking "m" fails the configure outright. Every site
# that wants the math library links ${TV_LIBM} instead of a bare m.
if(WIN32)
    set(TV_LIBM "")
else()
    set(TV_LIBM m)
endif()

# The DynASM backend. On Windows the x86-64 .dasc builds its Win64 arm (X64WIN).
option(TV_ENABLE_JIT "Build the DynASM machine-code interpreter" ON)

if(TV_ENABLE_JIT)

# ================================================================
# DynASM: generate native interpreter from .dasc source
# Architecture detection: ARM64 or x86_64
# ================================================================
set(DYNASM_DIR ${CMAKE_CURRENT_SOURCE_DIR}/dynasm)
# Built from minilua.c rather than run from a checked-in binary: the prebuilt
# ones covered only macOS arm64 and Linux x86_64, and nothing else could build.
add_executable(minilua ${DYNASM_DIR}/host/minilua.c)
if(MSVC)
    target_compile_options(minilua PRIVATE /w)
else()
    target_compile_options(minilua PRIVATE -w -fno-sanitize=all)
    target_link_options(minilua PRIVATE -fno-sanitize=all)
endif()
target_link_libraries(minilua PRIVATE ${TV_LIBM})
set_target_properties(minilua PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set(DYNASM_MINILUA $<TARGET_FILE:minilua>)
set(DYNASM_LUA ${DYNASM_DIR}/dynasm.lua)

# Detect architecture and set DynASM parameters
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
    set(DYNASM_ARCH "arm64")
    set(DYNASM_DASC ${DYNASM_DIR}/vm_arm64.dasc)
    set(DYNASM_GEN_H ${CMAKE_CURRENT_BINARY_DIR}/vm_arm64_gen.h)
    set(DYNASM_GLOBALS_H ${CMAKE_CURRENT_BINARY_DIR}/vm_arm64_globals.h)
    set(DYNASM_HOST_H ${CMAKE_CURRENT_SOURCE_DIR}/dynasm/vm_arm64_host.h)
    set(DYNASM_HOST_C ${CMAKE_CURRENT_SOURCE_DIR}/dynasm/vm_arm64_host.c)
    set(DYNASM_ENCODER_LUA ${DYNASM_DIR}/dasm_arm64.lua)
    if(APPLE)
        set(DYNASM_FLAGS -D APPLE)
    else()
        set(DYNASM_FLAGS "")
    endif()
    set(DYNASM_COMMENT "DynASM: generating vm_arm64_gen.h + vm_arm64_globals.h + syncing vm_arm64_host.h")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
    set(DYNASM_ARCH "x86_64")
    set(DYNASM_DASC ${DYNASM_DIR}/vm_x86_64.dasc)
    set(DYNASM_GEN_H ${CMAKE_CURRENT_BINARY_DIR}/vm_x86_64_gen.h)
    set(DYNASM_GLOBALS_H ${CMAKE_CURRENT_BINARY_DIR}/vm_x86_64_globals.h)
    set(DYNASM_HOST_H ${CMAKE_CURRENT_SOURCE_DIR}/dynasm/vm_x86_64_host.h)
    set(DYNASM_HOST_C ${CMAKE_CURRENT_SOURCE_DIR}/dynasm/vm_x86_64_host.c)
    set(DYNASM_ENCODER_LUA ${DYNASM_DIR}/dasm_x86.lua ${DYNASM_DIR}/dasm_x64.lua)
    if(WIN32)
        set(DYNASM_FLAGS -D X64 -D X64WIN)
    else()
        set(DYNASM_FLAGS -D X64)
    endif()
    set(DYNASM_COMMENT "DynASM: generating vm_x86_64_gen.h + vm_x86_64_globals.h + syncing vm_x86_64_host.h")
else()
    message(FATAL_ERROR "Unsupported architecture: ${CMAKE_SYSTEM_PROCESSOR}")
endif()

# The generated header depends on the flags as well as the sources: without this
# stamp, a change in flags leaves the previously generated assembler in place and
# the build silently disagrees with the C side. DYNASM_FLAGS now comes only from
# the architecture chain, so every tree on one machine generates the same header.
set(DYNASM_FLAGS_STAMP ${CMAKE_CURRENT_BINARY_DIR}/dynasm_flags.stamp)
file(GENERATE OUTPUT ${DYNASM_FLAGS_STAMP} CONTENT "${DYNASM_FLAGS}")

# WARNING: DYNASM_HOST_H sits in the source tree (vm_<arch>_host.c #includes it)
# but is git-ignored and regenerated here. Every build directory copies its own
# generated assembler over that one shared file. Two trees that generate the same
# assembler overwrite it with identical bytes; a future flag that differs between
# trees brings back the race, where they take turns and a concurrent build loses.
add_custom_command(
    OUTPUT ${DYNASM_GEN_H} ${DYNASM_GLOBALS_H} ${DYNASM_HOST_H}
    COMMAND ${DYNASM_MINILUA} ${DYNASM_LUA} ${DYNASM_FLAGS} -o ${DYNASM_GEN_H} ${DYNASM_DASC}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${DYNASM_GEN_H} -DOUTPUT=${DYNASM_GLOBALS_H}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/extract_globals.cmake
    COMMAND ${CMAKE_COMMAND} -E copy ${DYNASM_GEN_H} ${DYNASM_HOST_H}
    DEPENDS ${DYNASM_DASC} ${DYNASM_LUA} ${DYNASM_ENCODER_LUA} ${DYNASM_MINILUA}
            ${DYNASM_FLAGS_STAMP}
            ${CMAKE_CURRENT_SOURCE_DIR}/cmake/extract_globals.cmake
    COMMENT "${DYNASM_COMMENT} (flags: ${DYNASM_FLAGS})"
)
add_custom_target(dynasm_gen DEPENDS ${DYNASM_GEN_H} ${DYNASM_GLOBALS_H} ${DYNASM_HOST_H})

# Force vm_asm.c to recompile whenever the DynASM-generated headers change.
# CMake's implicit dependency scanner cannot detect generated headers that did
# not exist during the first configure, so we declare the dependency explicitly.
set_source_files_properties(vm_asm.c PROPERTIES
    OBJECT_DEPENDS "${DYNASM_GEN_H};${DYNASM_GLOBALS_H}"
)
# The host file includes the generated assembler itself; a stale object keeps old code.
set_source_files_properties(${DYNASM_HOST_C} PROPERTIES
    OBJECT_DEPENDS "${DYNASM_GEN_H};${DYNASM_HOST_H}"
)

else()
    # No backend: nothing generates a host file, so nothing compiles one.
    set(DYNASM_HOST_C "")
endif()


# Library sources (core VM only - FFI libraries are separate shared libs)
set(SOURCES
    # The collector. See tvgc.h for what each piece is.
    tvgc_arena.c
    tvgc_gray.c
    tvgc_core.c
    tvgc_cage.c
    tvgc_huge.c
    tvgc_alloc.c
    tvgc_cycle.c
    tvgc_final.c
    tvgc_xfer.c
    tvgc_verify.c
    tvgc_vm.c
    tvgc_api.c
    tvloader.c
    tvobj.c
    typev.c
    vm_asm.c
    ${DYNASM_HOST_C}
    tv_process.c
    tv_scheduler.c
    tv_channel.c
    tv_message_graph.c
    tv_message_mixed.c
    tv_mailbox.c
    tv_io_pool.c
    tv_kill.c
    tv_notify.c
    tv_share_san.c
    tv_str_ops.c
    tv_export.c
    tv_io.c
    ${TCFFI_DIR}/tvffi.c
    ${TCFFI_DIR}/tvffi_desc.c
    ${TCFFI_DIR}/tvffi_plugin.c
    tvdisasm.c
    tv_sched_instrument.c
    dynlib/dynlib.c
    env/env.c
    env/process_env.c
    vendor/itoa_yy.c
    vendor/dtoa_yy.c
)

# Library headers
set(HEADERS
    typev.h
    tvgc.h
    tvgc_hdr.h
    tvgc_bitmap.h
    tvgc_geom.h
    tvgc_sizeclass.h
    tvgc_arena.h
    tvgc_gray.h
    tvgc_core.h
    tvgc_cage.h
    tvgc_huge.h
    tvbc.h
    tvloader.h
    tvobj.h
    tv_channel.h
    tv_process.h
    tv_scheduler.h
    tv_sched_instrument.h
    tv_runtime.h
    tv_io_pool.h
    tv_kill.h
    tv_str_ops.h
    tv_export.h
    tv_diagnostics.h
    tv_utf8.h
    vm_asm.h
    ${TCFFI_DIR}/tvffi.h
    ${TCFFI_DIR}/tvffi_desc.h
    ${TCFFI_DIR}/tvffi_plugin.h
    tvapi.h
    tvdisasm.h
    dispatch.h
    dynlib/dynlib.h
    env/env.h
    env/process_env.h
    platform/platform.h
    vendor/yy.h
    vendor/utils_yy.h
)

# Create library
add_library(typev_lib ${SOURCES} ${HEADERS})

# Ensure generated headers are ready before compiling
if(TV_ENABLE_JIT)
    add_dependencies(typev_lib dynasm_gen)
else()
    target_compile_definitions(typev_lib PUBLIC TV_ENABLE_JIT=0)
endif()

# Include directories
target_include_directories(typev_lib
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
        $<BUILD_INTERFACE:${TCFFI_DIR}>
        $<INSTALL_INTERFACE:include>
)
# mimalloc: every TV_MALLOC/TV_FREE/TV_REALLOC/TV_CALLOC in the VM (see
# tv_malloc.h) routes here instead of the system allocator. Vendored at
# vendor/mimalloc rather than fetched, matching how every other third-party
# library in this tree is brought in. ON by default; toggle with
# -DTV_USE_MIMALLOC=OFF before configuring — TV_MALLOC falls back to plain
# malloc/free/realloc/calloc when off, and the two aligned macros fall back to
# posix_memalign and malloc, so nothing else needs to change. The fallback is
# POSIX-only: the Windows arm has no aligned allocator yet and tv_malloc.h
# refuses the combination rather than miscompile.
#
# MI_OVERRIDE (and the macOS interpose/zone variants) stay OFF on purpose:
# this is the explicit-call API, not a process-wide malloc() replacement —
# mixing an mi_malloc'd pointer with a bare free() (or vice versa) is
# undefined behavior, so a block must be released through the macro that
# matches how it was taken. Nothing outside tv_malloc.h names either
# allocator; the pairing is what keeps them apart.
option(TV_USE_MIMALLOC "Route TV_MALLOC/TV_FREE/etc. through mimalloc instead of the system allocator" ON)
if(NOT TV_USE_MIMALLOC AND WIN32)
    message(FATAL_ERROR
        "TV_USE_MIMALLOC=OFF needs an aligned allocator Windows does not provide")
endif()
if(TV_USE_MIMALLOC)
    set(MI_OVERRIDE OFF CACHE BOOL "" FORCE)
    set(MI_OSX_INTERPOSE OFF CACHE BOOL "" FORCE)
    set(MI_OSX_ZONE OFF CACHE BOOL "" FORCE)
    set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(MI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/vendor/mimalloc
                      ${CMAKE_CURRENT_BINARY_DIR}/vendor/mimalloc EXCLUDE_FROM_ALL)
    target_compile_definitions(typev_lib PUBLIC TV_USE_MIMALLOC)
    target_link_libraries(typev_lib PUBLIC mimalloc-static)
endif()

# Optional features
option(TV_TESTING "Build GC checks, heap transfer tracing, sharing diagnostics, select and assembly counters and io_uring statistics" OFF)
option(TV_FOREIGN_REF_LAZY_INDEX "Build the receiver index on lookup demand instead of first receive" ON)
option(TVGC_DEBUG "Enable debug logging in GC" OFF)
option(TVGC_VERIFY "Compile VM and collector checks, GC stress and automatic heap walks (TVGC_VERIFY_RUN=1). Also enabled by TV_TESTING or ADDR_SAN." OFF)
option(TV_INTERN_STATS "Intern table counters + exit dump (hot-path increments)" OFF)
option(TVGC_ENABLE_STATS "Enable profiling statistics (adds ~0.5% overhead)" OFF)
option(TV_DEBUG_COUNTERS "Enable channel, select and assembly counters, guard metrics and probes, and io_uring statistics" OFF)
option(TV_CHAOS_HOOKS "Yield the thread before every state transition and at the channel hook sites, counting the yields; for the chaos lane (tests/tools/chaos-lane.sh), built with THRD_SAN" OFF)
option(TV_PROC_STATS "Enable process cache hit/miss counters" OFF)
option(TVGC_STAT "Enable GC cycle / mark-only / huge-allocator counters, dumped at exit" OFF)
option(TV_DEBUG_STATS "Enable debug stats file dump (for testing)" OFF)
option(TV_DEBUG_MAX_REG "Enable max_reg assertions on every register write (Phase 0 gate)" OFF)
option(TV_SCHED_INSTRUMENT "Enable scheduler steal instrumentation (data collection)" OFF)
option(TV_AWAIT_TRACE "Enable spawn/await diagnostic ring buffers and process heap transfer tracing (TV_PG_TRACE)" OFF)
option(TV_CRASH_TRACE "Per-instruction pc-escape detection and a fatal-signal handler that walks the frame chain" OFF)
option(TV_DEBUG "Assertions on the call and return paths: closure tag, function index, and the return window against the caller's max_reg" OFF)
# ADDR_SAN / THRD_SAN are declared at the top level and apply to the whole tree.
# What remains here is what only this directory knows.

# Standalone collector tests and plugins compile VM headers without linking typev_lib.
# Share the profile and layout flags here and export them to the compiler and drivers.
set(tv_vm_definitions "")
foreach(flag TV_TESTING TV_FOREIGN_REF_LAZY_INDEX TVGC_ENABLE_STATS TV_PROC_STATS
             TV_DEBUG_STATS TV_SCHED_INSTRUMENT)
    if(${flag})
        list(APPEND tv_vm_definitions ${flag})
    endif()
endforeach()
if(TV_TESTING OR TVGC_VERIFY OR ADDR_SAN)
    list(APPEND tv_vm_definitions TVGC_VERIFY)
endif()
if(TV_TESTING OR TV_DEBUG_COUNTERS)
    list(APPEND tv_vm_definitions TV_GUARD_STATS TV_GUARD_PROBE)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT TV_IO_EPOLL)
        list(APPEND tv_vm_definitions TV_IO_DRAIN_STATS)
    endif()
endif()
add_compile_definitions(${tv_vm_definitions})
target_compile_definitions(typev_lib INTERFACE ${tv_vm_definitions})

if(THRD_SAN)
    # The generated DynASM emitter writes byte-aligned and does NULL+0 arithmetic by
    # design, and emits machine code TSan cannot instrument in any case.
    if(TV_ENABLE_JIT)
        set_source_files_properties(${DYNASM_HOST_C} PROPERTIES
            COMPILE_OPTIONS "-fno-sanitize=thread")
    endif()
endif()

if(ADDR_SAN)
    # The collector poisons its own heap (tvgc_asan.h).
    # Allocation unpoisons exactly what it hands out and the
    # scavenger poisons every run it proves free, so intra-arena use-after-free is
    # visible to ASan. TVGC_ASAN_RESYNC=1 adds a whole-arena re-derivation, off by
    # default because it reports a suspected live-object free in the adoption path.
    # TVGC_ASAN_NOFILL=1 disables the 0xA5 fill of freshly handed-out cells.
    # Same DynASM carve-out, for UBSan: byte-aligned stores, NULL+0 arithmetic and
    # null-pointer offsetof are all deliberate there. ASan stays on for that file.
    if(TV_ENABLE_JIT AND NOT MSVC)
        set_source_files_properties(${DYNASM_HOST_C} PROPERTIES
            COMPILE_OPTIONS "-fno-sanitize=undefined")
    endif()
endif()

if(TVGC_DEBUG)
    target_compile_definitions(typev_lib PRIVATE TVGC_DEBUG)
endif()

if(TV_INTERN_STATS)
    # PRIVATE is fine: plain uint64_t counters in .c files, no header/layout change.
    target_compile_definitions(typev_lib PRIVATE TV_INTERN_STATS)
endif()

if(TV_DEBUG_COUNTERS)
    target_compile_definitions(typev_lib PRIVATE TV_DEBUG_COUNTERS)
endif()

if(TV_ENABLE_JIT AND (TV_TESTING OR TV_DEBUG_COUNTERS))
    target_compile_definitions(typev_lib PUBLIC TV_ASM_COUNTERS)
endif()

set(TV_TEST_PUBLIC_PID_START "" CACHE STRING "Test only: first public process number")
if(NOT TV_TEST_PUBLIC_PID_START STREQUAL "")
    string(LENGTH "${TV_TEST_PUBLIC_PID_START}" pid_digits)
    if(NOT TV_TEST_PUBLIC_PID_START MATCHES "^(0|[1-9][0-9]*)$" OR pid_digits GREATER 17
       OR (pid_digits EQUAL 17 AND NOT TV_TEST_PUBLIC_PID_START STRLESS "36028797018963968"))
        message(FATAL_ERROR "TV_TEST_PUBLIC_PID_START must be an unsigned 55-bit decimal number")
    endif()
    target_compile_definitions(typev_lib PRIVATE TV_TEST_PUBLIC_PID_START=${TV_TEST_PUBLIC_PID_START}ULL)
endif()

if(TV_CHAOS_HOOKS)
    # The chaos lane also enforces the destroy-claim rule: a destroy with a worker
    # that follows no won claim aborts.
    target_compile_definitions(typev_lib PUBLIC TV_CHAOS_HOOKS TV_DEBUG_DESTROY_CLAIM)
endif()

if(TVGC_STAT)
    # PRIVATE: the counters are file-static in tvgc_cycle.c / tvgc_huge.c;
    # no struct layout changes, so consumers need not see the macro.
    target_compile_definitions(typev_lib PRIVATE TVGC_STAT)
endif()

if(TV_DEBUG_MAX_REG)
    # PUBLIC: assertions reference frame->max_reg which is always present,
    # but the check macros are only active when this is defined.
    target_compile_definitions(typev_lib PUBLIC TV_DEBUG_MAX_REG)
endif()

# The heap trace works on MSVC, where the await ring buffers are unavailable.
if(TV_TESTING OR TV_AWAIT_TRACE)
    target_compile_definitions(typev_lib PRIVATE TV_PG_TRACE)
endif()

if(TV_AWAIT_TRACE)
    # PRIVATE: only adds ring-buffer infrastructure inside typev.c +
    # macro-call-sites in tv_process.c / tv_kill.c. No struct layout
    # changes; consumers don't need the flag.
    target_compile_definitions(typev_lib PRIVATE TV_AWAIT_TRACE)
endif()

if(TV_CRASH_TRACE)
    # PUBLIC: dispatch.h reads it, so anything including that header must agree.
    target_compile_definitions(typev_lib PUBLIC TV_CRASH_TRACE)
endif()

if(TV_DEBUG)
    # PRIVATE: guards printf sites inside typev.c only.
    target_compile_definitions(typev_lib PRIVATE TV_DEBUG)
endif()

# Link dl library for dynamic loading (Unix), math library, pthread
if(UNIX)
    target_link_libraries(typev_lib PUBLIC dl m pthread)
    # libatomic + io_uring are Linux-only. macOS does not ship libatomic
    # (atomics are intrinsic to the toolchain) and has no io_uring.
    # GCC/Clang on Linux emit calls to __atomic_compare_exchange_16 /
    # __atomic_load_16 for the 128-bit packed_state CAS — libatomic
    # provides those symbols.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(typev_lib PUBLIC atomic)
    endif()
    # TV_IO_EPOLL is declared at the top level, where it applies to every target.
    # Only the liburing link is decided here: the epoll arm does not use it.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TV_IO_EPOLL)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # Statically link liburing. A binary built against one liburing
        # version must not depend on whatever liburing.so the host or
        # container happens to ship: a 2.6-built typev run against
        # liburing.so 2.5 makes the scheduler workers busy-spin (observed
        # in the HttpArena ubuntu:24.04 container). liburing.a bakes the
        # exact built-and-tested version into typev. Prefer the static
        # archive; fall back to the shared lib only if .a is unavailable.
        set(_tv_saved_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
        set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
        find_library(LIBURING_STATIC NAMES uring)
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${_tv_saved_suffixes}")
        if(LIBURING_STATIC)
            target_link_libraries(typev_lib PUBLIC ${LIBURING_STATIC})
            message(STATUS "liburing: static link (${LIBURING_STATIC})")
        else()
            find_library(LIBURING_LIBRARY NAMES uring)
            if(LIBURING_LIBRARY)
                target_link_libraries(typev_lib PUBLIC ${LIBURING_LIBRARY})
                message(STATUS "liburing: shared link (${LIBURING_LIBRARY}) — liburing.a not found")
            else()
                message(WARNING "liburing not found — io_uring backend will not link")
            endif()
        endif()
    endif()
elseif(WIN32)
    # None of these are implied. Synchronization carries WaitOnAddress and
    # WakeByAddressSingle, which tv_futex.h calls with no #pragma comment to
    # name the library, so leaving it out fails at link with nothing pointing
    # at the cause. ws2_32 and mswsock are Winsock and its extension functions
    # for the IOCP arm; bcrypt backs the random source.
    target_link_libraries(typev_lib PUBLIC
        kernel32 Synchronization ws2_32 mswsock bcrypt ${TV_LIBM})
else()
    target_link_libraries(typev_lib PUBLIC ${TV_LIBM})
endif()
# Main executable
add_executable(typev main.c)
option(TV_TEST_SMALL_PID_TABLE "Test only: limit typev to the root and two children" OFF)
if(TV_TEST_SMALL_PID_TABLE)
    target_compile_definitions(typev PRIVATE TV_TEST_SMALL_PID_TABLE)
endif()
target_link_libraries(typev PRIVATE typev_lib)
if(TV_DEBUG_COUNTERS)
    target_compile_definitions(typev PRIVATE TV_DEBUG_COUNTERS)
endif()

# Disassembler executable
add_executable(tvdisasm tvdisasm_main.c)
target_link_libraries(tvdisasm PRIVATE typev_lib)


# GC Test executables

# The rewritten collector, as one list. Every GC test links all of it: the
# pieces call into each other (core destroys the finalizer lists, which mark,
# which resolve through the cage), and hand-maintained per-target source lists
# drifted into link errors twice. One variable cannot drift.
#
# None of these link typev_lib. The collector is provable on its own, and
# keeping it that way means a failure in a GC test is the collector's.
set(TVGC_V2_SRCS
    env/process_env.c
    tvgc_arena.c
    tvgc_gray.c
    tvgc_core.c
    tvgc_cage.c
    tvgc_huge.c
    tvgc_alloc.c
    tvgc_cycle.c
    tvgc_final.c
    tvgc_verify.c
    tvgc_xfer.c
)

# Header-only units, proven without any collector state at all.
add_executable(typevgc_sweep_law_test test/typevgc_sweep_law_test.c)
target_include_directories(typevgc_sweep_law_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_executable(typevgc_geom_test      test/typevgc_geom_test.c)
target_include_directories(typevgc_geom_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_executable(typevgc_sizeclass_test test/typevgc_sizeclass_test.c)
target_include_directories(typevgc_sizeclass_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

foreach(gctest alloc gray barrier cycle cage verify final xfer cage_race huge)
    add_executable(typevgc_${gctest}_test
                   test/typevgc_${gctest}_test.c ${TVGC_V2_SRCS})
    # These link no VM library, so they inherit no include path either. A quoted
    # include resolves against the including file's own directory first, which
    # is test/, and everything they need is one level up.
    target_include_directories(typevgc_${gctest}_test PRIVATE
                               ${CMAKE_CURRENT_SOURCE_DIR})
endforeach()

# The same allocator at the LARGEST legal arena, as a standing lane.
#
# Width truncations in this collector are invisible at the default 256 KB and
# only appear at 1 MB, where an arena holds exactly 65536 cells: an empty-bin
# sentinel of 0xFFFF that is a real cell index there, a uint16_t cast left in
# the bump path that wrapped the frontier and re-issued live cells, and the
# 16-bit gray count that wrapped at exactly 65536. All were found
# by running at shift 20. Checking the extreme by hand is how it stops being
# checked.
add_executable(typevgc_alloc_test_1m test/typevgc_alloc_test.c ${TVGC_V2_SRCS})
target_include_directories(typevgc_alloc_test_1m PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(typevgc_alloc_test_1m PRIVATE TVGC_ARENA_SHIFT=20)

# The gray stack at the same extreme: at shift 20 an arena holds exactly 65536
# cells, one past what a 16-bit counter can count.
add_executable(typevgc_gray_test_1m test/typevgc_gray_test.c ${TVGC_V2_SRCS})
target_include_directories(typevgc_gray_test_1m PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(typevgc_gray_test_1m PRIVATE TVGC_ARENA_SHIFT=20)


add_executable(typev_gc_roots_test test/typev_gc_roots_test.c)
target_link_libraries(typev_gc_roots_test PRIVATE typev_lib)

add_executable(typev_gc_stress_test test/typev_gc_stress_test.c)
target_link_libraries(typev_gc_stress_test PRIVATE typev_lib)

# Concurrency integration tests
add_executable(typev_concurrency_test test/typev_concurrency_test.c)
target_link_libraries(typev_concurrency_test PRIVATE typev_lib)

# PROC_SET_ARG_PTR (cross-process GC pointer anchoring) tests
add_executable(typev_proc_set_arg_ptr_test test/typev_proc_set_arg_ptr_test.c)
target_link_libraries(typev_proc_set_arg_ptr_test PRIVATE typev_lib)

# PROC_GET_RET_PTR (cross-process GC pointer return + adoption) tests
add_executable(typev_proc_get_ret_ptr_test test/typev_proc_get_ret_ptr_test.c)
target_link_libraries(typev_proc_get_ret_ptr_test PRIVATE typev_lib)

# Death rows forward the adoption queue to a live parent (BUGS #5)
add_executable(typev_exit_pack_test test/typev_exit_pack_test.c)
target_link_libraries(typev_exit_pack_test PRIVATE typev_lib)

# The pid entry generation wraps past UINT32_MAX on one pid: stale snapshots stay stale, no abort
add_executable(typev_pid_gen_wrap_test test/typev_pid_gen_wrap_test.c)
target_link_libraries(typev_pid_gen_wrap_test PRIVATE typev_lib)

add_executable(typev_adoption_queue_test test/typev_adoption_queue_test.c)
target_link_libraries(typev_adoption_queue_test PRIVATE typev_lib)

# Shared mutable globals: publish atomics and publisher-death survival
add_executable(typev_globals_test test/typev_globals_test.c)
target_link_libraries(typev_globals_test PRIVATE typev_lib)

# Channel integration tests
add_executable(typev_channel_test test/typev_channel_test.c)
target_link_libraries(typev_channel_test PRIVATE typev_lib)

# NULL-channel invariant guard regression
# Runs each check in a child: fork on POSIX, CreateProcess re-exec on Windows.
add_executable(typev_null_chan_panic_test test/typev_null_chan_panic_test.c)
target_link_libraries(typev_null_chan_panic_test PRIVATE typev_lib)

# Channel-through-channel integration tests
add_executable(typev_chan_thru_chan_test test/typev_chan_thru_chan_test.c)
target_link_libraries(typev_chan_thru_chan_test PRIVATE typev_lib)

# Export-dir growth vs cross-thread clear race
add_executable(typev_export_dir_test test/typev_export_dir_test.c)
target_link_libraries(typev_export_dir_test PRIVATE typev_lib)
add_executable(typev_export_lifetime_test test/typev_export_lifetime_test.c)
target_link_libraries(typev_export_lifetime_test PRIVATE typev_lib)
add_executable(typev_export_final_release_test test/typev_export_final_release_test.c tv_export.c)
target_compile_definitions(typev_export_final_release_test PRIVATE TV_EXPORT_TEST_HOOKS)
target_link_libraries(typev_export_final_release_test PRIVATE typev_lib)

# Visibility drivers (one source, three modes). The guest fixture is
# compiled here from its layered-corpus source so it tracks every bytecode-format
# change; the checked-in .tvbc it replaces rotted across two version bumps.
set(P10_FIXTURE_SRC ${CMAKE_SOURCE_DIR}/tests/layered/corpus/layer2/pipe_two_workers_string_concat_sorted)
set(P10_FIXTURE_BC  ${CMAKE_CURRENT_BINARY_DIR}/p10_pipe.tvbc)
add_custom_command(
    OUTPUT ${P10_FIXTURE_BC}
    COMMAND $<TARGET_FILE:typec> -c ${P10_FIXTURE_SRC} -o ${P10_FIXTURE_BC}
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    DEPENDS typec ${P10_FIXTURE_SRC}/src/main.tc ${P10_FIXTURE_SRC}/module.json
    COMMENT "typec: compiling the p10 visibility fixture from the layered corpus")
add_custom_target(p10_fixture DEPENDS ${P10_FIXTURE_BC})
foreach(p10mode 1 2 3)
    add_executable(typev_p10_visibility_m${p10mode} test/typev_p10_visibility_test.c)
    target_link_libraries(typev_p10_visibility_m${p10mode} PRIVATE typev_lib)
    add_dependencies(typev_p10_visibility_m${p10mode} p10_fixture)
    target_compile_definitions(typev_p10_visibility_m${p10mode} PRIVATE
        P10_MODE=${p10mode}
        P10_FIXTURE="${P10_FIXTURE_BC}")
endforeach()

# Select integration tests
add_executable(typev_select_test test/typev_select_test.c)
target_link_libraries(typev_select_test PRIVATE typev_lib)

# V2 Select + Channel-Through-Channel tests (T-V2)
add_executable(typev_select_ch_test test/typev_select_ch_test.c)
target_link_libraries(typev_select_ch_test PRIVATE typev_lib)

# IO Pool integration tests
add_executable(typev_io_pool_test test/typev_io_pool_test.c)
target_link_libraries(typev_io_pool_test PRIVATE typev_lib)

add_executable(typev_runnext_test test/typev_runnext_test.c)
target_link_libraries(typev_runnext_test PRIVATE typev_lib)

add_executable(typev_local_queue_test test/typev_local_queue_test.c)
target_link_libraries(typev_local_queue_test PRIVATE typev_lib)

# Per-backend kqueue IO unit tests — macOS only
if(APPLE)
add_executable(typev_kqueue_io_test test/typev_kqueue_io_test.c)
target_link_libraries(typev_kqueue_io_test PRIVATE typev_lib)
endif()

# Single-worker IO integration tests
# Builds everywhere: readiness comes from tv_socketpair, which a completion port
# can attach to. This and the stress test are the only ones that drive
# tv_io_submit and the drain end to end, so they are what can see the IOCP arm
# working.
add_executable(typev_io_integration_test test/typev_io_integration_test.c)
target_link_libraries(typev_io_integration_test PRIVATE typev_lib)

# io_uring backend test; the file skips itself on the other backends.
add_executable(typev_uring_io_test test/typev_uring_io_test.c)
target_link_libraries(typev_uring_io_test PRIVATE typev_lib)
add_executable(typev_epoll_close_test test/typev_epoll_close_test.c)
target_link_libraries(typev_epoll_close_test PRIVATE typev_lib)

# Multi-worker IO stress tests
# Socket pairs, like the integration tests: the same test on all three platforms.
add_executable(typev_io_stress_test test/typev_io_stress_test.c)
target_link_libraries(typev_io_stress_test PRIVATE typev_lib)

# ================================================================
# FFI plugin shared libraries (all in typev/ffi/)
# ================================================================
# Each plugin is a .dylib/.so loaded at runtime via dlopen.
# Output goes to {build}/typev/{name}/lib{name}{ext} — the FFI
# loader resolves: {cwd}/{name}/lib{name}{ext}.

set(FFI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ffi)

# Helper: define an FFI plugin shared library
macro(add_ffi_plugin target_name source_file)
    set(_ffi_sources ${FFI_DIR}/${source_file})
    foreach(_extra ${ARGN})
        list(APPEND _ffi_sources ${FFI_DIR}/${_extra})
    endforeach()
    add_library(${target_name} SHARED ${_ffi_sources})
    target_include_directories(${target_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${TCFFI_DIR})
    if(WIN32)
        # A plugin links no VM library, so it inherits none of typev_lib's
        # libraries and has to name its own. Every plugin gets the set rather
        # than a per-plugin list: the linker drops what a DLL does not use, and
        # a missing one here surfaces as an unresolved __imp_ symbol that names
        # no library.
        # shell32 is named rather than left to CMAKE_C_STANDARD_LIBRARIES, which
        # supplies it today: ffi_stdsys.c calls SHGetFolderPathA, and relying on
        # a default is how that becomes a link error nobody expects.
        target_link_libraries(${target_name} PRIVATE
            kernel32 Synchronization ws2_32 mswsock bcrypt shell32)
    endif()
    # The loader looks for lib<name><ext> on every platform. MSVC gives a DLL no
    # prefix, so without this the file on disk is <name>.dll and the search misses
    # it -- which is why every plugin load failed on Windows with the DLL sitting
    # in the right directory.
    if(WIN32)
        set_target_properties(${target_name} PROPERTIES PREFIX "lib")
    endif()

    # Next to the binaries, in the layout the loader expects: <exe_dir>/<name>/lib<name>.so
    set_target_properties(${target_name} PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${target_name}
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${target_name}
        ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${target_name}
    )
endmacro()

add_ffi_plugin(stdsocket  ffi_stdsocket.c)
# stdsocket shares the vendored SHA-1 with stdcrypto (ws_accept)
target_sources(stdsocket PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/sha1/sha1.c)
target_include_directories(stdsocket PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/sha1)
add_ffi_plugin(stdfile    ffi_stdfile.c)
add_ffi_plugin(stdfs      ffi_stdfs.c)
add_ffi_plugin(stdenv     ffi_stdenv.c)
add_ffi_plugin(stdio      ffi_stdio.c)
add_ffi_plugin(stdmath    ffi_stdmath.c)
add_ffi_plugin(stdsys     ffi_stdsys.c)
add_ffi_plugin(stdcrypto  ffi_stdcrypto.c)
add_ffi_plugin(stdtime    ffi_stdtime.c)
add_ffi_plugin(stdproc    ffi_stdproc.c)
add_ffi_plugin(stdsignal  ffi_stdsignal.c)
add_ffi_plugin(stdrandom  ffi_stdrandom.c)
add_ffi_plugin(string     ffi_libstring.c)
add_ffi_plugin(term       ffi_libterm.c)

if(WIN32)
    set(_tv_vendor_regex_default ON)
else()
    set(_tv_vendor_regex_default OFF)
endif()
option(TV_VENDOR_REGEX "Build the string plugin's regex methods on the vendored TRE engine" ${_tv_vendor_regex_default})
if(TV_VENDOR_REGEX)
    target_sources(string PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/tre/regcomp.c
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/tre/regexec.c
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/tre/tre-mem.c)
    target_compile_definitions(string PRIVATE TV_VENDOR_REGEX=1)
endif()

# stdmath needs libm
target_link_libraries(stdmath PRIVATE ${TV_LIBM})

# stdtime: compile all timelib translation units into the plugin.
# astro.c is excluded — sunrise/sunset is specialist, not exposed.
set(TIMELIB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/timelib)
target_sources(stdtime PRIVATE
    ${TIMELIB_DIR}/timelib.c
    ${TIMELIB_DIR}/dow.c
    ${TIMELIB_DIR}/interval.c
    ${TIMELIB_DIR}/parse_date.c
    ${TIMELIB_DIR}/parse_iso_intervals.c
    ${TIMELIB_DIR}/parse_posix.c
    ${TIMELIB_DIR}/parse_tz.c
    ${TIMELIB_DIR}/tm2unixtime.c
    ${TIMELIB_DIR}/unixtime2tm.c
)
target_include_directories(stdtime PRIVATE ${TIMELIB_DIR})
if(UNIX)
    target_link_libraries(stdtime PRIVATE ${TV_LIBM} pthread)
else()
    target_link_libraries(stdtime PRIVATE ${TV_LIBM})
endif()

# stdrandom: compile nanoid vendor lib into the plugin
set(NANOID_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/nanoid)
target_sources(stdrandom PRIVATE ${NANOID_DIR}/nanoid.c)
target_include_directories(stdrandom PRIVATE ${NANOID_DIR})

# stdproc: compile subprocess vendor lib into the plugin
set(SUBPROCESS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/subprocess)
target_sources(stdproc PRIVATE ${SUBPROCESS_DIR}/subprocess.c)
target_include_directories(stdproc PRIVATE ${SUBPROCESS_DIR})

# Drives the vendored subprocess library on its own, without the VM.
add_executable(tv_subprocess_test test/tv_subprocess_test.c ${SUBPROCESS_DIR}/subprocess.c)
target_include_directories(tv_subprocess_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# stdcrypto: monocypher + sha256 + sha1 + md5 compiled in; xxhash is header-only
set(CRYPTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor)
target_sources(stdcrypto PRIVATE
    ${CRYPTO_DIR}/monocypher/monocypher.c
    ${CRYPTO_DIR}/sha256/sha256.c
    ${CRYPTO_DIR}/sha1/sha1.c
    ${CRYPTO_DIR}/md5/md5.c
)
target_include_directories(stdcrypto PRIVATE
    ${CRYPTO_DIR}/monocypher
    ${CRYPTO_DIR}/sha256
    ${CRYPTO_DIR}/sha1
    ${CRYPTO_DIR}/md5
    ${CRYPTO_DIR}/xxhash
)

# stdfs links the cwalk path library, vendored at vendor/cwalk/. The
# add_ffi_plugin macro only takes sources from FFI_DIR, so cwalk.c is
# added via target_sources. The macro already puts CMAKE_CURRENT_SOURCE_DIR
# on the include path, so #include "vendor/cwalk/cwalk.h" resolves.
target_sources(stdfs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/cwalk/cwalk.c)

# stdjson plugin: compile yyjson.c into the plugin .dylib. yyjson is
# vendored at vendor/yyjson/ (yyjson.c includes yyjson.h from the same
# directory; ffi_stdjson.c uses #include "vendor/yyjson/yyjson.h").
add_ffi_plugin(stdjson ffi_stdjson.c)
target_sources(stdjson PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/yyjson/yyjson.c)

# Ensure all FFI plugins are built alongside the main typev binary
add_dependencies(typev stdsocket stdfile stdfs stdenv stdio stdmath stdsys stdtime stdcrypto stdproc stdsignal stdrandom string term stdjson)


# Socket + IO integration tests (links stdsocket for direct FFI testing)
add_executable(typev_socket_test test/typev_socket_test.c)
target_link_libraries(typev_socket_test PRIVATE typev_lib stdsocket)

# File FFI integration tests (links stdfile for direct FFI testing)
add_executable(typev_file_ffi_test test/typev_file_ffi_test.c)
target_link_libraries(typev_file_ffi_test PRIVATE typev_lib stdfile)

add_executable(typev_proc_ffi_test test/typev_proc_ffi_test.c)
target_link_libraries(typev_proc_ffi_test PRIVATE typev_lib stdproc)

# These tests link a plugin's import library instead of
# loading it. Windows has no rpath, and the loader looks beside the executable
# and on PATH - not in bin/<plugin>/ where the plugin is built. Without the
# copy the test exits 0xC0000135 before main, printing nothing.
if(WIN32)
    add_custom_command(TARGET typev_socket_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:stdsocket> $<TARGET_FILE_DIR:typev_socket_test>)
    add_custom_command(TARGET typev_file_ffi_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:stdfile> $<TARGET_FILE_DIR:typev_file_ffi_test>)
    add_custom_command(TARGET typev_proc_ffi_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:stdproc> $<TARGET_FILE_DIR:typev_proc_ffi_test>)
endif()

# Finalize families: uobj, coroutine and teardown reclamation
add_executable(typev_finalize_families_test test/typev_finalize_families_test.c)
target_link_libraries(typev_finalize_families_test PRIVATE typev_lib)

# IO soak and chaos tests
# Socket pairs, like the integration and stress tests: the same test on all
# three platforms.
add_executable(typev_io_soak_test test/typev_io_soak_test.c)
target_link_libraries(typev_io_soak_test PRIVATE typev_lib)

# Micro-process throughput benchmark
add_executable(typev_spawn_bench test/typev_spawn_bench.c)
target_link_libraries(typev_spawn_bench PRIVATE typev_lib)

# Erlang-competitive benchmarks
add_executable(typev_erlang_bench test/typev_erlang_bench.c)
target_link_libraries(typev_erlang_bench PRIVATE typev_lib)

# CAS width + false-sharing benchmark
add_executable(typev_cas_bench test/typev_cas_bench.c)
target_link_libraries(typev_cas_bench PRIVATE typev_lib)

# Packed state unit test
add_executable(typev_packed_state_test test/typev_packed_state_test.c)
target_link_libraries(typev_packed_state_test PRIVATE typev_lib)

# Deque growth against concurrent thieves
add_executable(typev_deque_growth_test test/typev_deque_growth_test.c)
target_link_libraries(typev_deque_growth_test PRIVATE typev_lib)

# Export credit band under thief storms
add_executable(typev_export_credits_test test/typev_export_credits_test.c)
target_link_libraries(typev_export_credits_test PRIVATE typev_lib)

# Lifecycle stress tests
add_executable(typev_lifecycle_stress_test test/typev_lifecycle_stress_test.c)
target_link_libraries(typev_lifecycle_stress_test PRIVATE typev_lib)

# Teardown with queued or parked processes, for LeakSanitizer (mimalloc-off ASan tree)
add_executable(typev_teardown_lsan_test test/typev_teardown_lsan_test.c)
target_link_libraries(typev_teardown_lsan_test PRIVATE typev_lib)
# This test includes tv_process.c, so it needs the library's private flags too.
target_compile_definitions(typev_teardown_lsan_test PRIVATE
    $<TARGET_PROPERTY:typev_lib,COMPILE_DEFINITIONS>)

# String operations integration tests
add_executable(typev_str_ops_test test/typev_str_ops_test.c)
target_link_libraries(typev_str_ops_test PRIVATE typev_lib)

# Cross-cutting integration tests (channel+process lifecycle, globals, pipeline)
add_executable(typev_integration_test test/typev_integration_test.c)
target_link_libraries(typev_integration_test PRIVATE typev_lib)

# Concurrency completeness tests (try_send, select default, linking, monitoring, error diagnostics)
add_executable(typev_completeness_test test/typev_completeness_test.c)
target_link_libraries(typev_completeness_test PRIVATE typev_lib)

# Every test below compares the C interpreter against the assembler one, so all
# six need a backend to compare with. Without TV_ENABLE_JIT there is nothing on
# the other side of the comparison and they are not built: an interpreter-only
# build has no dual-engine claim to check, and a parity test that silently
# compared the C interpreter with itself would pass while proving nothing.
if(TV_ENABLE_JIT)

add_executable(typev_null_stack_test test/typev_null_stack_test.c)
target_link_libraries(typev_null_stack_test PRIVATE typev_lib)
add_dependencies(typev_null_stack_test dynasm_gen)

# A field load through a null class pointer: the C interpreter's null test and the assembler's
# signal trap must both end with the null-access code
add_executable(typev_null_load_test test/typev_null_load_test.c)
target_link_libraries(typev_null_load_test PRIVATE typev_lib)
add_dependencies(typev_null_load_test dynasm_gen)

# ASM parity fuzzer — scalar opcode C vs ASM comparison
add_executable(typev_asm_parity_test test/test_asm_parity.c)
target_link_libraries(typev_asm_parity_test PRIVATE typev_lib)

# Instruction-selection equivalence — every immediate form the compiler selects vs the two-word
# register sequence it replaces, on C and ASM (the VM half of the compiler's fusion claim)
add_executable(typev_isel_equiv_test test/test_isel_equiv.c)
target_link_libraries(typev_isel_equiv_test PRIVATE typev_lib)

# ASM structured parity fuzzer — struct/class/array C vs ASM comparison
add_executable(typev_asm_struct_parity_test test/test_asm_structured_parity.c)
target_link_libraries(typev_asm_struct_parity_test PRIVATE typev_lib)

# ASM BNT scalar parity test — MOV_NULL/CLR_NULL/MOV_RR_N/IS_NULL/IS_NOT_NULL
add_executable(typev_asm_bnt_parity_test test/test_asm_bnt_parity.c)
target_link_libraries(typev_asm_bnt_parity_test PRIVATE typev_lib)

# ASM BNT struct/class parity test — STRUCT_GET_NB_I/STRUCT_SET_NB_I/CLASS_GET_NB_I/CLASS_SET_NB_I
add_executable(typev_asm_bnt_struct_parity_test test/test_asm_bnt_struct_parity.c)
target_link_libraries(typev_asm_bnt_struct_parity_test PRIVATE typev_lib)

# ASM BNT lifecycle parity test — ARRAY_EXTEND_R/I, ARRAY_SLICE, ARRAY_EXTEND_FROM
# Validates that nullable-array lifecycle ops in vm_asm.c thread null bitmaps
# identically to the C interpreter. Catches the cap=new_len bug + the four
# vm_asm.c lifecycle handlers' nullbm port (BNT v2 pre-merge gates 1+2).
add_executable(typev_asm_bnt_lifecycle_test test/test_asm_bnt_lifecycle.c)
target_link_libraries(typev_asm_bnt_lifecycle_test PRIVATE typev_lib)

endif() # TV_ENABLE_JIT — the six dual-engine comparisons above

# Deterministic regression: tv_regfile_grow stale-cache
# detection. Asserts the contract that callsites (dasc grow paths +
# BNT_REFRESH macro) must satisfy.
add_executable(typev_bnt_grow_cache_test test/test_bnt_grow_cache.c)
target_link_libraries(typev_bnt_grow_cache_test PRIVATE typev_lib)

# BNT array lifecycle tests (C interpreter only)
add_executable(typev_bnt_array_test test/test_bnt_array.c)
target_link_libraries(typev_bnt_array_test PRIVATE typev_lib)

# Bytecode v17 shape-descriptor loader integration tests
add_executable(tvloader_shape_desc_test test/tvloader_shape_desc_test.c)
target_link_libraries(tvloader_shape_desc_test PRIVATE typev_lib)

# BNT cross-regfile tests (C interpreter only)
add_executable(typev_bnt_crossregfile_test test/test_bnt_crossregfile.c)
target_link_libraries(typev_bnt_crossregfile_test PRIVATE typev_lib)

# BNT regression tests — non-BNT ops still work with BNT-enabled VM
add_executable(typev_bnt_regression_test test/test_bnt_regression.c)
target_link_libraries(typev_bnt_regression_test PRIVATE typev_lib)

# Protocol race tests — SPEC_ID-targeted known-danger interleavings
add_executable(typev_race_test test/typev_race_test.c)
target_link_libraries(typev_race_test PRIVATE typev_lib)

if(WIN32)
    add_executable(typev_term_mode_test test/typev_term_mode_test.c)
    target_include_directories(typev_term_mode_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${TCFFI_DIR})
    add_executable(typev_term_input_test test/typev_term_input_test.c)
    target_include_directories(typev_term_input_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${TCFFI_DIR})
    add_executable(typev_signal_console_test test/typev_signal_console_test.c)
    target_include_directories(typev_signal_console_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${TCFFI_DIR})
endif()

# FFI_CALL_D register-direct integration tests
add_executable(typev_ffi_direct_test test/tv_ffi_direct_test.c)
target_link_libraries(typev_ffi_direct_test PRIVATE typev_lib)

# TVFFI_SIG_FLAG_BLOCKING return-value delivery tests
add_executable(typev_ffi_blocking_test test/tv_ffi_blocking_test.c)
target_link_libraries(typev_ffi_blocking_test PRIVATE typev_lib)

add_executable(typev_signal_queue_test test/typev_signal_queue_test.c)
target_include_directories(typev_signal_queue_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${TCFFI_DIR})
if(UNIX)
    target_link_libraries(typev_signal_queue_test PRIVATE pthread)
endif()

# FFI runtime integration tests (descriptor plugin loading + rejection cases)
add_library(tvffi_test_missing SHARED ${TCFFI_TEST_DIR}/ffi_plugins/missing_open_plugin.c)
add_library(tvffi_test_plugin SHARED ${TCFFI_TEST_DIR}/ffi_plugins/plugin.c)
add_library(tvffi_test_invalid SHARED ${TCFFI_TEST_DIR}/ffi_plugins/invalid_plugin.c)
add_library(tvffi_test_struct SHARED ${TCFFI_TEST_DIR}/ffi_plugins/struct_plugin.c)
add_dependencies(typev tvffi_test_struct)

foreach(tvffi_plugin_target IN ITEMS tvffi_test_missing tvffi_test_plugin tvffi_test_invalid tvffi_test_struct)
    target_include_directories(${tvffi_plugin_target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${TCFFI_DIR})
    # Same lib prefix the loader expects; MSVC gives a DLL none by default.
    if(WIN32)
        set_target_properties(${tvffi_plugin_target} PROPERTIES PREFIX "lib")
    endif()
    # Beside the binaries, like the real plugins: an FFI library is resolved relative to the
    # RUNNING EXECUTABLE, so a test plugin left in the source-tree build dir is invisible to a
    # test binary that lives in bin/.
    set_target_properties(${tvffi_plugin_target} PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${tvffi_plugin_target}
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${tvffi_plugin_target}
        ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${tvffi_plugin_target}
    )
endforeach()

add_executable(tvffi_runtime_test ${TCFFI_TEST_DIR}/tvffi_runtime_test.c)
target_link_libraries(tvffi_runtime_test PRIVATE typev_lib)
add_dependencies(tvffi_runtime_test tvffi_test_plugin tvffi_test_missing tvffi_test_invalid stdjson)

# Installation
install(TARGETS typev_lib
    EXPORT typev-targets
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
    RUNTIME DESTINATION bin
    INCLUDES DESTINATION include
)

install(TARGETS typev RUNTIME DESTINATION bin)
install(FILES
    typev.h
    tvbc.h
    tvloader.h
    tvgc.h
    tvapi.h
    DESTINATION include
)

install(FILES
    ${TCFFI_DIR}/tvffi.h
    ${TCFFI_DIR}/tvffi_desc.h
    ${TCFFI_DIR}/tvffi_plugin.h
    DESTINATION include/tcffi
)

# Channel-arena benchmark tools. benchmarks/ is not in the public repo, so they
# are built only when its sources are present.
set(TV_CHANNEL_ARENA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../benchmarks/channel-arena")
if(EXISTS "${TV_CHANNEL_ARENA_DIR}/stages.c")
    # Sender-side message arena experiment: isolated phase timings and ownership checks.
    add_executable(typev_message_stages ${TV_CHANNEL_ARENA_DIR}/stages.c)
    target_include_directories(typev_message_stages PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(typev_message_stages PRIVATE typev_lib)

    add_executable(typev_channel_costs ${TV_CHANNEL_ARENA_DIR}/costs.c)
    target_include_directories(typev_channel_costs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(typev_channel_costs PRIVATE typev_lib)

    # Isolated phase probe for channel-local arena reuse; no runtime timing hooks.
    add_executable(typev_channel_optimization ${TV_CHANNEL_ARENA_DIR}/optimization_phases.c)
    target_include_directories(typev_channel_optimization PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(typev_channel_optimization PRIVATE typev_lib)
endif()
