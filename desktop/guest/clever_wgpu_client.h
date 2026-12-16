/* WebGPU client for Linux guests (and any POSIX system): the functions of wgpu.h over the stream of
 * desktop/wgpu_linux_bridge.h. Plain C, no dependencies beyond libc, no threads.
 *
 *     wgpu_connect("ring:/mnt/gpu/ring");      or unix:/path, vsock:PORT, NULL for $CLEVER_WGPU
 *     uint32_t dev = wgpu_device();
 *     ...                                      as in a Wasm guest
 *     wgpu_disconnect();
 *
 * Differences from the Wasm imports:
 *   - A call that makes a resource always returns a handle, and calls that only return a status
 *     return 0: they are queued and sent at the next submit, present or question. Errors show up in
 *     wgpu_last_error(), the first one wins.
 *   - wgpu_map_guest_buffer needs memory from wgpu_shared_alloc(), which only a Unix socket has.
 *   - One connection per process, used by one thread.
 */
#ifndef CLEVER_WGPU_CLIENT_H
#define CLEVER_WGPU_CLIENT_H
#include <stddef.h>
#include <stdint.h>

int wgpu_connect(const char *where);            /* 0: connected */
void wgpu_disconnect(void);
int wgpu_connection_lost(void);                 /* nonzero once the stream failed; every call is then a no-op */
const char *wgpu_host_device(void);             /* name of the GPU */
/* Page-aligned memory shared with the host, never freed; NULL when there is none (left). */
void *wgpu_shared_alloc(size_t bytes);
void host_log(const char *s, uint32_t len);     /* stderr */
#endif
