/* clever-wasm Component Model host: links and runs WebAssembly components on the verified JIT.
 *
 * The component binary is decoded, validated and turned into flat records by verified CleverLang
 * (src/component_model.clvr, no trap site); this file never parses the component encoding. It
 *
 *   1. elaborates the records: instantiates nested components, resolves aliases, gives every
 *      resource type an identity and checks every import against what it is given (component
 *      function types structurally, core imports by exact signature / limits);
 *   2. links core instances. The engine runs self-contained core modules, while components wire
 *      memories, tables and globals between core instances (wit-component's shim and adapter
 *      modules do). Core instances that share such state are therefore merged into one module, with
 *      their segments and start functions run in instantiation order by synthesized functions;
 *      instances with separate memories stay separate modules;
 *   3. runs instantiation, then the export: `wasi:cli/run` or the function named by `invoke`.
 *
 * Every value that crosses a component boundary goes through the verified Canonical ABI: lifted
 * (bounds, alignment, encodings, discriminants, handles checked) to a host value stream, then
 * lowered into the destination with its own cabi_realloc. Component instances never see each
 * other's memory or handles.
 *
 * Not supported, always reported as a link error: component values, async / stream / future types
 * (WASI 0.3), 64-bit or shared memories, and canonical options naming two memories of one group.
 */
#ifndef CLEVER_WASM_COMPONENT_HOST_H
#define CLEVER_WASM_COMPONENT_HOST_H

#include <stddef.h>
#include <stdint.h>

#include "wasi_p1.h" /* WasiP1Config */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CwComponentConfig {
    WasiP1Config wasi;        /* argv, environment, preopens, stdio (mem / mem_ud are unused) */
    int use_jit;              /* 0: verified interpreter only */
    int stats;
    uint64_t mem_bytes;       /* linear memory cap per core module */
    const char *invoke;       /* export to call ("f" or "ns:pkg/iface#f"), or NULL for wasi:cli/run */
    int ninvoke_args;
    const char *const *invoke_args; /* WAVE text, one per parameter */
} CwComponentConfig;

/* The status cw_jit_compile returns for a module with features the JIT leaves to the verified
 * interpreter by design. Not an error: the instance simply has no native image. */
#define CW_JIT_DECLINED 24u

/* Message for an engine trap or error code, worded like other runtimes' messages. */
const char *cw_trap_name(uint32_t rc);

/* 1 when the bytes start with a component header, 0 otherwise (e.g. a core module). */
int cw_component_detect(const uint8_t *bytes, size_t len);

/* Links and runs a component. Returns the process exit status: the guest's exit code, 0 / 1 for
 * run's ok / err, 134 on a trap, 1 (with a message on stderr) when it cannot be loaded. */
int cw_component_run(const CwComponentConfig *cfg, const uint8_t *bytes, size_t len);

#ifdef __cplusplus
}
#endif
#endif
