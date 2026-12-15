# Embeds builtins/*.tc into a generated C header (hex arrays — no quoting hazards).
# Invoked by add_custom_command; INPUTS is a ;-list of .tc paths, OUTPUT the header.
set(_gen "/* Generated from the builtins dir by cmake/embed_builtins.cmake - do not edit. */\n")
foreach(f IN LISTS INPUTS)
    get_filename_component(n "${f}" NAME_WE)
    file(READ "${f}" hex HEX)
    string(REGEX REPLACE "(..)" "0x\\1," bytes "${hex}")
    string(APPEND _gen "static const char tc_builtin_${n}_src[] = {${bytes}0x00};\n")
endforeach()
file(WRITE "${OUTPUT}" "${_gen}")
