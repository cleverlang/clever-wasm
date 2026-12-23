/* TinyEMU's RISC-V CPU core (riscv_cpu.c) on the RV64 guest, without its devices. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "cutils.h"
#include "iomem.h"
#include "riscv_cpu.h"
#include "guest64.h"
static uint32_t port, halted;
static uint32_t dev_read(void *o, uint32_t off, int size) { return 0; }
static void port_write(void *o, uint32_t off, uint32_t v, int size) { if (!off) port = v; }
static void halt_write(void *o, uint32_t off, uint32_t v, int size) { halted = 1; }
/* The reset ROM at 0x1000 jumps to RAM: lui t0, 0x80000 (zero-extended); jr t0 */
static const uint32_t rom[] = {0x800002b7, 0x02029293, 0x0202d293, 0x00028067};
int main(void) {
    PhysMemoryMap *map = phys_mem_map_init();
    cpu_register_ram(map, 0x80000000u, 4 << 20, 0);
    cpu_register_ram(map, 0, 0x10000, 0);
    cpu_register_device(map, 0x10000000, 0x1000, NULL, port_write ? dev_read : NULL, port_write, DEVIO_SIZE32);
    cpu_register_device(map, 0x11100000, 0x1000, NULL, dev_read, halt_write, DEVIO_SIZE32);
    memcpy(phys_mem_get_ram_ptr(map, 0x80000000u, TRUE), guest64, sizeof guest64);
    memcpy(phys_mem_get_ram_ptr(map, 0x1000, TRUE), rom, sizeof rom);
    RISCVCPUState *s = riscv_cpu_init(map, 64);
    while (!halted && riscv_cpu_get_cycles(s) < 4000000000u) riscv_cpu_interp(s, 500000);
    printf("tinyemu halted=%u port=%08x cycles=%" PRIu64 "\n", halted, port, riscv_cpu_get_cycles(s));
    return !halted;
}
