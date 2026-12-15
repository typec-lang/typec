
#ifndef TV_KILL_H
#define TV_KILL_H

#include <stdint.h>

struct tv_process;
struct tv_runtime;


void tv_proc_kill(struct tv_process* target, uint8_t exit_status,
                   struct tv_runtime* rt);

#endif
