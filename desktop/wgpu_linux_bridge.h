/* WebGPU for Linux guests: the `wgpu` imports of CleverBox as a byte stream.
 *
 *   guest app -> desktop/guest/clever_wgpu_client.c --(Unix socket | ring file | any byte stream)-->
 *     desktop/wgpu_linux_bridge.c -> cb_gpu_call() -> verified table, WGSL compiler, Metal
 *
 * The first half of this file is plain C without dependencies and is shared by both sides. It also
 * defines the operation list from which desktop/cleverbox_bridge.c builds its Wasm import table,
 * so there is one set of names, signatures and numbers.
 *
 * Frame: WlbFrame, one 64-bit word per argument, payload, zero padding to 8 bytes. A reply is a
 * frame without arguments whose `ret` is the result. `p` arguments are offsets into the payload, or
 * into the shared arena with WLB_F_ARENA. `h` arguments are numbers chosen by the client: an
 * operation that makes a resource says which number (`ret`) it will have, so nobody waits for an
 * answer. Errors are sticky and read with `last_error`, as with the Wasm imports.
 *
 * The receiver checks every length with `gpuFrameOk` (src/webgpu_state.clvr, law gpu_frame_inside)
 * and every request with the same table as a Wasm guest. A malformed stream ends the connection.
 */
#ifndef WGPU_LINUX_BRIDGE_H
#define WGPU_LINUX_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

/* name, arguments : result.  h handle, p guest pointer, i u32, I u64, f f32. Append only. */
#define WGPU_OPS(X)                                                                                        \
    X(device, ":h") X(create_buffer, "hIi:h") X(map_guest_buffer, "hpii:h") X(write_buffer, "hIpi:i")      \
    X(read_buffer, "hIpi:i") X(create_texture, "hiii:h") X(create_shader, "hpi:h")                         \
    X(create_compute_pipeline, "hpi:h") X(create_render_pipeline, "hpihpipii:h")                           \
    X(create_bind_group, "hpi:h") X(create_encoder, "h:h") X(begin_compute, "h:i")                         \
    X(begin_render, "hhiffff:i") X(end_pass, "h:i") X(set_pipeline, "hh:i") X(set_bind_group, "hih:i")     \
    X(set_vertex_buffer, "hihI:i") X(dispatch, "hiii:i") X(draw, "hiiii:i")                                \
    X(copy_texture_to_buffer, "hhhIi:i") X(submit, "h:i") X(wait, ":i") X(surface_acquire, "h:h")          \
    X(surface_size, ":i") X(present, "h:i") X(destroy, "h:i") X(last_error, ":i") X(shader_error_pos, ":i") \
    X(texture_create, "hiiii:h") X(texture_write, "hiiiipii:i") X(sampler_create, "hi:h")                  \
    X(render_pipeline_create, "hpihpipip:h") X(begin_render_pass, "hp:i")                                  \
    X(set_viewport, "hffffff:i") X(set_scissor_rect, "hiiii:i") X(set_blend_constant, "hffff:i")           \
    X(set_stencil_reference, "hi:i") X(set_index_buffer, "hhiII:i") X(draw_indexed, "hiiiii:i")            \
    X(draw_indirect, "hhI:i") X(dispatch_indirect, "hhI:i") X(copy_buffer_to_texture, "hhIihiiii:i")       \
    X(copy_texture_to_texture, "hhiihiiii:i")

enum {
#define X(n, s) WLB_##n,
    WGPU_OPS(X)
#undef X
    WLB_OP_COUNT,
    WLB_hello = 0xFFFF          /* first frame: version, arena bytes wanted; reply payload: WlbHello */
};

#define WLB_VERSION 1u
#define WLB_MAX_ARGS 16u
#define WLB_MAX_PAYLOAD (64u << 20)
#define WLB_HANDLES 4096u
#define WLB_F_REPLY 1u          /* the sender waits for the result */
#define WLB_F_ARENA 2u          /* pointers of buffer and texture transfers are offsets into the arena */

typedef struct { uint32_t size; uint16_t op, flags; uint32_t ret, payload; } WlbFrame;
typedef struct { uint32_t version, reserved; uint64_t arena; char device[112]; } WlbHello;

/* Ring file: two byte rings with counters that only grow. Both sides use pread/pwrite, so it also
 * works on a 9P mount of the guest and nothing can fault when the file is cut short. */
#define WLB_RING_MAGIC 0x31475242555047ull
enum { WLB_R_MAGIC = 0, WLB_R_CAP = 8, WLB_R_UP_HEAD = 64, WLB_R_UP_TAIL = 128, WLB_R_DOWN_HEAD = 192, WLB_R_DOWN_TAIL = 256, WLB_R_CLOSED = 320, WLB_R_DATA = 4096 };
#define WLB_RING_CAP (8ull << 20)   /* a power of two; `up` (to the server) first, then `down` */

/* ---- Server ---- */
#ifdef __APPLE__
#include "cleverbox_bridge.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct WlbConn WlbConn;

/* A client on GPU `g`, which must outlive it and belongs to it alone. */
WlbConn *wlb_open(CbGpu *g);
void wlb_close(WlbConn *c);

/* Transport-neutral core, for a vsock or any other byte stream: append received bytes at `*at` (at
 * most `*room`), then run every complete frame. Nonzero from wlb_run: drop the connection. Replies
 * collect in a buffer that the caller sends and then clears. */
void wlb_rx(WlbConn *c, uint8_t **at, size_t *room);
int wlb_run(WlbConn *c, size_t received);
const uint8_t *wlb_tx(WlbConn *c, size_t *len);
void wlb_tx_clear(WlbConn *c);

/* Serve one client until it leaves. Both return nonzero after a protocol error. */
int wlb_serve_fd(WlbConn *c, int fd);                          /* connected stream socket */
int wlb_serve_ring(WlbConn *c, int fd, const volatile int *stop);
int wlb_listen_unix(const char *path);                         /* listening socket, mode 0600; -1: failed */
int wlb_create_ring(const char *path);                         /* fresh ring file, mode 0600; -1: failed */

typedef struct {
    uint64_t frames, bytes_in, bytes_out, presents, arena_transfers;
    double hundredth, last;         /* host time of two presents, in seconds */
} WlbStats;
void wlb_stats(const WlbConn *c, WlbStats *out);

#ifdef __cplusplus
}
#endif
#endif
#endif
