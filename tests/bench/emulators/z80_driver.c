/* superzazu/z80 on ZEXDOC, for a fixed number of instructions. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "z80.h"
#include "zexdoc.h"
static uint8_t mem[65536];
static uint8_t rb(void *u, uint16_t a) { return mem[a]; }
static void wb(void *u, uint16_t a, uint8_t v) { mem[a] = v; }
static uint8_t in(z80 *z, uint8_t p) { return 0xFF; }
static void out(z80 *z, uint8_t p, uint8_t v) {}
#ifndef STEPS
#define STEPS 60000000
#endif
int main(void) {
    static z80 z;
    z80_init(&z);
    z.read_byte = rb; z.write_byte = wb; z.port_in = in; z.port_out = out;
    memcpy(mem + 0x100, zexdoc, sizeof zexdoc);
    z.pc = 0x100;
    mem[5] = 0xDB; mem[6] = 0; mem[7] = 0xC9; /* BDOS: in a,(0); ret */
    for (uint32_t i = 0; i < STEPS; i++) z80_step(&z);
    uint32_t h = 1;
    for (int i = 0; i < 65536; i++) h = h * 31 + mem[i];
    printf("z80 mem=%08x pc=%04x sp=%04x cycles=%lu\n", h, z.pc, z.sp, z.cyc);
    return 0;
}
