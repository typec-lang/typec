
#ifndef TYPE_V_ENV_H
#define TYPE_V_ENV_H


#include "../platform/platform.h"
#include "../dynlib/dynlib.h"
#include <stdint.h>

typedef struct {
    char* file;
    char* func_name;
    uint64_t line;
    uint64_t column;
}TypeV_SourcePoint;

typedef struct  {
    const char* cwd;
    const char* exe_dir;
    const char* os;
    const char* arch;
    const char* dynlib_ext;
    const char** lib_paths;
    uint32_t    num_lib_paths;
    uint32_t    cap_lib_paths;
}TypeV_ENV;


void typev_env_init(void);
void typev_env_add_lib_path(const char* path);
TypeV_ENV get_env();





#endif
