/* clever-wasm WASI Preview 2 host interfaces. See wasi_p2.h for the contract.
 *
 * Interface and type definitions follow WASI 0.2.12 (github.com/WebAssembly/WASI). Semver
 * compatibility makes them valid for every 0.2.x component: releases only add functions. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _GNU_SOURCE
#endif
#include "wasi_p2.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ---- WIT ---- */
#define R_ "result<_, error-code>;\n"

static const char WIT_TEXT[] =
    "package wasi:io;\n"
    "interface error { resource error { to-debug-string: func() -> string; } }\n"
    "interface poll {\n"
    "  resource pollable { ready: func() -> bool; block: func(); }\n"
    "  poll: func(in: list<borrow<pollable>>) -> list<u32>;\n"
    "}\n"
    "interface streams {\n"
    "  use error.{error};\n"
    "  use poll.{pollable};\n"
    "  variant stream-error { last-operation-failed(error), closed }\n"
    "  resource input-stream {\n"
    "    read: func(len: u64) -> result<list<u8>, stream-error>;\n"
    "    blocking-read: func(len: u64) -> result<list<u8>, stream-error>;\n"
    "    skip: func(len: u64) -> result<u64, stream-error>;\n"
    "    blocking-skip: func(len: u64) -> result<u64, stream-error>;\n"
    "    subscribe: func() -> pollable;\n"
    "  }\n"
    "  resource output-stream {\n"
    "    check-write: func() -> result<u64, stream-error>;\n"
    "    write: func(contents: list<u8>) -> result<_, stream-error>;\n"
    "    blocking-write-and-flush: func(contents: list<u8>) -> result<_, stream-error>;\n"
    "    flush: func() -> result<_, stream-error>;\n"
    "    blocking-flush: func() -> result<_, stream-error>;\n"
    "    subscribe: func() -> pollable;\n"
    "    write-zeroes: func(len: u64) -> result<_, stream-error>;\n"
    "    blocking-write-zeroes-and-flush: func(len: u64) -> result<_, stream-error>;\n"
    "    splice: func(src: borrow<input-stream>, len: u64) -> result<u64, stream-error>;\n"
    "    blocking-splice: func(src: borrow<input-stream>, len: u64) -> result<u64, stream-error>;\n"
    "  }\n"
    "}\n"
    "package wasi:clocks;\n"
    "interface monotonic-clock {\n"
    "  use wasi:io/poll.{pollable};\n"
    "  type instant = u64;\n"
    "  type duration = u64;\n"
    "  now: func() -> instant;\n"
    "  resolution: func() -> duration;\n"
    "  subscribe-instant: func(when: instant) -> pollable;\n"
    "  subscribe-duration: func(when: duration) -> pollable;\n"
    "}\n"
    "interface wall-clock {\n"
    "  record datetime { seconds: u64, nanoseconds: u32 }\n"
    "  now: func() -> datetime;\n"
    "  resolution: func() -> datetime;\n"
    "}\n"
    "package wasi:random;\n"
    "interface random { get-random-bytes: func(len: u64) -> list<u8>; get-random-u64: func() -> u64; }\n"
    "interface insecure {\n"
    "  get-insecure-random-bytes: func(len: u64) -> list<u8>;\n"
    "  get-insecure-random-u64: func() -> u64;\n"
    "}\n"
    "interface insecure-seed { insecure-seed: func() -> tuple<u64, u64>; }\n"
    "package wasi:cli;\n"
    "interface environment {\n"
    "  get-environment: func() -> list<tuple<string, string>>;\n"
    "  get-arguments: func() -> list<string>;\n"
    "  initial-cwd: func() -> option<string>;\n"
    "}\n"
    "interface exit { exit: func(status: result); exit-with-code: func(status-code: u8); }\n"
    "interface stdin { use wasi:io/streams.{input-stream}; get-stdin: func() -> input-stream; }\n"
    "interface stdout { use wasi:io/streams.{output-stream}; get-stdout: func() -> output-stream; }\n"
    "interface stderr { use wasi:io/streams.{output-stream}; get-stderr: func() -> output-stream; }\n"
    "interface terminal-input { resource terminal-input; }\n"
    "interface terminal-output { resource terminal-output; }\n"
    "interface terminal-stdin { use terminal-input.{terminal-input}; get-terminal-stdin: func() -> option<terminal-input>; }\n"
    "interface terminal-stdout { use terminal-output.{terminal-output}; get-terminal-stdout: func() -> option<terminal-output>; }\n"
    "interface terminal-stderr { use terminal-output.{terminal-output}; get-terminal-stderr: func() -> option<terminal-output>; }\n"
    "package wasi:filesystem;\n"
    "interface types {\n"
    "  use wasi:io/streams.{input-stream, output-stream, error};\n"
    "  use wasi:clocks/wall-clock.{datetime};\n"
    "  type filesize = u64;\n"
    "  enum descriptor-type { unknown, block-device, character-device, directory, fifo, symbolic-link, regular-file, socket }\n"
    "  flags descriptor-flags { read, write, file-integrity-sync, data-integrity-sync, requested-write-sync, mutate-directory }\n"
    "  type link-count = u64;\n"
    "  record descriptor-stat {\n"
    "    type: descriptor-type, link-count: link-count, size: filesize,\n"
    "    data-access-timestamp: option<datetime>, data-modification-timestamp: option<datetime>,\n"
    "    status-change-timestamp: option<datetime>,\n"
    "  }\n"
    "  flags path-flags { symlink-follow }\n"
    "  flags open-flags { create, directory, exclusive, truncate }\n"
    "  variant new-timestamp { no-change, now, timestamp(datetime) }\n"
    "  record directory-entry { type: descriptor-type, name: string }\n"
    "  enum error-code {\n"
    "    access, would-block, already, bad-descriptor, busy, deadlock, quota, exist, file-too-large,\n"
    "    illegal-byte-sequence, in-progress, interrupted, invalid, io, is-directory, loop, too-many-links,\n"
    "    message-size, name-too-long, no-device, no-entry, no-lock, insufficient-memory, insufficient-space,\n"
    "    not-directory, not-empty, not-recoverable, unsupported, no-tty, no-such-device, overflow,\n"
    "    not-permitted, pipe, read-only, invalid-seek, text-file-busy, cross-device\n"
    "  }\n"
    "  enum advice { normal, sequential, random, will-need, dont-need, no-reuse }\n"
    "  record metadata-hash-value { lower: u64, upper: u64 }\n"
    "  resource directory-entry-stream { read-directory-entry: func() -> result<option<directory-entry>, error-code>; }\n"
    "  resource descriptor {\n"
    "    read-via-stream: func(offset: filesize) -> result<input-stream, error-code>;\n"
    "    write-via-stream: func(offset: filesize) -> result<output-stream, error-code>;\n"
    "    append-via-stream: func() -> result<output-stream, error-code>;\n"
    "    advise: func(offset: filesize, length: filesize, advice: advice) -> " R_
    "    sync-data: func() -> " R_
    "    get-flags: func() -> result<descriptor-flags, error-code>;\n"
    "    get-type: func() -> result<descriptor-type, error-code>;\n"
    "    set-size: func(size: filesize) -> " R_
    "    set-times: func(data-access-timestamp: new-timestamp, data-modification-timestamp: new-timestamp) -> " R_
    "    read: func(length: filesize, offset: filesize) -> result<tuple<list<u8>, bool>, error-code>;\n"
    "    write: func(buffer: list<u8>, offset: filesize) -> result<filesize, error-code>;\n"
    "    read-directory: func() -> result<directory-entry-stream, error-code>;\n"
    "    sync: func() -> " R_
    "    create-directory-at: func(path: string) -> " R_
    "    stat: func() -> result<descriptor-stat, error-code>;\n"
    "    stat-at: func(path-flags: path-flags, path: string) -> result<descriptor-stat, error-code>;\n"
    "    set-times-at: func(path-flags: path-flags, path: string, data-access-timestamp: new-timestamp,\n"
    "      data-modification-timestamp: new-timestamp) -> " R_
    "    link-at: func(old-path-flags: path-flags, old-path: string, new-descriptor: borrow<descriptor>, new-path: string) -> " R_
    "    open-at: func(path-flags: path-flags, path: string, open-flags: open-flags, flags: descriptor-flags) -> result<descriptor, error-code>;\n"
    "    readlink-at: func(path: string) -> result<string, error-code>;\n"
    "    remove-directory-at: func(path: string) -> " R_
    "    rename-at: func(old-path: string, new-descriptor: borrow<descriptor>, new-path: string) -> " R_
    "    symlink-at: func(old-path: string, new-path: string) -> " R_
    "    unlink-file-at: func(path: string) -> " R_
    "    is-same-object: func(other: borrow<descriptor>) -> bool;\n"
    "    metadata-hash: func() -> result<metadata-hash-value, error-code>;\n"
    "    metadata-hash-at: func(path-flags: path-flags, path: string) -> result<metadata-hash-value, error-code>;\n"
    "  }\n"
    "  filesystem-error-code: func(err: borrow<error>) -> option<error-code>;\n"
    "}\n"
    "interface preopens { use types.{descriptor}; get-directories: func() -> list<tuple<descriptor, string>>; }\n"
    "package wasi:sockets;\n"
    "interface network {\n"
    "  use wasi:io/error.{error};\n"
    "  resource network;\n"
    "  enum error-code {\n"
    "    unknown, access-denied, not-supported, invalid-argument, out-of-memory, timeout, concurrency-conflict,\n"
    "    not-in-progress, would-block, invalid-state, new-socket-limit, address-not-bindable, address-in-use,\n"
    "    remote-unreachable, connection-refused, connection-reset, connection-aborted, datagram-too-large,\n"
    "    name-unresolvable, temporary-resolver-failure, permanent-resolver-failure\n"
    "  }\n"
    "  enum ip-address-family { ipv4, ipv6 }\n"
    "  type ipv4-address = tuple<u8, u8, u8, u8>;\n"
    "  type ipv6-address = tuple<u16, u16, u16, u16, u16, u16, u16, u16>;\n"
    "  variant ip-address { ipv4(ipv4-address), ipv6(ipv6-address) }\n"
    "  record ipv4-socket-address { port: u16, address: ipv4-address }\n"
    "  record ipv6-socket-address { port: u16, flow-info: u32, address: ipv6-address, scope-id: u32 }\n"
    "  variant ip-socket-address { ipv4(ipv4-socket-address), ipv6(ipv6-socket-address) }\n"
    "  network-error-code: func(err: borrow<error>) -> option<error-code>;\n"
    "}\n"
    "interface instance-network { use network.{network}; instance-network: func() -> network; }\n"
    "interface ip-name-lookup {\n"
    "  use wasi:io/poll.{pollable};\n"
    "  use network.{network, error-code, ip-address};\n"
    "  resource resolve-address-stream {\n"
    "    resolve-next-address: func() -> result<option<ip-address>, error-code>;\n"
    "    subscribe: func() -> pollable;\n"
    "  }\n"
    "  resolve-addresses: func(network: borrow<network>, name: string) -> result<resolve-address-stream, error-code>;\n"
    "}\n"
    "interface tcp {\n"
    "  use wasi:io/streams.{input-stream, output-stream};\n"
    "  use wasi:io/poll.{pollable};\n"
    "  use wasi:clocks/monotonic-clock.{duration};\n"
    "  use network.{network, error-code, ip-socket-address, ip-address-family};\n"
    "  enum shutdown-type { receive, send, both }\n"
    "  resource tcp-socket {\n"
    "    start-bind: func(network: borrow<network>, local-address: ip-socket-address) -> " R_
    "    finish-bind: func() -> " R_
    "    start-connect: func(network: borrow<network>, remote-address: ip-socket-address) -> " R_
    "    finish-connect: func() -> result<tuple<input-stream, output-stream>, error-code>;\n"
    "    start-listen: func() -> " R_
    "    finish-listen: func() -> " R_
    "    accept: func() -> result<tuple<tcp-socket, input-stream, output-stream>, error-code>;\n"
    "    local-address: func() -> result<ip-socket-address, error-code>;\n"
    "    remote-address: func() -> result<ip-socket-address, error-code>;\n"
    "    is-listening: func() -> bool;\n"
    "    address-family: func() -> ip-address-family;\n"
    "    set-listen-backlog-size: func(value: u64) -> " R_
    "    keep-alive-enabled: func() -> result<bool, error-code>;\n"
    "    set-keep-alive-enabled: func(value: bool) -> " R_
    "    keep-alive-idle-time: func() -> result<duration, error-code>;\n"
    "    set-keep-alive-idle-time: func(value: duration) -> " R_
    "    keep-alive-interval: func() -> result<duration, error-code>;\n"
    "    set-keep-alive-interval: func(value: duration) -> " R_
    "    keep-alive-count: func() -> result<u32, error-code>;\n"
    "    set-keep-alive-count: func(value: u32) -> " R_
    "    hop-limit: func() -> result<u8, error-code>;\n"
    "    set-hop-limit: func(value: u8) -> " R_
    "    receive-buffer-size: func() -> result<u64, error-code>;\n"
    "    set-receive-buffer-size: func(value: u64) -> " R_
    "    send-buffer-size: func() -> result<u64, error-code>;\n"
    "    set-send-buffer-size: func(value: u64) -> " R_
    "    subscribe: func() -> pollable;\n"
    "    shutdown: func(shutdown-type: shutdown-type) -> " R_
    "  }\n"
    "}\n"
    "interface tcp-create-socket {\n"
    "  use network.{network, error-code, ip-address-family};\n"
    "  use tcp.{tcp-socket};\n"
    "  create-tcp-socket: func(address-family: ip-address-family) -> result<tcp-socket, error-code>;\n"
    "}\n"
    "interface udp {\n"
    "  use wasi:io/poll.{pollable};\n"
    "  use network.{network, error-code, ip-socket-address, ip-address-family};\n"
    "  record incoming-datagram { data: list<u8>, remote-address: ip-socket-address }\n"
    "  record outgoing-datagram { data: list<u8>, remote-address: option<ip-socket-address> }\n"
    "  resource incoming-datagram-stream {\n"
    "    receive: func(max-results: u64) -> result<list<incoming-datagram>, error-code>;\n"
    "    subscribe: func() -> pollable;\n"
    "  }\n"
    "  resource outgoing-datagram-stream {\n"
    "    check-send: func() -> result<u64, error-code>;\n"
    "    send: func(datagrams: list<outgoing-datagram>) -> result<u64, error-code>;\n"
    "    subscribe: func() -> pollable;\n"
    "  }\n"
    "  resource udp-socket {\n"
    "    start-bind: func(network: borrow<network>, local-address: ip-socket-address) -> " R_
    "    finish-bind: func() -> " R_
    "    stream: func(remote-address: option<ip-socket-address>) -> result<tuple<incoming-datagram-stream, outgoing-datagram-stream>, error-code>;\n"
    "    local-address: func() -> result<ip-socket-address, error-code>;\n"
    "    remote-address: func() -> result<ip-socket-address, error-code>;\n"
    "    address-family: func() -> ip-address-family;\n"
    "    unicast-hop-limit: func() -> result<u8, error-code>;\n"
    "    set-unicast-hop-limit: func(value: u8) -> " R_
    "    receive-buffer-size: func() -> result<u64, error-code>;\n"
    "    set-receive-buffer-size: func(value: u64) -> " R_
    "    send-buffer-size: func() -> result<u64, error-code>;\n"
    "    set-send-buffer-size: func(value: u64) -> " R_
    "    subscribe: func() -> pollable;\n"
    "  }\n"
    "}\n"
    "interface udp-create-socket {\n"
    "  use network.{network, error-code, ip-address-family};\n"
    "  use udp.{udp-socket};\n"
    "  create-udp-socket: func(address-family: ip-address-family) -> result<udp-socket, error-code>;\n"
    "}\n";

const char *const WASI_P2_WIT = WIT_TEXT;

/* filesystem error-code, in WIT order */
enum {
    FS_ACCESS, FS_WOULD_BLOCK, FS_ALREADY, FS_BAD_DESCRIPTOR, FS_BUSY, FS_DEADLOCK, FS_QUOTA, FS_EXIST,
    FS_FILE_TOO_LARGE, FS_ILLEGAL_BYTE_SEQUENCE, FS_IN_PROGRESS, FS_INTERRUPTED, FS_INVALID, FS_IO,
    FS_IS_DIRECTORY, FS_LOOP, FS_TOO_MANY_LINKS, FS_MESSAGE_SIZE, FS_NAME_TOO_LONG, FS_NO_DEVICE,
    FS_NO_ENTRY, FS_NO_LOCK, FS_INSUFFICIENT_MEMORY, FS_INSUFFICIENT_SPACE, FS_NOT_DIRECTORY, FS_NOT_EMPTY,
    FS_NOT_RECOVERABLE, FS_UNSUPPORTED, FS_NO_TTY, FS_NO_SUCH_DEVICE, FS_OVERFLOW, FS_NOT_PERMITTED,
    FS_PIPE, FS_READ_ONLY, FS_INVALID_SEEK, FS_TEXT_FILE_BUSY, FS_CROSS_DEVICE,
};
enum { DT2_UNKNOWN, DT2_BLOCK, DT2_CHAR, DT2_DIR, DT2_FIFO, DT2_LNK, DT2_REG, DT2_SOCK };
enum { DF_READ = 1, DF_WRITE = 2, DF_FILE_SYNC = 4, DF_DATA_SYNC = 8, DF_READ_SYNC = 16, DF_MUTATE = 32 };
enum { OPEN_CREATE = 1, OPEN_DIRECTORY = 2, OPEN_EXCLUSIVE = 4, OPEN_TRUNCATE = 8 };
enum { NET_NOT_SUPPORTED = 2, NET_PERMANENT_RESOLVER_FAILURE = 20 };

#define MAX_SYMLINK_HOPS 40
#define MAX_PATH_DEPTH 256
#define PATH_BUF 8192
#define MAX_OBJECTS (1u << 20)
#define READ_CHUNK 65536u
#define WRITE_PERMIT 65536u
#define FLUSH_LIMIT 4096u              /* blocking-write-and-flush, blocking-write-zeroes-and-flush */
#define MAX_RANDOM (64u << 20)

/* ---- objects ---- */
typedef enum { O_FREE = 0, O_ERROR, O_POLLABLE, O_IN, O_OUT, O_DESC, O_DIRS, O_TERMINAL, O_NETWORK } ObjKind;
enum { P_READY, P_READ, P_WRITE, P_TIME };

typedef struct {
    ObjKind kind;
    int fd;            /* host descriptor, or -1 */
    uint8_t own_fd;    /* close it with the object */
    uint8_t positioned;/* file stream: pread / pwrite at `off` */
    uint8_t append, closed;
    uint8_t is_dir;
    uint8_t poll;      /* P_* */
    uint32_t flags;    /* DF_* of a descriptor */
    uint64_t off;      /* stream position, write permit for streams is separate */
    uint64_t permit;
    uint64_t deadline; /* monotonic ns */
    int err;           /* O_ERROR: errno */
    DIR *dir;
    uint32_t next_free;
} Obj;

typedef struct { int fd; char *name; } Preopen;

struct WasiP2 {
    int argc, envc;
    char **argv, **envp;
    int std[3];
    Preopen *pre;
    int npre;
    Obj *obj;          /* rep = index + 1 */
    uint32_t nobj, cap, free_head, live;
    int exited;
    uint32_t code;
    uint64_t calls;
    const char *trap;
};

/* ---- streams of values ---- */
uint8_t *cw_buf_room(CwBuf *b, size_t n) {
    if (b->oom || n > SIZE_MAX / 4 || b->len > SIZE_MAX / 4) { b->oom = 1; return NULL; }
    if (b->cap - b->len < n || !b->p) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap - b->len < n) cap *= 2;
        uint8_t *p = realloc(b->p, cap);
        if (!p) { b->oom = 1; return NULL; }
        b->p = p;
        b->cap = cap;
    }
    return b->p + b->len;
}

void cw_buf_put(CwBuf *b, const void *p, size_t n) {
    uint8_t *d = cw_buf_room(b, n);
    if (d && n) memcpy(d, p, n);
    if (d) b->len += n;
}

void cw_buf_free(CwBuf *b) {
    free(b->p);
    memset(b, 0, sizeof *b);
}

static void put8(CwBuf *b, uint8_t v) { cw_buf_put(b, &v, 1); }
static void put32(CwBuf *b, uint32_t v) { cw_buf_put(b, &v, 4); }
static void put64(CwBuf *b, uint64_t v) { cw_buf_put(b, &v, 8); }
static void put_bytes(CwBuf *b, const void *p, size_t n) { put32(b, (uint32_t)n); cw_buf_put(b, p, n); }

static const uint8_t *get_n(CwReader *r, size_t n) {
    if (r->bad || n > (size_t)(r->end - r->p)) { r->bad = 1; return NULL; }
    const uint8_t *p = r->p;
    r->p += n;
    return p;
}
static uint8_t get8(CwReader *r) { const uint8_t *p = get_n(r, 1); return p ? *p : 0; }
static uint32_t get32(CwReader *r) { uint32_t v = 0; const uint8_t *p = get_n(r, 4); if (p) memcpy(&v, p, 4); return v; }
static uint64_t get64(CwReader *r) { uint64_t v = 0; const uint8_t *p = get_n(r, 8); if (p) memcpy(&v, p, 8); return v; }
typedef struct { const uint8_t *p; uint32_t n; } Bytes;
static Bytes get_bytes(CwReader *r) {
    Bytes b;
    b.n = get32(r);
    b.p = get_n(r, b.n);
    if (!b.p) b.n = 0;
    return b;
}

static uint32_t trap(WasiP2 *w, const char *why) { w->trap = why; return WASI_P2_TRAP_RC; }

/* Object creation. References into w->obj are invalid after this call. 0 = table full. */
static uint32_t obj_new(WasiP2 *w, Obj o) {
    uint32_t i = w->free_head;
    if (i) w->free_head = w->obj[i - 1].next_free;
    else {
        if (w->nobj == w->cap) {
            uint32_t cap = w->cap ? w->cap * 2 : 32;
            Obj *n = cap > MAX_OBJECTS ? NULL : realloc(w->obj, cap * sizeof *n);
            if (!n) {
                if (o.own_fd && o.fd >= 0) close(o.fd);
                if (o.dir) closedir(o.dir);
                return 0;
            }
            w->obj = n;
            w->cap = cap;
        }
        i = ++w->nobj;
    }
    w->obj[i - 1] = o;
    w->live++;
    return i;
}

static Obj *obj_get(WasiP2 *w, uint32_t rep, ObjKind kind) {
    if (rep == 0 || rep > w->nobj || w->obj[rep - 1].kind != kind) return NULL;
    return &w->obj[rep - 1];
}

void wasi_p2_drop(WasiP2 *w, uint32_t rep) {
    if (rep == 0 || rep > w->nobj || w->obj[rep - 1].kind == O_FREE) return;
    Obj *o = &w->obj[rep - 1];
    if (o->dir) closedir(o->dir);
    if (o->own_fd && o->fd >= 0) close(o->fd);
    memset(o, 0, sizeof *o);
    o->fd = -1;
    o->next_free = w->free_head;
    w->free_head = rep;
    w->live--;
}

/* Appends a fresh handle, or traps. */
static uint32_t put_obj(WasiP2 *w, CwBuf *out, Obj o) {
    uint32_t rep = obj_new(w, o);
    if (!rep) return trap(w, "too many host resources");
    put32(out, rep);
    return 0;
}

#define SELF(kind) \
    Obj *o = obj_get(w, get32(in), kind); \
    if (!o) return trap(w, "stale host resource")

/* ---- time ---- */
static uint64_t mono_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static uint64_t sat_add(uint64_t a, uint64_t b) { return b > UINT64_MAX - a ? UINT64_MAX : a + b; }

static int ready_fd(int fd, short ev) {
    struct pollfd p = {fd, ev, 0};
    int r;
    do r = poll(&p, 1, 0);
    while (r < 0 && errno == EINTR);
    return r != 0; /* POLLNVAL / POLLERR / POLLHUP: the operation itself reports it */
}

static int pollable_ready(const Obj *o) {
    switch (o->poll) {
    case P_READ: return ready_fd(o->fd, POLLIN);
    case P_WRITE: return ready_fd(o->fd, POLLOUT);
    case P_TIME: return mono_ns() >= o->deadline;
    default: return 1;
    }
}

/* Waits until one of n pollables is ready. `set` has room for n entries. */
static void wait_any(Obj *const *os, size_t n, struct pollfd *set) {
    for (;;) {
        nfds_t k = 0;
        uint64_t soonest = UINT64_MAX, now = mono_ns();
        for (size_t i = 0; i < n; i++) {
            if (os[i]->poll == P_READY) return;
            if (os[i]->poll == P_TIME) {
                if (os[i]->deadline <= now) return;
                if (os[i]->deadline < soonest) soonest = os[i]->deadline;
            } else {
                set[k++] = (struct pollfd){os[i]->fd, os[i]->poll == P_READ ? POLLIN : POLLOUT, 0};
            }
        }
        int ms = -1;
        if (soonest != UINT64_MAX) {
            uint64_t d = (soonest - now + 999999u) / 1000000u;
            ms = d > 60000u ? 60000 : (int)d;
        }
        if (poll(set, k, ms) > 0) return;
        if (errno == ENOMEM || errno == EINVAL) (void)usleep(1000);
    }
}

/* ---- wasi:io ---- */
static uint32_t error_string(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_ERROR);
    const char *s = strerror(o->err);
    put_bytes(out, s, strlen(s));
    return 0;
}

static uint32_t pollable_is_ready(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_POLLABLE);
    put8(out, (uint8_t)pollable_ready(o));
    return 0;
}

static uint32_t pollable_block(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)out;
    SELF(O_POLLABLE);
    struct pollfd p;
    wait_any(&o, 1, &p);
    return 0;
}

static uint32_t poll_list(WasiP2 *w, CwReader *in, CwBuf *out) {
    uint32_t n = get32(in);
    if (n == 0) return trap(w, "wasi:io/poll.poll requires at least one pollable");
    if (n > (size_t)(in->end - in->p) / 4) return trap(w, "malformed argument");
    Obj **os = calloc(n, sizeof *os);
    struct pollfd *set = calloc(n, sizeof *set);
    uint32_t rc = 0;
    if (!os || !set) { rc = trap(w, "out of memory"); goto done; }
    for (uint32_t i = 0; i < n; i++) {
        os[i] = obj_get(w, get32(in), O_POLLABLE);
        if (!os[i]) { rc = trap(w, "stale host resource"); goto done; }
    }
    for (;;) {
        size_t at = out->len;
        uint32_t count = 0;
        put32(out, 0);
        for (uint32_t i = 0; i < n; i++) if (pollable_ready(os[i])) { put32(out, i); count++; }
        if (out->oom) break;
        memcpy(out->p + at, &count, 4);
        if (count) break;
        out->len = at;
        wait_any(os, n, set);
    }
done:
    free(os);
    free(set);
    return rc;
}

/* result<T, stream-error>: 0 ok, 1 err; stream-error: 0 last-operation-failed(error), 1 closed */
static uint32_t stream_fail(WasiP2 *w, CwBuf *out, Obj *o, int e) {
    put32(out, 1);
    if (e == 0 || e == EPIPE) { o->closed = 1; put32(out, 1); return 0; }
    o->closed = 1;
    put32(out, 0);
    return put_obj(w, out, (Obj){.kind = O_ERROR, .fd = -1, .err = e});
}

static int wait_fd(int fd, short ev) {
    struct pollfd p = {fd, ev, 0};
    int r;
    do r = poll(&p, 1, -1);
    while (r < 0 && errno == EINTR);
    return r;
}

/* Reads up to n bytes into dst. Returns the count, 0 when nothing is available yet (never when
 * `block`), -1 at end of stream, -2 on error (errno). */
static ssize_t in_read(Obj *o, uint8_t *dst, size_t n, int block) {
    if (o->closed) return -1;
    if (n == 0) return 0;
    for (;;) {
        ssize_t r;
        if (o->positioned) {
            if (o->off > (uint64_t)INT64_MAX) return -1;
            r = pread(o->fd, dst, n, (off_t)o->off);
        } else {
            if (block) wait_fd(o->fd, POLLIN);
            else if (!ready_fd(o->fd, POLLIN)) return 0;
            r = read(o->fd, dst, n);
        }
        if (r > 0) { o->off += (uint64_t)r; return r; }
        if (r == 0) { o->closed = 1; return -1; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN && !o->positioned) { if (block) continue; return 0; }
        return -2;
    }
}

static uint32_t do_read(WasiP2 *w, CwReader *in, CwBuf *out, int block, int skip) {
    SELF(O_IN);
    uint64_t len = get64(in);
    size_t n = len > READ_CHUNK ? READ_CHUNK : (size_t)len, at = out->len;
    put32(out, 0);
    if (skip) put64(out, 0); else put32(out, 0);
    uint8_t *dst = cw_buf_room(out, n);
    if (!dst) return trap(w, "out of memory");
    ssize_t r = in_read(o, dst, n, block);
    if (r < 0) {
        int e = r == -2 ? errno : 0;
        out->len = at;
        return stream_fail(w, out, o, e);
    }
    if (skip) { uint64_t v = (uint64_t)r; memcpy(out->p + at + 4, &v, 8); }
    else { uint32_t v = (uint32_t)r; memcpy(out->p + at + 4, &v, 4); out->len += (size_t)r; }
    return 0;
}
static uint32_t in_read_(WasiP2 *w, CwReader *in, CwBuf *out) { return do_read(w, in, out, 0, 0); }
static uint32_t in_blocking_read(WasiP2 *w, CwReader *in, CwBuf *out) { return do_read(w, in, out, 1, 0); }
static uint32_t in_skip(WasiP2 *w, CwReader *in, CwBuf *out) { return do_read(w, in, out, 0, 1); }
static uint32_t in_blocking_skip(WasiP2 *w, CwReader *in, CwBuf *out) { return do_read(w, in, out, 1, 1); }

/* A pollable keeps its own duplicate of the descriptor it waits for. */
static uint32_t put_pollable(WasiP2 *w, CwBuf *out, const Obj *o, uint8_t kind) {
    Obj p = {.kind = O_POLLABLE, .fd = -1, .poll = P_READY};
    if (!o->positioned && !o->closed && o->fd >= 0) {
        p.fd = fcntl(o->fd, F_DUPFD_CLOEXEC, 3);
        if (p.fd >= 0) { p.own_fd = 1; p.poll = kind; }
    }
    return put_obj(w, out, p);
}
static uint32_t in_subscribe(WasiP2 *w, CwReader *in, CwBuf *out) { SELF(O_IN); return put_pollable(w, out, o, P_READ); }
static uint32_t out_subscribe(WasiP2 *w, CwReader *in, CwBuf *out) { SELF(O_OUT); return put_pollable(w, out, o, P_WRITE); }

/* Writes everything, waiting as needed. Returns 0 or an errno. */
static int out_write(Obj *o, const uint8_t *p, size_t n) {
    while (n) {
        ssize_t r;
        if (o->positioned) {
            if (o->append) { /* every write goes to the current end of the file */
                off_t end = lseek(o->fd, 0, SEEK_END);
                if (end < 0) return errno;
                o->off = (uint64_t)end;
            }
            if (o->off > (uint64_t)INT64_MAX - n) return EFBIG;
            r = pwrite(o->fd, p, n, (off_t)o->off);
        } else r = write(o->fd, p, n);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) { wait_fd(o->fd, POLLOUT); continue; }
            return errno ? errno : EIO;
        }
        if (r == 0) return EIO;
        o->off += (uint64_t)r;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static uint32_t out_result(WasiP2 *w, CwBuf *out, Obj *o, int e) {
    if (e) return stream_fail(w, out, o, e);
    put32(out, 0);
    return 0;
}

static uint32_t out_check_write(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_OUT);
    if (o->closed) return stream_fail(w, out, o, 0);
    int ready = o->positioned || ready_fd(o->fd, POLLOUT);
    o->permit = ready ? WRITE_PERMIT : 0;
    put32(out, 0);
    put64(out, o->permit);
    return 0;
}

static uint32_t do_write(WasiP2 *w, CwReader *in, CwBuf *out, int block, int zeroes) {
    static const uint8_t zero[FLUSH_LIMIT];
    SELF(O_OUT);
    Bytes b = {NULL, 0};
    uint64_t n;
    if (zeroes) n = get64(in);
    else { b = get_bytes(in); n = b.n; }
    if (o->closed) return stream_fail(w, out, o, 0);
    if (block) {
        if (n > FLUSH_LIMIT) return trap(w, "blocking write of more than 4096 bytes");
        o->permit = 0;
    } else {
        if (n > o->permit) return trap(w, "write exceeds the bytes permitted by check-write");
        o->permit -= n;
    }
    int e = 0;
    if (!zeroes) e = out_write(o, b.p, (size_t)n);
    else while (n && !e) {
        size_t k = n > sizeof zero ? sizeof zero : (size_t)n;
        e = out_write(o, zero, k);
        n -= k;
    }
    return out_result(w, out, o, e);
}
static uint32_t out_write_(WasiP2 *w, CwReader *in, CwBuf *out) { return do_write(w, in, out, 0, 0); }
static uint32_t out_write_flush(WasiP2 *w, CwReader *in, CwBuf *out) { return do_write(w, in, out, 1, 0); }
static uint32_t out_zeroes(WasiP2 *w, CwReader *in, CwBuf *out) { return do_write(w, in, out, 0, 1); }
static uint32_t out_zeroes_flush(WasiP2 *w, CwReader *in, CwBuf *out) { return do_write(w, in, out, 1, 1); }

/* Writes are unbuffered, so a flush only reports an earlier close. */
static uint32_t out_flush(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_OUT);
    if (o->closed) return stream_fail(w, out, o, 0);
    return out_result(w, out, o, 0);
}

static uint32_t do_splice(WasiP2 *w, CwReader *in, CwBuf *out, int block) {
    SELF(O_OUT);
    Obj *src = obj_get(w, get32(in), O_IN);
    uint64_t len = get64(in);
    if (!src) return trap(w, "stale host resource");
    if (o->closed) return stream_fail(w, out, o, 0);
    if (!block && !o->positioned && !ready_fd(o->fd, POLLOUT)) len = 0;
    size_t n = len > READ_CHUNK ? READ_CHUNK : (size_t)len;
    uint8_t *tmp = malloc(n ? n : 1);
    if (!tmp) return trap(w, "out of memory");
    ssize_t r = in_read(src, tmp, n, block);
    int e = r == -2 ? errno : 0;
    if (r < 0) { free(tmp); return stream_fail(w, out, src, e); }
    e = out_write(o, tmp, (size_t)r);
    free(tmp);
    if (e) return stream_fail(w, out, o, e);
    put32(out, 0);
    put64(out, (uint64_t)r);
    return 0;
}
static uint32_t out_splice(WasiP2 *w, CwReader *in, CwBuf *out) { return do_splice(w, in, out, 0); }
static uint32_t out_blocking_splice(WasiP2 *w, CwReader *in, CwBuf *out) { return do_splice(w, in, out, 1); }

/* ---- wasi:clocks ---- */
static uint32_t mono_now(WasiP2 *w, CwReader *in, CwBuf *out) { (void)w; (void)in; put64(out, mono_ns()); return 0; }
static uint32_t mono_resolution(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)w; (void)in;
    struct timespec t;
    uint64_t ns = clock_getres(CLOCK_MONOTONIC, &t) ? 1 : (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
    put64(out, ns ? ns : 1);
    return 0;
}
static uint32_t put_timer(WasiP2 *w, CwBuf *out, uint64_t deadline) {
    return put_obj(w, out, (Obj){.kind = O_POLLABLE, .fd = -1, .poll = P_TIME, .deadline = deadline});
}
static uint32_t mono_at(WasiP2 *w, CwReader *in, CwBuf *out) { return put_timer(w, out, get64(in)); }
static uint32_t mono_after(WasiP2 *w, CwReader *in, CwBuf *out) { return put_timer(w, out, sat_add(mono_ns(), get64(in))); }

static void put_datetime(CwBuf *out, struct timespec t) {
    put64(out, t.tv_sec < 0 ? 0 : (uint64_t)t.tv_sec);
    put32(out, t.tv_sec < 0 ? 0 : (uint32_t)t.tv_nsec);
}
static uint32_t wall_now(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)w; (void)in;
    struct timespec t = {0, 0};
    clock_gettime(CLOCK_REALTIME, &t);
    put_datetime(out, t);
    return 0;
}
static uint32_t wall_resolution(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)w; (void)in;
    struct timespec t = {0, 1};
    clock_getres(CLOCK_REALTIME, &t);
    put_datetime(out, t);
    return 0;
}

/* ---- wasi:random ---- */
static int fill_random(uint8_t *p, size_t n) {
#if defined(__ANDROID__) /* getentropy() only from API 28 */
    arc4random_buf(p, n);
    return 0;
#else
    while (n) {
        size_t k = n > 256 ? 256 : n;
        if (getentropy(p, k)) return -1;
        p += k;
        n -= k;
    }
    return 0;
#endif
}

static uint32_t random_bytes(WasiP2 *w, CwReader *in, CwBuf *out) {
    uint64_t n = get64(in);
    if (n > MAX_RANDOM) return trap(w, "random byte request too large");
    put32(out, (uint32_t)n);
    uint8_t *p = cw_buf_room(out, (size_t)n);
    if (!p || fill_random(p, (size_t)n)) return trap(w, "no entropy available");
    out->len += (size_t)n;
    return 0;
}
static uint32_t random_u64(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)in;
    uint64_t v;
    if (fill_random((uint8_t *)&v, sizeof v)) return trap(w, "no entropy available");
    put64(out, v);
    return 0;
}
static uint32_t random_seed(WasiP2 *w, CwReader *in, CwBuf *out) {
    uint32_t rc = random_u64(w, in, out);
    return rc ? rc : random_u64(w, in, out);
}

/* ---- wasi:cli ---- */
/* Component strings are Unicode: bytes of a host string that are not UTF-8 become U+FFFD. */
static void put_text(CwBuf *out, const char *s, size_t n) {
    size_t at = out->len;
    put32(out, 0);
    const uint8_t *p = (const uint8_t *)s, *end = p + n;
    while (p < end) {
        size_t k = *p < 0x80 ? 1 : *p >= 0xC2 && *p < 0xE0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : *p >= 0xF0 && *p < 0xF5 ? 4 : 0;
        int ok = k != 0 && k <= (size_t)(end - p);
        for (size_t i = 1; ok && i < k; i++) ok = (p[i] & 0xC0) == 0x80;
        if (ok && k == 3) ok = !(p[0] == 0xE0 && p[1] < 0xA0) && !(p[0] == 0xED && p[1] >= 0xA0);
        if (ok && k == 4) ok = !(p[0] == 0xF0 && p[1] < 0x90) && !(p[0] == 0xF4 && p[1] >= 0x90);
        if (ok) { cw_buf_put(out, p, k); p += k; }
        else { cw_buf_put(out, "\xEF\xBF\xBD", 3); p++; }
    }
    if (out->oom) return;
    uint32_t len = (uint32_t)(out->len - at - 4);
    memcpy(out->p + at, &len, 4);
}

static uint32_t env_get(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)in;
    put32(out, (uint32_t)w->envc);
    for (int i = 0; i < w->envc; i++) {
        const char *s = w->envp[i], *eq = strchr(s, '=');
        put_text(out, s, eq ? (size_t)(eq - s) : strlen(s));
        put_text(out, eq ? eq + 1 : "", eq ? strlen(eq + 1) : 0);
    }
    return 0;
}
static uint32_t args_get(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)in;
    put32(out, (uint32_t)w->argc);
    for (int i = 0; i < w->argc; i++) put_text(out, w->argv[i], strlen(w->argv[i]));
    return 0;
}
static uint32_t none(WasiP2 *w, CwReader *in, CwBuf *out) { (void)w; (void)in; put32(out, 0); return 0; }

static uint32_t exit_result(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)out;
    w->code = get32(in) ? 1 : 0;
    w->exited = 1;
    return WASI_P1_EXIT_RC;
}
static uint32_t exit_code(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)out;
    w->code = get8(in);
    w->exited = 1;
    return WASI_P1_EXIT_RC;
}

static uint32_t get_stdin(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)in;
    return put_obj(w, out, (Obj){.kind = O_IN, .fd = w->std[0]});
}
static uint32_t get_stdout(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)in;
    return put_obj(w, out, (Obj){.kind = O_OUT, .fd = w->std[1]});
}
static uint32_t get_stderr(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)in;
    return put_obj(w, out, (Obj){.kind = O_OUT, .fd = w->std[2]});
}
static uint32_t put_terminal(WasiP2 *w, CwBuf *out, int fd) {
    if (!isatty(fd)) { put32(out, 0); return 0; }
    put32(out, 1);
    return put_obj(w, out, (Obj){.kind = O_TERMINAL, .fd = -1});
}
static uint32_t term_stdin(WasiP2 *w, CwReader *in, CwBuf *out) { (void)in; return put_terminal(w, out, w->std[0]); }
static uint32_t term_stdout(WasiP2 *w, CwReader *in, CwBuf *out) { (void)in; return put_terminal(w, out, w->std[1]); }
static uint32_t term_stderr(WasiP2 *w, CwReader *in, CwBuf *out) { (void)in; return put_terminal(w, out, w->std[2]); }

/* ---- wasi:filesystem ---- */
static uint32_t fs_code(int e) {
    switch (e) {
    case EACCES: return FS_ACCESS;
    case EAGAIN: return FS_WOULD_BLOCK;
    case EALREADY: return FS_ALREADY;
    case EBADF: return FS_BAD_DESCRIPTOR;
    case EBUSY: return FS_BUSY;
    case EDEADLK: return FS_DEADLOCK;
    case EDQUOT: return FS_QUOTA;
    case EEXIST: return FS_EXIST;
    case EFBIG: return FS_FILE_TOO_LARGE;
    case EILSEQ: return FS_ILLEGAL_BYTE_SEQUENCE;
    case EINPROGRESS: return FS_IN_PROGRESS;
    case EINTR: return FS_INTERRUPTED;
    case EINVAL: return FS_INVALID;
    case EISDIR: return FS_IS_DIRECTORY;
    case ELOOP: return FS_LOOP;
    case EMLINK: return FS_TOO_MANY_LINKS;
    case EMSGSIZE: return FS_MESSAGE_SIZE;
    case ENAMETOOLONG: return FS_NAME_TOO_LONG;
    case ENODEV: return FS_NO_DEVICE;
    case ENOENT: return FS_NO_ENTRY;
    case ENOLCK: return FS_NO_LOCK;
    case ENOMEM: return FS_INSUFFICIENT_MEMORY;
    case ENOSPC: return FS_INSUFFICIENT_SPACE;
    case ENOTDIR: return FS_NOT_DIRECTORY;
    case ENOTEMPTY: return FS_NOT_EMPTY;
    case ENOTRECOVERABLE: return FS_NOT_RECOVERABLE;
    case ENOTSUP: return FS_UNSUPPORTED;
#if EOPNOTSUPP != ENOTSUP
    case EOPNOTSUPP: return FS_UNSUPPORTED;
#endif
    case ENOSYS: return FS_UNSUPPORTED;
    case ENOTTY: return FS_NO_TTY;
    case ENXIO: return FS_NO_SUCH_DEVICE;
    case EOVERFLOW: return FS_OVERFLOW;
    case EPERM: return FS_NOT_PERMITTED;
    case EPIPE: return FS_PIPE;
    case EROFS: return FS_READ_ONLY;
    case ESPIPE: return FS_INVALID_SEEK;
    case ETXTBSY: return FS_TEXT_FILE_BUSY;
    case EXDEV: return FS_CROSS_DEVICE;
    default: return FS_IO;
    }
}

static uint32_t fs_err(CwBuf *out, uint32_t code) { put32(out, 1); put32(out, code); return 0; }
static uint32_t fs_unit(CwBuf *out, int failed) {
    if (failed) return fs_err(out, fs_code(errno));
    put32(out, 0);
    return 0;
}

static uint32_t type_of(mode_t m) {
    if (S_ISREG(m)) return DT2_REG;
    if (S_ISDIR(m)) return DT2_DIR;
    if (S_ISLNK(m)) return DT2_LNK;
    if (S_ISCHR(m)) return DT2_CHAR;
    if (S_ISBLK(m)) return DT2_BLOCK;
    if (S_ISFIFO(m)) return DT2_FIFO;
    if (S_ISSOCK(m)) return DT2_SOCK;
    return DT2_UNKNOWN;
}

#if defined(__APPLE__)
#define ST_ATIM(st) ((st).st_atimespec)
#define ST_MTIM(st) ((st).st_mtimespec)
#define ST_CTIM(st) ((st).st_ctimespec)
#else
#define ST_ATIM(st) ((st).st_atim)
#define ST_MTIM(st) ((st).st_mtim)
#define ST_CTIM(st) ((st).st_ctim)
#endif

/* Sandboxed path resolution: the policy of resolve() in jit/wasi_p1.c, reporting filesystem
 * error-codes. On success `dirfd` is a directory inside the sandbox (owned iff `owned`) and `name`
 * the final component, on which the caller operates with *at() calls that do not follow symlinks.
 * With follow_final a final symlink is expanded inside the sandbox first. */
typedef struct {
    int dirfd, owned, must_dir;
    char name[NAME_MAX + 1];
} Resolved;

#define RESOLVED UINT32_MAX /* success; anything else is an error-code */

static void resolved_close(Resolved *r) {
    int e = errno;
    if (r->owned && r->dirfd >= 0) close(r->dirfd);
    r->owned = 0;
    r->dirfd = -1;
    errno = e;
}

static uint32_t resolve(int root, Bytes path, int follow_final, Resolved *out) {
    out->dirfd = -1;
    out->owned = out->must_dir = 0;
    out->name[0] = 0;
    if (path.n == 0) return FS_NO_ENTRY;
    if (path.n >= PATH_BUF / 2) return FS_NAME_TOO_LONG;
    if (memchr(path.p, 0, path.n)) return FS_INVALID;
    if (path.p[0] == '/') return FS_NOT_PERMITTED;
    char buf[PATH_BUF];
    memcpy(buf, path.p, path.n);
    buf[path.n] = 0;
    size_t blen = path.n;
    while (blen > 1 && buf[blen - 1] == '/') { buf[--blen] = 0; out->must_dir = 1; }

    int stack[MAX_PATH_DEPTH];
    int depth = 0, hops = 0;
    uint32_t rc;
    size_t pos = 0;
#define CUR() (depth ? stack[depth - 1] : root)
    for (;;) {
        while (buf[pos] == '/') pos++;
        size_t start = pos;
        while (buf[pos] && buf[pos] != '/') pos++;
        size_t clen = pos - start, after = pos;
        while (buf[after] == '/') after++;
        int last = buf[after] == 0;
        char comp[NAME_MAX + 1];
        if (clen > NAME_MAX) { rc = FS_NAME_TOO_LONG; goto fail; }
        memcpy(comp, buf + start, clen);
        comp[clen] = 0;
        if (clen == 0 || strcmp(comp, ".") == 0) {
            if (last) { memcpy(out->name, ".", 2); break; }
            continue;
        }
        if (strcmp(comp, "..") == 0) {
            if (depth == 0) { rc = FS_NOT_PERMITTED; goto fail; }
            close(stack[--depth]);
            if (last) { memcpy(out->name, ".", 2); break; }
            continue;
        }
        if (last && !follow_final && !out->must_dir) { memcpy(out->name, comp, clen + 1); break; }
        struct stat st;
        if (fstatat(CUR(), comp, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (last && errno == ENOENT) { memcpy(out->name, comp, clen + 1); break; }
            rc = fs_code(errno);
            goto fail;
        }
        if (S_ISLNK(st.st_mode)) {
            if (++hops > MAX_SYMLINK_HOPS) { rc = FS_LOOP; goto fail; }
            char next[PATH_BUF];
            ssize_t n = readlinkat(CUR(), comp, next, sizeof next - 1);
            if (n < 0) { rc = fs_code(errno); goto fail; }
            if (n == 0) { rc = FS_NO_ENTRY; goto fail; }
            if (next[0] == '/') { rc = FS_NOT_PERMITTED; goto fail; }
            /* continue with target + "/" + rest of the path */
            size_t rlen = strlen(buf + after), tl = (size_t)n;
            if (tl + 1 + rlen + 1 > sizeof next) { rc = FS_NAME_TOO_LONG; goto fail; }
            if (rlen) { next[tl++] = '/'; memcpy(next + tl, buf + after, rlen); tl += rlen; }
            next[tl] = 0;
            memcpy(buf, next, tl + 1);
            pos = 0;
            continue;
        }
        if (last) { memcpy(out->name, comp, clen + 1); break; }
        if (!S_ISDIR(st.st_mode)) { rc = FS_NOT_DIRECTORY; goto fail; }
        if (depth >= MAX_PATH_DEPTH) { rc = FS_NAME_TOO_LONG; goto fail; }
        int nfd = openat(CUR(), comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0) { rc = errno == ELOOP ? FS_NOT_PERMITTED : fs_code(errno); goto fail; }
        stack[depth++] = nfd;
    }
#undef CUR
    for (int i = 0; i + 1 < depth; i++) close(stack[i]);
    out->dirfd = depth ? stack[depth - 1] : root;
    out->owned = depth > 0;
    return RESOLVED;
fail:
    for (int i = 0; i < depth; i++) close(stack[i]);
    return rc;
}

/* Resolve `path` below directory descriptor `o`, or write the error and return. */
#define RESOLVE(o, path, follow, r) do { \
        if (!(o)->is_dir) return fs_err(out, FS_NOT_DIRECTORY); \
        uint32_t c_ = resolve((o)->fd, path, follow, r); \
        if (c_ != RESOLVED) return fs_err(out, c_); \
    } while (0)
/* Operations that change a directory need mutate-directory. */
#define MUTATE(o) do { if ((o)->is_dir && !((o)->flags & DF_MUTATE)) return fs_err(out, FS_READ_ONLY); } while (0)

static uint32_t get_directories(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)in;
    put32(out, (uint32_t)w->npre);
    for (int i = 0; i < w->npre; i++) {
        int fd = fcntl(w->pre[i].fd, F_DUPFD_CLOEXEC, 3);
        if (fd < 0) return trap(w, "cannot duplicate a preopened directory");
        uint32_t rc = put_obj(w, out, (Obj){.kind = O_DESC, .fd = fd, .own_fd = 1, .is_dir = 1,
                                           .flags = DF_READ | DF_WRITE | DF_MUTATE});
        if (rc) return rc;
        put_text(out, w->pre[i].name, strlen(w->pre[i].name));
    }
    return 0;
}

static uint32_t via_stream(WasiP2 *w, CwReader *in, CwBuf *out, ObjKind kind, int append) {
    SELF(O_DESC);
    uint64_t off = append ? 0 : get64(in);
    if (o->is_dir) return fs_err(out, FS_IS_DIRECTORY);
    if (!(o->flags & (kind == O_IN ? DF_READ : DF_WRITE))) return fs_err(out, FS_BAD_DESCRIPTOR);
    Obj s = {.kind = kind, .own_fd = 1, .positioned = 1, .off = off};
    s.append = (uint8_t)append;
    s.fd = fcntl(o->fd, F_DUPFD_CLOEXEC, 3);
    if (s.fd < 0) return fs_err(out, fs_code(errno));
    struct stat st;
    if (fstat(s.fd, &st) || !(S_ISREG(st.st_mode) || S_ISBLK(st.st_mode))) s.positioned = 0;
    put32(out, 0);
    return put_obj(w, out, s);
}
static uint32_t d_read_stream(WasiP2 *w, CwReader *in, CwBuf *out) { return via_stream(w, in, out, O_IN, 0); }
static uint32_t d_write_stream(WasiP2 *w, CwReader *in, CwBuf *out) { return via_stream(w, in, out, O_OUT, 0); }
static uint32_t d_append_stream(WasiP2 *w, CwReader *in, CwBuf *out) { return via_stream(w, in, out, O_OUT, 1); }

static uint32_t d_advise(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    uint64_t off = get64(in), len = get64(in);
    uint32_t a = get32(in);
    if (o->is_dir) return fs_err(out, FS_BAD_DESCRIPTOR);
    if (off > INT64_MAX || len > INT64_MAX) return fs_err(out, FS_INVALID);
#if defined(__linux__)
    static const int adv[] = {POSIX_FADV_NORMAL, POSIX_FADV_SEQUENTIAL, POSIX_FADV_RANDOM,
                              POSIX_FADV_WILLNEED, POSIX_FADV_DONTNEED, POSIX_FADV_NOREUSE};
    int e = posix_fadvise(o->fd, (off_t)off, (off_t)len, adv[a < 6 ? a : 0]);
    if (e) return fs_err(out, fs_code(e));
#else
    (void)a; /* advisory only */
#endif
    put32(out, 0);
    return 0;
}

static uint32_t d_sync(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    int r = fsync(o->fd);
    return fs_unit(out, r != 0 && errno != EINVAL && errno != EROFS);
}

static uint32_t d_get_flags(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    put32(out, 0);
    put32(out, o->flags);
    return 0;
}

static uint32_t d_get_type(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    struct stat st;
    if (fstat(o->fd, &st)) return fs_err(out, fs_code(errno));
    put32(out, 0);
    put32(out, type_of(st.st_mode));
    return 0;
}

static uint32_t d_set_size(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    uint64_t n = get64(in);
    if (o->is_dir) return fs_err(out, FS_IS_DIRECTORY);
    if (!(o->flags & DF_WRITE)) return fs_err(out, FS_BAD_DESCRIPTOR);
    if (n > INT64_MAX) return fs_err(out, FS_INVALID);
    int r;
    do r = ftruncate(o->fd, (off_t)n);
    while (r && errno == EINTR);
    return fs_unit(out, r);
}

/* new-timestamp: 0 no-change, 1 now, 2 timestamp(datetime). Returns 0 or an error-code + 1. */
static uint32_t get_times(CwReader *in, struct timespec ts[2]) {
    uint32_t bad = 0;
    for (int i = 0; i < 2; i++) {
        uint32_t c = get32(in);
        ts[i].tv_sec = 0;
        ts[i].tv_nsec = c == 0 ? UTIME_OMIT : UTIME_NOW;
        if (c == 2) {
            uint64_t s = get64(in);
            uint32_t ns = get32(in);
            if (s > INT64_MAX || ns >= 1000000000u) bad = FS_INVALID + 1u;
            else { ts[i].tv_sec = (time_t)s; ts[i].tv_nsec = (long)ns; }
        }
    }
    return bad;
}

static uint32_t d_set_times(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    struct timespec ts[2];
    uint32_t bad = get_times(in, ts);
    if (bad) return fs_err(out, bad - 1);
    if (!(o->flags & (DF_WRITE | DF_MUTATE))) return fs_err(out, FS_NOT_PERMITTED);
    return fs_unit(out, futimens(o->fd, ts));
}

static uint32_t d_read(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    uint64_t len = get64(in), off = get64(in);
    if (o->is_dir) return fs_err(out, FS_IS_DIRECTORY);
    if (!(o->flags & DF_READ)) return fs_err(out, FS_BAD_DESCRIPTOR);
    if (off > INT64_MAX) return fs_err(out, FS_INVALID);
    size_t n = len > READ_CHUNK ? READ_CHUNK : (size_t)len, at = out->len;
    put32(out, 0);
    put32(out, 0);
    uint8_t *dst = cw_buf_room(out, n);
    if (!dst) return trap(w, "out of memory");
    ssize_t r;
    do r = pread(o->fd, dst, n, (off_t)off);
    while (r < 0 && errno == EINTR);
    if (r < 0) { out->len = at; return fs_err(out, fs_code(errno)); }
    uint32_t v = (uint32_t)r;
    memcpy(out->p + at + 4, &v, 4);
    out->len += (size_t)r;
    put8(out, r == 0 && n != 0);
    return 0;
}

static uint32_t d_write(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    Bytes b = get_bytes(in);
    uint64_t off = get64(in);
    if (o->is_dir) return fs_err(out, FS_IS_DIRECTORY);
    if (!(o->flags & DF_WRITE)) return fs_err(out, FS_BAD_DESCRIPTOR);
    if (off > INT64_MAX) return fs_err(out, FS_INVALID);
    ssize_t r;
    do r = b.n ? pwrite(o->fd, b.p, b.n, (off_t)off) : 0;
    while (r < 0 && errno == EINTR);
    if (r < 0) return fs_err(out, fs_code(errno));
    put32(out, 0);
    put64(out, (uint64_t)r);
    return 0;
}

static uint32_t d_read_directory(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    if (!o->is_dir) return fs_err(out, FS_NOT_DIRECTORY);
    int fd = openat(o->fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return fs_err(out, fs_code(errno));
    DIR *d = fdopendir(fd);
    if (!d) { int e = errno; close(fd); return fs_err(out, fs_code(e)); }
    put32(out, 0);
    return put_obj(w, out, (Obj){.kind = O_DIRS, .fd = -1, .dir = d});
}

static uint32_t dirs_next(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DIRS);
    struct dirent *e;
    do { errno = 0; e = readdir(o->dir); }
    while (e && (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0));
    if (!e) {
        if (errno) return fs_err(out, fs_code(errno));
        put32(out, 0);
        put32(out, 0);
        return 0;
    }
    uint32_t t = DT2_UNKNOWN;
    struct stat st;
    switch (e->d_type) {
    case DT_REG: t = DT2_REG; break;
    case DT_DIR: t = DT2_DIR; break;
    case DT_LNK: t = DT2_LNK; break;
    default: if (fstatat(dirfd(o->dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) t = type_of(st.st_mode);
    }
    put32(out, 0);
    put32(out, 1);
    put32(out, t);
    put_text(out, e->d_name, strlen(e->d_name));
    return 0;
}

static uint32_t d_mkdir(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    Bytes path = get_bytes(in);
    MUTATE(o);
    Resolved r;
    RESOLVE(o, path, 0, &r);
    int x = mkdirat(r.dirfd, r.name, 0777);
    resolved_close(&r);
    return fs_unit(out, x);
}

static void put_stat(CwBuf *out, const struct stat *st) {
    put32(out, 0);
    put32(out, type_of(st->st_mode));
    put64(out, (uint64_t)st->st_nlink);
    put64(out, (uint64_t)st->st_size);
    put32(out, 1); put_datetime(out, ST_ATIM(*st));
    put32(out, 1); put_datetime(out, ST_MTIM(*st));
    put32(out, 1); put_datetime(out, ST_CTIM(*st));
}

static uint32_t d_stat(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    struct stat st;
    if (fstat(o->fd, &st)) return fs_err(out, fs_code(errno));
    put_stat(out, &st);
    return 0;
}

/* lstat of a resolved path; a trailing slash requires a directory. Returns RESOLVED or an error-code. */
static uint32_t stat_path(int root, uint32_t pflags, Bytes path, struct stat *st) {
    Resolved r;
    uint32_t c = resolve(root, path, pflags & 1u, &r);
    if (c != RESOLVED) return c;
    int x = fstatat(r.dirfd, r.name, st, AT_SYMLINK_NOFOLLOW);
    resolved_close(&r);
    if (x) return fs_code(errno);
    return r.must_dir && !S_ISDIR(st->st_mode) ? FS_NOT_DIRECTORY : RESOLVED;
}

static uint32_t d_stat_at(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    uint32_t pf = get32(in);
    Bytes path = get_bytes(in);
    if (!o->is_dir) return fs_err(out, FS_NOT_DIRECTORY);
    struct stat st;
    uint32_t c = stat_path(o->fd, pf, path, &st);
    if (c != RESOLVED) return fs_err(out, c);
    put_stat(out, &st);
    return 0;
}

static uint32_t d_set_times_at(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    uint32_t pf = get32(in);
    Bytes path = get_bytes(in);
    struct timespec ts[2];
    uint32_t bad = get_times(in, ts);
    if (bad) return fs_err(out, bad - 1);
    MUTATE(o);
    Resolved r;
    RESOLVE(o, path, pf & 1u, &r);
    int x = utimensat(r.dirfd, r.name, ts, AT_SYMLINK_NOFOLLOW);
    resolved_close(&r);
    return fs_unit(out, x);
}

static uint32_t d_link_at(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    uint32_t pf = get32(in);
    Bytes from = get_bytes(in);
    Obj *to = obj_get(w, get32(in), O_DESC);
    Bytes dst = get_bytes(in);
    if (!to) return trap(w, "stale host resource");
    if (pf & 1u) return fs_err(out, FS_INVALID); /* a hard link names the file itself, as in wasi-libc */
    MUTATE(o);
    MUTATE(to);
    Resolved a, b;
    RESOLVE(o, from, 0, &a);
    uint32_t c = to->is_dir ? resolve(to->fd, dst, 0, &b) : FS_NOT_DIRECTORY;
    if (c != RESOLVED) { resolved_close(&a); return fs_err(out, c); }
    int x = linkat(a.dirfd, a.name, b.dirfd, b.name, 0);
    resolved_close(&a);
    resolved_close(&b);
    return fs_unit(out, x);
}

static uint32_t d_open_at(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    uint32_t pf = get32(in);
    Bytes path = get_bytes(in);
    uint32_t of = get32(in), df = get32(in);
    int mutate = (o->flags & DF_MUTATE) != 0;
    if (!mutate && ((of & (OPEN_CREATE | OPEN_TRUNCATE)) || (df & (DF_WRITE | DF_MUTATE)))) return fs_err(out, FS_READ_ONLY);
    Resolved r;
    RESOLVE(o, path, pf & 1u, &r);
    if ((of & OPEN_DIRECTORY) && (of & (OPEN_CREATE | OPEN_EXCLUSIVE | OPEN_TRUNCATE))) {
        resolved_close(&r);
        return fs_err(out, FS_INVALID);
    }
    /* O_NOFOLLOW: a final symlink was expanded above, or must not be followed */
    int fl = O_CLOEXEC | O_NOFOLLOW;
    if (of & OPEN_DIRECTORY) fl |= O_DIRECTORY | O_RDONLY;
    else if (df & DF_WRITE) fl |= (df & DF_READ) ? O_RDWR : O_WRONLY;
    else fl |= O_RDONLY;
    if (of & OPEN_CREATE) fl |= O_CREAT;
    if (of & OPEN_EXCLUSIVE) fl |= O_EXCL;
    if (of & OPEN_TRUNCATE) {
        fl |= O_TRUNC;
        if ((fl & O_ACCMODE) == O_RDONLY) fl = (fl & ~O_ACCMODE) | O_RDWR;
    }
    if (r.must_dir) fl |= O_DIRECTORY;
    if (df & DF_FILE_SYNC) fl |= O_SYNC;
#ifdef O_DSYNC
    if (df & DF_DATA_SYNC) fl |= O_DSYNC;
#endif
    fl |= O_NONBLOCK; /* opening a FIFO must not hang the host; regular files ignore it */
    int fd;
    do fd = openat(r.dirfd, r.name, fl, 0666);
    while (fd < 0 && errno == EINTR);
    resolved_close(&r);
    if (fd < 0) return fs_err(out, fs_code(errno));
    struct stat st;
    if (fstat(fd, &st)) { int e = errno; close(fd); return fs_err(out, fs_code(e)); }
    int dir = S_ISDIR(st.st_mode);
    uint32_t flags = df & (DF_READ | DF_WRITE | DF_FILE_SYNC | DF_DATA_SYNC | DF_READ_SYNC);
    if (dir) flags = DF_READ | (mutate ? (df & DF_MUTATE) : 0u);
    put32(out, 0);
    return put_obj(w, out, (Obj){.kind = O_DESC, .fd = fd, .own_fd = 1, .is_dir = (uint8_t)dir, .flags = flags});
}

static uint32_t d_readlink_at(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    Bytes path = get_bytes(in);
    Resolved r;
    RESOLVE(o, path, 0, &r);
    char target[PATH_BUF];
    ssize_t n = readlinkat(r.dirfd, r.name, target, sizeof target);
    resolved_close(&r);
    if (n < 0) return fs_err(out, fs_code(errno));
    if (n > 0 && target[0] == '/') return fs_err(out, FS_NOT_PERMITTED); /* never disclose host paths */
    put32(out, 0);
    put_text(out, target, (size_t)n);
    return 0;
}

static uint32_t d_unlink(WasiP2 *w, CwReader *in, CwBuf *out, int dir) {
    SELF(O_DESC);
    Bytes path = get_bytes(in);
    MUTATE(o);
    Resolved r;
    RESOLVE(o, path, 0, &r);
    int must_dir = r.must_dir && !dir;
    struct stat st;
    int x = 0;
    errno = 0;
    if (!dir && fstatat(r.dirfd, r.name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISDIR(st.st_mode)) { x = -1; errno = EISDIR; } /* EPERM on some hosts */
        else if (must_dir) { x = -1; errno = ENOTDIR; }
    }
    if (!x) x = unlinkat(r.dirfd, r.name, dir ? AT_REMOVEDIR : 0);
    resolved_close(&r);
    return fs_unit(out, x);
}
static uint32_t d_rmdir(WasiP2 *w, CwReader *in, CwBuf *out) { return d_unlink(w, in, out, 1); }
static uint32_t d_unlink_file(WasiP2 *w, CwReader *in, CwBuf *out) { return d_unlink(w, in, out, 0); }

static uint32_t d_rename_at(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    Bytes from = get_bytes(in);
    Obj *to = obj_get(w, get32(in), O_DESC);
    Bytes dst = get_bytes(in);
    if (!to) return trap(w, "stale host resource");
    MUTATE(o);
    MUTATE(to);
    Resolved a, b;
    RESOLVE(o, from, 0, &a);
    uint32_t c = to->is_dir ? resolve(to->fd, dst, 0, &b) : FS_NOT_DIRECTORY;
    if (c != RESOLVED) { resolved_close(&a); return fs_err(out, c); }
    int x = renameat(a.dirfd, a.name, b.dirfd, b.name);
    resolved_close(&a);
    resolved_close(&b);
    return fs_unit(out, x);
}

static uint32_t d_symlink_at(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    Bytes target = get_bytes(in), path = get_bytes(in);
    MUTATE(o);
    if (target.n == 0) return fs_err(out, FS_NO_ENTRY);
    if (target.n >= PATH_BUF) return fs_err(out, FS_NAME_TOO_LONG);
    if (memchr(target.p, 0, target.n)) return fs_err(out, FS_INVALID);
    if (target.p[0] == '/') return fs_err(out, FS_NOT_PERMITTED);
    char t[PATH_BUF];
    memcpy(t, target.p, target.n);
    t[target.n] = 0;
    Resolved r;
    RESOLVE(o, path, 0, &r);
    int x = symlinkat(t, r.dirfd, r.name);
    resolved_close(&r);
    return fs_unit(out, x);
}

static uint32_t d_is_same(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    Obj *q = obj_get(w, get32(in), O_DESC);
    if (!q) return trap(w, "stale host resource");
    struct stat a, b;
    put8(out, fstat(o->fd, &a) == 0 && fstat(q->fd, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino);
    return 0;
}

static uint64_t mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * 0xff51afd7ed558ccdull;
    return h ^ (h >> 32);
}
static void put_hash(CwBuf *out, const struct stat *st) {
    uint64_t a = mix(mix(0x9e3779b97f4a7c15ull, (uint64_t)st->st_dev), (uint64_t)st->st_ino);
    uint64_t b = mix(mix(mix(a, (uint64_t)st->st_size), (uint64_t)ST_MTIM(*st).tv_sec), (uint64_t)ST_MTIM(*st).tv_nsec);
    put32(out, 0);
    put64(out, a);
    put64(out, b);
}
static uint32_t d_hash(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    struct stat st;
    if (fstat(o->fd, &st)) return fs_err(out, fs_code(errno));
    put_hash(out, &st);
    return 0;
}
static uint32_t d_hash_at(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_DESC);
    uint32_t pf = get32(in);
    Bytes path = get_bytes(in);
    if (!o->is_dir) return fs_err(out, FS_NOT_DIRECTORY);
    struct stat st;
    uint32_t c = stat_path(o->fd, pf, path, &st);
    if (c != RESOLVED) return fs_err(out, c);
    put_hash(out, &st);
    return 0;
}

static uint32_t fs_error_code(WasiP2 *w, CwReader *in, CwBuf *out) {
    SELF(O_ERROR);
    put32(out, 1);
    put32(out, fs_code(o->err));
    return 0;
}

/* ---- wasi:sockets: linked, never granted ---- */
static uint32_t get_network(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)in;
    return put_obj(w, out, (Obj){.kind = O_NETWORK, .fd = -1});
}
static uint32_t no_socket(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)w; (void)in;
    return fs_err(out, NET_NOT_SUPPORTED);
}
static uint32_t no_lookup(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)w; (void)in;
    return fs_err(out, NET_PERMANENT_RESOLVER_FAILURE);
}
/* Methods of resources that are never created. */
static uint32_t unreachable_method(WasiP2 *w, CwReader *in, CwBuf *out) {
    (void)in; (void)out;
    return trap(w, "sockets are not available");
}

/* ---- function table ---- */
#define M(r, n) "[method]" r "." n
static const struct { const char *iface, *name; WasiP2Fn fn; } FNS[] = {
    {"wasi:io/error", M("error", "to-debug-string"), error_string},
    {"wasi:io/poll", M("pollable", "ready"), pollable_is_ready},
    {"wasi:io/poll", M("pollable", "block"), pollable_block},
    {"wasi:io/poll", "poll", poll_list},
    {"wasi:io/streams", M("input-stream", "read"), in_read_},
    {"wasi:io/streams", M("input-stream", "blocking-read"), in_blocking_read},
    {"wasi:io/streams", M("input-stream", "skip"), in_skip},
    {"wasi:io/streams", M("input-stream", "blocking-skip"), in_blocking_skip},
    {"wasi:io/streams", M("input-stream", "subscribe"), in_subscribe},
    {"wasi:io/streams", M("output-stream", "check-write"), out_check_write},
    {"wasi:io/streams", M("output-stream", "write"), out_write_},
    {"wasi:io/streams", M("output-stream", "blocking-write-and-flush"), out_write_flush},
    {"wasi:io/streams", M("output-stream", "flush"), out_flush},
    {"wasi:io/streams", M("output-stream", "blocking-flush"), out_flush},
    {"wasi:io/streams", M("output-stream", "subscribe"), out_subscribe},
    {"wasi:io/streams", M("output-stream", "write-zeroes"), out_zeroes},
    {"wasi:io/streams", M("output-stream", "blocking-write-zeroes-and-flush"), out_zeroes_flush},
    {"wasi:io/streams", M("output-stream", "splice"), out_splice},
    {"wasi:io/streams", M("output-stream", "blocking-splice"), out_blocking_splice},
    {"wasi:clocks/monotonic-clock", "now", mono_now},
    {"wasi:clocks/monotonic-clock", "resolution", mono_resolution},
    {"wasi:clocks/monotonic-clock", "subscribe-instant", mono_at},
    {"wasi:clocks/monotonic-clock", "subscribe-duration", mono_after},
    {"wasi:clocks/wall-clock", "now", wall_now},
    {"wasi:clocks/wall-clock", "resolution", wall_resolution},
    {"wasi:random/random", "get-random-bytes", random_bytes},
    {"wasi:random/random", "get-random-u64", random_u64},
    {"wasi:random/insecure", "get-insecure-random-bytes", random_bytes},
    {"wasi:random/insecure", "get-insecure-random-u64", random_u64},
    {"wasi:random/insecure-seed", "insecure-seed", random_seed},
    {"wasi:cli/environment", "get-environment", env_get},
    {"wasi:cli/environment", "get-arguments", args_get},
    {"wasi:cli/environment", "initial-cwd", none},
    {"wasi:cli/exit", "exit", exit_result},
    {"wasi:cli/exit", "exit-with-code", exit_code},
    {"wasi:cli/stdin", "get-stdin", get_stdin},
    {"wasi:cli/stdout", "get-stdout", get_stdout},
    {"wasi:cli/stderr", "get-stderr", get_stderr},
    {"wasi:cli/terminal-stdin", "get-terminal-stdin", term_stdin},
    {"wasi:cli/terminal-stdout", "get-terminal-stdout", term_stdout},
    {"wasi:cli/terminal-stderr", "get-terminal-stderr", term_stderr},
    {"wasi:filesystem/preopens", "get-directories", get_directories},
    {"wasi:filesystem/types", "filesystem-error-code", fs_error_code},
    {"wasi:filesystem/types", M("directory-entry-stream", "read-directory-entry"), dirs_next},
    {"wasi:filesystem/types", M("descriptor", "read-via-stream"), d_read_stream},
    {"wasi:filesystem/types", M("descriptor", "write-via-stream"), d_write_stream},
    {"wasi:filesystem/types", M("descriptor", "append-via-stream"), d_append_stream},
    {"wasi:filesystem/types", M("descriptor", "advise"), d_advise},
    {"wasi:filesystem/types", M("descriptor", "sync-data"), d_sync},
    {"wasi:filesystem/types", M("descriptor", "get-flags"), d_get_flags},
    {"wasi:filesystem/types", M("descriptor", "get-type"), d_get_type},
    {"wasi:filesystem/types", M("descriptor", "set-size"), d_set_size},
    {"wasi:filesystem/types", M("descriptor", "set-times"), d_set_times},
    {"wasi:filesystem/types", M("descriptor", "read"), d_read},
    {"wasi:filesystem/types", M("descriptor", "write"), d_write},
    {"wasi:filesystem/types", M("descriptor", "read-directory"), d_read_directory},
    {"wasi:filesystem/types", M("descriptor", "sync"), d_sync},
    {"wasi:filesystem/types", M("descriptor", "create-directory-at"), d_mkdir},
    {"wasi:filesystem/types", M("descriptor", "stat"), d_stat},
    {"wasi:filesystem/types", M("descriptor", "stat-at"), d_stat_at},
    {"wasi:filesystem/types", M("descriptor", "set-times-at"), d_set_times_at},
    {"wasi:filesystem/types", M("descriptor", "link-at"), d_link_at},
    {"wasi:filesystem/types", M("descriptor", "open-at"), d_open_at},
    {"wasi:filesystem/types", M("descriptor", "readlink-at"), d_readlink_at},
    {"wasi:filesystem/types", M("descriptor", "remove-directory-at"), d_rmdir},
    {"wasi:filesystem/types", M("descriptor", "rename-at"), d_rename_at},
    {"wasi:filesystem/types", M("descriptor", "symlink-at"), d_symlink_at},
    {"wasi:filesystem/types", M("descriptor", "unlink-file-at"), d_unlink_file},
    {"wasi:filesystem/types", M("descriptor", "is-same-object"), d_is_same},
    {"wasi:filesystem/types", M("descriptor", "metadata-hash"), d_hash},
    {"wasi:filesystem/types", M("descriptor", "metadata-hash-at"), d_hash_at},
    {"wasi:sockets/instance-network", "instance-network", get_network},
    {"wasi:sockets/network", "network-error-code", none},
    {"wasi:sockets/ip-name-lookup", "resolve-addresses", no_lookup},
    {"wasi:sockets/tcp-create-socket", "create-tcp-socket", no_socket},
    {"wasi:sockets/udp-create-socket", "create-udp-socket", no_socket},
};

static int same(const char *z, const char *s, size_t n) { return strlen(z) == n && memcmp(z, s, n) == 0; }

WasiP2Fn wasi_p2_find(const char *iface, size_t iface_len, const char *name, size_t name_len) {
    for (size_t i = 0; i < sizeof FNS / sizeof *FNS; i++)
        if (same(FNS[i].iface, iface, iface_len) && same(FNS[i].name, name, name_len)) return FNS[i].fn;
    static const char sockets[] = "wasi:sockets/", method[] = "[method]";
    if (iface_len > sizeof sockets - 1 && memcmp(iface, sockets, sizeof sockets - 1) == 0 &&
        name_len > sizeof method - 1 && memcmp(name, method, sizeof method - 1) == 0) return unreachable_method;
    return NULL;
}

uint32_t wasi_p2_call(WasiP2 *w, WasiP2Fn fn, const uint8_t *in, size_t in_len, CwBuf *out) {
    w->calls++;
    CwReader r = {in, in + in_len, 0};
    uint32_t rc = fn(w, &r, out);
    if (!rc && r.bad) rc = trap(w, "malformed argument");
    if (!rc && out->oom) rc = trap(w, "out of memory");
    return rc;
}

/* ---- lifecycle ---- */
static char **dup_strv(int n, const char *const *v) {
    char **r = calloc((size_t)n + 1, sizeof *r);
    for (int i = 0; r && i < n; i++) {
        if (!(r[i] = strdup(v[i]))) {
            while (i--) free(r[i]);
            free(r);
            return NULL;
        }
    }
    return r;
}
static void free_strv(char **v, int n) {
    for (int i = 0; v && i < n; i++) free(v[i]);
    free(v);
}

WasiP2 *wasi_p2_new(const WasiP1Config *cfg, char *err, size_t err_len) {
    WasiP2 *w = calloc(1, sizeof *w);
    if (!w) { snprintf(err, err_len, "out of memory"); return NULL; }
    w->argc = cfg->argc;
    w->envc = cfg->envc;
    w->argv = dup_strv(cfg->argc, cfg->argv);
    w->envp = dup_strv(cfg->envc, cfg->envp);
    w->std[0] = cfg->stdin_fd;
    w->std[1] = cfg->stdout_fd;
    w->std[2] = cfg->stderr_fd;
    w->pre = calloc((size_t)cfg->npreopens + 1, sizeof *w->pre);
    if (!w->argv || !w->envp || !w->pre) { snprintf(err, err_len, "out of memory"); goto fail; }
    for (int i = 0; i < cfg->npreopens; i++) {
        int fd = open(cfg->preopen_host[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) {
            snprintf(err, err_len, "failed to open directory '%s': %s", cfg->preopen_host[i], strerror(errno));
            goto fail;
        }
        w->pre[w->npre].fd = fd;
        w->pre[w->npre].name = strdup(cfg->preopen_guest[i] ? cfg->preopen_guest[i] : cfg->preopen_host[i]);
        if (!w->pre[w->npre++].name) { snprintf(err, err_len, "out of memory"); goto fail; }
    }
    return w;
fail:
    wasi_p2_free(w);
    return NULL;
}

void wasi_p2_free(WasiP2 *w) {
    if (!w) return;
    for (uint32_t i = 1; i <= w->nobj; i++) wasi_p2_drop(w, i);
    free(w->obj);
    for (int i = 0; i < w->npre; i++) { close(w->pre[i].fd); free(w->pre[i].name); }
    free(w->pre);
    free_strv(w->argv, w->argc);
    free_strv(w->envp, w->envc);
    free(w);
}

int wasi_p2_exited(const WasiP2 *w, uint32_t *code) {
    if (w->exited && code) *code = w->code;
    return w->exited;
}
const char *wasi_p2_trap_reason(const WasiP2 *w) { return w->trap ? w->trap : "host function failed"; }
uint64_t wasi_p2_calls(const WasiP2 *w) { return w->calls; }
uint32_t wasi_p2_live(const WasiP2 *w) { return w->live; }
