#ifndef UNKERNEL_ARM64_SFI_H
#define UNKERNEL_ARM64_SFI_H
/* Direct ARM64 -> ARM64 execution of guest user code for the cleverWASM Linux runner.
 * Pure software fault isolation on Apple Silicon: no hypervisor, no second address space.
 * See docs/ARM64_DIRECT_SFI.md. */
#include "unkernel_kwemu_jit.h"

/* Code memory one vCPU's engine takes from the end of the instance's MAP_JIT arena. */
#define SFI_CODE_BYTES (64u << 20)

typedef struct Sfi Sfi;
/* `code` is SFI_CODE_BYTES of writable MAP_JIT memory that belongs to this vCPU alone. */
Sfi *sfi_create(CwJit *jit, KwSlots slots, uint8_t *code);
/* The three imports through which kwemu asks its host for a JIT. */
uint32_t sfi_host_caps(const Sfi *s);
int sfi_host_compile(Sfi *s, uint64_t ptr, uint64_t len, uint32_t slot);
void sfi_host_free(Sfi *s, uint32_t slot);
void sfi_destroy(Sfi *s, int report);
#endif
