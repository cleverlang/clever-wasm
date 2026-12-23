/* clever-wasm: standalone WASI runner on the verified CleverLang JIT / interpreter.
 *
 * Core modules run against WASI Preview 1 (jit/wasi_p1.c). Files with a Component Model header are
 * detected automatically and run against WASI Preview 2 (jit/component_host.c + jit/wasi_p2.c).
 *
 *   clever-wasm run [--interp|--jit] [--dir HOST[:GUEST]] [--env K=V] [--invoke FN]
 *                   [--stats] <file.wasm> [--] [args...]
 *
 * AArch64 (Apple Silicon macOS, Linux, Android) uses the ARM64 JIT (jit/arm64_jit.h +
 * jit/jit_host.c); Linux x86_64 uses the x86_64 JIT (jit/x86_64_jit.h + jit/jit_host_x86_64.c). Both share the verified interpreter,
 * which runs everything the JIT does not compile and the whole program under --interp.
 *
 * Exit status: the guest's proc_exit code (low 8 bits, as a POSIX process would see it), 0 when
 * _start returns, 134 on a Wasm trap (like `wasmtime`), 1 on load/link/usage errors (2 for usage).
 */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _GNU_SOURCE
#endif
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
#include "arm64_jit.h"
#define CW_ARCH "arm64"
#elif defined(__x86_64__)
#include "x86_64_jit.h"
#define CW_ARCH "x86_64"
#else
#error "clever-wasm: unsupported host (Apple Silicon macOS, or AArch64 / x86_64 Linux or Android required)"
#endif
#include "component_host.h"
#include "cw_interp.h"
#include "wasi_p1.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WASM_PAGE 65536ull
#define HDR_MEM_PAGES 5u
#define HDR_W3X 31u /* extension header; its word 0 is nonzero when memory uses 1-byte pages */
#define TRAP_EXIT_STATUS 134

extern char **environ;

typedef struct {
    CwJit *jit;
    int loading;
} MemView;

/* Accessible guest memory = min(active mapping, memory.size): the x86_64 interpreter path
 * temporarily maps the full reservation, ARM64 publishes interpreter growth before each import. */
static uint8_t *guest_mem(void *ud, uint64_t *size) {
    MemView *v = ud;
    CwJit *j = v->jit;
    uint64_t pages = j->vm[HDR_MEM_PAGES], w3x = j->vm[HDR_W3X];
    uint64_t unit = w3x && j->vm[w3x] ? 1 : WASM_PAGE;
    uint64_t bytes = pages > j->mem_len / unit ? j->mem_len : pages * unit;
    if (!v->loading && j->ctx->reserved[0] < bytes) bytes = j->ctx->reserved[0];
    *size = bytes;
    return j->mem;
}

static const char *trap_name(uint32_t rc) {
    return rc == WASI_P1_BAD_CALL_RC ? "malformed WASI host call" : cw_trap_name(rc);
}

static uint8_t *slurp(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || st.st_size < 0) { fclose(f); return NULL; }
    size_t n = (size_t)st.st_size;
    uint8_t *buf = malloc(n ? n : 1);
    if (buf && n && fread(buf, 1, n, f) != n) { free(buf); buf = NULL; }
    fclose(f);
    *len = n;
    return buf;
}

static void usage(FILE *o) {
    fprintf(o,
            "clever-wasm (" CW_ARCH ") - run WebAssembly modules (WASI Preview 1) and\n"
            "components (WASI Preview 2) on the verified CleverLang JIT\n\n"
            "usage: clever-wasm run [options] <file.wasm> [--] [args...]\n\n"
            "options:\n"
            "  --jit                 compile with the verified native JIT (default)\n"
            "  --interp              run everything in the verified interpreter\n"
            "  --dir HOST[:GUEST]    preopen host directory HOST as GUEST (default: HOST);\n"
            "                        use HOST::GUEST when HOST itself contains ':'\n"
            "  --env K=V             set a guest environment variable (repeatable)\n"
            "  --inherit-env         pass the host environment to the guest\n"
            "  --invoke FN           call export FN with the remaining args (numbers), print results;\n"
            "                        components: FN is `f` or `ns:pkg/iface#f`, args are WAVE values\n"
            "  --stats               print engine statistics to stderr\n"
            "  --mem-mib N           linear memory reservation cap (default 4096)\n");
}

/* A v128 occupies two 64-bit slots, low half first; every other value one. */
static uint32_t slots(const char *sig, size_t n) {
    uint32_t k = (uint32_t)n;
    for (size_t i = 0; i < n; i++) k += sig[i] == 'v';
    return k;
}

static int parse_arg(const char *s, char t, uint64_t *out) {
    char *end = NULL;
    errno = 0;
    switch (t) {
    case 'i': { /* signed or unsigned 32-bit, passed zero-extended (the JIT's canonical form) */
        long long v = strtoll(s, &end, 0);
        if (errno == ERANGE || v < INT32_MIN || v > (long long)UINT32_MAX) return -1;
        *out = (uint64_t)(uint32_t)v;
        break;
    }
    case 'I': {
        if (s[0] == '-') {
            long long v = strtoll(s, &end, 0);
            *out = (uint64_t)v;
        } else {
            unsigned long long v = strtoull(s, &end, 0);
            *out = (uint64_t)v;
        }
        if (errno == ERANGE) return -1;
        break;
    }
    case 'f': {
        float v = strtof(s, &end);
        uint32_t bits;
        memcpy(&bits, &v, 4);
        *out = bits;
        break;
    }
    case 'F': {
        double v = strtod(s, &end);
        memcpy(out, &v, 8);
        break;
    }
    case 'v': { /* an unsigned 128-bit integer, decimal or 0x hexadecimal */
        unsigned base = s[0] == '0' && (s[1] | 32) == 'x' ? 16 : 10;
        unsigned __int128 v = 0, max = ~(unsigned __int128)0;
        const char *p = s + (base == 16 ? 2 : 0);
        if (!*p) return -1;
        for (; *p; p++) {
            unsigned d = *p >= '0' && *p <= '9' ? (unsigned)(*p - '0') : (*p | 32) >= 'a' && (*p | 32) <= 'f' ? (unsigned)((*p | 32) - 'a') + 10 : 16;
            if (d >= base || v > (max - d) / base) return -1;
            v = v * base + d;
        }
        out[0] = (uint64_t)v;
        out[1] = (uint64_t)(v >> 64);
        return 0;
    }
    default: return -1;
    }
    return (end && *end == 0 && end != s) ? 0 : -1;
}

static void print_result(char t, const uint64_t *r) {
    uint64_t v = r[0];
    switch (t) {
    case 'i': printf("%" PRId32 "\n", (int32_t)(uint32_t)v); break;
    case 'I': printf("%" PRId64 "\n", (int64_t)v); break;
    case 'f': { float f; uint32_t b = (uint32_t)v; memcpy(&f, &b, 4); printf("%.9g\n", (double)f); break; }
    case 'F': { double d; memcpy(&d, &v, 8); printf("%.17g\n", d); break; }
    case 'v': { /* unsigned decimal, like wasmtime */
        unsigned __int128 x = (unsigned __int128)r[1] << 64 | r[0];
        char buf[40], *p = buf + sizeof buf - 1;
        *p = 0;
        do *--p = (char)('0' + (int)(x % 10)); while (x /= 10);
        puts(p);
        break;
    }
    default: puts(v == UINT64_MAX ? "null" : "<ref>"); break;
    }
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        usage(argc < 2 ? stderr : stdout);
        return argc < 2 ? 2 : 0;
    }
    int ai = 1;
    if (strcmp(argv[ai], "run") == 0) ai++;

    int use_jit = 1, stats = 0, inherit_env = 0;
    const char *invoke = NULL, *file = NULL;
    uint64_t mem_mib = 4096;
    int ndirs = 0, nenv = 0;
    const char **dir_host = calloc((size_t)argc, sizeof *dir_host);
    const char **dir_guest = calloc((size_t)argc, sizeof *dir_guest);
    char **dir_buf = calloc((size_t)argc, sizeof *dir_buf);
    const char **envs = NULL;
    size_t envcap = 0;
    if (!dir_host || !dir_guest || !dir_buf) { fprintf(stderr, "clever-wasm: out of memory\n"); return 1; }

    for (; ai < argc; ai++) {
        const char *a = argv[ai];
        if (strcmp(a, "--") == 0) { ai++; break; }
        if (a[0] != '-' || a[1] == 0) { file = a; ai++; break; }
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) { usage(stdout); return 0; }
        if (strcmp(a, "--jit") == 0) use_jit = 1;
        else if (strcmp(a, "--interp") == 0) use_jit = 0;
        else if (strcmp(a, "--stats") == 0) stats = 1;
        else if (strcmp(a, "--inherit-env") == 0) inherit_env = 1;
        else if ((strcmp(a, "--dir") == 0 || strcmp(a, "--invoke") == 0 || strcmp(a, "--env") == 0 ||
                  strcmp(a, "--mem-mib") == 0) && ai + 1 < argc) {
            const char *v = argv[++ai];
            if (a[2] == 'd') {
                /* HOST::GUEST (wasmtime syntax); a single ':' is accepted when HOST has none. */
                char *copy = strdup(v);
                if (!copy) { fprintf(stderr, "clever-wasm: out of memory\n"); return 1; }
                char *sep = strstr(copy, "::");
                char *guest = NULL;
                if (sep) { *sep = 0; guest = sep + 2; }
                else if ((sep = strchr(copy, ':')) != NULL && strchr(sep + 1, ':') == NULL) { *sep = 0; guest = sep + 1; }
                dir_buf[ndirs] = copy;
                dir_host[ndirs] = copy;
                dir_guest[ndirs] = guest && *guest ? guest : copy;
                ndirs++;
            } else if (a[2] == 'i') invoke = v;
            else if (a[2] == 'e') {
                if (!strchr(v, '=')) { fprintf(stderr, "clever-wasm: --env expects K=V, got '%s'\n", v); return 2; }
                if ((size_t)nenv + 1 >= envcap) {
                    envcap = envcap ? envcap * 2 : 16;
                    const char **n = realloc(envs, envcap * sizeof *n);
                    if (!n) { fprintf(stderr, "clever-wasm: out of memory\n"); return 1; }
                    envs = n;
                }
                envs[nenv++] = v;
            } else {
                char *end;
                mem_mib = strtoull(v, &end, 10);
                if (*end || mem_mib == 0) { fprintf(stderr, "clever-wasm: bad --mem-mib '%s'\n", v); return 2; }
            }
        } else {
            fprintf(stderr, "clever-wasm: unknown option '%s'\n\n", a);
            usage(stderr);
            return 2;
        }
    }
    if (!file && ai < argc) file = argv[ai++];
    if (!file) { usage(stderr); return 2; }
    if (ai < argc && strcmp(argv[ai], "--") == 0) ai++; /* `file.wasm -- args...` */
    int guest_argc = argc - ai + 1;
    const char **guest_argv = calloc((size_t)guest_argc + 1u, sizeof *guest_argv);
    if (!guest_argv) { fprintf(stderr, "clever-wasm: out of memory\n"); return 1; }
    const char *base = strrchr(file, '/');
    guest_argv[0] = base ? base + 1 : file;
    for (int i = 1; i < guest_argc; i++) guest_argv[i] = argv[ai + i - 1];

    if (inherit_env) {
        for (char **e = environ; e && *e; e++) {
            if ((size_t)nenv + 1 >= envcap) {
                envcap = envcap ? envcap * 2 : 16;
                const char **n = realloc(envs, envcap * sizeof *n);
                if (!n) { fprintf(stderr, "clever-wasm: out of memory\n"); return 1; }
                envs = n;
            }
            envs[nenv++] = *e;
        }
    }

    size_t len = 0;
    uint8_t *wasm = slurp(file, &len);
    if (!wasm) { fprintf(stderr, "clever-wasm: failed to read '%s': %s\n", file, strerror(errno)); return 1; }

    if (cw_component_detect(wasm, len)) {
        const CwComponentConfig ccfg = {
            .wasi = {
                .argc = invoke ? 1 : guest_argc, .argv = guest_argv,
                .envc = nenv, .envp = envs,
                .npreopens = ndirs, .preopen_host = dir_host, .preopen_guest = dir_guest,
                .stdin_fd = 0, .stdout_fd = 1, .stderr_fd = 2,
            },
            .use_jit = use_jit, .stats = stats, .mem_bytes = mem_mib << 20,
            .invoke = invoke, .ninvoke_args = guest_argc - 1, .invoke_args = guest_argv + 1,
        };
        int cstatus = cw_component_run(&ccfg, wasm, len);
        for (int i = 0; i < ndirs; i++) free(dir_buf[i]);
        free(dir_buf);
        free(dir_host);
        free(dir_guest);
        free(envs);
        free(guest_argv);
        free(wasm);
        return cstatus;
    }

    int status = 1;
    char err[512] = {0};
    CwJit jit;
    int jit_live = 0;
    MemView view = {&jit, 1};
    WasiP1Config cfg = {
        .argc = invoke ? 1 : guest_argc, .argv = guest_argv,
        .envc = nenv, .envp = envs,
        .npreopens = ndirs, .preopen_host = dir_host, .preopen_guest = dir_guest,
        .stdin_fd = 0, .stdout_fd = 1, .stderr_fd = 2,
        .mem = guest_mem, .mem_ud = &view,
    };
    WasiP1 *wasi = wasi_p1_new(&cfg, err, sizeof err);
    if (!wasi) { fprintf(stderr, "clever-wasm: %s\n", err); goto out; }
    if (wasi_p1_link(wasi, wasm, len, err, sizeof err)) { fprintf(stderr, "clever-wasm: link error: %s\n", err); goto out; }

    /* The interpreter's decoded workspace scales with the module: grow it until it fits. */
    uint64_t vm_words = 1ull << 22;
    while (vm_words < (uint64_t)len * 8u) vm_words <<= 1;
    uint32_t rc = 0;
    for (;;) {
        if (cw_jit_init(&jit, vm_words, mem_mib << 20)) { fprintf(stderr, "clever-wasm: failed to reserve memory\n"); goto out; }
        jit_live = 1;
        cw_jit_set_host_fn(&jit, wasi_p1_host_call, wasi);
        view.loading = 1;
        rc = cw_jit_load(&jit, wasm, len);
        view.loading = 0;
        if (rc == 22u && vm_words < (1ull << 27) && !wasi_p1_exited(wasi, NULL)) {
            cw_jit_free(&jit);
            jit_live = 0;
            vm_words <<= 1;
            continue;
        }
        break;
    }
    uint32_t code = 0;
    if (wasi_p1_exited(wasi, &code)) { status = (int)(code & 0xffu); goto out; }
    /* cw_jit_load validates before anything else; 100+ is the validator's range, of which 145 and
     * 146 are capacity limits rather than malformed input. */
    if (rc >= 100u) {
        fprintf(stderr, rc == 145u || rc == 146u ? "clever-wasm: module exceeds an engine limit (status %u)\n"
                                                 : "clever-wasm: invalid module (status %u)\n", rc);
        goto out;
    }
    if (rc) {
        fprintf(stderr, "clever-wasm: instantiation failed: %s (status %u)\n", trap_name(rc), rc);
        status = rc < 20 || (rc >= 27 && rc <= 30) ? TRAP_EXIT_STATUS : 1;
        goto out;
    }

    const char *mode = "interp";
    if (use_jit) {
        uint32_t crc = cw_jit_compile(&jit, wasm, len);
        if (crc == 0) mode = "jit";
        else if (crc != CW_JIT_DECLINED) fprintf(stderr, "clever-wasm: warning: JIT compilation failed (status %u); using the interpreter\n", crc);
    }
    uint32_t nimp = (uint32_t)wasi_p1_num_func_imports(wasm, len);
    if (stats) {
        uint32_t nfuncs = (uint32_t)jit.vm[2], native = 0, inlined = 0;
        for (uint32_t f = nimp; f < nfuncs; f++) {
            if (cw_jit_native(&jit, f)) native++;
            else if (cw_jit_why(&jit, f) == CW_WHY_MOVED) inlined++;
        }
        fprintf(stderr, "[clever-wasm] arch=%s mode=%s funcs=%u imports=%u native=%u inlined=%u interpreted=%u vm_words=%" PRIu64 "\n",
                CW_ARCH, mode, nfuncs - nimp, nimp, native, inlined, nfuncs - nimp - native - inlined, vm_words);
        cw_jit_print_interpreted(&jit, nimp, stderr);
    }

    /* Reactor modules: run _initialize before an --invoke. */
    if (invoke) {
        uint32_t fi = clever_wasm_find_export(wasm, len, jit.vm, jit.vm_words, (const uint8_t *)"_initialize", 11);
        if (fi != 0xffffffffu) {
            char isig[256];
            if (wasi_p1_func_sig(wasm, len, fi, isig, sizeof isig) || strcmp(isig, ">") != 0) {
                fprintf(stderr, "clever-wasm: '_initialize' must have type [] -> []\n");
                goto out;
            }
            uint64_t r[8];
            uint32_t nr = 0;
            rc = cw_jit_call(&jit, fi, NULL, 0, 0, r, &nr);
            if (wasi_p1_exited(wasi, &code)) { status = (int)(code & 0xffu); goto out; }
            if (rc) { fprintf(stderr, "clever-wasm: error: wasm trap in _initialize: %s\n", trap_name(rc)); status = TRAP_EXIT_STATUS; goto out; }
        }
    }
    const char *entry = invoke ? invoke : "_start";
    uint32_t fidx = clever_wasm_find_export(wasm, len, jit.vm, jit.vm_words, (const uint8_t *)entry, strlen(entry));
    if (fidx == 0xffffffffu) { fprintf(stderr, "clever-wasm: export '%s' not found\n", entry); goto out; }
    char sig[256];
    if (wasi_p1_func_sig(wasm, len, fidx, sig, sizeof sig)) { fprintf(stderr, "clever-wasm: cannot read the type of '%s'\n", entry); goto out; }
    const char *gt = strchr(sig, '>');
    uint32_t np = (uint32_t)(gt - sig), nr_sig = (uint32_t)strlen(gt + 1);
    if (!invoke && (np || nr_sig)) { fprintf(stderr, "clever-wasm: '_start' must have type [] -> []\n"); goto out; }
    uint32_t nargs = invoke ? (uint32_t)(guest_argc - 1) : 0u;
    if (nargs != np) {
        fprintf(stderr, "clever-wasm: '%s' expects %u argument(s), got %u\n", entry, np, nargs);
        goto out;
    }
    uint32_t arg_slots = slots(sig, np), res_slots = slots(gt + 1, nr_sig);
    uint64_t *args = calloc(arg_slots + 1u, sizeof *args);
    if (!args) goto out;
    for (uint32_t i = 0, at = 0; i < np; at += slots(sig + i++, 1)) {
        if (parse_arg(guest_argv[i + 1], sig[i], &args[at])) {
            fprintf(stderr, "clever-wasm: bad argument %u '%s' for type %c\n", i, guest_argv[i + 1], sig[i]);
            free(args);
            goto out;
        }
    }
    /* The interpreter writes every declared result (multi-value) into the caller's buffer. */
    uint64_t *results = calloc(res_slots > 8u ? res_slots : 8u, sizeof *results);
    if (!results) { free(args); goto out; }
    uint32_t nres = 0;
    rc = cw_jit_call(&jit, fidx, args, arg_slots, 0, results, &nres);
    free(args);
    if (stats) fprintf(stderr, "[clever-wasm] host_calls=%" PRIu64 " rc=%u\n", wasi_p1_calls(wasi), rc);
    if (wasi_p1_exited(wasi, &code)) {
        status = (int)(code & 0xffu);
    } else if (rc) {
        fprintf(stderr, "clever-wasm: error: wasm trap: %s (status %u) in '%s'\n", trap_name(rc), rc, entry);
        status = TRAP_EXIT_STATUS;
    } else {
        if (invoke) {
            const char *rt = gt + 1;
            for (uint32_t i = 0, at = 0; i < nr_sig && at < nres; at += slots(rt + i++, 1)) print_result(rt[i], results + at);
            fflush(stdout);
        }
        status = 0;
    }
    free(results);
out:
    if (jit_live) cw_jit_free(&jit);
    wasi_p1_free(wasi);
    for (int i = 0; i < ndirs; i++) free(dir_buf[i]);
    free(dir_buf);
    free(dir_host);
    free(dir_guest);
    free(envs);
    free(guest_argv);
    free(wasm);
    return status;
}
