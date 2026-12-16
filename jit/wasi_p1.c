/* clever-wasm WASI Preview 1 host. See wasi_p1.h for the contract.
 *
 * ABI facts (errno values, rights bits, struct layouts) follow wasi-libc's witx-generated
 * wasi/api.h; every struct offset used below is the one statically asserted there. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _GNU_SOURCE
#endif
#include "wasi_p1.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif

/* ---- WASI constants (wasi/api.h) ---- */
enum {
    E_SUCCESS = 0, E_2BIG = 1, E_ACCES = 2, E_ADDRINUSE = 3, E_ADDRNOTAVAIL = 4, E_AFNOSUPPORT = 5,
    E_AGAIN = 6, E_ALREADY = 7, E_BADF = 8, E_BADMSG = 9, E_BUSY = 10, E_CANCELED = 11, E_CHILD = 12,
    E_CONNABORTED = 13, E_CONNREFUSED = 14, E_CONNRESET = 15, E_DEADLK = 16, E_DESTADDRREQ = 17,
    E_DOM = 18, E_DQUOT = 19, E_EXIST = 20, E_FAULT = 21, E_FBIG = 22, E_HOSTUNREACH = 23,
    E_IDRM = 24, E_ILSEQ = 25, E_INPROGRESS = 26, E_INTR = 27, E_INVAL = 28, E_IO = 29,
    E_ISCONN = 30, E_ISDIR = 31, E_LOOP = 32, E_MFILE = 33, E_MLINK = 34, E_MSGSIZE = 35,
    E_MULTIHOP = 36, E_NAMETOOLONG = 37, E_NETDOWN = 38, E_NETRESET = 39, E_NETUNREACH = 40,
    E_NFILE = 41, E_NOBUFS = 42, E_NODEV = 43, E_NOENT = 44, E_NOEXEC = 45, E_NOLCK = 46,
    E_NOLINK = 47, E_NOMEM = 48, E_NOMSG = 49, E_NOPROTOOPT = 50, E_NOSPC = 51, E_NOSYS = 52,
    E_NOTCONN = 53, E_NOTDIR = 54, E_NOTEMPTY = 55, E_NOTRECOVERABLE = 56, E_NOTSOCK = 57,
    E_NOTSUP = 58, E_NOTTY = 59, E_NXIO = 60, E_OVERFLOW = 61, E_OWNERDEAD = 62, E_PERM = 63,
    E_PIPE = 64, E_PROTO = 65, E_PROTONOSUPPORT = 66, E_PROTOTYPE = 67, E_RANGE = 68, E_ROFS = 69,
    E_SPIPE = 70, E_SRCH = 71, E_STALE = 72, E_TIMEDOUT = 73, E_TXTBSY = 74, E_XDEV = 75,
    E_NOTCAPABLE = 76,
};

enum { FT_UNKNOWN = 0, FT_BLOCK = 1, FT_CHAR = 2, FT_DIR = 3, FT_REG = 4, FT_DGRAM = 5, FT_STREAM = 6, FT_SYMLINK = 7 };
enum { FDF_APPEND = 1, FDF_DSYNC = 2, FDF_NONBLOCK = 4, FDF_RSYNC = 8, FDF_SYNC = 16 };
enum { OF_CREAT = 1, OF_DIRECTORY = 2, OF_EXCL = 4, OF_TRUNC = 8 };
enum { LOOKUP_FOLLOW = 1 };
enum { FST_ATIM = 1, FST_ATIM_NOW = 2, FST_MTIM = 4, FST_MTIM_NOW = 8 };
enum { EV_CLOCK = 0, EV_FD_READ = 1, EV_FD_WRITE = 2 };

#define R(n) (1ull << (n))
#define RT_FD_DATASYNC R(0)
#define RT_FD_READ R(1)
#define RT_FD_SEEK R(2)
#define RT_FD_FDSTAT_SET_FLAGS R(3)
#define RT_FD_SYNC R(4)
#define RT_FD_TELL R(5)
#define RT_FD_WRITE R(6)
#define RT_FD_ADVISE R(7)
#define RT_FD_ALLOCATE R(8)
#define RT_PATH_CREATE_DIRECTORY R(9)
#define RT_PATH_CREATE_FILE R(10)
#define RT_PATH_LINK_SOURCE R(11)
#define RT_PATH_LINK_TARGET R(12)
#define RT_PATH_OPEN R(13)
#define RT_FD_READDIR R(14)
#define RT_PATH_READLINK R(15)
#define RT_PATH_RENAME_SOURCE R(16)
#define RT_PATH_RENAME_TARGET R(17)
#define RT_PATH_FILESTAT_GET R(18)
#define RT_PATH_FILESTAT_SET_SIZE R(19)
#define RT_PATH_FILESTAT_SET_TIMES R(20)
#define RT_FD_FILESTAT_GET R(21)
#define RT_FD_FILESTAT_SET_SIZE R(22)
#define RT_FD_FILESTAT_SET_TIMES R(23)
#define RT_PATH_SYMLINK R(24)
#define RT_PATH_REMOVE_DIRECTORY R(25)
#define RT_PATH_UNLINK_FILE R(26)
#define RT_POLL_FD_READWRITE R(27)
#define RT_SOCK_SHUTDOWN R(28)
#define RT_SOCK_ACCEPT R(29)

#define RIGHTS_FILE (RT_FD_DATASYNC | RT_FD_READ | RT_FD_SEEK | RT_FD_FDSTAT_SET_FLAGS | RT_FD_SYNC | \
                     RT_FD_TELL | RT_FD_WRITE | RT_FD_ADVISE | RT_FD_ALLOCATE | RT_FD_FILESTAT_GET | \
                     RT_FD_FILESTAT_SET_SIZE | RT_FD_FILESTAT_SET_TIMES | RT_POLL_FD_READWRITE)
#define RIGHTS_DIR (RT_FD_FDSTAT_SET_FLAGS | RT_FD_SYNC | RT_FD_DATASYNC | RT_PATH_CREATE_DIRECTORY | \
                    RT_PATH_CREATE_FILE | RT_PATH_LINK_SOURCE | RT_PATH_LINK_TARGET | RT_PATH_OPEN | \
                    RT_FD_READDIR | RT_PATH_READLINK | RT_PATH_RENAME_SOURCE | RT_PATH_RENAME_TARGET | \
                    RT_PATH_FILESTAT_GET | RT_PATH_FILESTAT_SET_SIZE | RT_PATH_FILESTAT_SET_TIMES | \
                    RT_FD_FILESTAT_GET | RT_FD_FILESTAT_SET_TIMES | RT_PATH_SYMLINK | \
                    RT_PATH_REMOVE_DIRECTORY | RT_PATH_UNLINK_FILE)
#define RIGHTS_ALL (RIGHTS_FILE | RIGHTS_DIR | RT_SOCK_SHUTDOWN | RT_SOCK_ACCEPT)

#define MAX_SYMLINK_HOPS 40
#define MAX_PATH_DEPTH 256
#define MAX_FDS 65536u
#define PATH_BUF 8192

/* ---- WASI function table: name, exact Wasm signature (params>results) ---- */
typedef enum {
    WF_UNBOUND = 0, WF_ENOSYS,
    WF_ARGS_GET, WF_ARGS_SIZES_GET, WF_ENVIRON_GET, WF_ENVIRON_SIZES_GET,
    WF_CLOCK_RES_GET, WF_CLOCK_TIME_GET,
    WF_FD_ADVISE, WF_FD_ALLOCATE, WF_FD_CLOSE, WF_FD_DATASYNC, WF_FD_FDSTAT_GET,
    WF_FD_FDSTAT_SET_FLAGS, WF_FD_FDSTAT_SET_RIGHTS, WF_FD_FILESTAT_GET, WF_FD_FILESTAT_SET_SIZE,
    WF_FD_FILESTAT_SET_TIMES, WF_FD_PREAD, WF_FD_PRESTAT_GET, WF_FD_PRESTAT_DIR_NAME, WF_FD_PWRITE,
    WF_FD_READ, WF_FD_READDIR, WF_FD_RENUMBER, WF_FD_SEEK, WF_FD_SYNC, WF_FD_TELL, WF_FD_WRITE,
    WF_PATH_CREATE_DIRECTORY, WF_PATH_FILESTAT_GET, WF_PATH_FILESTAT_SET_TIMES, WF_PATH_LINK,
    WF_PATH_OPEN, WF_PATH_READLINK, WF_PATH_REMOVE_DIRECTORY, WF_PATH_RENAME, WF_PATH_SYMLINK,
    WF_PATH_UNLINK_FILE, WF_POLL_ONEOFF, WF_PROC_EXIT, WF_PROC_RAISE, WF_SCHED_YIELD,
    WF_RANDOM_GET, WF_SOCK_ACCEPT, WF_SOCK_RECV, WF_SOCK_SEND, WF_SOCK_SHUTDOWN,
} WasiFn;

static const struct { const char *name; const char *sig; WasiFn id; } WASI_FNS[] = {
    {"args_get", "ii>i", WF_ARGS_GET},
    {"args_sizes_get", "ii>i", WF_ARGS_SIZES_GET},
    {"environ_get", "ii>i", WF_ENVIRON_GET},
    {"environ_sizes_get", "ii>i", WF_ENVIRON_SIZES_GET},
    {"clock_res_get", "ii>i", WF_CLOCK_RES_GET},
    {"clock_time_get", "iIi>i", WF_CLOCK_TIME_GET},
    {"fd_advise", "iIIi>i", WF_FD_ADVISE},
    {"fd_allocate", "iII>i", WF_FD_ALLOCATE},
    {"fd_close", "i>i", WF_FD_CLOSE},
    {"fd_datasync", "i>i", WF_FD_DATASYNC},
    {"fd_fdstat_get", "ii>i", WF_FD_FDSTAT_GET},
    {"fd_fdstat_set_flags", "ii>i", WF_FD_FDSTAT_SET_FLAGS},
    {"fd_fdstat_set_rights", "iII>i", WF_FD_FDSTAT_SET_RIGHTS},
    {"fd_filestat_get", "ii>i", WF_FD_FILESTAT_GET},
    {"fd_filestat_set_size", "iI>i", WF_FD_FILESTAT_SET_SIZE},
    {"fd_filestat_set_times", "iIIi>i", WF_FD_FILESTAT_SET_TIMES},
    {"fd_pread", "iiiIi>i", WF_FD_PREAD},
    {"fd_prestat_get", "ii>i", WF_FD_PRESTAT_GET},
    {"fd_prestat_dir_name", "iii>i", WF_FD_PRESTAT_DIR_NAME},
    {"fd_pwrite", "iiiIi>i", WF_FD_PWRITE},
    {"fd_read", "iiii>i", WF_FD_READ},
    {"fd_readdir", "iiiIi>i", WF_FD_READDIR},
    {"fd_renumber", "ii>i", WF_FD_RENUMBER},
    {"fd_seek", "iIii>i", WF_FD_SEEK},
    {"fd_sync", "i>i", WF_FD_SYNC},
    {"fd_tell", "ii>i", WF_FD_TELL},
    {"fd_write", "iiii>i", WF_FD_WRITE},
    {"path_create_directory", "iii>i", WF_PATH_CREATE_DIRECTORY},
    {"path_filestat_get", "iiiii>i", WF_PATH_FILESTAT_GET},
    {"path_filestat_set_times", "iiiiIIi>i", WF_PATH_FILESTAT_SET_TIMES},
    {"path_link", "iiiiiii>i", WF_PATH_LINK},
    {"path_open", "iiiiiIIii>i", WF_PATH_OPEN},
    {"path_readlink", "iiiiii>i", WF_PATH_READLINK},
    {"path_remove_directory", "iii>i", WF_PATH_REMOVE_DIRECTORY},
    {"path_rename", "iiiiii>i", WF_PATH_RENAME},
    {"path_symlink", "iiiii>i", WF_PATH_SYMLINK},
    {"path_unlink_file", "iii>i", WF_PATH_UNLINK_FILE},
    {"poll_oneoff", "iiii>i", WF_POLL_ONEOFF},
    {"proc_exit", "i>", WF_PROC_EXIT},
    {"proc_raise", "i>i", WF_PROC_RAISE},
    {"sched_yield", ">i", WF_SCHED_YIELD},
    {"random_get", "ii>i", WF_RANDOM_GET},
    {"sock_accept", "iii>i", WF_SOCK_ACCEPT},
    {"sock_recv", "iiiiii>i", WF_SOCK_RECV},
    {"sock_send", "iiiii>i", WF_SOCK_SEND},
    {"sock_shutdown", "ii>i", WF_SOCK_SHUTDOWN},
};

typedef struct {
    uint8_t fn;        /* WasiFn */
    uint8_t nparams, nresults;
} WasiImport;

typedef struct {
    int used;
    int host_fd;
    int own;           /* close host_fd on fd_close (not for borrowed stdio) */
    uint8_t type;      /* WASI filetype */
    uint64_t rights_base, rights_inh;
    char *preopen;     /* guest name of a preopened directory, else NULL */
} WasiFd;

struct WasiP1 {
    int argc, envc;
    char **argv, **envp;
    WasiFd *fds;
    uint32_t nfds;     /* table capacity */
    WasiImport *imports;
    uint32_t nimports;
    WasiMemFn mem;
    void *mem_ud;
    int exited;
    uint32_t exit_code;
    uint64_t calls;
};

/* ---- small helpers ---- */
static void put_u16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static uint16_t get_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t get_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

typedef struct { uint8_t *base; uint64_t size; } Mem;

/* [off, off+len) within the accessible memory; 64-bit, overflow-free. */
static int in_bounds(const Mem *m, uint64_t off, uint64_t len) {
    return m->base != NULL && off <= m->size && len <= m->size - off;
}

static uint16_t werr(int e) {
    switch (e) {
    case 0: return E_SUCCESS;
    case E2BIG: return E_2BIG;
    case EACCES: return E_ACCES;
    case EADDRINUSE: return E_ADDRINUSE;
    case EADDRNOTAVAIL: return E_ADDRNOTAVAIL;
    case EAFNOSUPPORT: return E_AFNOSUPPORT;
    case EAGAIN: return E_AGAIN;
    case EALREADY: return E_ALREADY;
    case EBADF: return E_BADF;
    case EBADMSG: return E_BADMSG;
    case EBUSY: return E_BUSY;
    case ECANCELED: return E_CANCELED;
    case ECHILD: return E_CHILD;
    case ECONNABORTED: return E_CONNABORTED;
    case ECONNREFUSED: return E_CONNREFUSED;
    case ECONNRESET: return E_CONNRESET;
    case EDEADLK: return E_DEADLK;
    case EDESTADDRREQ: return E_DESTADDRREQ;
    case EDOM: return E_DOM;
    case EDQUOT: return E_DQUOT;
    case EEXIST: return E_EXIST;
    case EFAULT: return E_FAULT;
    case EFBIG: return E_FBIG;
    case EHOSTUNREACH: return E_HOSTUNREACH;
    case EIDRM: return E_IDRM;
    case EILSEQ: return E_ILSEQ;
    case EINPROGRESS: return E_INPROGRESS;
    case EINTR: return E_INTR;
    case EINVAL: return E_INVAL;
    case EIO: return E_IO;
    case EISCONN: return E_ISCONN;
    case EISDIR: return E_ISDIR;
    case ELOOP: return E_LOOP;
    case EMFILE: return E_MFILE;
    case EMLINK: return E_MLINK;
    case EMSGSIZE: return E_MSGSIZE;
    case EMULTIHOP: return E_MULTIHOP;
    case ENAMETOOLONG: return E_NAMETOOLONG;
    case ENETDOWN: return E_NETDOWN;
    case ENETRESET: return E_NETRESET;
    case ENETUNREACH: return E_NETUNREACH;
    case ENFILE: return E_NFILE;
    case ENOBUFS: return E_NOBUFS;
    case ENODEV: return E_NODEV;
    case ENOENT: return E_NOENT;
    case ENOEXEC: return E_NOEXEC;
    case ENOLCK: return E_NOLCK;
    case ENOLINK: return E_NOLINK;
    case ENOMEM: return E_NOMEM;
    case ENOMSG: return E_NOMSG;
    case ENOPROTOOPT: return E_NOPROTOOPT;
    case ENOSPC: return E_NOSPC;
    case ENOSYS: return E_NOSYS;
    case ENOTCONN: return E_NOTCONN;
    case ENOTDIR: return E_NOTDIR;
    case ENOTEMPTY: return E_NOTEMPTY;
    case ENOTRECOVERABLE: return E_NOTRECOVERABLE;
    case ENOTSOCK: return E_NOTSOCK;
    case ENOTSUP: return E_NOTSUP;
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
    case EOPNOTSUPP: return E_NOTSUP;
#endif
    case ENOTTY: return E_NOTTY;
    case ENXIO: return E_NXIO;
    case EOVERFLOW: return E_OVERFLOW;
    case EOWNERDEAD: return E_OWNERDEAD;
    case EPERM: return E_PERM;
    case EPIPE: return E_PIPE;
    case EPROTO: return E_PROTO;
    case EPROTONOSUPPORT: return E_PROTONOSUPPORT;
    case EPROTOTYPE: return E_PROTOTYPE;
    case ERANGE: return E_RANGE;
    case EROFS: return E_ROFS;
    case ESPIPE: return E_SPIPE;
    case ESRCH: return E_SRCH;
    case ESTALE: return E_STALE;
    case ETIMEDOUT: return E_TIMEDOUT;
    case ETXTBSY: return E_TXTBSY;
    case EXDEV: return E_XDEV;
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK: return E_AGAIN;
#endif
    default: return E_IO;
    }
}

static uint8_t filetype_of(mode_t m) {
    if (S_ISREG(m)) return FT_REG;
    if (S_ISDIR(m)) return FT_DIR;
    if (S_ISCHR(m)) return FT_CHAR;
    if (S_ISBLK(m)) return FT_BLOCK;
    if (S_ISLNK(m)) return FT_SYMLINK;
    if (S_ISSOCK(m)) return FT_STREAM;
    return FT_UNKNOWN; /* FIFOs have no WASI P1 filetype */
}

static uint64_t rights_for(uint8_t type, int host_fd) {
    switch (type) {
    case FT_DIR: return RIGHTS_DIR;
    case FT_REG: return RIGHTS_FILE;
    case FT_CHAR:
        /* wasi-libc's isatty(): a character device without seek/tell rights. */
        return isatty(host_fd) ? (RIGHTS_FILE & ~(RT_FD_SEEK | RT_FD_TELL)) : RIGHTS_FILE;
    default: return RIGHTS_FILE & ~(RT_FD_SEEK | RT_FD_TELL);
    }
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

static uint64_t ts_ns(struct timespec t) {
    if (t.tv_sec < 0) return 0;
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void put_filestat(uint8_t *p, const struct stat *st) {
    memset(p, 0, 64);
    put_u64(p + 0, (uint64_t)st->st_dev);
    put_u64(p + 8, (uint64_t)st->st_ino);
    p[16] = filetype_of(st->st_mode);
    put_u64(p + 24, (uint64_t)st->st_nlink);
    put_u64(p + 32, (uint64_t)st->st_size);
    put_u64(p + 40, ts_ns(ST_ATIM(*st)));
    put_u64(p + 48, ts_ns(ST_MTIM(*st)));
    put_u64(p + 56, ts_ns(ST_CTIM(*st)));
}

/* ---- fd table ---- */
static WasiFd *fd_get(WasiP1 *w, uint32_t fd) {
    if (fd >= w->nfds || !w->fds[fd].used) return NULL;
    return &w->fds[fd];
}

static int fd_alloc(WasiP1 *w, uint32_t *out) {
    for (uint32_t i = 0; i < w->nfds; i++) {
        if (!w->fds[i].used) { *out = i; return 0; }
    }
    if (w->nfds >= MAX_FDS) return -1;
    uint32_t ncap = w->nfds ? w->nfds * 2u : 16u;
    if (ncap > MAX_FDS) ncap = MAX_FDS;
    WasiFd *n = realloc(w->fds, (size_t)ncap * sizeof *n);
    if (!n) return -1;
    memset(n + w->nfds, 0, (size_t)(ncap - w->nfds) * sizeof *n);
    *out = w->nfds;
    w->fds = n;
    w->nfds = ncap;
    return 0;
}

static void fd_release(WasiFd *f) {
    if (f->own && f->host_fd >= 0) close(f->host_fd);
    free(f->preopen);
    memset(f, 0, sizeof *f);
    f->host_fd = -1;
}

/* ---- sandboxed path resolution ----
 * Resolves `path` relative to the preopen-derived directory `root` without ever leaving it.
 * On success *dirfd is a directory inside the sandbox (owned iff *owned) and `name` the final
 * component ("." for the directory itself), on which the caller operates with *at() calls and
 * AT_SYMLINK_NOFOLLOW / O_NOFOLLOW. When follow_final is set, a final symlink is expanded
 * (inside the sandbox) first. Absolute paths, `..` above the root and absolute symlink targets
 * are refused with ENOTCAPABLE. */
typedef struct {
    int dirfd;
    int owned;
    int must_dir; /* the guest path ended in '/' */
    char name[NAME_MAX + 1];
} Resolved;

static void resolved_close(Resolved *r) {
    if (r->owned && r->dirfd >= 0) close(r->dirfd);
    r->owned = 0;
    r->dirfd = -1;
}

static uint16_t resolve(int root, const uint8_t *path, uint32_t len, int follow_final, Resolved *out) {
    out->dirfd = -1;
    out->owned = 0;
    out->must_dir = 0;
    out->name[0] = 0;
    if (len == 0) return E_NOENT;
    if (len >= PATH_BUF / 2) return E_NAMETOOLONG;
    if (memchr(path, 0, len)) return E_INVAL;
    if (path[0] == '/') return E_NOTCAPABLE;

    char buf[PATH_BUF];
    memcpy(buf, path, len);
    buf[len] = 0;
    size_t blen = len;
    while (blen > 1 && buf[blen - 1] == '/') { buf[--blen] = 0; out->must_dir = 1; }

    int stack[MAX_PATH_DEPTH];
    int depth = 0, hops = 0;
    uint16_t rc = E_SUCCESS;
    size_t pos = 0;
#define CUR() (depth ? stack[depth - 1] : root)
    for (;;) {
        while (buf[pos] == '/') pos++;
        size_t start = pos;
        while (buf[pos] && buf[pos] != '/') pos++;
        size_t clen = pos - start;
        size_t after = pos;
        while (buf[after] == '/') after++;
        int last = buf[after] == 0;
        char comp[NAME_MAX + 1];
        if (clen > NAME_MAX) { rc = E_NAMETOOLONG; goto fail; }
        memcpy(comp, buf + start, clen);
        comp[clen] = 0;

        if (clen == 0 || (clen == 1 && comp[0] == '.')) {
            if (last) { memcpy(out->name, ".", 2); break; }
            continue;
        }
        if (clen == 2 && comp[0] == '.' && comp[1] == '.') {
            if (depth == 0) { rc = E_NOTCAPABLE; goto fail; }
            close(stack[--depth]);
            if (last) { memcpy(out->name, ".", 2); break; }
            continue;
        }
        if (!last || follow_final || out->must_dir) {
            struct stat st;
            if (fstatat(CUR(), comp, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                if (last && errno == ENOENT) { memcpy(out->name, comp, clen + 1); break; }
                rc = werr(errno);
                goto fail;
            }
            if (S_ISLNK(st.st_mode)) {
                if (++hops > MAX_SYMLINK_HOPS) { rc = E_LOOP; goto fail; }
                char target[PATH_BUF];
                ssize_t n = readlinkat(CUR(), comp, target, sizeof target - 1);
                if (n < 0) { rc = werr(errno); goto fail; }
                if (n == 0) { rc = E_NOENT; goto fail; }
                target[n] = 0;
                if (target[0] == '/') { rc = E_NOTCAPABLE; goto fail; }
                /* new buffer = target + "/" + rest-of-path */
                const char *rest = buf + after;
                size_t rlen = strlen(rest);
                if ((size_t)n + 1 + rlen + 1 > sizeof buf) { rc = E_NAMETOOLONG; goto fail; }
                char tmp[PATH_BUF];
                memcpy(tmp, target, (size_t)n);
                size_t tl = (size_t)n;
                if (rlen) { tmp[tl++] = '/'; memcpy(tmp + tl, rest, rlen); tl += rlen; }
                tmp[tl] = 0;
                memcpy(buf, tmp, tl + 1);
                pos = 0;
                continue;
            }
            if (last) { memcpy(out->name, comp, clen + 1); break; }
            if (!S_ISDIR(st.st_mode)) { rc = E_NOTDIR; goto fail; }
        } else {
            memcpy(out->name, comp, clen + 1);
            break;
        }
        if (depth >= MAX_PATH_DEPTH) { rc = E_NAMETOOLONG; goto fail; }
        int nfd = openat(CUR(), comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0) { rc = errno == ELOOP ? E_NOTCAPABLE : werr(errno); goto fail; }
        stack[depth++] = nfd;
    }
#undef CUR
    for (int i = 0; i + 1 < depth; i++) close(stack[i]);
    out->dirfd = depth ? stack[depth - 1] : root;
    out->owned = depth > 0;
    return E_SUCCESS;
fail:
    for (int i = 0; i < depth; i++) close(stack[i]);
    return rc;
}

/* ---- linking: module parsing ---- */
static int rd_uleb(const uint8_t **p, const uint8_t *end, uint32_t *out) {
    uint32_t v = 0;
    for (unsigned s = 0; s <= 28 && *p < end; s += 7) {
        uint8_t b = *(*p)++;
        if (s == 28 && (b & 0x70u)) return 0;
        v |= (uint32_t)(b & 0x7fu) << s;
        if (!(b & 0x80u)) { *out = v; return 1; }
    }
    return 0;
}

/* Skips one LEB128 integer of up to 64 bits (heap types and 64-bit limits). */
static int skip_leb(const uint8_t **p, const uint8_t *end) {
    for (int n = 0; n < 10 && *p < end; n++)
        if (!(*(*p)++ & 0x80u)) return 1;
    return 0;
}

/* Reads a value type as a signature character; every reference type is 'r'. 0: malformed. */
static char rd_valtype(const uint8_t **p, const uint8_t *end) {
    if (*p >= end) return 0;
    uint8_t t = *(*p)++;
    switch (t) {
    case 0x7f: return 'i';
    case 0x7e: return 'I';
    case 0x7d: return 'f';
    case 0x7c: return 'F';
    case 0x7b: return 'v';
    case 0x63: case 0x64: return skip_leb(p, end) ? 'r' : 0; /* (ref null? heaptype) */
    default: return t >= 0x68 && t <= 0x75 ? 'r' : 0;        /* abstract heap type shorthands */
    }
}

/* Struct field or array element: storage type and mutability. */
static int skip_field(const uint8_t **p, const uint8_t *end) {
    if (*p < end && (**p == 0x77 || **p == 0x78)) (*p)++; /* i16, i8 */
    else if (!rd_valtype(p, end)) return 0;
    return (*p)++ < end;
}

/* Table or memory limits: 1 = maximum, 2 = shared, 4 = 64-bit, 8 = custom page size. */
static int skip_limits(const uint8_t **p, const uint8_t *end) {
    if (*p >= end) return 0;
    uint8_t fl = *(*p)++;
    return !(fl & ~15u) && skip_leb(p, end) && (!(fl & 1u) || skip_leb(p, end)) && (!(fl & 8u) || skip_leb(p, end));
}

typedef struct {
    const uint8_t *types; const uint8_t *types_end;     /* type section body */
    const uint8_t *imports; const uint8_t *imports_end; /* import section body */
    const uint8_t *funcs; const uint8_t *funcs_end;     /* function section body */
} Sections;

static int find_sections(const uint8_t *wasm, size_t len, Sections *s) {
    memset(s, 0, sizeof *s);
    if (len < 8 || memcmp(wasm, "\0asm", 4) != 0) return -1;
    const uint8_t *p = wasm + 8, *end = wasm + len;
    while (p < end) {
        uint8_t id = *p++;
        uint32_t size;
        if (!rd_uleb(&p, end, &size) || size > (size_t)(end - p)) return -1;
        if (id == 1) { s->types = p; s->types_end = p + size; }
        else if (id == 2) { s->imports = p; s->imports_end = p + size; }
        else if (id == 3) { s->funcs = p; s->funcs_end = p + size; }
        p += size;
    }
    return 0;
}

/* Signature of type index `ti` as "params>results"; -1 when it is not a function type. A recursive
 * group (0x4e) defines one index per member. */
static int type_sig(const Sections *s, uint32_t ti, char *buf, size_t cap) {
    if (!s->types) return -1;
    const uint8_t *p = s->types, *end = s->types_end;
    uint32_t entries, group = 0, k, x;
    if (!rd_uleb(&p, end, &entries)) return -1;
    for (uint32_t i = 0;; i++) {
        while (group == 0) {
            if (entries-- == 0) return -1;
            if (p < end && *p == 0x4e) { p++; if (!rd_uleb(&p, end, &group)) return -1; }
            else group = 1;
        }
        group--;
        if (p < end && (*p == 0x50 || *p == 0x4f)) { /* sub, sub final: supertypes */
            p++;
            if (!rd_uleb(&p, end, &k)) return -1;
            while (k--) if (!rd_uleb(&p, end, &x)) return -1;
        }
        if (p >= end) return -1;
        uint8_t form = *p++;
        if (i == ti && form != 0x60) return -1;
        size_t n = 0;
        switch (form) {
        case 0x60:
            for (int part = 0; part < 2; part++) {
                if (!rd_uleb(&p, end, &k)) return -1;
                while (k--) {
                    char c = rd_valtype(&p, end);
                    if (!c) return -1;
                    if (i == ti) { if (n + 2 >= cap) return -1; buf[n++] = c; }
                }
                if (i == ti && part == 0) { if (n + 2 >= cap) return -1; buf[n++] = '>'; }
            }
            if (i == ti) { buf[n] = 0; return 0; }
            break;
        case 0x5f: /* struct */
            if (!rd_uleb(&p, end, &k)) return -1;
            while (k--) if (!skip_field(&p, end)) return -1;
            break;
        case 0x5e: if (!skip_field(&p, end)) return -1; break; /* array */
        case 0x5d: if (!skip_leb(&p, end)) return -1; break;   /* cont */
        default: return -1;
        }
    }
}

typedef int (*ImportVisit)(void *ud, const uint8_t *mod, uint32_t mlen, const uint8_t *name,
                           uint32_t nlen, uint8_t kind, uint32_t type_idx);

static int walk_imports(const Sections *s, ImportVisit visit, void *ud) {
    if (!s->imports) return 0;
    const uint8_t *p = s->imports, *end = s->imports_end;
    uint32_t count;
    if (!rd_uleb(&p, end, &count)) return -1;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t ml, nl;
        if (!rd_uleb(&p, end, &ml) || ml > (size_t)(end - p)) return -1;
        const uint8_t *mod = p; p += ml;
        if (!rd_uleb(&p, end, &nl) || nl > (size_t)(end - p)) return -1;
        const uint8_t *name = p; p += nl;
        if (p >= end) return -1;
        uint8_t kind = *p++;
        uint32_t ti = 0, x;
        switch (kind) {
        case 0: if (!rd_uleb(&p, end, &ti)) return -1; break;
        case 1: if (rd_valtype(&p, end) != 'r' || !skip_limits(&p, end)) return -1; break; /* table */
        case 2: if (!skip_limits(&p, end)) return -1; break; /* memory */
        case 3: if (!rd_valtype(&p, end) || p++ >= end) return -1; break; /* global */
        case 4: if (p >= end) return -1; p++; if (!rd_uleb(&p, end, &x)) return -1; break; /* tag */
        default: return -1;
        }
        int r = visit(ud, mod, ml, name, nl, kind, ti);
        if (r) return r;
    }
    return 0;
}

static int count_visit(void *ud, const uint8_t *mod, uint32_t mlen, const uint8_t *name, uint32_t nlen,
                       uint8_t kind, uint32_t ti) {
    (void)mod; (void)mlen; (void)name; (void)nlen; (void)ti;
    if (kind == 0) (*(uint32_t *)ud)++;
    return 0;
}

int wasi_p1_num_func_imports(const uint8_t *wasm, size_t len) {
    Sections s;
    uint32_t n = 0;
    if (find_sections(wasm, len, &s) || walk_imports(&s, count_visit, &n)) return -1;
    return (int)n;
}

typedef struct { uint32_t want, seen, ti; int found; } NthImport;

static int nth_visit(void *ud, const uint8_t *mod, uint32_t mlen, const uint8_t *name, uint32_t nlen,
                     uint8_t kind, uint32_t ti) {
    (void)mod; (void)mlen; (void)name; (void)nlen;
    NthImport *q = ud;
    if (kind != 0) return 0;
    if (q->seen++ == q->want) { q->ti = ti; q->found = 1; return 1; }
    return 0;
}

int wasi_p1_func_sig(const uint8_t *wasm, size_t len, uint32_t func, char *buf, size_t buf_len) {
    Sections s;
    if (find_sections(wasm, len, &s)) return -1;
    NthImport q = {func, 0, 0, 0};
    if (walk_imports(&s, nth_visit, &q) < 0) return -1;
    if (q.found) return type_sig(&s, q.ti, buf, buf_len);
    uint32_t local = func - q.seen, count, ti = 0;
    const uint8_t *p = s.funcs, *end = s.funcs_end;
    if (!p || !rd_uleb(&p, end, &count) || local >= count) return -1;
    for (uint32_t i = 0; i <= local; i++)
        if (!rd_uleb(&p, end, &ti)) return -1;
    return type_sig(&s, ti, buf, buf_len);
}

typedef struct { WasiP1 *w; const Sections *s; char *err; size_t err_len; uint32_t fidx; } LinkCtx;

static int link_visit(void *ud, const uint8_t *mod, uint32_t mlen, const uint8_t *name, uint32_t nlen,
                      uint8_t kind, uint32_t ti) {
    LinkCtx *c = ud;
    static const char kinds[][8] = {"func", "table", "memory", "global", "tag"};
    int is_wasi = mlen == 22 && memcmp(mod, "wasi_snapshot_preview1", 22) == 0;
    if (kind != 0 || !is_wasi) {
        snprintf(c->err, c->err_len, "unknown import: `%.*s::%.*s` (%s) has not been defined",
                 (int)(mlen > 64 ? 64 : mlen), (const char *)mod, (int)(nlen > 64 ? 64 : nlen),
                 (const char *)name, kind < 5 ? kinds[kind] : "?");
        return -1;
    }
    char sig[96];
    if (type_sig(c->s, ti, sig, sizeof sig)) {
        snprintf(c->err, c->err_len, "malformed type for import `%.*s`", (int)(nlen > 64 ? 64 : nlen),
                 (const char *)name);
        return -1;
    }
    const char *gt = strchr(sig, '>');
    WasiImport imp = {WF_ENOSYS, (uint8_t)(gt - sig), (uint8_t)strlen(gt + 1)};
    for (size_t i = 0; i < sizeof WASI_FNS / sizeof WASI_FNS[0]; i++) {
        if (strlen(WASI_FNS[i].name) == nlen && memcmp(WASI_FNS[i].name, name, nlen) == 0) {
            if (strcmp(WASI_FNS[i].sig, sig) != 0) {
                snprintf(c->err, c->err_len,
                         "incompatible import type for `wasi_snapshot_preview1::%s`: expected %s, found %s",
                         WASI_FNS[i].name, WASI_FNS[i].sig, sig);
                return -1;
            }
            imp.fn = (uint8_t)WASI_FNS[i].id;
            break;
        }
    }
    c->w->imports[c->fidx++] = imp;
    return 0;
}

int wasi_p1_link(WasiP1 *w, const uint8_t *wasm, size_t len, char *err, size_t err_len) {
    Sections s;
    if (find_sections(wasm, len, &s)) { snprintf(err, err_len, "malformed module"); return -1; }
    int n = wasi_p1_num_func_imports(wasm, len);
    if (n < 0) { snprintf(err, err_len, "malformed import section"); return -1; }
    free(w->imports);
    w->imports = calloc((size_t)n + 1u, sizeof *w->imports);
    w->nimports = 0;
    if (!w->imports) { snprintf(err, err_len, "out of memory"); return -1; }
    LinkCtx c = {w, &s, err, err_len, 0};
    if (walk_imports(&s, link_visit, &c)) return -1;
    w->nimports = c.fidx;
    return 0;
}

/* ---- construction ---- */
static char **dup_strv(int n, const char *const *v) {
    char **out = calloc((size_t)n + 1u, sizeof *out);
    if (!out) return NULL;
    for (int i = 0; i < n; i++) {
        out[i] = strdup(v[i] ? v[i] : "");
        if (!out[i]) {
            for (int k = 0; k < i; k++) free(out[k]);
            free(out);
            return NULL;
        }
    }
    return out;
}

static void free_strv(char **v) {
    if (!v) return;
    for (char **p = v; *p; p++) free(*p);
    free(v);
}

static int add_stdio(WasiP1 *w, uint32_t gfd, int host_fd) {
    WasiFd *f = &w->fds[gfd];
    struct stat st;
    f->used = 1;
    f->host_fd = host_fd;
    f->own = 0;
    f->type = fstat(host_fd, &st) == 0 ? filetype_of(st.st_mode) : FT_UNKNOWN;
    f->rights_base = rights_for(f->type, host_fd);
    f->rights_inh = 0;
    return 0;
}

WasiP1 *wasi_p1_new(const WasiP1Config *cfg, char *err, size_t err_len) {
    WasiP1 *w = calloc(1, sizeof *w);
    if (!w) { snprintf(err, err_len, "out of memory"); return NULL; }
    w->argc = cfg->argc;
    w->envc = cfg->envc;
    w->argv = dup_strv(cfg->argc, cfg->argv);
    w->envp = dup_strv(cfg->envc, cfg->envp);
    w->mem = cfg->mem;
    w->mem_ud = cfg->mem_ud;
    uint32_t cap = 16;
    while (cap < 3u + (uint32_t)cfg->npreopens) cap *= 2;
    w->fds = calloc(cap, sizeof *w->fds);
    w->nfds = w->fds ? cap : 0;
    if (!w->argv || !w->envp || !w->fds) { snprintf(err, err_len, "out of memory"); goto fail; }
    for (uint32_t i = 0; i < cap; i++) w->fds[i].host_fd = -1;
    add_stdio(w, 0, cfg->stdin_fd);
    add_stdio(w, 1, cfg->stdout_fd);
    add_stdio(w, 2, cfg->stderr_fd);
    for (int i = 0; i < cfg->npreopens; i++) {
        int fd = open(cfg->preopen_host[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) {
            snprintf(err, err_len, "failed to open directory '%s': %s", cfg->preopen_host[i], strerror(errno));
            goto fail;
        }
        WasiFd *f = &w->fds[3 + i];
        f->used = 1;
        f->host_fd = fd;
        f->own = 1;
        f->type = FT_DIR;
        f->rights_base = RIGHTS_DIR;
        f->rights_inh = RIGHTS_DIR | RIGHTS_FILE;
        f->preopen = strdup(cfg->preopen_guest[i] ? cfg->preopen_guest[i] : cfg->preopen_host[i]);
        if (!f->preopen) { snprintf(err, err_len, "out of memory"); goto fail; }
    }
    return w;
fail:
    wasi_p1_free(w);
    return NULL;
}

void wasi_p1_free(WasiP1 *w) {
    if (!w) return;
    for (uint32_t i = 0; i < w->nfds; i++)
        if (w->fds[i].used) fd_release(&w->fds[i]);
    free(w->fds);
    free(w->imports);
    free_strv(w->argv);
    free_strv(w->envp);
    free(w);
}

int wasi_p1_exited(const WasiP1 *w, uint32_t *code) {
    if (code) *code = w->exit_code;
    return w->exited;
}

uint64_t wasi_p1_calls(const WasiP1 *w) { return w->calls; }

/* ---- string vectors (args / environ) ---- */
static uint16_t strv_sizes(Mem *m, char **v, int n, uint32_t count_ptr, uint32_t size_ptr) {
    if (!in_bounds(m, count_ptr, 4) || !in_bounds(m, size_ptr, 4)) return E_FAULT;
    uint64_t total = 0;
    for (int i = 0; i < n; i++) total += strlen(v[i]) + 1u;
    if (total > UINT32_MAX) return E_OVERFLOW;
    put_u32(m->base + count_ptr, (uint32_t)n);
    put_u32(m->base + size_ptr, (uint32_t)total);
    return E_SUCCESS;
}

static uint16_t strv_get(Mem *m, char **v, int n, uint32_t ptrs, uint32_t buf) {
    uint64_t total = 0;
    for (int i = 0; i < n; i++) total += strlen(v[i]) + 1u;
    if (!in_bounds(m, ptrs, (uint64_t)n * 4u) || !in_bounds(m, buf, total)) return E_FAULT;
    uint64_t off = buf;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(v[i]) + 1u;
        put_u32(m->base + ptrs + (uint64_t)i * 4u, (uint32_t)off);
        memcpy(m->base + off, v[i], l);
        off += l;
    }
    return E_SUCCESS;
}

/* ---- clocks / random ---- */
static int clock_of(uint32_t id, clockid_t *out) {
    switch (id) {
    case 0: *out = CLOCK_REALTIME; return 0;
    case 1: *out = CLOCK_MONOTONIC; return 0;
    case 2: *out = CLOCK_PROCESS_CPUTIME_ID; return 0;
    case 3: *out = CLOCK_THREAD_CPUTIME_ID; return 0;
    default: return -1;
    }
}

static uint64_t now_ns(clockid_t c) {
    struct timespec ts;
    if (clock_gettime(c, &ts) != 0) return 0;
    return ts_ns(ts);
}

static int fill_random(uint8_t *p, size_t n) {
#if defined(__APPLE__) || defined(__ANDROID__) /* Bionic has getrandom() only from API 28 */
    arc4random_buf(p, n);
    return 0;
#else
    while (n > 0) {
        ssize_t r = getrandom(p, n, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (fd < 0) return -1;
            while (n > 0) {
                ssize_t k = read(fd, p, n);
                if (k <= 0) { if (k < 0 && errno == EINTR) continue; close(fd); return -1; }
                p += k;
                n -= (size_t)k;
            }
            close(fd);
            return 0;
        }
        p += r;
        n -= (size_t)r;
    }
    return 0;
#endif
}

/* ---- iovecs ---- */
#define IOV_CAP 1024u

static uint16_t gather_iovs(Mem *m, uint32_t iovs, uint32_t n, struct iovec *out, int *cnt) {
    if (!in_bounds(m, iovs, (uint64_t)n * 8u)) return E_FAULT;
    uint32_t use = n < IOV_CAP ? n : IOV_CAP;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t ptr = get_u32(m->base + iovs + (uint64_t)i * 8u);
        uint32_t len = get_u32(m->base + iovs + (uint64_t)i * 8u + 4u);
        if (!in_bounds(m, ptr, len)) return E_FAULT;
        if (i < use) {
            out[i].iov_base = m->base + ptr;
            out[i].iov_len = len;
        }
    }
    *cnt = (int)use;
    return E_SUCCESS;
}

/* rw: 0 = read, 1 = write; positional when pos != NULL. */
static uint16_t do_rw(WasiP1 *w, Mem *m, uint32_t fd, uint32_t iovs, uint32_t n, const uint64_t *pos,
                      uint32_t ret_ptr, int rw) {
    WasiFd *f = fd_get(w, fd);
    if (!f) return E_BADF;
    if (f->type == FT_DIR) return E_ISDIR;
    if (!in_bounds(m, ret_ptr, 4)) return E_FAULT;
    if (pos && *pos > (uint64_t)INT64_MAX) return E_INVAL;
    struct iovec v[IOV_CAP];
    int cnt = 0;
    uint16_t e = gather_iovs(m, iovs, n, v, &cnt);
    if (e) return e;
    ssize_t r;
    do {
        if (pos) r = rw ? pwritev(f->host_fd, v, cnt, (off_t)*pos) : preadv(f->host_fd, v, cnt, (off_t)*pos);
        else r = rw ? writev(f->host_fd, v, cnt) : readv(f->host_fd, v, cnt);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return werr(errno);
    if ((uint64_t)r > UINT32_MAX) r = (ssize_t)UINT32_MAX;
    put_u32(m->base + ret_ptr, (uint32_t)r);
    return E_SUCCESS;
}

/* ---- filesystem calls ---- */
static uint16_t dir_arg(WasiP1 *w, uint32_t fd, WasiFd **out) {
    WasiFd *f = fd_get(w, fd);
    if (!f) return E_BADF;
    if (f->type != FT_DIR) return E_NOTDIR;
    *out = f;
    return E_SUCCESS;
}

static uint16_t path_arg(WasiP1 *w, Mem *m, uint32_t fd, uint32_t path, uint32_t plen, int follow,
                         Resolved *r) {
    WasiFd *d;
    uint16_t e = dir_arg(w, fd, &d);
    if (e) return e;
    if (!in_bounds(m, path, plen)) return E_FAULT;
    return resolve(d->host_fd, m->base + path, plen, follow, r);
}

static uint16_t do_path_open(WasiP1 *w, Mem *m, const uint64_t *a) {
    uint32_t dirfd = (uint32_t)a[0], dirflags = (uint32_t)a[1], path = (uint32_t)a[2], plen = (uint32_t)a[3];
    uint32_t oflags = (uint32_t)a[4] & 0xffffu, fdflags = (uint32_t)a[7] & 0xffffu, ret = (uint32_t)a[8];
    uint64_t rb = a[5], ri = a[6];
    if (!in_bounds(m, ret, 4)) return E_FAULT;
    if (oflags & ~(uint32_t)(OF_CREAT | OF_DIRECTORY | OF_EXCL | OF_TRUNC)) return E_INVAL;
    WasiFd *parent;
    uint16_t e = dir_arg(w, dirfd, &parent);
    if (e) return e;
    /* fd_alloc() below may realloc the fd table: never touch `parent` after it. */
    const int parent_fd = parent->host_fd;
    const uint64_t parent_inh = parent->rights_inh;
    parent = NULL;
    Resolved r;
    if (!in_bounds(m, path, plen)) return E_FAULT;
    e = resolve(parent_fd, m->base + path, plen, dirflags & LOOKUP_FOLLOW, &r);
    if (e) return e;

    int want_write = (rb & (RT_FD_WRITE | RT_FD_ALLOCATE | RT_FD_FILESTAT_SET_SIZE)) != 0;
    int want_read = (rb & (RT_FD_READ | RT_FD_READDIR)) != 0;
    int flags = O_CLOEXEC | O_NOFOLLOW;
    if (oflags & OF_DIRECTORY) flags |= O_DIRECTORY | O_RDONLY;
    else if (want_write && want_read) flags |= O_RDWR;
    else if (want_write) flags |= O_WRONLY;
    else flags |= O_RDONLY;
    if (oflags & OF_CREAT) flags |= O_CREAT;
    if (oflags & OF_EXCL) flags |= O_EXCL;
    if (oflags & OF_TRUNC) {
        flags |= O_TRUNC;
        if ((flags & O_ACCMODE) == O_RDONLY) flags = (flags & ~O_ACCMODE) | O_WRONLY;
    }
    if (r.must_dir) flags |= O_DIRECTORY;
    if (fdflags & FDF_APPEND) flags |= O_APPEND;
    if (fdflags & FDF_NONBLOCK) flags |= O_NONBLOCK;
    if (fdflags & FDF_SYNC) flags |= O_SYNC;
#ifdef O_DSYNC
    if (fdflags & FDF_DSYNC) flags |= O_DSYNC;
#endif
#ifdef O_RSYNC
    if (fdflags & FDF_RSYNC) flags |= O_RSYNC;
#endif
    int hfd;
    do hfd = openat(r.dirfd, r.name, flags, 0666);
    while (hfd < 0 && errno == EINTR);
    int oerr = errno;
    resolved_close(&r);
    if (hfd < 0) return werr(oerr); /* O_NOFOLLOW on a final symlink: ELOOP */
    struct stat st;
    if (fstat(hfd, &st) != 0) { int fe = errno; close(hfd); return werr(fe); }
    uint32_t gfd;
    if (fd_alloc(w, &gfd)) { close(hfd); return E_NFILE; }
    WasiFd *f = &w->fds[gfd];
    f->used = 1;
    f->host_fd = hfd;
    f->own = 1;
    f->type = filetype_of(st.st_mode);
    uint64_t max = f->type == FT_DIR ? RIGHTS_DIR : rights_for(f->type, hfd);
    f->rights_base = rb & max & parent_inh;
    f->rights_inh = ri & parent_inh;
    f->preopen = NULL;
    put_u32(m->base + ret, gfd);
    return E_SUCCESS;
}

static uint16_t do_readdir(WasiP1 *w, Mem *m, uint32_t fd, uint32_t buf, uint32_t blen, uint64_t cookie,
                           uint32_t ret) {
    WasiFd *f;
    uint16_t e = dir_arg(w, fd, &f);
    if (e) return e;
    if (!in_bounds(m, buf, blen) || !in_bounds(m, ret, 4)) return E_FAULT;
    int dfd = openat(f->host_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return werr(errno);
    DIR *d = fdopendir(dfd);
    if (!d) { int de = errno; close(dfd); return werr(de); }
    uint64_t idx = 0;
    uint32_t used = 0;
    struct dirent *de;
    errno = 0;
    while (used < blen && (de = readdir(d)) != NULL) {
        if (idx++ < cookie) continue;
        size_t nl = strlen(de->d_name);
        uint8_t hdr[24];
        memset(hdr, 0, sizeof hdr);
        put_u64(hdr + 0, idx);
        put_u64(hdr + 8, (uint64_t)de->d_ino);
        put_u32(hdr + 16, (uint32_t)nl);
        uint8_t t = FT_UNKNOWN;
        switch (de->d_type) {
        case DT_REG: t = FT_REG; break;
        case DT_DIR: t = FT_DIR; break;
        case DT_LNK: t = FT_SYMLINK; break;
        case DT_CHR: t = FT_CHAR; break;
        case DT_BLK: t = FT_BLOCK; break;
        case DT_SOCK: t = FT_STREAM; break;
        default: {
            struct stat st;
            if (fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) t = filetype_of(st.st_mode);
        }
        }
        hdr[20] = t;
        uint32_t room = blen - used;
        uint32_t k = room < 24u ? room : 24u;
        memcpy(m->base + buf + used, hdr, k);
        used += k;
        room = blen - used;
        uint32_t kn = room < nl ? room : (uint32_t)nl;
        memcpy(m->base + buf + used, de->d_name, kn);
        used += kn;
    }
    closedir(d);
    put_u32(m->base + ret, used);
    return E_SUCCESS;
}

static int times_arg(uint64_t atim, uint64_t mtim, uint32_t fst, struct timespec ts[2]) {
    if ((fst & FST_ATIM) && (fst & FST_ATIM_NOW)) return -1;
    if ((fst & FST_MTIM) && (fst & FST_MTIM_NOW)) return -1;
    if (fst & ~(uint32_t)(FST_ATIM | FST_ATIM_NOW | FST_MTIM | FST_MTIM_NOW)) return -1;
    ts[0].tv_sec = 0; ts[1].tv_sec = 0;
    ts[0].tv_nsec = (fst & FST_ATIM_NOW) ? UTIME_NOW : UTIME_OMIT;
    ts[1].tv_nsec = (fst & FST_MTIM_NOW) ? UTIME_NOW : UTIME_OMIT;
    if (fst & FST_ATIM) { ts[0].tv_sec = (time_t)(atim / 1000000000ull); ts[0].tv_nsec = (long)(atim % 1000000000ull); }
    if (fst & FST_MTIM) { ts[1].tv_sec = (time_t)(mtim / 1000000000ull); ts[1].tv_nsec = (long)(mtim % 1000000000ull); }
    return 0;
}

/* ---- poll_oneoff ---- */
static uint16_t do_poll(WasiP1 *w, Mem *m, uint32_t in, uint32_t out, uint32_t nsubs, uint32_t nev_ptr) {
    if (nsubs == 0) return E_INVAL;
    if (!in_bounds(m, in, (uint64_t)nsubs * 48u) || !in_bounds(m, out, (uint64_t)nsubs * 32u) ||
        !in_bounds(m, nev_ptr, 4))
        return E_FAULT;
    struct pollfd *pfd = calloc(nsubs, sizeof *pfd);
    uint32_t *pmap = calloc(nsubs, sizeof *pmap);
    uint64_t *deadline = calloc(nsubs, sizeof *deadline); /* monotonic ns, clocks only */
    if (!pfd || !pmap || !deadline) { free(pfd); free(pmap); free(deadline); return E_NOMEM; }
    uint32_t npfd = 0, nev = 0;
    int have_clock = 0;
    uint64_t start = now_ns(CLOCK_MONOTONIC), soonest = UINT64_MAX;
    uint16_t rc = E_SUCCESS;
#define EMIT(ud, err, type, nbytes, flags) do {                       \
        uint8_t *ev_ = m->base + out + (uint64_t)nev * 32u;           \
        memset(ev_, 0, 32);                                          \
        put_u64(ev_ + 0, (ud));                                      \
        put_u16(ev_ + 8, (err));                                     \
        ev_[10] = (type);                                            \
        put_u64(ev_ + 16, (nbytes));                                 \
        put_u16(ev_ + 24, (flags));                                  \
        nev++;                                                       \
    } while (0)
    /* Pass 1: validate, collect, report immediate errors. Read subscriptions before writing any
     * events (the buffers may overlap). */
    uint8_t *subs = malloc((size_t)nsubs * 48u);
    if (!subs) { rc = E_NOMEM; goto done; }
    memcpy(subs, m->base + in, (size_t)nsubs * 48u);
    for (uint32_t i = 0; i < nsubs; i++) {
        const uint8_t *s = subs + (size_t)i * 48u;
        uint8_t tag = s[8];
        if (tag > EV_FD_WRITE) { rc = E_INVAL; goto done; }
    }
    for (uint32_t i = 0; i < nsubs; i++) {
        const uint8_t *s = subs + (size_t)i * 48u;
        uint64_t ud = get_u64(s);
        uint8_t tag = s[8];
        deadline[i] = UINT64_MAX;
        if (tag == EV_CLOCK) {
            uint32_t id = get_u32(s + 16);
            uint64_t timeout = get_u64(s + 24);
            uint16_t fl = get_u16(s + 40);
            clockid_t c;
            if (clock_of(id, &c)) { EMIT(ud, E_INVAL, EV_CLOCK, 0, 0); continue; }
            uint64_t rel = timeout;
            if (fl & 1u) {
                uint64_t now = now_ns(c);
                rel = timeout > now ? timeout - now : 0;
            }
            deadline[i] = rel > UINT64_MAX - start ? UINT64_MAX - 1 : start + rel;
            if (deadline[i] < soonest) soonest = deadline[i];
            have_clock = 1;
        } else {
            uint32_t fd = get_u32(s + 16);
            WasiFd *f = fd_get(w, fd);
            if (!f) { EMIT(ud, E_BADF, tag, 0, 0); continue; }
            pfd[npfd].fd = f->host_fd;
            pfd[npfd].events = tag == EV_FD_READ ? POLLIN : POLLOUT;
            pmap[npfd++] = i;
        }
    }
    for (;;) {
        int timeout_ms = -1;
        if (nev > 0) timeout_ms = 0;
        else if (have_clock) {
            uint64_t now = now_ns(CLOCK_MONOTONIC);
            uint64_t rel = soonest > now ? soonest - now : 0;
            if (npfd == 0) {
                /* Pure sleep: nanosecond precision. */
                if (rel) {
                    struct timespec req = {(time_t)(rel / 1000000000ull), (long)(rel % 1000000000ull)};
                    while (nanosleep(&req, &req) != 0 && errno == EINTR) {}
                }
                timeout_ms = 0;
            } else {
                uint64_t ms = (rel + 999999ull) / 1000000ull;
                timeout_ms = ms > INT_MAX ? INT_MAX : (int)ms;
            }
        }
        int n = npfd ? poll(pfd, npfd, timeout_ms) : 0;
        if (n < 0) {
            if (errno == EINTR) continue;
            rc = werr(errno);
            goto done;
        }
        for (uint32_t k = 0; k < npfd && n > 0; k++) {
            if (!pfd[k].revents) continue;
            const uint8_t *s = subs + (size_t)pmap[k] * 48u;
            uint8_t tag = s[8];
            uint16_t err = (pfd[k].revents & POLLNVAL) ? E_BADF : E_SUCCESS;
            uint16_t flags = (pfd[k].revents & POLLHUP) ? 1u : 0u;
            uint64_t nbytes = 0;
            if (!err && tag == EV_FD_READ) {
                int avail = 0;
                struct stat st;
                if (fstat(pfd[k].fd, &st) == 0 && S_ISREG(st.st_mode)) {
                    off_t cur = lseek(pfd[k].fd, 0, SEEK_CUR);
                    if (cur >= 0 && st.st_size > cur) nbytes = (uint64_t)(st.st_size - cur);
                } else if (ioctl(pfd[k].fd, FIONREAD, &avail) == 0 && avail > 0) {
                    nbytes = (uint64_t)avail;
                }
            }
            EMIT(get_u64(s), err, tag, nbytes, flags);
        }
        if (have_clock) {
            uint64_t now = now_ns(CLOCK_MONOTONIC);
            for (uint32_t i = 0; i < nsubs; i++) {
                const uint8_t *s = subs + (size_t)i * 48u;
                if (s[8] == EV_CLOCK && deadline[i] != UINT64_MAX && deadline[i] <= now)
                    EMIT(get_u64(s), E_SUCCESS, EV_CLOCK, 0, 0);
            }
        }
        if (nev > 0) break;
        if (!have_clock && npfd == 0) break; /* nothing can ever fire */
    }
    put_u32(m->base + nev_ptr, nev);
done:
#undef EMIT
    free(subs);
    free(pfd);
    free(pmap);
    free(deadline);
    return rc;
}

/* ---- dispatcher ---- */
uint32_t wasi_p1_host_call(void *ud, uint32_t func_idx, const uint64_t *args, uint32_t nargs,
                           uint64_t *results, uint32_t nresults) {
    WasiP1 *w = ud;
    w->calls++;
    if (func_idx >= w->nimports) return WASI_P1_BAD_CALL_RC;
    const WasiImport *imp = &w->imports[func_idx];
    if (nargs != imp->nparams || nresults != imp->nresults) return WASI_P1_BAD_CALL_RC;
    Mem m;
    m.base = w->mem(w->mem_ud, &m.size);
    if (!m.base) m.size = 0;
#define A32(i) ((uint32_t)args[i])
#define A64(i) (args[i])
    uint16_t e = E_SUCCESS;
    switch ((WasiFn)imp->fn) {
    case WF_UNBOUND:
    case WF_ENOSYS:
        for (uint32_t i = 0; i < nresults; i++) results[i] = 0;
        if (nresults) results[0] = E_NOSYS;
        return 0;
    case WF_PROC_EXIT:
        w->exited = 1;
        w->exit_code = A32(0);
        return WASI_P1_EXIT_RC;

    case WF_ARGS_SIZES_GET: e = strv_sizes(&m, w->argv, w->argc, A32(0), A32(1)); break;
    case WF_ARGS_GET: e = strv_get(&m, w->argv, w->argc, A32(0), A32(1)); break;
    case WF_ENVIRON_SIZES_GET: e = strv_sizes(&m, w->envp, w->envc, A32(0), A32(1)); break;
    case WF_ENVIRON_GET: e = strv_get(&m, w->envp, w->envc, A32(0), A32(1)); break;

    case WF_CLOCK_RES_GET: {
        clockid_t c;
        struct timespec ts;
        if (clock_of(A32(0), &c)) { e = E_INVAL; break; }
        if (!in_bounds(&m, A32(1), 8)) { e = E_FAULT; break; }
        if (clock_getres(c, &ts) != 0) { e = werr(errno); break; }
        put_u64(m.base + A32(1), ts_ns(ts));
        break;
    }
    case WF_CLOCK_TIME_GET: {
        clockid_t c;
        struct timespec ts;
        if (clock_of(A32(0), &c)) { e = E_INVAL; break; }
        if (!in_bounds(&m, A32(2), 8)) { e = E_FAULT; break; }
        if (clock_gettime(c, &ts) != 0) { e = werr(errno); break; }
        put_u64(m.base + A32(2), ts_ns(ts));
        break;
    }
    case WF_RANDOM_GET:
        if (!in_bounds(&m, A32(0), A32(1))) { e = E_FAULT; break; }
        if (fill_random(m.base + A32(0), A32(1))) e = E_IO;
        break;
    case WF_SCHED_YIELD: sched_yield(); break;
    case WF_PROC_RAISE: e = E_NOTSUP; break;

    case WF_FD_WRITE: e = do_rw(w, &m, A32(0), A32(1), A32(2), NULL, A32(3), 1); break;
    case WF_FD_READ: e = do_rw(w, &m, A32(0), A32(1), A32(2), NULL, A32(3), 0); break;
    case WF_FD_PWRITE: {
        uint64_t pos = A64(3);
        WasiFd *f = fd_get(w, A32(0));
        if (f && (f->rights_base & RT_FD_SEEK) == 0) { e = E_SPIPE; break; }
        e = do_rw(w, &m, A32(0), A32(1), A32(2), &pos, A32(4), 1);
        break;
    }
    case WF_FD_PREAD: {
        uint64_t pos = A64(3);
        WasiFd *f = fd_get(w, A32(0));
        if (f && (f->rights_base & RT_FD_SEEK) == 0) { e = E_SPIPE; break; }
        e = do_rw(w, &m, A32(0), A32(1), A32(2), &pos, A32(4), 0);
        break;
    }
    case WF_FD_SEEK: {
        WasiFd *f = fd_get(w, A32(0));
        uint32_t whence = A32(2) & 0xffu;
        if (!f) { e = E_BADF; break; }
        if (!in_bounds(&m, A32(3), 8)) { e = E_FAULT; break; }
        if (f->type == FT_DIR) { e = E_BADF; break; }
        if ((A32(2) & ~0xffu) || whence > 2) { e = E_INVAL; break; }
        if ((f->rights_base & (RT_FD_SEEK | RT_FD_TELL)) == 0) { e = E_SPIPE; break; }
        off_t r = lseek(f->host_fd, (off_t)(int64_t)A64(1), whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END);
        if (r < 0) { e = werr(errno); break; }
        put_u64(m.base + A32(3), (uint64_t)r);
        break;
    }
    case WF_FD_TELL: {
        WasiFd *f = fd_get(w, A32(0));
        if (!f) { e = E_BADF; break; }
        if (!in_bounds(&m, A32(1), 8)) { e = E_FAULT; break; }
        if (f->type == FT_DIR) { e = E_BADF; break; }
        if ((f->rights_base & RT_FD_TELL) == 0) { e = E_SPIPE; break; }
        off_t r = lseek(f->host_fd, 0, SEEK_CUR);
        if (r < 0) { e = werr(errno); break; }
        put_u64(m.base + A32(1), (uint64_t)r);
        break;
    }
    case WF_FD_CLOSE: {
        WasiFd *f = fd_get(w, A32(0));
        if (!f) { e = E_BADF; break; }
        fd_release(f);
        break;
    }
    case WF_FD_RENUMBER: {
        WasiFd *from = fd_get(w, A32(0)), *to = fd_get(w, A32(1));
        if (!from || !to) { e = E_BADF; break; }
        if (from == to) break;
        fd_release(to);
        *to = *from;
        memset(from, 0, sizeof *from);
        from->host_fd = -1;
        break;
    }
    case WF_FD_SYNC:
    case WF_FD_DATASYNC: {
        WasiFd *f = fd_get(w, A32(0));
        if (!f) { e = E_BADF; break; }
#if defined(__APPLE__)
        if (fsync(f->host_fd) != 0) e = werr(errno);
#else
        if ((imp->fn == WF_FD_SYNC ? fsync(f->host_fd) : fdatasync(f->host_fd)) != 0) e = werr(errno);
#endif
        if (e == E_INVAL || e == E_NOTSUP) e = E_SUCCESS; /* pipes/ttys: nothing to sync */
        break;
    }
    case WF_FD_ADVISE: {
        WasiFd *f = fd_get(w, A32(0));
        if (!f) { e = E_BADF; break; }
        if ((A32(3) & 0xffu) > 5u || (A32(3) & ~0xffu)) { e = E_INVAL; break; }
        if (f->type == FT_DIR) { e = E_BADF; break; }
#if defined(__linux__)
        static const int adv[] = {POSIX_FADV_NORMAL, POSIX_FADV_SEQUENTIAL, POSIX_FADV_RANDOM,
                                  POSIX_FADV_WILLNEED, POSIX_FADV_DONTNEED, POSIX_FADV_NOREUSE};
        int r = posix_fadvise(f->host_fd, (off_t)A64(1), (off_t)A64(2), adv[A32(3) & 0xffu]);
        if (r && r != ESPIPE) e = werr(r);
#endif
        break;
    }
    case WF_FD_ALLOCATE: {
        WasiFd *f = fd_get(w, A32(0));
        if (!f) { e = E_BADF; break; }
        if (f->type != FT_REG) { e = f->type == FT_DIR ? E_BADF : E_SPIPE; break; }
        uint64_t off = A64(1), len = A64(2);
        if (off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off) { e = E_FBIG; break; }
        struct stat st;
        if (fstat(f->host_fd, &st) != 0) { e = werr(errno); break; }
        if ((uint64_t)st.st_size < off + len && ftruncate(f->host_fd, (off_t)(off + len)) != 0) e = werr(errno);
        break;
    }
    case WF_FD_FDSTAT_GET: {
        WasiFd *f = fd_get(w, A32(0));
        if (!f) { e = E_BADF; break; }
        if (!in_bounds(&m, A32(1), 24)) { e = E_FAULT; break; }
        int fl = fcntl(f->host_fd, F_GETFL);
        uint16_t wf = 0;
        if (fl >= 0) {
            if (fl & O_APPEND) wf |= FDF_APPEND;
            if (fl & O_NONBLOCK) wf |= FDF_NONBLOCK;
#ifdef O_DSYNC
            if (fl & O_DSYNC) wf |= FDF_DSYNC;
#endif
            if ((fl & O_SYNC) == O_SYNC) wf |= FDF_SYNC;
        }
        uint8_t *p = m.base + A32(1);
        memset(p, 0, 24);
        p[0] = f->type;
        put_u16(p + 2, wf);
        put_u64(p + 8, f->rights_base);
        put_u64(p + 16, f->rights_inh);
        break;
    }
    case WF_FD_FDSTAT_SET_FLAGS: {
        WasiFd *f = fd_get(w, A32(0));
        uint32_t want = A32(1) & 0xffffu;
        if (!f) { e = E_BADF; break; }
        if (want & ~(uint32_t)(FDF_APPEND | FDF_NONBLOCK)) { e = E_NOTSUP; break; }
        int fl = fcntl(f->host_fd, F_GETFL);
        if (fl < 0) { e = werr(errno); break; }
        fl &= ~(O_APPEND | O_NONBLOCK);
        if (want & FDF_APPEND) fl |= O_APPEND;
        if (want & FDF_NONBLOCK) fl |= O_NONBLOCK;
        if (fcntl(f->host_fd, F_SETFL, fl) != 0) e = werr(errno);
        break;
    }
    case WF_FD_FDSTAT_SET_RIGHTS: {
        WasiFd *f = fd_get(w, A32(0));
        if (!f) { e = E_BADF; break; }
        if ((A64(1) & ~f->rights_base) || (A64(2) & ~f->rights_inh)) { e = E_NOTCAPABLE; break; }
        f->rights_base = A64(1);
        f->rights_inh = A64(2);
        break;
    }
    case WF_FD_FILESTAT_GET: {
        WasiFd *f = fd_get(w, A32(0));
        struct stat st;
        if (!f) { e = E_BADF; break; }
        if (!in_bounds(&m, A32(1), 64)) { e = E_FAULT; break; }
        if (fstat(f->host_fd, &st) != 0) { e = werr(errno); break; }
        put_filestat(m.base + A32(1), &st);
        break;
    }
    case WF_FD_FILESTAT_SET_SIZE: {
        WasiFd *f = fd_get(w, A32(0));
        if (!f) { e = E_BADF; break; }
        if (f->type == FT_DIR) { e = E_BADF; break; }
        if (A64(1) > (uint64_t)INT64_MAX) { e = E_FBIG; break; }
        if (ftruncate(f->host_fd, (off_t)A64(1)) != 0) e = werr(errno);
        break;
    }
    case WF_FD_FILESTAT_SET_TIMES: {
        WasiFd *f = fd_get(w, A32(0));
        struct timespec ts[2];
        if (!f) { e = E_BADF; break; }
        if (times_arg(A64(1), A64(2), A32(3) & 0xffffu, ts) || (A32(3) & ~0xffffu)) { e = E_INVAL; break; }
        if (futimens(f->host_fd, ts) != 0) e = werr(errno);
        break;
    }
    case WF_FD_PRESTAT_GET: {
        WasiFd *f = fd_get(w, A32(0));
        if (!f || !f->preopen) { e = E_BADF; break; }
        if (!in_bounds(&m, A32(1), 8)) { e = E_FAULT; break; }
        uint8_t *p = m.base + A32(1);
        memset(p, 0, 8);
        put_u32(p + 4, (uint32_t)strlen(f->preopen));
        break;
    }
    case WF_FD_PRESTAT_DIR_NAME: {
        WasiFd *f = fd_get(w, A32(0));
        if (!f || !f->preopen) { e = E_BADF; break; }
        size_t nl = strlen(f->preopen);
        if (!in_bounds(&m, A32(1), A32(2))) { e = E_FAULT; break; }
        if (A32(2) < nl) { e = E_NAMETOOLONG; break; }
        memcpy(m.base + A32(1), f->preopen, nl);
        break;
    }
    case WF_FD_READDIR: e = do_readdir(w, &m, A32(0), A32(1), A32(2), A64(3), A32(4)); break;

    case WF_PATH_OPEN: e = do_path_open(w, &m, args); break;
    case WF_PATH_CREATE_DIRECTORY: {
        Resolved r;
        e = path_arg(w, &m, A32(0), A32(1), A32(2), 0, &r);
        if (e) break;
        if (mkdirat(r.dirfd, r.name, 0777) != 0) e = werr(errno);
        resolved_close(&r);
        break;
    }
    case WF_PATH_REMOVE_DIRECTORY: {
        Resolved r;
        e = path_arg(w, &m, A32(0), A32(1), A32(2), 0, &r);
        if (e) break;
        if (strcmp(r.name, ".") == 0) e = E_INVAL;
        else if (unlinkat(r.dirfd, r.name, AT_REMOVEDIR) != 0) e = errno == EEXIST ? E_NOTEMPTY : werr(errno);
        resolved_close(&r);
        break;
    }
    case WF_PATH_UNLINK_FILE: {
        Resolved r;
        struct stat st;
        e = path_arg(w, &m, A32(0), A32(1), A32(2), 0, &r);
        if (e) break;
        if (r.must_dir || (fstatat(r.dirfd, r.name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode)))
            e = E_ISDIR; /* uniform across Linux (EISDIR) and macOS (EPERM) */
        else if (unlinkat(r.dirfd, r.name, 0) != 0) e = werr(errno);
        resolved_close(&r);
        break;
    }
    case WF_PATH_FILESTAT_GET: {
        Resolved r;
        struct stat st;
        if (!in_bounds(&m, A32(4), 64)) { e = E_FAULT; break; }
        e = path_arg(w, &m, A32(0), A32(2), A32(3), A32(1) & LOOKUP_FOLLOW, &r);
        if (e) break;
        if (fstatat(r.dirfd, r.name, &st, AT_SYMLINK_NOFOLLOW) != 0) e = werr(errno);
        else if (r.must_dir && !S_ISDIR(st.st_mode)) e = E_NOTDIR;
        else put_filestat(m.base + A32(4), &st);
        resolved_close(&r);
        break;
    }
    case WF_PATH_FILESTAT_SET_TIMES: {
        Resolved r;
        struct timespec ts[2];
        if (times_arg(A64(4), A64(5), A32(6) & 0xffffu, ts) || (A32(6) & ~0xffffu)) { e = E_INVAL; break; }
        e = path_arg(w, &m, A32(0), A32(2), A32(3), A32(1) & LOOKUP_FOLLOW, &r);
        if (e) break;
        if (utimensat(r.dirfd, r.name, ts, AT_SYMLINK_NOFOLLOW) != 0) e = werr(errno);
        resolved_close(&r);
        break;
    }
    case WF_PATH_READLINK: {
        Resolved r;
        if (!in_bounds(&m, A32(3), A32(4)) || !in_bounds(&m, A32(5), 4)) { e = E_FAULT; break; }
        e = path_arg(w, &m, A32(0), A32(1), A32(2), 0, &r);
        if (e) break;
        char tmp[PATH_BUF];
        ssize_t n = readlinkat(r.dirfd, r.name, tmp, sizeof tmp);
        if (n < 0) e = werr(errno);
        else {
            uint32_t k = (uint64_t)n < A32(4) ? (uint32_t)n : A32(4);
            memcpy(m.base + A32(3), tmp, k);
            put_u32(m.base + A32(5), k);
        }
        resolved_close(&r);
        break;
    }
    case WF_PATH_SYMLINK: {
        Resolved r;
        if (!in_bounds(&m, A32(0), A32(1))) { e = E_FAULT; break; }
        if (A32(1) == 0 || A32(1) >= PATH_BUF) { e = A32(1) ? E_NAMETOOLONG : E_NOENT; break; }
        char target[PATH_BUF];
        memcpy(target, m.base + A32(0), A32(1));
        target[A32(1)] = 0;
        if (memchr(target, 0, A32(1))) { e = E_INVAL; break; }
        if (target[0] == '/') { e = E_NOTCAPABLE; break; }
        e = path_arg(w, &m, A32(2), A32(3), A32(4), 0, &r);
        if (e) break;
        if (symlinkat(target, r.dirfd, r.name) != 0) e = werr(errno);
        resolved_close(&r);
        break;
    }
    case WF_PATH_LINK: {
        Resolved a, b;
        e = path_arg(w, &m, A32(0), A32(2), A32(3), A32(1) & LOOKUP_FOLLOW, &a);
        if (e) break;
        e = path_arg(w, &m, A32(4), A32(5), A32(6), 0, &b);
        if (e) { resolved_close(&a); break; }
        if (linkat(a.dirfd, a.name, b.dirfd, b.name, 0) != 0) e = werr(errno);
        resolved_close(&a);
        resolved_close(&b);
        break;
    }
    case WF_PATH_RENAME: {
        Resolved a, b;
        e = path_arg(w, &m, A32(0), A32(1), A32(2), 0, &a);
        if (e) break;
        e = path_arg(w, &m, A32(3), A32(4), A32(5), 0, &b);
        if (e) { resolved_close(&a); break; }
        if (renameat(a.dirfd, a.name, b.dirfd, b.name) != 0) e = werr(errno);
        resolved_close(&a);
        resolved_close(&b);
        break;
    }
    case WF_POLL_ONEOFF: e = do_poll(w, &m, A32(0), A32(1), A32(2), A32(3)); break;

    case WF_SOCK_ACCEPT:
    case WF_SOCK_RECV:
    case WF_SOCK_SEND:
    case WF_SOCK_SHUTDOWN: {
        WasiFd *f = fd_get(w, A32(0));
        e = !f ? E_BADF : (f->type == FT_STREAM || f->type == FT_DGRAM) ? E_NOTSUP : E_NOTSOCK;
        break;
    }
    }
#undef A32
#undef A64
    results[0] = e;
    return 0;
}
