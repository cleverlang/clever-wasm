/* clever-wasm WASI Preview 1 (`wasi_snapshot_preview1`) host.
 *
 * A pure C host-import provider: it never touches the verified CleverLang runtime directly.
 * It plugs into either JIT host (jit/arm64_jit.h on Apple Silicon macOS, jit/x86_64_jit.h on
 * Linux x86_64) and the verified interpreter fallback through the shared `CwHostFn` callback
 * (`cw_jit_set_host_fn(j, wasi_p1_host_call, wasi)`), so native code and the interpreter see
 * byte-for-byte the same host.
 *
 *   - Linking: wasi_p1_link() parses the module's import + type sections, maps every function
 *     import ordinal to a WASI function and checks its exact Wasm signature. Unknown
 *     `wasi_snapshot_preview1` names link to a stub returning ENOSYS; any import from another
 *     module (or a non-function import) is a link error, never a silent zero.
 *   - Memory: every guest pointer is checked against the *current* accessible linear memory
 *     (re-read through the accessor on every call, because memory.grow moves the limit) in
 *     64-bit arithmetic; any out-of-bounds (or 32-bit-wrapping) range returns WASI_EFAULT.
 *   - Filesystem: capability sandboxed. Guest paths are resolved component by component from a
 *     preopened directory with openat(O_NOFOLLOW); `..` may never climb above the preopen,
 *     absolute paths and absolute symlink targets are refused (ENOTCAPABLE / EPERM), relative
 *     symlinks are expanded manually inside the sandbox with a 40-hop limit.
 *   - proc_exit: records the exit code and returns WASI_P1_EXIT_RC as the host-call status,
 *     which unwinds the JIT (trap exit) or the interpreter exactly like a trap, without
 *     longjmp and without terminating the host process.
 */
#ifndef CLEVER_WASM_WASI_P1_H
#define CLEVER_WASM_WASI_P1_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Host-call status that signals a clean proc_exit (outside every interpreter / JIT code range:
 * traps are 1..11, API errors 20..26, validation errors 100..147). */
#define WASI_P1_EXIT_RC 0x45584954u /* 'EXIT' */
/* Host-call status for a malformed host call (arity mismatch the linker should have caught). */
#define WASI_P1_BAD_CALL_RC 0x57415349u /* 'WASI' */

/* Returns the base of linear memory and its currently accessible size in bytes. */
typedef uint8_t *(*WasiMemFn)(void *ud, uint64_t *size);

typedef struct WasiP1 WasiP1;

typedef struct WasiP1Config {
    int argc;
    const char *const *argv;    /* argv[0] is the program name seen by the guest */
    int envc;
    const char *const *envp;    /* "KEY=VALUE" */
    int npreopens;
    const char *const *preopen_host;  /* host directory to expose */
    const char *const *preopen_guest; /* guest-visible name (e.g. "." or "/data") */
    int stdin_fd, stdout_fd, stderr_fd; /* host fds backing guest 0/1/2 */
    WasiMemFn mem;
    void *mem_ud;
} WasiP1Config;

/* Creates a host. Returns NULL and writes a message to err on failure (e.g. a --dir that does not
 * exist or is not a directory). */
WasiP1 *wasi_p1_new(const WasiP1Config *cfg, char *err, size_t err_len);
void wasi_p1_free(WasiP1 *w);

/* Parses the import section of `wasm` and binds every function import. Returns 0 on success, or
 * -1 with a message in err (unknown module, signature mismatch, unsupported import kind). */
int wasi_p1_link(WasiP1 *w, const uint8_t *wasm, size_t len, char *err, size_t err_len);

/* The CwHostFn-compatible dispatcher (pass `w` as the user data). */
uint32_t wasi_p1_host_call(void *ud, uint32_t func_idx, const uint64_t *args, uint32_t nargs,
                           uint64_t *results, uint32_t nresults);

/* After a call returned WASI_P1_EXIT_RC: 1 and the guest's exit code. */
int wasi_p1_exited(const WasiP1 *w, uint32_t *code);
/* Number of host calls served (statistics). */
uint64_t wasi_p1_calls(const WasiP1 *w);

/* Module inspection helpers for the CLI (bounded, never trust the module).
 * Writes the signature of function `func` (imports included) as e.g. "iI>f" into buf
 * (i=i32, I=i64, f=f32, F=f64, v=v128, r=ref). Returns 0 on success. */
int wasi_p1_func_sig(const uint8_t *wasm, size_t len, uint32_t func, char *buf, size_t buf_len);
/* Number of imported functions, or -1 on a malformed import section. */
int wasi_p1_num_func_imports(const uint8_t *wasm, size_t len);

#ifdef __cplusplus
}
#endif
#endif
