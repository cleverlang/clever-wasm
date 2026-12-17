/* CleverBox Linux sandbox: the real unkernel.wasm kernel as a child process of the app.
 *
 * It runs in one of three modes, which --mode names and which share everything in this file:
 *   wasm   the kernel in the cleverWASM JIT; guest programs through kwemu and that JIT
 *   sfi    the same kernel; guest ARM64 code is copied into a software sandbox and runs directly
 *   aot    the kernel compiled ahead of time, guest programs interpreted, no executable memory:
 *          another binary, cleverbox-aot (desktop/cleverbox_aot.c includes this file)
 * The fourth mode, Hypervisor.framework, is desktop/cleverbox_hv.c; it speaks the same protocol.
 * A snapshot is the machine's memory and says nothing of the mode, so one mode can restore what
 * another has saved, as long as both run the same kernel: --smp 1 takes the one for several CPUs.
 *
 * jit/unkernel_host.c (included below) is the machine: CPUs, console, disks, display, input and
 * snapshots. This file adds what the app needs, a control channel and machines that replace each
 * other: a restore ends the running one and starts a copy-on-write copy of the snapshot.
 *
 *   cleverbox-linux KERNEL.wasm --control FD [--shm FD] [--cpus N] [--mem MIB] [--display WxH]
 *                   [--disk FILE[:cow]]... [--virgl FILE] [--append STR] [--prompt STR] [--restore FILE]
 *                   [--cache-dir DIR] [--mode wasm|sfi|aot] [--smp 0|1] [--net 0|1]
 *
 * stdin/stdout are the guest console (a pty in raw mode). FD carries lines, both ways:
 *   app:    boot | snap | save FILE | restore | size ROWS COLS | display W H |
 *           ev DEVICE TYPE CODE VALUE | exec ID COMMAND | shot FILE | stats | quit
 *   helper: ready LOAD_MS JIT_MS NATIVE TOTAL CODE_BYTES WARM | prompt BOOT_MS |
 *           snap PAUSE_US BYTES TOTAL_US | saved MS BYTES | restore US | fb W H STRIDE | input MASK |
 *           picture MS (the first one a restored 3D machine shows, since the restore) |
 *           touch MS (from a finger going down to the next picture) |
 *           out ID BASE64 | done ID STATUS TEXT | shot FILE | stats NAME VALUE ... |
 *           (its `exec_pages` is the executable memory this process has besides signed files, in KiB,
 *           and `exec_maps` the number of such mappings: 0 and 0 in the mode aot) |
 *           renderer 3d NAME | renderer 2d (after `stats`: who draws for the guest) |
 *           exit CODE | error TEXT
 * The shared memory: cleverbox_frames.h.
 */
#include "cleverbox_frames.h"
#define main unkernel_host_main
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "../jit/unkernel_host.c"
#pragma clang diagnostic pop
#undef main

#include "cleverbox_audit.h"
#include "cleverbox_frames.h" /* its second part */
#include "cleverbox_control.h"
#if defined(CLEVERBOX_AOT)
#define MODE "aot"
static int aot_module_open(Module *m);
#else
#define MODE "wasm"
#define CLEVERBOX_AOT 0
#endif

enum { NEXT_EXIT, NEXT_RESTORE, NEXT_QUIT };

static RunOptions opt = {.prompt = " # ", .mem_mib = 256, .cpus = 1, .interactive = 1, .display_w = 640, .display_h = 480};
static Disk disks[MAX_DISKS];
static Module module;

/* `lock` guards everything below. The machine is `live` while its CPUs run. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static Sandbox machine, *live;
static Snapshot snap = {.fd = -1};
static double created;
static int have_snap, saving, next_action, booted;
static double asked;
static char save_to[PATH_MAX];

static void *drop_thread(void *arg) {
    snapshot_free(arg);
    free(arg);
    return NULL;
}

static void *write_thread(void *arg) {
    (void)arg;
    /* `saving` keeps `snap` as it is. */
    if (snapshot_write(&snap, save_to)) say("error cannot write %s: %s", save_to, strerror(errno));
    else say("saved %.2f %llu", snap.write_ms, (unsigned long long)snap.h.stored_bytes);
    pthread_mutex_lock(&lock);
    snap.h.prompt[0] = 0;
    saving = 0;
    pthread_mutex_unlock(&lock);
    return NULL;
}

static int detached(void *(*fn)(void *), void *arg) {
    pthread_t t;
    if (pthread_create(&t, NULL, fn, arg)) return -1;
    return pthread_detach(t);
}

/* The machine reports from its own threads. */
static void note(Sandbox *sb, int what, int error) {
    switch (what) {
    case NOTE_PROMPT: say("prompt %.3f", sb->t_prompt - sb->t_enter); break;
    case NOTE_SCREEN:
        if (frames_drawn && !opt.screen->width) frames_publish(); /* the picture ends without a frame */
        say("fb %u %u %u", opt.screen->width, opt.screen->width ? opt.screen->height : 0, opt.screen->stride);
        break;
    case NOTE_PICTURE: say("picture %.1f", now_ms() - created); break;
    case NOTE_TOUCH: say("touch %.1f", sb->dev.touch_ms); break;
    case NOTE_INPUT: say("input %u", sb->dev.s.input_open); break;
    case NOTE_SNAPSHOT: {
        pthread_mutex_lock(&lock);
        int write = saving;
        if (error) {
            saving = 0;
            pthread_mutex_unlock(&lock);
            say("error snapshot failed: %d", error);
            break;
        }
        /* Unmapping gigabytes takes longer than the guest should stand still. */
        Snapshot *old = malloc(sizeof *old);
        if (old) {
            *old = snap;
            if (detached(drop_thread, old)) drop_thread(old);
        }
        snap = sb->snap;
        have_snap = 1;
        sb->snap = (Snapshot){.fd = -1};
        if (write && detached(write_thread, NULL)) write = saving = 0;
        if (!write) snap.h.prompt[0] = 0; /* the app restores its own screen */
        double total = now_ms() - asked;
        pthread_mutex_unlock(&lock);
        say("snap %.1f %llu %.1f", snap.pause_ms * 1e3, (unsigned long long)snap.h.dev_bytes, total * 1e3);
        break;
    }
    }
}

/* A command in the guest. */
static void exec_output(Sandbox *sb, uint32_t id, const uint8_t *p, size_t n) {
    (void)sb;
    for (size_t k; n; p += k, n -= k) {
        char b[401];
        base64(p, k = n < 300 ? n : 300, b);
        say("out %u %s", id, b);
    }
}
static void exec_done(Sandbox *sb, uint32_t id, int status, const char *error) {
    (void)sb;
    say("done %u %d %s", id, status, error ? error : "");
}

static void stats(void) {
    const Devices *d = &live->dev;
    ExecAudit x = exec_audit();
    const WdStats *w = d->gl && d->gl->v ? wd_stats(d->gl->v) : NULL;
    say("stats pictures %llu rss %.1f footprint %.1f gl_load %.1f gl_jit %.1f gl_open %.1f gl_restore %.1f gl_save %.1f commands %llu calls %llu "
        "blocks %llu block_bytes %llu exec_maps %u exec_pages %llu", (unsigned long long)d->flushes, peak_rss_mib(), footprint_mib(), w ? w->load_ms : 0, w ? w->jit_ms : 0,
        w ? w->gl_ms : 0, w ? w->restore_ms : 0, w ? w->save_ms : 0, w ? (unsigned long long)w->commands : 0,
        w ? (unsigned long long)w->gl_calls : 0, (unsigned long long)d->blocks, (unsigned long long)d->block_bytes,
        x.maps, (unsigned long long)x.bytes >> 10);
    if (w && w->renderer[0] && !d->gl->dead) say("renderer 3d %s", w->renderer);
    else say("renderer 2d");
}

/* End the running machine; main() goes on with `action`. With the lock. */
static void stop(int action) {
    next_action = action;
    us_bus_stop(&live->bus);
    wake_cpu0(live);
}

static void command(const char *c) {
    unsigned a, b, t;
    int v;
    if (sscanf(c, "size %u %u", &a, &b) == 2 && a - 1 < 1000 && b - 1 < 1000) {
        struct winsize ws = {.ws_row = (unsigned short)a, .ws_col = (unsigned short)b};
        ioctl(STDOUT_FILENO, TIOCSWINSZ, &ws);
        winch_flag = 1;
        if (live) wake_cpu0(live);
    } else if (!strcmp(c, "boot")) {
        booted = 1;
        pthread_cond_signal(&changed);
    } else if (!strcmp(c, "quit")) {
        if (!live) _exit(0);
        stop(NEXT_QUIT);
    } else if (!live) {
        if (strncmp(c, "ev ", 3)) say("error the machine does not run");
    } else if (sscanf(c, "ev %u %u %u %d", &a, &t, &b, &v) == 4)
        input_event(live, a, t, b, v);
    else if (sscanf(c, "display %u %u", &a, &b) == 2 && a >= 64 && b >= 64 && a <= 3840 && b <= 3840) {
        opt.display_w = a;
        opt.display_h = b;
        display_resize(live, a, b);
    } else if (!strcmp(c, "snap") || !strncmp(c, "save /", 6)) {
        if (saving) { say("error a snapshot is still being written"); return; }
        if (c[1] == 'a') {
            snprintf(save_to, sizeof save_to, "%s", c + 5);
            saving = 1;
        }
        asked = now_ms();
        snapshot_request(live);
    } else if (sscanf(c, "exec %u %n", &a, &v) == 1 && c[v]) {
        if (tty_exec(live, a, c + v)) say("done %u 255 out of memory", a);
    } else if (!strncmp(c, "shot /", 6)) {
        if (screenshot(&live->dev, c + 5)) say("error cannot write %s", c + 5);
        else say("shot %s", c + 5);
    } else if (!strcmp(c, "stats")) stats();
    else if (!strcmp(c, "restore")) {
        if (have_snap) stop(NEXT_RESTORE);
        else say("error there is no snapshot");
    }
}

static void *reader(void *arg) {
    (void)arg;
    static char line[65536];
    size_t n = 0;
    for (char c;;) {
        ssize_t r = read(control, &c, 1);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) _exit(0); /* the app is gone */
        if (c != '\n') { if (n < sizeof line - 1) line[n++] = c; continue; }
        line[n] = 0;
        n = 0;
        pthread_mutex_lock(&lock);
        command(line);
        pthread_mutex_unlock(&lock);
    }
}

static int usage_error(const char *why) {
    fprintf(stderr, "cleverbox-linux: %s\nusage: cleverbox-linux KERNEL.wasm --control FD [--shm FD] [--cpus N] [--mem MIB] "
            "[--display WxH] [--disk FILE[:cow]]... [--virgl FILE] [--append STR] [--prompt STR] [--restore FILE] [--cache-dir DIR] "
            "[--mode wasm|sfi|aot] [--smp 0|1] [--net 0|1]\n", why);
    return 2;
}

int main(int argc, char **argv) {
    int shm = -1, smp = -1;
    const char *mode = MODE;
    const char *append = "", *restore = NULL, *cache = NULL;
    for (int i = 2; i < argc; i += 2) {
        const char *a = argv[i], *value = i + 1 < argc ? argv[i + 1] : NULL;
        if (!value) return usage_error("an option needs a value");
        if (!strcmp(a, "--control")) control = atoi(value);
        else if (!strcmp(a, "--shm")) shm = atoi(value);
        else if (!strcmp(a, "--mem")) opt.mem_mib = (uint32_t)atoi(value);
        else if (!strcmp(a, "--cpus")) opt.cpus = (uint32_t)atoi(value);
        else if (!strcmp(a, "--virgl")) opt.virgl = value;
        else if (!strcmp(a, "--append")) append = value;
        else if (!strcmp(a, "--prompt")) opt.prompt = value;
        else if (!strcmp(a, "--restore")) restore = value;
        else if (!strcmp(a, "--mode")) mode = value;
        else if (!strcmp(a, "--smp")) smp = atoi(value) != 0;
        else if (!strcmp(a, "--net")) opt.net = atoi(value) != 0;
        else if (!strcmp(a, "--cache-dir")) cache = value;
        else if (!strcmp(a, "--display")) { if (display_size(value, &opt)) return usage_error("a display is at most 3840x3840"); }
        else if (!strcmp(a, "--disk")) {
            if (opt.ndisks == MAX_DISKS || disk_open(value, &disks[opt.ndisks])) return usage_error("cannot use the disk");
            const Disk *d = &disks[opt.ndisks++];
            if (d->writable && !d->cow_dir) return usage_error("a snapshot cannot hold a writable disk");
        } else return usage_error("unknown option");
    }
    if (argc < 2 || control < 0) return usage_error("no kernel or control channel");
    if (opt.mem_mib < 64 || opt.mem_mib > 4095 || opt.cpus < 1 || opt.cpus > MAX_CPUS) return usage_error("memory is 64 to 4095 MiB, CPUs are 1 to 16");
    if (CLEVERBOX_AOT ? strcmp(mode, "aot") != 0 : strcmp(mode, "wasm") && strcmp(mode, "sfi"))
        return usage_error(CLEVERBOX_AOT ? "this binary has the mode aot only" : "the mode is wasm or sfi (cleverbox-aot and cleverbox-hv have the others)");
    opt.exec_mode = strcmp(mode, "sfi") ? "wasm" : "arm64-sfi";
    if (smp < 0) smp = opt.cpus > 1;
    if (opt.cpus > 1 && !smp) return usage_error("several CPUs need --smp 1");
    signal(SIGPIPE, SIG_IGN);
    us_thread_setup("main");
    opt.disks = disks;
    opt.note = note;
    opt.exec_output = exec_output;
    opt.exec_done = exec_done;
    if (shm >= 0) {
        if (!(opt.screen = frames_open(shm))) return usage_error("cannot map the shared memory");
    } else
        opt.display_w = 0;

#if CLEVERBOX_AOT
    (void)cache;
    (void)module_open;
    if (aot_module_open(&module)) {
#else
    if (module_open(&module, argv[1], smp, cache, 0)) {
#endif
        say("error the kernel was rejected");
        return 1;
    }
    char cmdline[sizeof module.h.cmdline + 1024];
    if (snprintf(cmdline, sizeof cmdline, "%s%s%s%s", module.h.cmdline, opt.cpus > 1 ? " kw.smp=boot" : "", *append ? " " : "",
                 append) >= (int)sizeof cmdline)
        return usage_error("the kernel command line is too long");
    opt.cmdline = cmdline;
    opt.initrd = module.initrd;
    opt.initrd_len = module.initrd_len;
    if (restore) {
        const char *why = snapshot_open(&snap, restore, &module) ? "it cannot be read" : devices_match(&snap, &opt);
        if (!why && (snap.h.cpus != opt.cpus || snap.h.pages != opt.mem_mib * 16)) why = "it is of another machine";
        if (why) { say("error cannot restore %s: %s", restore, why); return 1; }
        have_snap = 1;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, reader, NULL)) return 1;
    const CacheHeader *h = &module.h;
    say("ready %.2f %.2f %u %u %llu %d", module.warm ? module.open_ms : module.load_ms, module.warm ? 0.0 : module.compile_ms,
        h->defined_native, h->defined, (unsigned long long)h->text_code, module.warm);

    /* Everything is compiled; the machine starts when the app says so. */
    pthread_mutex_lock(&lock);
    while (!booted) pthread_cond_wait(&changed, &lock);
    int from = have_snap;
    for (;;) {
        double t = created = now_ms();
        if (sandbox_create(&machine, &module, &opt, 0, from ? &snap : NULL)) {
            say("error cannot create the machine: %s", strerror(errno));
            return 1;
        }
        next_action = NEXT_EXIT;
        live = &machine;
        pthread_mutex_unlock(&lock);
        if (from) {
            say("restore %.1f", (now_ms() - t) * 1e3);
            say("input %u", machine.dev.s.input_open); /* opened before the snapshot was taken */
        }
        sandbox_run(&machine);
        pthread_mutex_lock(&lock);
        live = NULL;
        int action = next_action;
        uint32_t code = machine.exit_code;
        if (action == NEXT_QUIT) _exit(0);
        if (action == NEXT_EXIT) {
            if (machine.why[0]) say("error %s", machine.why);
            while (saving) { pthread_mutex_unlock(&lock); usleep(10000); pthread_mutex_lock(&lock); }
            say("exit %u", code);
            return 0;
        }
        sandbox_destroy(&machine, 0);
        from = 1;
    }
}
