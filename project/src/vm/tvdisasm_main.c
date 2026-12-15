
#include "tvdisasm.h"
#include "tvloader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_usage(const char* prog_name) {
    fprintf(stderr,
        "Usage: %s <file.tvbc> [OPTIONS]\n"
        "\n"
        "No options          Full disassembly\n"
        "\n"
        "Section selectors (combinable):\n"
        "  --header          Show file header (version, counts, entry point)\n"
        "  --strings         Show string pool\n"
        "  --globals         Show global variables\n"
        "  --structs         Show struct shapes\n"
        "  --classes         Show class shapes\n"
        "\n"
        "Function selectors:\n"
        "  --list-functions  List all functions (index, name, params, returns, code size)\n"
        "  --func <ID|NAME>  Disassemble a specific function by index or name\n"
        "                    (numeric = index, otherwise = name substring match)\n"
        "\n"
        "Modifiers:\n"
        "  --no-const        Omit the constant pool when disassembling functions\n"
        "  --gcmaps          Show GC map bitmaps at safepoint instructions\n"
        "\n"
        "Meta:\n"
        "  --help            Print this usage message\n",
        prog_name);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }

    const char* path = argv[1];

    int show_header = 0;
    int show_strings = 0;
    int show_globals = 0;
    int show_structs = 0;
    int show_classes = 0;
    int list_functions = 0;
    int no_const = 0;
    const char* func_selector = NULL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--header") == 0) {
            show_header = 1;
        } else if (strcmp(argv[i], "--strings") == 0) {
            show_strings = 1;
        } else if (strcmp(argv[i], "--globals") == 0) {
            show_globals = 1;
        } else if (strcmp(argv[i], "--structs") == 0) {
            show_structs = 1;
        } else if (strcmp(argv[i], "--classes") == 0) {
            show_classes = 1;
        } else if (strcmp(argv[i], "--list-functions") == 0) {
            list_functions = 1;
        } else if (strcmp(argv[i], "--no-const") == 0) {
            no_const = 1;
        } else if (strcmp(argv[i], "--gcmaps") == 0) {
            tv_disasm_show_gcmaps = 1;
        } else if (strcmp(argv[i], "--func") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --func requires an argument (function index or name)\n");
                return 1;
            }
            func_selector = argv[++i];
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    tv_loaded_program* prog = tv_load_file(path);
    if (!prog) {
        fprintf(stderr, "tvdisasm: failed to load '%s'\n", path);
        return 1;
    }

    int any_flag = show_header | show_strings | show_globals | show_structs |
                   show_classes | list_functions | (func_selector != NULL);

    int ret = 0;

    if (!any_flag) {
        tv_disasm_program(prog);
    } else {
        if (show_header)  tv_disasm_header(prog);
        if (show_strings) tv_disasm_strings(prog);
        if (show_globals) tv_disasm_globals(prog);
        if (show_structs) tv_disasm_structs(prog);
        if (show_classes) tv_disasm_classes(prog);

        if (list_functions) tv_disasm_list_functions(prog);

        if (func_selector) {
            int show_const = !no_const;

            char* endptr;
            unsigned long idx = strtoul(func_selector, &endptr, 10);
            if (*endptr == '\0' && endptr != func_selector) {
                if (idx >= prog->num_functions) {
                    fprintf(stderr, "Function index %lu out of range (0..%u)\n",
                            idx, prog->num_functions - 1);
                    ret = 1;
                } else {
                    tv_disasm_function_ex(prog, (uint16_t)idx, show_const);
                }
            } else {
                ret = tv_disasm_function_by_name(prog, func_selector, show_const);
            }
        }
    }

    tv_program_free(prog);
    return ret;
}
