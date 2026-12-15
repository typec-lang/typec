# 3.21 is a floor, not a preference: below it policy CMP0091 is OLD, which makes
# CMAKE_MSVC_RUNTIME_LIBRARY a no-op and forces the CRT choice into the flags
# variables this file overwrites wholesale. See the MSVC runtime note below.
cmake_minimum_required(VERSION 3.21)
project(typec VERSION 0.1.0 LANGUAGES C)

# Type-C: the compiler and the VM in one tree.
#
#   src/compiler/  tc_*  — lexer, parser, checker, IR, TVBC emitter
#   src/vm/        tv_*  — the typev runtime (GC, scheduler, channels, asm interpreter)
#   src/cli/             — the `typec` driver: compile, then run in-process
#
# Targets: `typec` (both halves) and `typev` (VM only, runs a .tvbc).

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Every binary lands in build/bin, and the FFI plugins land in build/bin/<name>/.
# That is not cosmetic: plugins are resolved relative to the RUNNING EXECUTABLE, so
# `typec` only finds them by living where `typev` lives.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# The Linux readiness arm: sockets on epoll, file work on the IO pool. Off by
# default, so Linux keeps io_uring. Defined for the WHOLE tree rather than one
# target: tv_io_platform.h decides the layout of tv_io_backend and whether the
# FFI is completion-based, and the dlopen'd plugins link no library to inherit
# it from — a plugin built without it parks on a completion that never comes.
option(TV_IO_EPOLL "Linux: use epoll for sockets instead of io_uring" OFF)
if(TV_IO_EPOLL AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_compile_definitions(TV_IO_USE_EPOLL=1)
    message(STATUS "io backend: epoll (sockets) + io pool (files)")
endif()

# Target microarchitecture. "native" for local builds; override with
# -DTV_MARCH=x86-64-v3 for a portable distributable binary.
set(TV_MARCH "native" CACHE STRING "target microarchitecture passed to -march=")

# cl.exe shares none of these spellings. Left unguarded it ignores every token but
# -DNDEBUG with a warning and compiles Release at /Od — a build that passes, and
# benchmarks catastrophically, with nothing reporting it.
if(MSVC)
    # /MD, not /MT: under /MT every DLL carries its own CRT and therefore its own
    # errno, and the VM reads errno to encode FFI results that the plugins set.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

    set(CMAKE_C_FLAGS_RELEASE "/O2 /DNDEBUG")
    set(CMAKE_C_FLAGS_RELWITHDEBINFO "/O2 /DNDEBUG /Zi")

    # /experimental:c11atomics is not optional: without it <stdatomic.h> refuses
    # to compile at all, and /std:clatest does not imply it. Still flagged
    # experimental as of 19.51, but it carries this tree's atomics unmodified.
    # /Zc:preprocessor is needed by the dispatch macros, which open a switch in
    # one macro and close it thousands of lines later.
    add_compile_options(/experimental:c11atomics /Zc:preprocessor /utf-8)

    # windows.h without this pulls in rpc.h, and rpcndr.h there does
    # `#define small char` — which turns any variable named `small` into a
    # syntax error hundreds of files away. tc_sync.h includes windows.h and is
    # included by tc_arena.h, so that reached the compiler unit tests. NOMINMAX
    # removes the same trap for min and max. Set for the whole tree rather than
    # per file so a new windows.h include cannot reintroduce it.
    add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX)
else()
    set(CMAKE_C_FLAGS_RELEASE "-O3 -DNDEBUG -march=${TV_MARCH} -funroll-loops -finline-functions")
    set(CMAKE_C_FLAGS_RELWITHDEBINFO "-O3 -DNDEBUG -march=${TV_MARCH} -funroll-loops -finline-functions -g")

    # Release artifacts carry no DWARF (RELEASE has no -g) and no symbol table.
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} -s")
    set(CMAKE_SHARED_LINKER_FLAGS_RELEASE "${CMAKE_SHARED_LINKER_FLAGS_RELEASE} -s")
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# Sanitizers. One switch each, applied to the WHOLE tree — compiler, VM, vendored
# allocator, every test binary.
#
#   cmake -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DADDR_SAN=ON
#   cmake -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTHRD_SAN=ON
option(ADDR_SAN "Build with AddressSanitizer (+ UBSan on GCC/Clang; ASan only on MSVC)" OFF)
option(THRD_SAN "Build with ThreadSanitizer: data races" OFF)

# The two sanitizer runtimes cannot be linked into one binary. One build tree each.
if(ADDR_SAN AND THRD_SAN)
    message(FATAL_ERROR "ADDR_SAN and THRD_SAN cannot be combined: the two sanitizer "
                        "runtimes do not coexist in one binary. Configure a separate "
                        "build directory for each.")
endif()

# There is no ThreadSanitizer for MSVC at all; refuse rather than hand back a build
# that only looks instrumented.
if(THRD_SAN AND MSVC)
    message(FATAL_ERROR
        "THRD_SAN is GCC/Clang-only; there is no ThreadSanitizer for MSVC at all. "
        "Run the race lane on macOS or Linux.")
endif()

if(ADDR_SAN OR THRD_SAN)
    # The build types above define NDEBUG, which deletes every assert — including the
    # ones in tv_scheduler.c that a sanitizer tree is built to bring back. -U wins
    # because directory options are placed after the build-type flags.
    if(MSVC)
        add_compile_options(/UNDEBUG /Zi)
    else()
        add_compile_options(-UNDEBUG -fno-omit-frame-pointer -g)
    endif()
endif()

# Keeps the asserts an optimised build deletes, without a sanitizer.
option(TV_ASSERTS "Keep assert() in optimised builds" OFF)

if(TV_ASSERTS AND NOT (ADDR_SAN OR THRD_SAN))
    if(MSVC)
        add_compile_options(/UNDEBUG)
    else()
        add_compile_options(-UNDEBUG)
    endif()
endif()

if(ADDR_SAN AND MSVC)
    # ASan only: MSVC has no UBSan. ASan refuses incremental linking.
    add_compile_options(/fsanitize=address)
    add_link_options(/INCREMENTAL:NO /DEBUG)
    set(MI_TRACK "ASAN" CACHE STRING "" FORCE)
    # The runtime DLL sits beside cl.exe; copy it so bin/ runs outside a dev shell.
    get_filename_component(_cl_dir "${CMAKE_C_COMPILER}" DIRECTORY)
    file(COPY "${_cl_dir}/clang_rt.asan_dynamic-x86_64.dll"
         DESTINATION "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
elseif(ADDR_SAN)
    add_compile_options(-fsanitize=address,undefined -fsanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
    # mimalloc annotates its own memory rather than being blindly instrumented,
    # so its redzones describe real block boundaries.
    set(MI_TRACK "ASAN" CACHE STRING "" FORCE)
endif()

if(THRD_SAN)
    add_compile_options(-fsanitize=thread)
    add_link_options(-fsanitize=thread)
    set(MI_DEBUG_TSAN ON CACHE BOOL "" FORCE)
endif()

add_subdirectory(src/vm)         # typev_lib + the typev/tvdisasm binaries + VM tests
add_subdirectory(src/compiler)   # typec_lib
add_subdirectory(src/cli)        # the typec driver

# Unit suites over the compiler's pure modules (arena, interner, manifest, ...).
file(GLOB TYPEC_UNIT_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/unit/*.c")
if(TYPEC_UNIT_SOURCES)
    add_executable(typec-unit ${TYPEC_UNIT_SOURCES} src/vm/vendor/subprocess/subprocess.c)
    target_link_libraries(typec-unit PRIVATE typec_lib)
    # Fixtures that need to exist on disk go here: inside the build tree, so they are already
    # ignored by git, and pinned at compile time so they never depend on the working directory.
    target_compile_definitions(typec-unit PRIVATE
        TC_UNIT_SCRATCH="${CMAKE_BINARY_DIR}/unit-scratch"
        TC_SPEC_PATH="${CMAKE_SOURCE_DIR}/../../typec-spec/spec.md"
        TC_APPENDIX_COPY="${CMAKE_SOURCE_DIR}/tests/unit/appendix-a.md")
    set_target_properties(typec-unit PROPERTIES C_EXTENSIONS OFF)
    # Strict C11 hides the POSIX clock from glibc's <time.h>; the VM headers a suite includes use it.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(typec-unit PRIVATE _DEFAULT_SOURCE)
    endif()
    # Same 1 MB PE-header default that overflowed typec.exe: these suites run the
    # real parser and checker on the main thread. Reserve, not commit.
    if(MSVC)
        target_link_options(typec-unit PRIVATE /STACK:8388608)
    endif()
endif()
