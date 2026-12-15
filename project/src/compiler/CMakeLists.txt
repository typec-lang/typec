# The compiler half: lexer, parser, checker, IR, optimizer, TVBC emitter.
#
# Strict ISO C11 (C_EXTENSIONS OFF) so the compiler stays portable. The VM half
# needs GNU extensions and sets its own policy.

file(GLOB TYPEC_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.c")

# Builtin prototype surfaces: real .tc files under builtins/, embedded into the
# binary as hex arrays so the single-binary goal holds. Edit the .tc files to
# add or remove builtins; the checker resolves members from them.
file(GLOB TYPEC_BUILTIN_TCS CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/builtins/*.tc")
set(TYPEC_BUILTINS_GEN "${CMAKE_BINARY_DIR}/gen/tc_builtins_gen.h")
add_custom_command(OUTPUT "${TYPEC_BUILTINS_GEN}"
    COMMAND ${CMAKE_COMMAND} "-DINPUTS=${TYPEC_BUILTIN_TCS}" "-DOUTPUT=${TYPEC_BUILTINS_GEN}"
            -P "${CMAKE_SOURCE_DIR}/cmake/embed_builtins.cmake"
    DEPENDS ${TYPEC_BUILTIN_TCS} "${CMAKE_SOURCE_DIR}/cmake/embed_builtins.cmake"
    COMMENT "Embedding builtins/*.tc"
    VERBATIM)

add_library(typec_lib STATIC ${TYPEC_SOURCES} "${TYPEC_BUILTINS_GEN}")

set_target_properties(typec_lib PROPERTIES C_EXTENSIONS OFF)

# Strict C11 makes glibc hide the POSIX clock declarations tv_thread.h needs.
target_compile_definitions(typec_lib PRIVATE $<$<PLATFORM_ID:Linux>:_POSIX_C_SOURCE=200809L>)

target_include_directories(typec_lib
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_BINARY_DIR}/gen")

if(MSVC)
    # /W4 is the nearest equivalent. C4100 is unreferenced formal parameter,
    # which is what -Wno-unused-parameter turns off.
    target_compile_options(typec_lib PRIVATE /W4 /wd4100)
else()
    target_compile_options(typec_lib PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

# Parallel parse / check / lowering (see tc_pool).
# typev_lib: the compiler builds the VM-ready tv_loaded_program directly (tc_tvbc_build_program
# uses tv_derive_*, the VM allocator, and the FFI resolver).
target_link_libraries(typec_lib PUBLIC Threads::Threads typev_lib)
