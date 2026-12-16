/* CleverBox's hardware mode: an ARM64 Linux machine on Apple's Hypervisor.framework.
 *
 * `out/cleverbox_hv --exec-mode hv` boots a real arm64 Linux kernel in a VM whose CPUs are the
 * host's own cores (EL1 and EL0 run natively, stage-2 page tables in hardware) and gives it the
 * devices of CleverBox's host: the Omarchy disk image, the user-mode network of
 * jit/unkernel_net.c and the 9P2000.L file server of jit/unkernel_host.c, both on virtio-mmio.
 * `--exec-mode wasm` runs unkernel.wasm on the cleverWASM JIT instead, as out/unkernel_host
 * does. See docs/CLEVERBOX_HYPERVISOR.md.
 *
 * The machine's physical address map, which the device tree it is given describes:
 *
 *   0x0800_0000  GICv3 distributor            (Hypervisor.framework's own GIC, hv_gic_create)
 *   0x0900_0000  SBSA UART, SPI 1             (the console: ttyAMA0)
 *   0x0901_0000  CleverBox device page        (+0: power off with a status, +4: guest ready)
 *   0x0a00_0000  virtio-mmio, 0x200 apart, SPI 16 onwards
 *   0x1000_0000  GICv3 redistributors         (one 128 KiB frame per vCPU)
 *   0x4000_0000  RAM
 */
#ifndef CW_UNKERNEL_HV_H
#define CW_UNKERNEL_HV_H
#include <stdint.h>

#define HV_GICD_BASE 0x08000000ull
#define HV_UART_BASE 0x09000000ull
#define HV_DEV_BASE 0x09010000ull
#define HV_VIRTIO_BASE 0x0a000000ull
#define HV_VIRTIO_STRIDE 0x200ull
#define HV_GICR_BASE 0x10000000ull
#define HV_RAM_BASE 0x40000000ull

#define HV_UART_SPI 1u
#define HV_VIRTIO_SPI 16u
#define HV_MAX_CPUS 64u
#define HV_MAX_DEVICES 32u

/* The entry point of `out/cleverbox_hv`: chooses the execution mode, then runs the machine. */
int cw_hv_main(int argc, char **argv);
#endif
