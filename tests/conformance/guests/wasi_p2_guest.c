/* Freestanding guest for tests/conformance/test_wasi_p2.py: calls the WASI Preview 2 interfaces
 * directly through their canonical core signatures (no libc, no adapter), selected by argv[1].
 * Built with: zig cc --target=wasm32-freestanding -O2 -nostdlib, then linked into a component by
 * component_encoder.py. */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef int i32;
typedef unsigned long long u64;

#define IMPORT(mod, name) __attribute__((import_module(mod), import_name(name)))
#define EXPORT(name) __attribute__((export_name(name)))

IMPORT("wasi:io/error", "[method]error.to-debug-string") void error_debug(i32, void *);
IMPORT("wasi:io/error", "[resource-drop]error") void error_drop(i32);
IMPORT("wasi:io/poll", "[method]pollable.ready") i32 pollable_ready(i32);
IMPORT("wasi:io/poll", "[method]pollable.block") void pollable_block(i32);
IMPORT("wasi:io/poll", "poll") void poll_list(const i32 *, u32, void *);
IMPORT("wasi:io/poll", "[resource-drop]pollable") void pollable_drop(i32);
IMPORT("wasi:io/streams", "[method]input-stream.read") void in_read(i32, u64, void *);
IMPORT("wasi:io/streams", "[method]input-stream.blocking-read") void in_blocking_read(i32, u64, void *);
IMPORT("wasi:io/streams", "[method]input-stream.skip") void in_skip(i32, u64, void *);
IMPORT("wasi:io/streams", "[method]input-stream.blocking-skip") void in_blocking_skip(i32, u64, void *);
IMPORT("wasi:io/streams", "[method]input-stream.subscribe") i32 in_subscribe(i32);
IMPORT("wasi:io/streams", "[resource-drop]input-stream") void in_drop(i32);
IMPORT("wasi:io/streams", "[method]output-stream.check-write") void out_check(i32, void *);
IMPORT("wasi:io/streams", "[method]output-stream.write") void out_write(i32, const void *, u32, void *);
IMPORT("wasi:io/streams", "[method]output-stream.blocking-write-and-flush") void out_write_flush(i32, const void *, u32, void *);
IMPORT("wasi:io/streams", "[method]output-stream.flush") void out_flush(i32, void *);
IMPORT("wasi:io/streams", "[method]output-stream.blocking-flush") void out_blocking_flush(i32, void *);
IMPORT("wasi:io/streams", "[method]output-stream.subscribe") i32 out_subscribe(i32);
IMPORT("wasi:io/streams", "[method]output-stream.write-zeroes") void out_zeroes(i32, u64, void *);
IMPORT("wasi:io/streams", "[method]output-stream.blocking-write-zeroes-and-flush") void out_zeroes_flush(i32, u64, void *);
IMPORT("wasi:io/streams", "[method]output-stream.splice") void out_splice(i32, i32, u64, void *);
IMPORT("wasi:io/streams", "[method]output-stream.blocking-splice") void out_blocking_splice(i32, i32, u64, void *);
IMPORT("wasi:io/streams", "[resource-drop]output-stream") void out_drop(i32);
IMPORT("wasi:clocks/monotonic-clock", "now") u64 mono_now(void);
IMPORT("wasi:clocks/monotonic-clock", "resolution") u64 mono_resolution(void);
IMPORT("wasi:clocks/monotonic-clock", "subscribe-instant") i32 mono_at(u64);
IMPORT("wasi:clocks/monotonic-clock", "subscribe-duration") i32 mono_after(u64);
IMPORT("wasi:clocks/wall-clock", "now") void wall_now(void *);
IMPORT("wasi:clocks/wall-clock", "resolution") void wall_resolution(void *);
IMPORT("wasi:random/random", "get-random-bytes") void random_bytes(u64, void *);
IMPORT("wasi:random/random", "get-random-u64") u64 random_u64(void);
IMPORT("wasi:random/insecure", "get-insecure-random-bytes") void insecure_bytes(u64, void *);
IMPORT("wasi:random/insecure", "get-insecure-random-u64") u64 insecure_u64(void);
IMPORT("wasi:random/insecure-seed", "insecure-seed") void insecure_seed(void *);
IMPORT("wasi:cli/environment", "get-environment") void env_get(void *);
IMPORT("wasi:cli/environment", "get-arguments") void args_get(void *);
IMPORT("wasi:cli/environment", "initial-cwd") void cwd_get(void *);
IMPORT("wasi:cli/exit", "exit") void exit_result(i32);
IMPORT("wasi:cli/stdin", "get-stdin") i32 get_stdin(void);
IMPORT("wasi:cli/stdout", "get-stdout") i32 get_stdout(void);
IMPORT("wasi:cli/stderr", "get-stderr") i32 get_stderr(void);
IMPORT("wasi:cli/terminal-stdout", "get-terminal-stdout") void term_stdout(void *);
IMPORT("wasi:filesystem/preopens", "get-directories") void get_directories(void *);
#define D(n) IMPORT("wasi:filesystem/types", "[method]descriptor." n)
D("read-via-stream") void d_read_stream(i32, u64, void *);
D("write-via-stream") void d_write_stream(i32, u64, void *);
D("append-via-stream") void d_append_stream(i32, void *);
D("advise") void d_advise(i32, u64, u64, i32, void *);
D("sync-data") void d_sync_data(i32, void *);
D("get-flags") void d_get_flags(i32, void *);
D("get-type") void d_get_type(i32, void *);
D("set-size") void d_set_size(i32, u64, void *);
D("set-times") void d_set_times(i32, i32, u64, i32, i32, u64, i32, void *);
D("read") void d_read(i32, u64, u64, void *);
D("write") void d_write(i32, const void *, u32, u64, void *);
D("read-directory") void d_read_directory(i32, void *);
D("sync") void d_sync(i32, void *);
D("create-directory-at") void d_mkdir(i32, const void *, u32, void *);
D("stat") void d_stat(i32, void *);
D("stat-at") void d_stat_at(i32, i32, const void *, u32, void *);
D("set-times-at") void d_set_times_at(i32, i32, const void *, u32, i32, u64, i32, i32, u64, i32, void *);
D("link-at") void d_link_at(i32, i32, const void *, u32, i32, const void *, u32, void *);
D("open-at") void d_open_at(i32, i32, const void *, u32, i32, i32, void *);
D("readlink-at") void d_readlink_at(i32, const void *, u32, void *);
D("remove-directory-at") void d_rmdir(i32, const void *, u32, void *);
D("rename-at") void d_rename_at(i32, const void *, u32, i32, const void *, u32, void *);
D("symlink-at") void d_symlink_at(i32, const void *, u32, const void *, u32, void *);
D("unlink-file-at") void d_unlink(i32, const void *, u32, void *);
D("is-same-object") i32 d_is_same(i32, i32);
D("metadata-hash") void d_hash(i32, void *);
D("metadata-hash-at") void d_hash_at(i32, i32, const void *, u32, void *);
IMPORT("wasi:filesystem/types", "[method]directory-entry-stream.read-directory-entry") void dirs_next(i32, void *);
IMPORT("wasi:filesystem/types", "filesystem-error-code") void fs_error_code(i32, void *);
IMPORT("wasi:filesystem/types", "[resource-drop]descriptor") void d_drop(i32);
IMPORT("wasi:filesystem/types", "[resource-drop]directory-entry-stream") void dirs_drop(i32);
IMPORT("wasi:sockets/tcp-create-socket", "create-tcp-socket") void create_tcp(i32, void *);

/* ---- runtime ---- */
extern u8 __heap_base;
static u32 heap;
static u32 allocs;

EXPORT("cabi_realloc") void *cabi_realloc(void *old, u32 old_size, u32 align, u32 size) {
    (void)old; (void)old_size;
    allocs++;
    if (!heap) heap = (u32)&__heap_base;
    heap = (heap + align - 1) & ~(align - 1);
    u32 p = heap;
    heap += size;
    u32 need = (heap + 65535) / 65536, have = __builtin_wasm_memory_size(0);
    if (need > have && __builtin_wasm_memory_grow(0, need - have) == (unsigned long)-1) __builtin_trap();
    return (void *)p;
}

void *memset(void *d, int c, unsigned long n) { for (u8 *p = d; n--;) *p++ = (u8)c; return d; }
void *memcpy(void *d, const void *s, unsigned long n) { u8 *a = d; const u8 *b = s; while (n--) *a++ = *b++; return d; }

typedef struct { const char *p; u32 n; } Str;
static u32 len(const char *s) { u32 n = 0; while (s[n]) n++; return n; }
static int is(Str a, const char *b) { if (a.n != len(b)) return 0; for (u32 i = 0; i < a.n; i++) if (a.p[i] != b[i]) return 0; return 1; }

static i32 out;
static char line[4096];
static u32 used;
static void flush(void) {
    u32 r[3];
    if (used) out_write_flush(out, line, used, r);
    used = 0;
}
static void putn(const char *s, u32 n) { for (u32 i = 0; i < n; i++) { if (used == sizeof line) flush(); line[used++] = s[i]; } }
static void put(const char *s) { putn(s, len(s)); }
static void putu(u64 v) { char b[20]; int i = 20; do b[--i] = (char)('0' + v % 10); while (v /= 10); putn(b + i, 20 - (u32)i); }

static const char *const EC[] = {"access", "would-block", "already", "bad-descriptor", "busy", "deadlock", "quota", "exist",
    "file-too-large", "illegal-byte-sequence", "in-progress", "interrupted", "invalid", "io", "is-directory", "loop",
    "too-many-links", "message-size", "name-too-long", "no-device", "no-entry", "no-lock", "insufficient-memory",
    "insufficient-space", "not-directory", "not-empty", "not-recoverable", "unsupported", "no-tty", "no-such-device",
    "overflow", "not-permitted", "pipe", "read-only", "invalid-seek", "text-file-busy", "cross-device"};

/* "label: ok" / "label: <error-code>" for result<_, error-code> at r. Returns 1 when ok. */
static int report(const char *label, const u8 *r, u32 payload) {
    put(label);
    put(": ");
    if (r[0]) put(EC[r[payload]]); else put("ok");
    put("\n");
    return !r[0];
}
static void num(const char *label, u64 v) { put(label); put("="); putu(v); put("\n"); }

static _Alignas(8) u8 R[128];
static u32 u32at(u32 off) { return *(u32 *)(void *)(R + off); }
static u64 u64at(u32 off) { return *(u64 *)(void *)(R + off); }

#define P(s) (s), len(s)
enum { CREATE = 1, DIRECTORY = 2, EXCLUSIVE = 4, TRUNCATE = 8, READ = 1, WRITE = 2, MUTATE = 32 };

static i32 open_at(i32 dir, i32 follow, const char *path, i32 of, i32 fl) {
    d_open_at(dir, follow, P(path), of, fl, R);
    return R[0] ? -1 - (i32)R[4] : (i32)u32at(4);
}
static i32 must_open(i32 dir, const char *path, i32 of, i32 fl) {
    i32 d = open_at(dir, 1, path, of, fl);
    if (d < 0) { put("open "); put(path); put(" failed: "); put(EC[-1 - d]); put("\n"); flush(); __builtin_trap(); }
    return d;
}

/* Waits until the stream accepts data and returns the permit, as `write` requires. */
static u64 permit(i32 s) {
    i32 p = out_subscribe(s);
    pollable_block(p);
    pollable_drop(p);
    out_check(s, R);
    return R[0] ? 0 : u64at(8);
}

/* ---- commands ---- */
static void cmd_env(Str *args, u32 n) {
    num("argc", n);
    for (u32 i = 0; i < n; i++) { put("arg "); putn(args[i].p, args[i].n); put("\n"); }
    env_get(R);
    Str *e = (Str *)u32at(0);
    u32 ne = u32at(4);
    for (u32 i = 0; i < ne; i++) { put("env "); putn(e[2 * i].p, e[2 * i].n); put("="); putn(e[2 * i + 1].p, e[2 * i + 1].n); put("\n"); }
    term_stdout(R);
    num("terminal", R[0]);
    i32 err = get_stderr();
    out_write_flush(err, P("to stderr\n"), R);
    out_drop(err);
}

static void cmd_cat(int splice) {
    i32 in = get_stdin();
    u64 total = 0;
    for (;;) {
        if (splice) {
            out_blocking_splice(out, in, 1 << 20, R);
            if (R[0]) break;
            total += u64at(8);
            continue;
        }
        in_blocking_read(in, 4096, R);
        if (R[0]) break;
        const char *p = (const char *)u32at(4);
        u32 n = u32at(8);
        total += n;
        putn(p, n);
        heap = (u32)p; /* free */
    }
    num("\nclosed", R[splice ? 8 : 4]);
    num("total", total);
    in_read(in, 1, R);
    num("again", R[0] * 10 + R[4]);
    in_drop(in);
}

static void cmd_skip(void) {
    i32 in = get_stdin();
    i32 p = in_subscribe(in);
    pollable_block(p);
    num("ready", (u64)pollable_ready(p));
    pollable_drop(p);
    in_blocking_skip(in, 3, R);
    num("skipped", u64at(8));
    in_skip(in, 2, R);
    num("skipped", u64at(8));
    in_read(in, 0, R);
    num("empty", R[0] * 10 + u32at(8));
    in_blocking_read(in, 4, R);
    putn((const char *)u32at(4), u32at(8));
    put("\n");
    in_drop(in);
}

static void cmd_write(void) {
    flush();
    u64 n = permit(out);
    out_write(out, P("abc"), R);
    u32 a = R[0];
    out_write(out, P(""), R);
    a |= R[0];
    permit(out);
    out_zeroes(out, 4, R);
    a |= R[0];
    out_flush(out, R);
    a |= R[0];
    out_blocking_flush(out, R);
    a |= R[0];
    out_zeroes_flush(out, 2, R);
    a |= R[0];
    put("\n");
    num("permit", n >= 1);
    num("errors", a);
}

static void cmd_big(void) {
    u32 pages = 160; /* 10 MiB */
    u32 base = (u32)__builtin_wasm_memory_grow(0, pages) * 65536;
    u8 *p = (u8 *)base;
    for (u32 i = 0; i < pages * 65536; i += 4096) p[i] = (u8)(i >> 12);
    u64 sum = 0;
    for (u32 i = 0; i < 1 << 20; i += 4096) {
        for (u32 k = 0; k < 4096; k++) p[i + k] = (u8)('a' + (i / 4096 + k) % 26);
        out_write_flush(out, p + i, 4096, R);
        sum += R[0];
    }
    put("\n");
    num("errors", sum);
}

static void cmd_clocks(void) {
    u64 a = mono_now(), res = mono_resolution();
    num("resolution", res > 0 && res < 1000000000);
    i32 t = mono_after(20000000);
    num("early", (u64)pollable_ready(t));
    pollable_block(t);
    u64 b = mono_now();
    num("slept", b - a >= 20000000 && b - a < 10000000000ull);
    num("late", (u64)pollable_ready(t));
    i32 set[3] = {mono_after(3600000000000ull), mono_at(0), t};
    poll_list(set, 3, R);
    u32 *idx = (u32 *)u32at(0), n = u32at(4);
    u32 bad = n == 0; /* the hour-long timer (0) is never ready */
    for (u32 i = 0; i < n; i++) bad |= idx[i] != 1 && idx[i] != 2;
    num("poll ok", !bad);
    i32 far = mono_after(~0ull);
    num("far", (u64)pollable_ready(far));
    pollable_drop(far);
    for (int i = 0; i < 3; i++) pollable_drop(set[i]);
    wall_now(R);
    num("wall", u64at(0) > 1700000000 && u64at(0) < 10000000000ull && u32at(8) < 1000000000);
    wall_resolution(R);
    num("wall-resolution", u64at(0) == 0 && u32at(8) > 0);
}

static void cmd_random(void) {
    random_bytes(1 << 20, R);
    u8 *p = (u8 *)u32at(0);
    u32 bits = 0;
    for (u32 i = 0; i < 1 << 20; i++) bits += (u32)__builtin_popcount(p[i]);
    num("len", u32at(4));
    num("balanced", bits > 4100000 && bits < 4290000);
    num("u64", random_u64() != random_u64());
    insecure_bytes(16, R);
    num("insecure", u32at(4));
    num("insecure-u64", insecure_u64() != insecure_u64());
    insecure_seed(R);
    num("seed", u64at(0) != u64at(8));
    random_bytes(0, R);
    num("none", u32at(4));
}

static void print_stat(const char *label) {
    if (!report(label, R, 8)) return;
    put("  type="); putu(R[8]); put(" size="); putu(u64at(24)); put(" mtime="); putu(R[56] ? u64at(64) : 0); put("\n");
}

static void list_dir(i32 d) {
    d_read_directory(d, R);
    if (!report("read-directory", R, 4)) return;
    i32 s = (i32)u32at(4);
    u32 count = 0, dirs = 0, links = 0, sum = 0;
    for (;;) {
        dirs_next(s, R);
        if (R[0] || !R[4]) break;
        count++;
        dirs += R[8] == 3;
        links += R[8] == 5;
        const u8 *p = (const u8 *)u32at(12);
        for (u32 i = 0; i < u32at(16); i++) sum += p[i];
    }
    dirs_drop(s);
    put("  entries="); putu(count); put(" dirs="); putu(dirs); put(" links="); putu(links); put(" sum="); putu(sum); put("\n");
}

static void cmd_fs(i32 dir) {
    i32 f = must_open(dir, "pos.bin", CREATE | TRUNCATE, READ | WRITE);
    d_write(f, "ABCDEFGH", 8, 0, R);
    num("written", u64at(8));
    d_write(f, "xy", 2, 3, R);
    d_read(f, 100, 1, R);
    putn((const char *)u32at(4), u32at(8)); num(" eof", R[12]);
    d_read(f, 10, 8, R);
    num("at end: n", u32at(8)); num("eof", R[12]);
    d_set_size(f, 5, R); report("set-size", R, 1);
    d_append_stream(f, R);
    i32 s = (i32)u32at(4);
    out_write_flush(s, "++", 2, R);
    out_drop(s);
    d_write_stream(f, 1, R);
    s = (i32)u32at(4);
    num("permit", permit(s) >= 1);
    out_write(s, "!", 1, R);
    permit(s);
    out_zeroes(s, 1, R);
    out_blocking_flush(s, R);
    out_drop(s);
    d_read_stream(f, 0, R);
    s = (i32)u32at(4);
    in_blocking_read(s, 4, R);
    putn((const char *)u32at(4), 1); num(" n", u32at(8));
    in_blocking_read(s, 100, R);
    putn((const char *)u32at(4), u32at(8)); put("\n");
    in_blocking_read(s, 1, R);
    num("stream end", R[0] * 10 + R[4]);
    in_drop(s);
    d_advise(f, 0, 100, 2, R); report("advise", R, 1);
    d_sync_data(f, R); report("sync-data", R, 1);
    d_sync(f, R); report("sync", R, 1);
    d_get_flags(f, R); num("flags", R[1]);
    d_get_type(f, R); num("type", R[1]);
    d_set_times(f, 0, 0, 0, 2, 1000000000, 5, R); report("set-times", R, 1);
    d_stat(f, R); print_stat("stat");
    num("same", (u64)d_is_same(f, f)); num("same dir", (u64)d_is_same(f, dir));
    d_hash(f, R); u64 h = u64at(8);
    d_hash_at(dir, 0, P("pos.bin"), R); num("hash", h == u64at(8) && !R[0]);
    d_drop(f);

    d_mkdir(dir, P("sub"), R); report("mkdir", R, 1);
    d_mkdir(dir, P("sub"), R); report("mkdir again", R, 1);
    i32 sub = must_open(dir, "sub", DIRECTORY, READ | MUTATE);
    d_rename_at(dir, P("pos.bin"), sub, P("moved.bin"), R); report("rename", R, 1);
    d_link_at(sub, 0, P("moved.bin"), dir, P("hard"), R); report("link", R, 1);
    d_symlink_at(dir, P("sub/moved.bin"), P("soft"), R); report("symlink", R, 1);
    d_readlink_at(dir, P("soft"), R);
    putn((const char *)u32at(4), u32at(8)); put("\n");
    d_stat_at(dir, 0, P("soft"), R); num("lstat type", R[8]);
    d_stat_at(dir, 1, P("soft"), R); print_stat("stat soft");
    d_set_times_at(dir, 1, P("soft"), 0, 0, 0, 2, 77, 0, R); report("set-times-at", R, 1);
    d_stat_at(dir, 0, P("hard"), R); print_stat("stat hard");
    list_dir(dir);
    d_rmdir(dir, P("sub"), R); report("rmdir full", R, 1);
    d_unlink(dir, P("soft"), R); report("unlink link", R, 1);
    d_unlink(sub, P("moved.bin"), R); report("unlink", R, 1);
    d_unlink(dir, P("sub"), R); report("unlink dir", R, 1);
    d_rmdir(dir, P("hard"), R); report("rmdir file", R, 1);
    d_read_stream(sub, 0, R); report("stream of dir", R, 4);
    d_read(sub, 1, 0, R); report("read dir", R, 4);
    d_drop(sub);
    d_rmdir(dir, P("sub"), R); report("rmdir", R, 1);
    put("excl: "); put(EC[-1 - open_at(dir, 0, "hard", CREATE | EXCLUSIVE, WRITE)]); put("\n");
    put("missing: "); put(EC[-1 - open_at(dir, 0, "nope", 0, READ)]); put("\n");
    put("file as dir: "); put(EC[-1 - open_at(dir, 0, "hard", DIRECTORY, READ)]); put("\n");
    put("file/: "); put(EC[-1 - open_at(dir, 0, "hard/", 0, READ)]); put("\n");
    f = must_open(dir, "hard", 0, READ);
    d_write(f, "z", 1, 0, R); report("write read-only", R, 8);
    d_write_stream(f, 0, R); report("write stream read-only", R, 4);
    d_mkdir(f, P("x"), R); report("mkdir below file", R, 1);
    d_stat_at(f, 0, P("x"), R); report("stat below file", R, 8);
    d_drop(f);
    /* a directory opened without mutate-directory is read-only */
    i32 ro = must_open(dir, ".", DIRECTORY, READ);
    d_mkdir(ro, P("x"), R); report("ro mkdir", R, 1);
    d_unlink(ro, P("hard"), R); report("ro unlink", R, 1);
    put("ro create: "); put(EC[-1 - open_at(ro, 0, "x", CREATE, WRITE)]); put("\n");
    put("ro write: "); put(EC[-1 - open_at(ro, 0, "hard", 0, WRITE)]); put("\n");
    d_drop(ro);
}

static void cmd_escape(i32 dir) {
    static const char *const paths[] = {"../secret.txt", "sub/../../secret.txt", "./../secret.txt", "/etc/passwd", "escape_link/secret.txt",
        "abs_link/passwd", "escape_file", "sub/../sub/../../secret.txt", "..", "../sb", "../../../../../../etc/passwd", "escape_link/sb/input.txt",
        "//etc/passwd", "sub/up/../secret.txt"};
    d_mkdir(dir, P("sub"), R);
    d_symlink_at(dir, P(".."), P("sub/up"), R); report("symlink inside", R, 1);
    for (u32 i = 0; i < sizeof paths / sizeof *paths; i++) {
        i32 d = open_at(dir, 1, paths[i], 0, READ);
        put("open "); put(paths[i]); put(": "); put(d < 0 ? EC[-1 - d] : "ESCAPED"); put("\n");
        d_stat_at(dir, 1, P(paths[i]), R); report("  stat", R, 8);
        d_hash_at(dir, 1, P(paths[i]), R); report("  hash", R, 8);
    }
    put("open escape_file nofollow: "); put(EC[-1 - open_at(dir, 0, "escape_file", 0, READ)]); put("\n");
    put("create via escape_new: "); put(EC[-1 - open_at(dir, 1, "escape_new", CREATE, WRITE)]); put("\n");
    put("create ../x: "); put(EC[-1 - open_at(dir, 0, "../x", CREATE, WRITE)]); put("\n");
    d_rename_at(dir, P("input.txt"), dir, P("../stolen"), R); report("rename out", R, 1);
    d_rename_at(dir, P("../secret.txt"), dir, P("in.txt"), R); report("rename in", R, 1);
    d_link_at(dir, 0, P("../secret.txt"), dir, P("in.txt"), R); report("link in", R, 1);
    d_link_at(dir, 0, P("input.txt"), dir, P("../out.txt"), R); report("link out", R, 1);
    d_symlink_at(dir, P("/etc/passwd"), P("abs"), R); report("symlink absolute", R, 1);
    d_symlink_at(dir, P("x"), P("../abs"), R); report("symlink out", R, 1);
    d_mkdir(dir, P("../x"), R); report("mkdir out", R, 1);
    d_rmdir(dir, P("../sb"), R); report("rmdir out", R, 1);
    d_unlink(dir, P("../secret.txt"), R); report("unlink out", R, 1);
    d_unlink(dir, P("escape_link/secret.txt"), R); report("unlink via link", R, 1);
    d_set_times_at(dir, 1, P("escape_file"), 1, 0, 0, 1, 0, 0, R); report("set-times out", R, 1);
    d_readlink_at(dir, P("abs_link"), R); report("readlink absolute", R, 4);
    d_readlink_at(dir, P("escape_link/sb/escape_link"), R); report("readlink via link", R, 4);
    i32 sub = must_open(dir, "sub", DIRECTORY, READ | MUTATE);
    put("sub/..: "); put(EC[-1 - open_at(sub, 1, "../input.txt", 0, READ)]); put("\n"); /* a descriptor is a root of its own */
    put("sub/up: "); put(EC[-1 - open_at(sub, 1, "up/input.txt", 0, READ)]); put("\n");
    d_drop(sub);
    d_open_at(dir, 0, "a\0b", 3, 0, READ, R); report("embedded NUL", R, 4);
    d_open_at(dir, 0, "", 0, 0, READ, R); report("empty path", R, 4);
    i32 ok = open_at(dir, 1, "sub/up/input.txt", 0, READ); /* resolves inside the sandbox */
    put("inside via link: "); put(ok < 0 ? EC[-1 - ok] : "ok"); put("\n");
}

static void cmd_manyfds(i32 dir) {
    i32 first = 0, last = 0;
    for (int round = 0; round < 3; round++) {
        i32 fd[200];
        for (int i = 0; i < 200; i++) fd[i] = must_open(dir, "input.txt", 0, READ);
        first = fd[0];
        last = fd[199];
        for (int i = 199; i >= 0; i--) d_drop(fd[i]); /* freed handles are reused last in, first out */
    }
    num("span", (u64)(last - first));
}

/* Calls that must trap. */
static void cmd_trap(Str what, i32 dir) {
    flush();
    if (is(what, "unreachable")) __builtin_trap();
    if (is(what, "oob")) { *(volatile u32 *)0xfffffff0u = 1; }
    if (is(what, "div")) { volatile u32 z = 0; num("x", 7u / z); }
    if (is(what, "poll-empty")) poll_list(0, 0, R);
    if (is(what, "over-permit")) {
        void *p = (void *)(__builtin_wasm_memory_grow(0, 160) * 65536);
        u64 n = permit(out);
        out_write(out, p, (u32)n + 1, R);
    }
    if (is(what, "flush-4097")) { heap = 0; u8 *p = cabi_realloc(0, 0, 1, 4097); out_write_flush(out, p, 4097, R); }
    if (is(what, "ptr-oob")) out_write_flush(out, (void *)0xfffffff0u, 8, R);
    if (is(what, "ptr-wrap")) out_write_flush(out, (void *)0xfffffff0u, 0x20, R);
    if (is(what, "len-huge")) out_write_flush(out, (void *)16, 0xffffffffu, R);
    if (is(what, "ret-oob")) out_check(out, (void *)(__builtin_wasm_memory_size(0) * 65536 - 8));
    if (is(what, "ret-unaligned")) out_check(out, R + 4);
    if (is(what, "list-unaligned")) poll_list((i32 *)(R + 1), 1, R + 8);
    if (is(what, "bad-utf8")) d_open_at(dir, 0, "\xff\xfe", 2, 0, READ, R);
    if (is(what, "surrogate-utf8")) d_open_at(dir, 0, "\xed\xa0\x80", 3, 0, READ, R);
    if (is(what, "bad-enum")) d_advise(dir, 0, 0, 6, R);
    if (is(what, "bad-variant")) d_set_times(dir, 3, 0, 0, 0, 0, 0, R);
    if (is(what, "handle-zero")) out_check(0, R);
    if (is(what, "handle-unknown")) out_check(12345, R);
    if (is(what, "handle-wrong-type")) in_read(out, 1, R);
    if (is(what, "double-drop")) { i32 e = get_stderr(); out_drop(e); out_drop(e); }
    if (is(what, "use-after-drop")) { i32 e = get_stderr(); out_drop(e); out_check(e, R); }
    if (is(what, "drop-wrong-type")) pollable_drop(get_stderr());
    if (is(what, "random-huge")) random_bytes(1ull << 40, R);
    put("SURVIVED\n");
}

EXPORT("run") i32 run(void) {
    out = get_stdout();
    args_get(R);
    Str *a = (Str *)u32at(0);
    u32 n = u32at(4);
    Str cmd = n > 1 ? a[1] : (Str){"env", 3};
    i32 dir = 0, rc = 0;
    get_directories(R);
    u32 *pre = (u32 *)u32at(0), npre = u32at(4);
    if (npre) dir = (i32)pre[0];
    if (is(cmd, "env")) cmd_env(a, n);
    else if (is(cmd, "cat")) cmd_cat(0);
    else if (is(cmd, "splice")) { flush(); cmd_cat(1); }
    else if (is(cmd, "skip")) cmd_skip();
    else if (is(cmd, "write")) cmd_write();
    else if (is(cmd, "big")) cmd_big();
    else if (is(cmd, "clocks")) cmd_clocks();
    else if (is(cmd, "random")) cmd_random();
    else if (is(cmd, "preopens")) {
        for (u32 i = 0; i < npre; i++) { put("dir "); putn((const char *)pre[3 * i + 1], pre[3 * i + 2]); put("\n"); list_dir((i32)pre[3 * i]); }
    } else if (is(cmd, "fs")) cmd_fs(dir);
    else if (is(cmd, "escape")) cmd_escape(dir);
    else if (is(cmd, "manyfds")) cmd_manyfds(dir);
    else if (is(cmd, "net")) { create_tcp(0, R); num("tcp", R[0] * 100 + R[4]); cwd_get(R); num("cwd", R[0]); }
    else if (is(cmd, "epipe")) {
        for (int i = 0; i < 100000; i++) {
            out_write_flush(out, line, 4096, R);
            if (R[0]) { i32 e = get_stderr(); out_write_flush(e, R[4] ? "closed\n" : "failed\n", 7, R); break; }
        }
        used = 0;
    } else if (is(cmd, "fserror")) {
        /* an offset no file can have: the stream operation fails with an error resource */
        i32 f = must_open(dir, "err.bin", CREATE, WRITE);
        d_write_stream(f, 1ull << 63, R);
        i32 s = (i32)u32at(4);
        out_write_flush(s, "x", 1, R);
        num("write", R[0] * 10 + R[4]);
        if (R[0] && !R[4]) {
            i32 e = (i32)u32at(8);
            fs_error_code(e, R);
            put("code "); put(R[0] ? EC[R[1]] : "none"); put("\n");
            error_debug(e, R);
            num("text", u32at(4) > 0);
            error_drop(e);
        }
        out_drop(s);
        d_drop(f);
    } else if (is(cmd, "exit0")) { put("bye\n"); flush(); exit_result(0); }
    else if (is(cmd, "exit1")) { put("bye\n"); flush(); exit_result(1); }
    else if (is(cmd, "err")) rc = 1;
    else if (is(cmd, "trap")) cmd_trap(a[2], dir);
    else { put("unknown command\n"); rc = 1; }
    flush();
    for (u32 i = 0; i < npre; i++) d_drop((i32)pre[3 * i]);
    out_drop(out);
    return rc;
}
