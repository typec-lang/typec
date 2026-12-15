# extract_globals.cmake — Extract GLOB_* enum from DynASM generated header
# Usage: cmake -DINPUT=vm_<arch>_gen.h -DOUTPUT=vm_<arch>_globals.h -P extract_globals.cmake
# Arch-agnostic: derives header guard from output filename.

file(READ "${INPUT}" content)

# Extract the enum block after .globals GLOB_
string(REGEX MATCH "enum \\{[^}]*GLOB_[^}]*\\}" enum_block "${content}")

if(NOT enum_block)
    message(FATAL_ERROR "Could not find GLOB_ enum in ${INPUT}")
endif()

# Derive header guard from output filename (e.g. vm_arm64_globals.h → VM_ARM64_GLOBALS_H)
get_filename_component(guard_base "${OUTPUT}" NAME_WE)
string(TOUPPER "${guard_base}" GUARD_NAME)
set(guard "${GUARD_NAME}_H")

# Build output
set(out "/* Auto-extracted GLOB_* enum from ${INPUT} — DO NOT EDIT */\n")
string(APPEND out "#ifndef ${guard}\n")
string(APPEND out "#define ${guard}\n\n")
string(APPEND out "${enum_block}")
string(APPEND out ";\n\n")
string(APPEND out "#endif /* ${guard} */\n")

file(WRITE "${OUTPUT}" "${out}")
