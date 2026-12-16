/* clever-wasm WASI Preview 2 (`wasi:*@0.2`) host interfaces.
 *
 * Pure C, no knowledge of Wasm memories: jit/component_host.c lifts arguments out of the guest with
 * the verified Canonical ABI (src/component_model.clvr) and calls a function here with the argument
 * values as a byte stream; the function appends its result value to another stream. The stream
 * format is documented at the top of src/component_model.clvr.
 *
 *   - Types: WASI_P2_WIT is the WIT text of every interface this host provides. The component host
 *     parses it once and checks each component import against it structurally, so a component whose
 *     import types differ is a link error, never a misread value.
 *   - Resources: guests only ever hold handles; the representation behind a handle is an index into
 *     the object table here. Streams, pollables and errors own what they need (duplicated file
 *     descriptors), so dropping a parent never leaves a dangling child.
 *   - Filesystem: the same capability sandbox as jit/wasi_p1.c. Guest paths are resolved component
 *     by component from a preopened directory with openat(O_NOFOLLOW); `..` above the preopen,
 *     absolute paths and absolute symlink targets are refused with `not-permitted`.
 *   - Sockets: the interfaces link, but every socket creation and lookup is refused.
 */
#ifndef CLEVER_WASM_WASI_P2_H
#define CLEVER_WASM_WASI_P2_H

#include <stddef.h>
#include <stdint.h>

#include "wasi_p1.h" /* WasiP1Config, WASI_P1_EXIT_RC */

#ifdef __cplusplus
extern "C" {
#endif

/* Host-call status of a trap raised by a host function (reason: wasi_p2_trap_reason). */
#define WASI_P2_TRAP_RC 0x50324552u

typedef struct WasiP2 WasiP2;

/* Growable output stream. `oom` is sticky. */
typedef struct CwBuf {
    uint8_t *p;
    size_t len, cap;
    int oom;
} CwBuf;

/* Makes room for n more bytes and returns where they go, or NULL (oom set). Does not change len. */
uint8_t *cw_buf_room(CwBuf *b, size_t n);
void cw_buf_put(CwBuf *b, const void *p, size_t n);
void cw_buf_free(CwBuf *b);

/* Input stream; reading past the end sets `bad` and yields zeroes. */
typedef struct CwReader {
    const uint8_t *p, *end;
    int bad;
} CwReader;

typedef uint32_t (*WasiP2Fn)(WasiP2 *w, CwReader *in, CwBuf *out);

/* WIT text of the provided interfaces, dependencies first. */
extern const char *const WASI_P2_WIT;

WasiP2 *wasi_p2_new(const WasiP1Config *cfg, char *err, size_t err_len);
void wasi_p2_free(WasiP2 *w);

/* Implementation of `name` ("now", "[method]pollable.block", ...) in `iface` ("wasi:io/poll").
 * Every function of WASI_P2_WIT has one. Returns NULL for anything else. */
WasiP2Fn wasi_p2_find(const char *iface, size_t iface_len, const char *name, size_t name_len);

/* Runs a host function. Returns 0, WASI_P2_TRAP_RC, or WASI_P1_EXIT_RC after wasi:cli/exit. */
uint32_t wasi_p2_call(WasiP2 *w, WasiP2Fn fn, const uint8_t *in, size_t in_len, CwBuf *out);

/* The last owned handle to the object `rep` was dropped. */
void wasi_p2_drop(WasiP2 *w, uint32_t rep);

int wasi_p2_exited(const WasiP2 *w, uint32_t *code);
const char *wasi_p2_trap_reason(const WasiP2 *w);
uint64_t wasi_p2_calls(const WasiP2 *w);
/* Objects alive (streams, descriptors, pollables, ...); 0 after a guest dropped everything. */
uint32_t wasi_p2_live(const WasiP2 *w);

#ifdef __cplusplus
}
#endif
#endif
