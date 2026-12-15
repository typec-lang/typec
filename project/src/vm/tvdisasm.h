#ifndef TV_DISASM_H
#define TV_DISASM_H

#include "tvloader.h"

void tv_disasm_program(tv_loaded_program* prog);

void tv_disasm_function(tv_loaded_program* prog, uint16_t func_idx);

void tv_disasm_function_ex(tv_loaded_program* prog, uint16_t func_idx, int show_const);

void tv_disasm_header(tv_loaded_program* prog);

void tv_disasm_strings(tv_loaded_program* prog);

void tv_disasm_globals(tv_loaded_program* prog);

void tv_disasm_structs(tv_loaded_program* prog);

void tv_disasm_classes(tv_loaded_program* prog);

void tv_disasm_list_functions(tv_loaded_program* prog);

int tv_disasm_function_by_name(tv_loaded_program* prog, const char* name, int show_const);

extern int tv_disasm_show_gcmaps;

#endif
