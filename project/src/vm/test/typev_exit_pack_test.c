#include "tv_process.h"
#include <stdio.h>

static int check(uint64_t pid, uint8_t code, int crashed) {
    uint64_t v = TV_EXIT_PACK(pid, code, crashed);
    if ((v & (TV_PUBLIC_PID_LIMIT - 1)) != pid) return 1;
    if (((v >> 55) & 0xFF) != code) return 1;
    if ((int)(v >> 63) != crashed) return 1;
    return 0;
}

int main(void) {
    uint64_t top = TV_PUBLIC_PID_LIMIT - 1;
    int bad = check(0, 0, 0) + check(top, 255, 1) + check(top, 0, 0) + check(0, 255, 1) + check(1, 44, 1);
    printf("=== exit pack: %d failed ===\n", bad);
    return bad != 0;
}
