
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../tvbc.h"

static void w8(FILE* f, uint8_t v)  { fwrite(&v, 1, 1, f); }
static void w16(FILE* f, uint16_t v) {
    uint8_t buf[2] = { v & 0xFF, (v >> 8) & 0xFF };
    fwrite(buf, 1, 2, f);
}
static void w32(FILE* f, uint32_t v) {
    uint8_t buf[4] = { v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF, (v >> 24) & 0xFF };
    fwrite(buf, 1, 4, f);
}

int main(int argc, char** argv) {
    const char* path = "hello.tvbc";
    if (argc > 1) path = argv[1];

    FILE* f = fopen(path, "wb");
    if (!f) { perror("fopen"); return 1; }

    w32(f, 0x54564243);
    w16(f, 2);
    w16(f, 0);
    w16(f, 0);
    w16(f, 0);
    w16(f, 0);
    w16(f, 0);
    w16(f, 1);
    w16(f, 0);
    w16(f, 0);


    uint32_t code[] = {
        make_ad(MOV_RI, 0, (uint16_t)42),
        make_abc(EXIT, 1, 0, 0),
    };
    uint16_t code_size = sizeof(code) / sizeof(code[0]);

    w16(f, 0xFFFF);
    w16(f, 0);
    w32(f, code_size);
    w8(f, 0);
    w8(f, 0);
    w8(f, 0);
    w8(f, 0);
    w16(f, 0);

    for (int i = 0; i < code_size; i++) {
        w32(f, code[i]);
    }

    fclose(f);
    printf("Wrote %s\n", path);
    return 0;
}
