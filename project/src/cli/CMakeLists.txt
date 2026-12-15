# The two front ends. Both link the same compiler and VM; they differ in what they expose.
#
#   typec      the product: compile, run, check
#   typec-dev  the workshop: harnesses and compiler-internals dumps
#
# GNU extensions stay ON here: this is the seam, and it includes the VM's headers, which reach
# for syscall() and friends. The compiler library on the other side stays strict ISO C11.
#
# ENABLE_EXPORTS mirrors the typev binary: dlopen'd FFI plugins resolve VM internals out of the
# running executable, so its symbols have to be dynamic.

add_library(typec_cli STATIC cli.c)
target_include_directories(typec_cli PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(typec_cli PUBLIC typec_lib typev_lib)
# Diagnostic probes use isolated child compilers on every platform.
target_sources(typec_cli PRIVATE ../vm/vendor/subprocess/subprocess.c)
target_include_directories(typec_cli PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../vm")
if(MSVC)
    target_compile_options(typec_cli PRIVATE /W4 /wd4100)
else()
    target_compile_options(typec_cli PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

add_executable(typec main.c)
target_link_libraries(typec PRIVATE typec_cli)

# The parser and checker recurse as deep as the program nests, and tc_pool gives
# its worker threads 8 MB for exactly that reason. The MAIN thread's stack comes
# from the PE header instead, which defaults to 1 MB — so on Windows the thread
# that does most of the work had the smallest stack of the three platforms, and
# typec.exe stack-overflowed (0xC00000FD) compiling a corpus program that macOS
# and Linux handle. Reserve, not commit: pages are taken only as used.
if(MSVC)
    target_link_options(typec PRIVATE /STACK:8388608)
endif()
set_target_properties(typec PROPERTIES ENABLE_EXPORTS TRUE)
if(MSVC)
    target_compile_options(typec PRIVATE /W4 /wd4100)
else()
    target_compile_options(typec PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

add_executable(typec-dev ../dev/main.c)
target_link_libraries(typec-dev PRIVATE typec_cli)

add_executable(typec_compile_error_child ../../tests/tools/compile-error-child.c)

# Same reason as typec: this driver runs the same parser and checker.
if(MSVC)
    target_link_options(typec-dev PRIVATE /STACK:8388608)
endif()
set_target_properties(typec-dev PROPERTIES ENABLE_EXPORTS TRUE)
if(MSVC)
    target_compile_options(typec-dev PRIVATE /W4 /wd4100)
else()
    target_compile_options(typec-dev PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()
