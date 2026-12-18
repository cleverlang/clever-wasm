#!/usr/bin/env python3
"""WASI Preview 1 conformance + JIT/interpreter parity suite for the `clever-wasm` CLI.

Every guest is a real WASI P1 module: C programs built against wasi-libc with
`zig cc --target=wasm32-wasi`, hand-written WAT for exact pointer/edge cases, and (when its
sources are available) the unmodified zlib 1.3.1 `example` and `minigzip` programs.

For every case the module runs under `--jit` AND `--interp` and the suite asserts:
  * bit-exact parity: identical exit status, stdout, stderr and resulting sandbox tree;
  * non-vacuity: the `--jit` run really executed native code (native > 0 defined functions
    compiled) and the `--interp` run executed none;
  * the case's own expectations (exact output, exit codes, host-side file contents, EFAULT on
    every out-of-bounds pointer form, ENOTCAPABLE on every sandbox escape).
With --asan the whole suite is repeated against out/clever-wasm-asan (host C under
-fsanitize=address,undefined) and its results must equal the regular binary's.

usage: test_wasi_p1.py [--bin out/clever-wasm] [--asan] [--json out/wasi_p1.json] [-k NAME] [--require-all]

The zlib cases need the zlib 1.3.1 sources (ZLIB_SRC=...); without them they are reported as
skipped, and --require-all turns a skip into a failure.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CACHE = os.path.join(ROOT, "out", "wasi_p1_tests")
ZIG = shutil.which("zig")
WAT2WASM = shutil.which("wat2wasm")
ZLIB_SRC = os.environ.get(
    "ZLIB_SRC",
    "/Users/betterclever/projects/wraith/.cache/ghostty/zig-pkg/N-V-__8AAB0eQwD-0MdOEBmz7intriBReIsIDNlukNVoNu6o")
ASAN_ENV = {
    # The JIT owns SIGSEGV/SIGBUS (guard-page traps); ASan must leave those signals to it.
    "ASAN_OPTIONS": "handle_segv=0:handle_sigbus=0:allow_user_segv_handler=1:detect_leaks=0:"
                    "halt_on_error=1:abort_on_error=0",
    "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
}

# --------------------------------------------------------------------------------------------
# Guest sources
# --------------------------------------------------------------------------------------------
HELLO_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
extern char **environ;
int main(int argc, char **argv) {
  printf("argc=%d\n", argc);
  for (int i = 0; i < argc; i++) printf("argv[%d]=%s\n", i, argv[i]);
  for (char **e = environ; *e; e++) printf("env %s\n", *e);
  const char *foo = getenv("FOO"), *missing = getenv("MISSING");
  printf("getenv(FOO)=%s\n", foo ? foo : "(null)");
  printf("getenv(MISSING)=%s\n", missing ? missing : "(null)");
  printf("isatty(1)=%d\n", isatty(1));
  fprintf(stderr, "to stderr: %d\n", 12345);
  puts("unicode: h\xc3\xa9llo \xe2\x9c\x93");
  if (argc > 1 && strcmp(argv[1], "ret3") == 0) return 3;
  return 0;
}
"""

EXIT_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wasi/api.h>
static int code;
__attribute__((noinline)) static int deep(int n) {
  if (n == 0) exit(code);           /* proc_exit from 300 nested guest frames */
  return deep(n - 1) + 1;
}
int main(int argc, char **argv) {
  printf("before exit\n");          /* buffered: exit() must flush it */
  code = argc > 1 ? atoi(argv[1]) : 0;
  if (argc > 2 && strcmp(argv[2], "deep") == 0) return deep(300);
  if (argc > 2 && strcmp(argv[2], "raw") == 0) { fflush(stdout); __wasi_proc_exit((__wasi_exitcode_t)code); }
  if (argc > 2 && strcmp(argv[2], "abort") == 0) abort();
  exit(code);
}
"""

CLOCKS_C = r"""
#include <stdio.h>
#include <time.h>
#include <wasi/api.h>
static long long ns(__wasi_clockid_t c) { __wasi_timestamp_t t = 0; __wasi_clock_time_get(c, 1, &t); return (long long)t; }
int main(void) {
  printf("realtime_sane=%d\n", ns(__WASI_CLOCKID_REALTIME) > 1704067200LL * 1000000000LL);
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  printf("libc_realtime_sane=%d\n", ts.tv_sec > 1704067200);
  __wasi_timestamp_t res = 0;
  printf("res rc=%d ok=%d\n", __wasi_clock_res_get(__WASI_CLOCKID_MONOTONIC, &res), res > 0 && res <= 1000000);
  long long prev = ns(__WASI_CLOCKID_MONOTONIC); int mono = 1;
  for (int i = 0; i < 20000; i++) { long long t = ns(__WASI_CLOCKID_MONOTONIC); if (t < prev) mono = 0; prev = t; }
  printf("monotonic=%d\n", mono);
  long long t0 = ns(__WASI_CLOCKID_MONOTONIC);
  struct timespec d = {0, 25000000};
  nanosleep(&d, NULL);
  long long el = ns(__WASI_CLOCKID_MONOTONIC) - t0;
  printf("nanosleep_ok=%d\n", el >= 25000000 && el < 5000000000LL);

  __wasi_subscription_t s[2] = {0};
  __wasi_event_t ev[2] = {0};
  __wasi_size_t n = 0;
  s[0].userdata = 111; s[0].u.tag = __WASI_EVENTTYPE_CLOCK;
  s[0].u.u.clock.id = __WASI_CLOCKID_MONOTONIC; s[0].u.u.clock.timeout = 10000000;
  s[1] = s[0]; s[1].userdata = 222; s[1].u.u.clock.timeout = 3000000000ULL;
  t0 = ns(__WASI_CLOCKID_MONOTONIC);
  int rc = __wasi_poll_oneoff(s, ev, 2, &n);
  el = ns(__WASI_CLOCKID_MONOTONIC) - t0;
  printf("poll2 rc=%d n=%u ud=%llu type=%d err=%d timing_ok=%d\n", rc, n, (unsigned long long)ev[0].userdata,
         ev[0].type, ev[0].error, el >= 10000000 && el < 2000000000LL);
  s[0].u.u.clock.flags = __WASI_SUBCLOCKFLAGS_SUBSCRIPTION_CLOCK_ABSTIME; s[0].u.u.clock.timeout = 1;
  rc = __wasi_poll_oneoff(s, ev, 1, &n);
  printf("poll_abs_past rc=%d n=%u ud=%llu\n", rc, n, (unsigned long long)ev[0].userdata);
  printf("poll0 rc=%d\n", __wasi_poll_oneoff(s, ev, 0, &n));
  s[0].userdata = 333; s[0].u.tag = __WASI_EVENTTYPE_FD_WRITE; s[0].u.u.fd_write.file_descriptor = 1;
  rc = __wasi_poll_oneoff(s, ev, 1, &n);
  printf("poll_stdout rc=%d n=%u ud=%llu type=%d err=%d\n", rc, n, (unsigned long long)ev[0].userdata, ev[0].type, ev[0].error);
  s[0].userdata = 444; s[0].u.u.fd_write.file_descriptor = 99;
  rc = __wasi_poll_oneoff(s, ev, 1, &n);
  printf("poll_badfd rc=%d n=%u ud=%llu err=%d\n", rc, n, (unsigned long long)ev[0].userdata, ev[0].error);
  __wasi_timestamp_t t;
  printf("bad clock=%d bad res=%d\n", __wasi_clock_time_get(99, 1, &t), __wasi_clock_res_get(99, &t));
  long long c0 = ns(__WASI_CLOCKID_PROCESS_CPUTIME_ID);
  volatile double x = 0; for (int i = 0; i < 3000000; i++) x += i * 0.5;
  printf("cputime_ok=%d thread_ok=%d\n", ns(__WASI_CLOCKID_PROCESS_CPUTIME_ID) > c0, ns(__WASI_CLOCKID_THREAD_CPUTIME_ID) > 0);
  printf("time_ok=%d\n", time(NULL) > 1704067200);
  printf("yield=%d\n", __wasi_sched_yield());
  return 0;
}
"""

RANDOM_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wasi/api.h>
static unsigned char big[1 << 20];
int main(void) {
  unsigned char a[32], b[32];
  int r1 = getentropy(a, sizeof a), r2 = getentropy(b, sizeof b), bits = 0;
  for (int i = 0; i < 32; i++) bits += __builtin_popcount(a[i]);
  printf("getentropy rc=%d,%d differ=%d bits_ok=%d\n", r1, r2, memcmp(a, b, 32) != 0, bits > 64 && bits < 192);
  int rc = __wasi_random_get(big, sizeof big);
  size_t z = 0; for (size_t i = 0; i < sizeof big; i++) z += big[i] == 0;
  printf("random_get 1MiB rc=%d zeros_ok=%d\n", rc, z < 6000);
  printf("random_get wrap=%d\n", __wasi_random_get((uint8_t *)0xFFFFFFF0u, 32));
  unsigned int u1 = arc4random(), u2 = arc4random();
  printf("arc4random differ=%d\n", u1 != u2 || arc4random() != u1);
  return 0;
}
"""

STDIN_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
int main(void) {
  size_t cap = 1 << 16, n = 0; unsigned char *buf = malloc(cap); size_t k;
  while ((k = fread(buf + n, 1, cap - n, stdin)) > 0) { n += k; if (n == cap) buf = realloc(buf, cap *= 2); }
  unsigned long long h = 1469598103934665603ULL; size_t lines = 0;
  for (size_t i = 0; i < n; i++) { h ^= buf[i]; h *= 1099511628211ULL; lines += buf[i] == '\n'; }
  printf("len=%zu lines=%zu fnv=%016llx\n", n, lines, h);
  for (size_t i = 0; i < n && i < 40; i++) putchar(isprint(buf[i]) ? toupper(buf[i]) : '.');
  putchar('\n');
  free(buf);
  return 0;
}
"""

COMPUTE_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
static uint32_t lcg(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s; }
static int cmpi(const void *a, const void *b) { int x = *(const int *)a, y = *(const int *)b; return (x > y) - (x < y); }
int main(void) {
  uint64_t h = 1469598103934665603ull;
  char *chunks[48];
  for (int i = 0; i < 48; i++) {            /* ~48 MiB of memory.grow */
    chunks[i] = malloc(1 << 20);
    if (!chunks[i]) { puts("oom"); return 1; }
    memset(chunks[i], i * 7 + 1, 1 << 20);
    chunks[i][i * 1000] = (char)i;
  }
  for (int i = 0; i < 48; i++)
    for (int k = 0; k < (1 << 20); k += 997) { h ^= (unsigned char)chunks[i][k]; h *= 1099511628211ull; }
  printf("heap fnv=%016llx\n", (unsigned long long)h);
  double s = 0, p = 1; float fs = 0;
  for (int i = 1; i <= 200000; i++) {
    double x = i * 1e-3;
    s += sin(x) * sqrt(x) / (1.0 + x * x);
    p *= 1.0 + 1e-6 * cos(x);
    fs += (float)i * 0.5f / (float)(i + 1);
  }
  printf("sum=%.17g prod=%.17g fsum=%.9g\n", s, p, (double)fs);
  printf("exp*log=%.17g pow=%.17g atan2=%.17g fmod=%.17g\n", exp(1.5) * log(10.0), pow(2.0, 0.5), atan2(-1.0, -3.0), fmod(1e10, 3.7));
  printf("nan=%d inf=%g -0=%g floor=%g rint=%g\n", isnan(sqrt(-1.0)), 1.0 / 0.0 * 1, -0.0, floor(-2.5), rint(2.5));
  uint32_t seed = 12345; int n = 300000; int *a = malloc(n * sizeof(int));
  for (int i = 0; i < n; i++) a[i] = (int)lcg(&seed);
  qsort(a, n, sizeof(int), cmpi);
  int sorted = 1; uint64_t q = 0;
  for (int i = 0; i < n; i++) { if (i && a[i - 1] > a[i]) sorted = 0; q = q * 31 + (uint32_t)a[i]; }
  printf("qsort sorted=%d hash=%016llx\n", sorted, (unsigned long long)q);
  size_t big = 1 << 20; char *out = malloc(big);  /* allocated after growth: high addresses */
  for (size_t i = 0; i < big; i++) out[i] = (i % 64 == 63) ? '\n' : (char)('a' + (i * 7) % 26);
  fwrite(out, 1, big, stdout);
  for (int i = 0; i < 48; i++) free(chunks[i]);
  free(a); free(out);
  return 0;
}
"""

FS_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <wasi/api.h>

static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s errno=%d\n", __LINE__, #c, errno); return 1; } } while (0)

static int popen_(const char *p, int follow, uint16_t oflags, __wasi_rights_t rights, __wasi_fd_t *out) {
  return __wasi_path_open(3, follow ? __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW : 0, p, oflags, rights, rights, 0, out);
}

int main(void) {
  __wasi_prestat_t ps; char name[64] = {0};
  CHECK(__wasi_fd_prestat_get(3, &ps) == 0);
  CHECK(__wasi_fd_prestat_dir_name(3, (uint8_t *)name, ps.u.dir.pr_name_len) == 0);
  printf("preopen fd3=%s tag=%d\n", name, ps.tag);
  printf("prestat fd4=%d fd1=%d\n", __wasi_fd_prestat_get(4, &ps), __wasi_fd_prestat_get(1, &ps));
  printf("dir_name short=%d\n", __wasi_fd_prestat_dir_name(3, (uint8_t *)name, 2));

  /* stdio file write / read back / seek / tell */
  FILE *f = fopen("/sandbox/out.txt", "w");
  CHECK(f);
  for (int i = 0; i < 1000; i++) fprintf(f, "line %d\n", i);
  CHECK(fclose(f) == 0);
  f = fopen("/sandbox/out.txt", "r");
  CHECK(f);
  CHECK(fseek(f, 0, SEEK_END) == 0);
  long sz = ftell(f);
  CHECK(fseek(f, 7, SEEK_SET) == 0);
  char buf[64] = {0};
  CHECK(fgets(buf, sizeof buf, f));
  printf("size=%ld second=%s", sz, buf);
  fclose(f);
  struct stat st;
  CHECK(stat("/sandbox/out.txt", &st) == 0);
  printf("stat size=%lld regular=%d\n", (long long)st.st_size, S_ISREG(st.st_mode));
  CHECK(stat("/sandbox/input.txt", &st) == 0);
  f = fopen("/sandbox/input.txt", "r"); CHECK(f); CHECK(fgets(buf, sizeof buf, f)); fclose(f);
  printf("input.txt size=%lld first=%s", (long long)st.st_size, buf);

  /* pwrite / pread / truncate / append / fd_renumber / fdstat flags */
  int fd = open("/sandbox/pos.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
  CHECK(fd >= 0);
  CHECK(pwrite(fd, "ABCDEFGH", 8, 0) == 8);
  CHECK(pwrite(fd, "xy", 2, 3) == 2);
  char pb[9] = {0};
  CHECK(pread(fd, pb, 8, 0) == 8);
  printf("pread=%s tell=%lld\n", pb, (long long)lseek(fd, 0, SEEK_CUR));
  CHECK(lseek(fd, -2, SEEK_END) == 6);
  CHECK(read(fd, pb, 8) == 2);
  printf("tail=%.2s seek_neg=%d\n", pb, (int)lseek(fd, -100, SEEK_SET));
  CHECK(ftruncate(fd, 5) == 0);
  CHECK(fstat(fd, &st) == 0);
  printf("truncated=%lld\n", (long long)st.st_size);
  int fd2 = open("/sandbox/pos.bin", O_RDONLY);
  CHECK(fd2 >= 0);
  CHECK(__wasi_fd_renumber(fd2, fd) == 0);
  printf("renumber old=%d\n", __wasi_fd_close(fd2));
  CHECK(close(fd) == 0);
  fd = open("/sandbox/pos.bin", O_WRONLY | O_APPEND);
  CHECK(fd >= 0);
  printf("append flag=%d\n", (fcntl(fd, F_GETFL) & O_APPEND) != 0);
  CHECK(write(fd, "++", 2) == 2);
  CHECK(fcntl(fd, F_SETFL, 0) == 0);
  printf("append cleared=%d\n", (fcntl(fd, F_GETFL) & O_APPEND) == 0);
  close(fd);

  /* directories: mkdir, create, rename, readdir, unlink, rmdir */
  CHECK(mkdir("/sandbox/sub", 0755) == 0);
  CHECK(mkdir("/sandbox/sub", 0755) == -1 && errno == EEXIST);
  for (int i = 0; i < 5; i++) {
    char p[64]; snprintf(p, sizeof p, "/sandbox/sub/f%d.txt", i);
    FILE *g = fopen(p, "w"); CHECK(g); fprintf(g, "%d", i * i); fclose(g);
  }
  CHECK(rename("/sandbox/sub/f4.txt", "/sandbox/sub/renamed.txt") == 0);
  CHECK(unlink("/sandbox/sub/f0.txt") == 0);
  CHECK(unlink("/sandbox/sub/f0.txt") == -1 && errno == ENOENT);
  DIR *d = opendir("/sandbox/sub");
  CHECK(d);
  char *names[64]; int n = 0; struct dirent *e;
  while ((e = readdir(d)) && n < 64) if (e->d_name[0] != '.') names[n++] = strdup(e->d_name);
  closedir(d);
  qsort(names, n, sizeof *names, cmp);
  printf("readdir:");
  for (int i = 0; i < n; i++) printf(" %s", names[i]);
  printf("\n");
  CHECK(rmdir("/sandbox/sub") == -1 && errno == ENOTEMPTY);
  CHECK(unlink("/sandbox/sub") == -1);
  printf("unlink-dir errno=%s\n", errno == EISDIR ? "EISDIR" : errno == EPERM ? "EPERM" : "other");
  for (int i = 0; i < n; i++) { char p[96]; snprintf(p, sizeof p, "/sandbox/sub/%s", names[i]); CHECK(unlink(p) == 0); free(names[i]); }
  CHECK(rmdir("/sandbox/sub") == 0);
  CHECK(access("/sandbox/sub", F_OK) == -1 && errno == ENOENT);

  /* readdir with cookie pagination over 300 entries */
  CHECK(mkdir("/sandbox/many", 0755) == 0);
  for (int i = 0; i < 300; i++) {
    char p[96]; snprintf(p, sizeof p, "/sandbox/many/entry_with_a_longish_name_%03d", i);
    int c = open(p, O_WRONLY | O_CREAT, 0644); CHECK(c >= 0); close(c);
  }
  d = opendir("/sandbox/many"); CHECK(d);
  int cnt = 0; long sum = 0;
  while ((e = readdir(d))) if (e->d_name[0] != '.') { cnt++; sum += atoi(e->d_name + 26); }
  closedir(d);
  printf("many: count=%d idsum=%ld\n", cnt, sum);
  { __wasi_fd_t dfd; CHECK(popen_("many", 0, __WASI_OFLAGS_DIRECTORY, __WASI_RIGHTS_FD_READDIR, &dfd) == 0);
    char small[40]; __wasi_size_t used = 0; uint64_t cookie = 0; int calls = 0, ents = 0;
    for (;;) {  /* 40-byte buffer: every call returns at most one (truncated) entry */
      CHECK(__wasi_fd_readdir(dfd, (uint8_t *)small, sizeof small, cookie, &used) == 0);
      calls++;
      if (used < 24) break;
      __wasi_dirent_t de; memcpy(&de, small, sizeof de);
      cookie = de.d_next; ents++;
      if (used < sizeof small) break;
    }
    printf("paginated readdir: entries=%d (incl . ..) calls=%d\n", ents, calls);
    __wasi_fd_close(dfd); }

  /* capability sandbox: every escape is refused by the host */
  CHECK(mkdir("/sandbox/inner", 0755) == 0);
  CHECK(symlink("inner", "/sandbox/inner_link") == 0);
  __wasi_fd_t o;
  const char *esc[] = {"../secret.txt", "inner/../../secret.txt", "./../secret.txt", "/etc/passwd",
                       "escape_link/secret.txt", "abs_link/passwd", "inner_link/../../secret.txt",
                       "inner/../inner/../../secret.txt", "..", "../sb"};
  for (unsigned i = 0; i < sizeof esc / sizeof *esc; i++)
    printf("escape %-34s -> errno %d\n", esc[i], popen_(esc[i], 1, 0, __WASI_RIGHTS_FD_READ, &o));
  printf("open escape_file follow -> %d nofollow -> %d\n",
         popen_("escape_file", 1, 0, __WASI_RIGHTS_FD_READ, &o), popen_("escape_file", 0, 0, __WASI_RIGHTS_FD_READ, &o));
  printf("create through dangling escape link -> %d\n",
         popen_("escape_new", 1, __WASI_OFLAGS_CREAT, __WASI_RIGHTS_FD_WRITE, &o));
  printf("rename out -> ../stolen: %d\n", __wasi_path_rename(3, "out.txt", 3, "../stolen.txt"));
  printf("rename ../secret -> in: %d\n", __wasi_path_rename(3, "../secret.txt", 3, "in.txt"));
  printf("symlink abs target: %d\n", __wasi_path_symlink("/etc/passwd", 3, "evil"));
  printf("link ../secret: %d\n", __wasi_path_link(3, 0, "../secret.txt", 3, "hard"));
  printf("mkdir ../x: %d\n", __wasi_path_create_directory(3, "../x"));
  printf("rmdir ..: %d\n", __wasi_path_remove_directory(3, ".."));
  printf("unlink ../secret: %d\n", __wasi_path_unlink_file(3, "../secret.txt"));
  __wasi_filestat_t fs;
  printf("stat ../secret: %d stat escape_link: %d\n",
         __wasi_path_filestat_get(3, __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW, "../secret.txt", &fs),
         __wasi_path_filestat_get(3, __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW, "escape_link", &fs));
  printf("stat escape_link nofollow: %d type=%d\n", __wasi_path_filestat_get(3, 0, "escape_link", &fs), fs.filetype);
  printf("embedded NUL: %d empty: %d\n", __wasi_path_open(3, 0, "a\0b", 0, __WASI_RIGHTS_FD_READ, 0, 0, &o) , popen_("", 0, 0, 0, &o));
  /* allowed: relative links and '..' that stay inside */
  f = fopen("/sandbox/inner_link/../inner/ok.txt", "w"); CHECK(f); fputs("inside", f); fclose(f);
  int r = popen_("inner/../inner_link/ok.txt", 1, 0, __WASI_RIGHTS_FD_READ, &o);
  printf("inside via link -> %d\n", r);
  if (r == 0) {
    char ib[16] = {0}; __wasi_iovec_t iv = {(uint8_t *)ib, 15}; __wasi_size_t nr = 0;
    printf("read rc=%d n=%u data=%s close=%d\n", __wasi_fd_read(o, &iv, 1, &nr), nr, ib, __wasi_fd_close(o));
  }
  char lb[64] = {0}; __wasi_size_t ln = 0;
  CHECK(__wasi_path_readlink(3, "inner_link", (uint8_t *)lb, sizeof lb, &ln) == 0);
  printf("readlink=%.*s\n", (int)ln, lb);
  CHECK(link("/sandbox/inner/ok.txt", "/sandbox/inner/hard.txt") == 0);
  CHECK(stat("/sandbox/inner/hard.txt", &st) == 0);
  printf("hardlink nlink=%d\n", (int)st.st_nlink);

  /* fdstat / filetypes / misc errors */
  __wasi_fdstat_t fds;
  CHECK(__wasi_fd_fdstat_get(3, &fds) == 0);
  printf("fd3 type=%d readdir_right=%d\n", fds.fs_filetype, (fds.fs_rights_base & __WASI_RIGHTS_FD_READDIR) != 0);
  __wasi_filesize_t pos = 0;
  printf("seek dir -> %d read dir -> %d\n", __wasi_fd_seek(3, 0, __WASI_WHENCE_SET, &pos),
         __wasi_fd_read(3, &(__wasi_iovec_t){(uint8_t *)buf, 4}, 1, &ln));
  printf("bad fd write -> %d close bad -> %d\n", __wasi_fd_write(77, NULL, 0, &ln), __wasi_fd_close(77));
  printf("open file as dir -> %d\n", popen_("out.txt/x", 0, 0, __WASI_RIGHTS_FD_READ, &o));
  printf("open missing -> %d excl existing -> %d\n", popen_("nope.txt", 0, 0, __WASI_RIGHTS_FD_READ, &o),
         popen_("out.txt", 0, __WASI_OFLAGS_CREAT | __WASI_OFLAGS_EXCL, __WASI_RIGHTS_FD_WRITE, &o));
  printf("path_open on non-dir fd -> %d\n", __wasi_path_open(1, 0, "x", 0, 0, 0, 0, &o));
  printf("sock_accept stdin -> %d\n", __wasi_sock_accept(0, 0, &o));
  f = fopen("/sandbox/result.txt", "w"); CHECK(f); fputs("clever-wasm wasi p1 ok\n", f); fclose(f);
  printf("done\n");
  return 0;
}
"""

MANYFDS_C = r"""
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <wasi/api.h>
/* 40 descriptors open at once: the host fd table (16 slots) must grow twice while path_open
 * holds a pointer to the parent directory entry. Every fd must keep working afterwards. */
int main(int argc, char **argv) {
  const char *dir = argc > 1 ? argv[1] : ".";
  int fds[40]; char p[256];
  for (int i = 0; i < 40; i++) {
    snprintf(p, sizeof p, "%s/f%02d.txt", dir, i);
    fds[i] = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fds[i] < 0) { printf("open %d failed\n", i); return 1; }
  }
  int bad = 0;
  for (int i = 0; i < 40; i++) {
    __wasi_fdstat_t st;
    if (__wasi_fd_fdstat_get(fds[i], &st) || !(st.fs_rights_base & __WASI_RIGHTS_FD_SEEK) ||
        !(st.fs_rights_base & __WASI_RIGHTS_FD_WRITE)) bad++;
    char b[32]; int n = snprintf(b, sizeof b, "file %d\n", i);
    if (write(fds[i], b, n) != n) bad++;
  }
  for (int i = 39; i >= 0; i--) {
    char b[32] = {0}, want[32];
    snprintf(want, sizeof want, "file %d\n", i);
    if (lseek(fds[i], 0, SEEK_SET) != 0 || read(fds[i], b, sizeof b - 1) != (ssize_t)strlen(want) || strcmp(b, want)) bad++;
    if (close(fds[i])) bad++;
  }
  printf("fds=%d..%d bad=%d\n", fds[0], fds[39], bad);
  return bad != 0;
}
"""

# Hand-written edge cases: every pointer form that must fault, and the ones that must not.
EFAULT_WAT = r"""
(module
  (import "wasi_snapshot_preview1" "fd_write" (func $fd_write (param i32 i32 i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "fd_read" (func $fd_read (param i32 i32 i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "random_get" (func $random_get (param i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "clock_time_get" (func $clock (param i32 i64 i32) (result i32)))
  (import "wasi_snapshot_preview1" "args_sizes_get" (func $asg (param i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "args_get" (func $ag (param i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "environ_get" (func $eg (param i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "path_open" (func $path_open (param i32 i32 i32 i32 i32 i64 i64 i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "poll_oneoff" (func $poll (param i32 i32 i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "fd_prestat_dir_name" (func $pdn (param i32 i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "fd_fdstat_get" (func $fdstat (param i32 i32) (result i32)))
  (import "wasi_snapshot_preview1" "not_a_real_wasi_function" (func $nx (param i32) (result i32)))
  (memory (export "memory") 1 4)
  (data (i32.const 0) "hello from wat\n")
  (func $iov (param $at i32) (param $ptr i32) (param $len i32)
    (i32.store (local.get $at) (local.get $ptr))
    (i32.store offset=4 (local.get $at) (local.get $len)))
  (func (export "write_ok") (result i32)
    (call $iov (i32.const 64) (i32.const 0) (i32.const 15))
    (call $fd_write (i32.const 1) (i32.const 64) (i32.const 1) (i32.const 96)))
  (func (export "write_count") (result i32)
    (call $iov (i32.const 64) (i32.const 0) (i32.const 15))
    (drop (call $fd_write (i32.const 1) (i32.const 64) (i32.const 1) (i32.const 96)))
    (i32.load (i32.const 96)))
  (func (export "iovs_straddle") (result i32)
    (call $fd_write (i32.const 1) (i32.const 65532) (i32.const 1) (i32.const 96)))
  (func (export "iov_buf_oob") (result i32)
    (call $iov (i32.const 64) (i32.const 65530) (i32.const 7))
    (call $fd_write (i32.const 1) (i32.const 64) (i32.const 1) (i32.const 96)))
  (func (export "iov_buf_wrap") (result i32)
    (call $iov (i32.const 64) (i32.const 0xFFFFFFF0) (i32.const 0x20))
    (call $fd_write (i32.const 1) (i32.const 64) (i32.const 1) (i32.const 96)))
  (func (export "iovs_len_wrap") (result i32)
    ;; 0x20000001 * 8 wraps to 8 in 32-bit arithmetic: must still fault
    (call $iov (i32.const 64) (i32.const 0) (i32.const 1))
    (call $fd_write (i32.const 1) (i32.const 64) (i32.const 0x20000001) (i32.const 96)))
  (func (export "second_iov_oob") (result i32)
    (call $iov (i32.const 64) (i32.const 0) (i32.const 5))
    (call $iov (i32.const 72) (i32.const 70000) (i32.const 1))
    (call $fd_write (i32.const 1) (i32.const 64) (i32.const 2) (i32.const 96)))
  (func (export "nwritten_straddle") (result i32)
    (call $iov (i32.const 64) (i32.const 0) (i32.const 1))
    (call $fd_write (i32.const 1) (i32.const 64) (i32.const 1) (i32.const 65533)))
  (func (export "read_into_oob") (result i32)
    (call $iov (i32.const 64) (i32.const 65535) (i32.const 2))
    (call $fd_read (i32.const 0) (i32.const 64) (i32.const 1) (i32.const 96)))
  (func (export "random_wrap") (result i32) (call $random_get (i32.const 0xFFFFFFF0) (i32.const 0x20)))
  (func (export "random_end_exact") (result i32) (call $random_get (i32.const 65520) (i32.const 16)))
  (func (export "random_end_empty") (result i32) (call $random_get (i32.const 65536) (i32.const 0)))
  (func (export "random_past_end_empty") (result i32) (call $random_get (i32.const 65537) (i32.const 0)))
  (func (export "random_one_over") (result i32) (call $random_get (i32.const 65520) (i32.const 17)))
  (func (export "clock_straddle") (result i32) (call $clock (i32.const 1) (i64.const 0) (i32.const 65529)))
  (func (export "clock_end_exact") (result i32) (call $clock (i32.const 1) (i64.const 0) (i32.const 65528)))
  (func (export "args_sizes_oob") (result i32) (call $asg (i32.const 0) (i32.const 65534)))
  (func (export "args_get_oob") (result i32) (call $ag (i32.const 65535) (i32.const 0)))
  (func (export "environ_get_oob") (result i32) (call $eg (i32.const 0) (i32.const 0xFFFFFFFF)))
  (func (export "path_oob") (result i32)
    (call $path_open (i32.const 3) (i32.const 0) (i32.const 65000) (i32.const 1000) (i32.const 0)
                     (i64.const 2) (i64.const 0) (i32.const 0) (i32.const 96)))
  (func (export "path_nul") (result i32)
    ;; "a\00b": an embedded NUL inside the given length is EINVAL, never a truncated lookup
    (i32.store8 (i32.const 200) (i32.const 0x61)) (i32.store8 (i32.const 201) (i32.const 0))
    (i32.store8 (i32.const 202) (i32.const 0x62))
    (call $path_open (i32.const 3) (i32.const 0) (i32.const 200) (i32.const 3) (i32.const 0)
                     (i64.const 2) (i64.const 0) (i32.const 0) (i32.const 96)))
  (func (export "path_abs") (result i32)
    (i32.store8 (i32.const 200) (i32.const 0x2f)) (i32.store8 (i32.const 201) (i32.const 0x65))
    (call $path_open (i32.const 3) (i32.const 0) (i32.const 200) (i32.const 2) (i32.const 0)
                     (i64.const 2) (i64.const 0) (i32.const 0) (i32.const 96)))
  (func (export "path_fd_ptr_oob") (result i32)
    (call $path_open (i32.const 3) (i32.const 0) (i32.const 0) (i32.const 5) (i32.const 0)
                     (i64.const 2) (i64.const 0) (i32.const 0) (i32.const 65535)))
  (func (export "poll_out_oob") (result i32) (call $poll (i32.const 0) (i32.const 65530) (i32.const 1) (i32.const 96)))
  (func (export "poll_in_wrap") (result i32) (call $poll (i32.const 0) (i32.const 0) (i32.const 0x5555556) (i32.const 96)))
  (func (export "prestat_name_oob") (result i32) (call $pdn (i32.const 3) (i32.const 65535) (i32.const 8)))
  (func (export "fdstat_oob") (result i32) (call $fdstat (i32.const 1) (i32.const 65520)))
  (func (export "bad_fd") (result i32)
    (call $iov (i32.const 64) (i32.const 0) (i32.const 1))
    (call $fd_write (i32.const 99) (i32.const 64) (i32.const 1) (i32.const 96)))
  (func (export "enosys") (result i32) (call $nx (i32.const 0)))
  (func (export "poll_zero") (result i32) (call $poll (i32.const 0) (i32.const 512) (i32.const 0) (i32.const 96)))
  ;; the accessible size is re-read on every call: OOB before memory.grow, in bounds after it
  (func (export "grow_then_ok") (result i32)
    (local $before i32)
    (local.set $before (call $random_get (i32.const 70000) (i32.const 16)))
    (drop (memory.grow (i32.const 1)))
    (i32.add (i32.mul (local.get $before) (i32.const 100))
             (call $random_get (i32.const 70000) (i32.const 16))))
)
"""
EFAULT_EXPECT = {
    "write_ok": "hello from wat\n0", "write_count": "hello from wat\n15", "iovs_straddle": "21",
    "iov_buf_oob": "21", "iov_buf_wrap": "21", "iovs_len_wrap": "21", "second_iov_oob": "21",
    "nwritten_straddle": "21", "read_into_oob": "21", "random_wrap": "21", "random_end_exact": "0",
    "random_end_empty": "0", "random_past_end_empty": "21", "random_one_over": "21",
    "clock_straddle": "21", "clock_end_exact": "0", "args_sizes_oob": "21", "args_get_oob": "21",
    "environ_get_oob": "21", "path_oob": "21", "path_nul": "28", "path_abs": "76", "path_fd_ptr_oob": "21", "poll_out_oob": "21",
    "poll_in_wrap": "21", "prestat_name_oob": "21", "fdstat_oob": "21", "bad_fd": "8", "enosys": "52",
    "poll_zero": "28", "grow_then_ok": "2100",
}

PROGRAM_WAT = r"""
(module
  (import "wasi_snapshot_preview1" "proc_exit" (func $exit (param i32)))
  (import "wasi_snapshot_preview1" "fd_write" (func $fd_write (param i32 i32 i32 i32) (result i32)))
  (memory (export "memory") 1)
  (global $g (mut i32) (i32.const 0))
  (data (i32.const 0) "\10\00\00\00\05\00\00\00")
  (data (i32.const 16) "init\n")
  (func $deep (param i32)
    (if (i32.eqz (local.get 0)) (then (call $exit (i32.const 42))))
    (call $deep (i32.sub (local.get 0) (i32.const 1))))
  (func (export "_start") (call $deep (i32.const 200)) unreachable)
  (func (export "_initialize")
    (global.set $g (i32.const 5))
    (drop (call $fd_write (i32.const 1) (i32.const 0) (i32.const 1) (i32.const 32))))
  (func (export "get_g") (result i32) (global.get $g))
  (func (export "trap_unreachable") unreachable)
  (func (export "trap_div") (result i32) (i32.div_s (i32.const 1) (i32.const 0)))
  (func (export "trap_oob") (result i32) (i32.load (i32.const 70000)))
  (func (export "add") (param i32 i32) (result i32) (i32.add (local.get 0) (local.get 1)))
  (func (export "mul_f64") (param f64 f64) (result f64) (f64.mul (local.get 0) (local.get 1)))
  (func (export "div_f32") (param f32 f32) (result f32) (f32.div (local.get 0) (local.get 1)))
  (func (export "neg_i64") (param i64) (result i64) (i64.sub (i64.const 0) (local.get 0)))
  (func (export "exit_from_invoke") (param i32) (call $exit (local.get 0)))
)
"""
BADSIG_WAT = r"""
(module
  (import "wasi_snapshot_preview1" "fd_write" (func (param i32 i32) (result i32)))
  (func (export "_start")))
"""
UNKNOWN_WAT = r"""
(module
  (import "env" "host_magic" (func (param i32) (result i32)))
  (func (export "_start")))
"""
NOMAIN_WAT = r"""(module (func (export "other")))"""
BADSTART_WAT = r"""(module (func (export "_start") (param i32)))"""
# 70 results: more than the 8 register results, through the interpreter's multi-value path.
MULTI_WAT = ("(module (func (export \"many\") (result " + "i64 " * 70 + ")\n" +
             "".join(f"    (i64.const {i * 1000003 - 35})\n" for i in range(70)) + "))")


# --------------------------------------------------------------------------------------------
# Build helpers
# --------------------------------------------------------------------------------------------
def _digest(*parts):
    h = hashlib.sha256()
    for p in parts:
        h.update(p.encode() if isinstance(p, str) else p)
        h.update(b"\0")
    return h.hexdigest()[:16]


def build_c(name, src, extra_sources=(), extra_flags=(), key_flags=None):
    """key_flags: path-independent stand-in for extra_flags in the cache key (default extra_flags)."""
    os.makedirs(CACHE, exist_ok=True)
    blobs = [src, " ".join(extra_flags if key_flags is None else key_flags)] + [open(p, "rb").read() for p in extra_sources]
    out = os.path.join(CACHE, f"{name}-{_digest(*blobs)}.wasm")
    if os.path.exists(out):
        return out
    cpath = os.path.join(CACHE, f"{name}.c")
    with open(cpath, "w") as f:
        f.write(src)
    if not ZIG:
        raise RuntimeError(f"zig is required to build {name} (no cached {os.path.basename(out)})")
    cmd = [ZIG, "cc", "--target=wasm32-wasi", "-O2", "-s", *extra_flags, cpath, *extra_sources, "-o", out + ".tmp"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"zig cc failed for {name}:\n{r.stderr}")
    os.replace(out + ".tmp", out)
    return out


def build_wat(name, src):
    os.makedirs(CACHE, exist_ok=True)
    out = os.path.join(CACHE, f"{name}-{_digest(src)}.wasm")
    if os.path.exists(out):
        return out
    wpath = os.path.join(CACHE, f"{name}.wat")
    with open(wpath, "w") as f:
        f.write(src)
    if not WAT2WASM:
        raise RuntimeError(f"wat2wasm is required to build {name}")
    r = subprocess.run([WAT2WASM, wpath, "-o", out + ".tmp"], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"wat2wasm failed for {name}:\n{r.stderr}")
    os.replace(out + ".tmp", out)
    return out


def build_zlib(name, main_c):
    srcs = [os.path.join(ZLIB_SRC, f + ".c") for f in
            ("adler32 crc32 deflate infback inffast inflate inftrees trees zutil compress uncompr "
             "gzclose gzlib gzread gzwrite").split()]
    main = os.path.join(ZLIB_SRC, "test", main_c)
    return build_c(name, open(main).read(), srcs, ("-DZ_HAVE_UNISTD_H", "-I" + ZLIB_SRC),
                   key_flags=("-DZ_HAVE_UNISTD_H", "-I<zlib>"))


# --------------------------------------------------------------------------------------------
# Runner
# --------------------------------------------------------------------------------------------
STATS_RE = re.compile(r"^\[clever-wasm\] arch=(\S+) mode=(\S+) funcs=(\d+) imports=(\d+) native=(\d+)", re.M)


class Result:
    def __init__(self, rc, out, err, mode, native, funcs, tree):
        self.rc, self.out, self.err, self.mode, self.native, self.funcs, self.tree = rc, out, err, mode, native, funcs, tree

    def key(self):
        return (self.rc, self.out, self.err, self.tree)


def snapshot(d):
    if not d:
        return None
    tree = {}
    for base, dirs, files in os.walk(d, followlinks=False):
        for n in sorted(dirs + files):
            p = os.path.join(base, n)
            rel = os.path.relpath(p, d)
            if os.path.islink(p):
                tree[rel] = ("L", os.readlink(p))
            elif os.path.isdir(p):
                tree[rel] = ("D",)
            else:
                tree[rel] = ("F", hashlib.sha256(open(p, "rb").read()).hexdigest())
    return tree


def run(binary, mode, wasm, args=(), env=(), dirs=(), stdin=b"", invoke=None, setup=None, extra_env=None):
    """Runs one module. `setup(tmp)` builds a fresh tree and returns (dir_specs, sandbox_root)."""
    with tempfile.TemporaryDirectory(prefix="cw-wasi-") as tmp:
        root = None
        dspecs = list(dirs)
        if setup:
            dspecs, root = setup(tmp)
        cmd = [binary, "run", mode, "--stats"]
        for dspec in dspecs:
            cmd += ["--dir", dspec]
        for e in env:
            cmd += ["--env", e]
        if invoke:
            cmd += ["--invoke", invoke]
        cmd += [wasm, "--", *args]
        penv = dict(os.environ)
        penv.update(extra_env or {})
        p = subprocess.run(cmd, input=stdin, capture_output=True, timeout=300, cwd=tmp, env=penv)
        err = p.stderr.decode("utf-8", "replace")
        m = STATS_RE.search(err)
        clean = "\n".join(l for l in err.splitlines() if not l.startswith("[clever-wasm]"))
        tree = snapshot(root)
        return Result(p.returncode, p.stdout, clean, m.group(2) if m else None,
                      int(m.group(5)) if m else -1, int(m.group(3)) if m else -1, tree)


def sandbox_setup(tmp):
    """A preopened sandbox `sb` next to a secret it must never reach, plus escape symlinks."""
    box = os.path.join(tmp, "box")
    sb = os.path.join(box, "sb")
    os.makedirs(sb)
    with open(os.path.join(box, "secret.txt"), "w") as f:
        f.write("TOPSECRET\n")
    with open(os.path.join(sb, "input.txt"), "w") as f:
        f.write("host provided input\nsecond line\n")
    os.symlink("..", os.path.join(sb, "escape_link"))
    os.symlink("/etc", os.path.join(sb, "abs_link"))
    os.symlink("../secret.txt", os.path.join(sb, "escape_file"))
    os.symlink("../created_outside.txt", os.path.join(sb, "escape_new"))
    return [f"{sb}::/sandbox"], box


def cwd_setup(tmp):
    d = os.path.join(tmp, "work")
    os.makedirs(d)
    return [f"{d}::."], d


# --------------------------------------------------------------------------------------------
# Cases
# --------------------------------------------------------------------------------------------
class Suite:
    def __init__(self, binary, asan_binary, only):
        self.binary, self.asan_binary, self.only = binary, asan_binary, only
        self.cases, self.failures, self.skipped = [], [], []

    def case(self, name, wasm, check=None, expect_native=True, **kw):
        if self.only and not any(o in name for o in self.only):
            return
        t0 = time.time()
        res = {}
        errors = []
        for mode in ("--jit", "--interp"):
            res[mode] = run(self.binary, mode, wasm, **kw)
        j, i = res["--jit"], res["--interp"]
        # non-vacuity: the JIT run executed native code, the interpreter run did not
        # expect_native None: a module the JIT refuses as a whole (mode=interp) is accepted too
        if (expect_native is not None and j.mode != "jit") or (expect_native and j.native <= 0):
            errors.append(f"--jit did not run natively (mode={j.mode} native={j.native})")
        if i.mode != "interp" or i.native != 0:
            errors.append(f"--interp was not interpreter-only (mode={i.mode} native={i.native})")
        if j.key() != i.key():
            errors.append("JIT/interpreter divergence:\n" + _diff(j, i))
        if check:
            try:
                check(j)
            except AssertionError as e:
                errors.append(f"expectation failed: {e}\n--- stdout ---\n{j.out[:3000].decode('utf-8', 'replace')}"
                              f"\n--- stderr ---\n{j.err[:2000]}\n--- rc={j.rc}")
        if self.asan_binary:
            for mode in ("--jit", "--interp"):
                a = run(self.asan_binary, mode, wasm, extra_env=ASAN_ENV, **kw)
                if "AddressSanitizer" in a.err or "runtime error:" in a.err or "UndefinedBehaviorSanitizer" in a.err:
                    errors.append(f"sanitizer report ({mode}):\n{a.err[:4000]}")
                elif a.key() != res[mode].key():
                    errors.append(f"ASan build diverges ({mode}):\n" + _diff(res[mode], a))
        dt = time.time() - t0
        ok = not errors
        self.cases.append({"name": name, "ok": ok, "seconds": round(dt, 2), "rc": j.rc,
                           "native_funcs": j.native, "defined_funcs": j.funcs,
                           "stdout_sha256": hashlib.sha256(j.out).hexdigest()[:16]})
        status = "ok  " if ok else "FAIL"
        print(f"  {status} {name:<44} rc={j.rc:<4} native={j.native}/{j.funcs}  {dt:5.2f}s", flush=True)
        if not ok:
            self.failures.append(name)
            for e in errors:
                print("       " + e.replace("\n", "\n       "))

    def skip(self, name, why):
        self.skipped.append({"name": name, "why": why})
        print(f"  skip {name:<44} ({why})")


def _diff(a, b):
    lines = []
    if a.rc != b.rc:
        lines.append(f"rc {a.rc} != {b.rc}")
    if a.out != b.out:
        lines.append(f"stdout differs ({len(a.out)} vs {len(b.out)} bytes): {a.out[:200]!r} vs {b.out[:200]!r}")
    if a.err != b.err:
        lines.append(f"stderr differs: {a.err[:300]!r} vs {b.err[:300]!r}")
    if a.tree != b.tree:
        lines.append(f"sandbox trees differ: {a.tree} vs {b.tree}")
    return "\n".join(lines)


def eq(a, b, what=""):
    assert a == b, f"{what}: expected {b!r}, got {a!r}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "out", "clever-wasm"))
    ap.add_argument("--asan", action="store_true", help="also run every case on out/clever-wasm-asan")
    ap.add_argument("--json")
    ap.add_argument("-k", action="append", help="only cases whose name contains this")
    ap.add_argument("--require-all", action="store_true",
                    help="fail instead of skipping cases whose inputs (zlib sources) are unavailable")
    a = ap.parse_args()
    if not os.access(a.bin, os.X_OK):
        sys.exit(f"missing {a.bin}: run tools/build_cli.sh first")
    asan_bin = None
    if a.asan:
        asan_bin = a.bin + "-asan"
        if not os.access(asan_bin, os.X_OK):
            sys.exit(f"missing {asan_bin}: run tools/build_cli.sh --asan first")

    S = Suite(a.bin, asan_bin, a.k)
    t0 = time.time()
    zig_v = subprocess.run([ZIG, "version"], capture_output=True, text=True).stdout.strip() if ZIG else "absent: cache only"
    print(f"== building guests (zig {zig_v},"
          f" cache {os.path.relpath(CACHE, ROOT)})", flush=True)
    W = {n: build_c(n, s) for n, s in
         [("hello", HELLO_C), ("exit", EXIT_C), ("clocks", CLOCKS_C), ("random", RANDOM_C),
          ("stdin", STDIN_C), ("compute", COMPUTE_C), ("fs", FS_C), ("manyfds", MANYFDS_C)]}
    W.update({n: build_wat(n, s) for n, s in
              [("efault", EFAULT_WAT), ("program", PROGRAM_WAT), ("badsig", BADSIG_WAT),
               ("unknown", UNKNOWN_WAT), ("nomain", NOMAIN_WAT), ("badstart", BADSTART_WAT),
               ("multi", MULTI_WAT)]})
    have_zlib = os.path.exists(os.path.join(ZLIB_SRC, "zlib.h")) and os.path.exists(os.path.join(ZLIB_SRC, "test", "minigzip.c"))
    if have_zlib:
        W["zlib_example"] = build_zlib("zlib_example", "example.c")
        W["minigzip"] = build_zlib("minigzip", "minigzip.c")
    print(f"   {len(W)} modules ready ({time.time() - t0:.1f}s)")
    print(f"== cases (binary {os.path.relpath(a.bin, ROOT)}{', + ASan/UBSan build' if asan_bin else ''})", flush=True)

    # --- args / env / stdout / stderr -------------------------------------------------------
    def hello_check(r):
        eq(r.rc, 0, "exit")
        eq(r.out.decode(), "argc=4\nargv[0]=hello.wasm\nargv[1]=alpha\nargv[2]=beta gamma\nargv[3]=ünï\n"
                           "env FOO=bar\nenv EMPTY=\nenv WITH_EQ=a=b\ngetenv(FOO)=bar\ngetenv(MISSING)=(null)\n"
                           "isatty(1)=0\nunicode: héllo ✓\n", "stdout")
        eq(r.err, "to stderr: 12345", "stderr")
    hello_copy = os.path.join(CACHE, "hello.wasm")
    shutil.copyfile(W["hello"], hello_copy)
    S.case("args+env+stdout+stderr", hello_copy, hello_check, args=["alpha", "beta gamma", "ünï"],
           env=["FOO=bar", "EMPTY=", "WITH_EQ=a=b"])
    S.case("main returns 3", W["hello"], lambda r: eq(r.rc, 3, "exit"), args=["ret3"])
    S.case("empty env, no args", W["hello"], lambda r: (eq(r.rc, 0), eq(r.out.decode().splitlines()[0], "argc=1")))

    # --- proc_exit ----------------------------------------------------------------------------
    for code, how in [(0, "libc"), (42, "libc"), (255, "libc"), (7, "deep"), (42, "raw"), (99, "deep")]:
        S.case(f"proc_exit({code}) via {how}", W["exit"],
               lambda r, c=code: (eq(r.rc, c, "exit status"), eq(r.out, b"before exit\n", "flushed stdout")),
               args=[str(code), how])
    S.case("abort() -> trap 134", W["exit"],
           lambda r: (eq(r.rc, 134, "exit"), eq("unreachable" in r.err, True, "trap message")), args=["1", "abort"])

    # --- clocks / random ----------------------------------------------------------------------
    S.case("clocks + poll_oneoff + sched_yield", W["clocks"], lambda r: (eq(r.rc, 0), eq(r.out.decode(),
           "realtime_sane=1\nlibc_realtime_sane=1\nres rc=0 ok=1\nmonotonic=1\nnanosleep_ok=1\n"
           "poll2 rc=0 n=1 ud=111 type=0 err=0 timing_ok=1\npoll_abs_past rc=0 n=1 ud=111\npoll0 rc=28\n"
           "poll_stdout rc=0 n=1 ud=333 type=2 err=0\npoll_badfd rc=0 n=1 ud=444 err=8\n"
           "bad clock=28 bad res=28\ncputime_ok=1 thread_ok=1\ntime_ok=1\nyield=0\n", "stdout")))
    S.case("random_get + getentropy + arc4random", W["random"], lambda r: (eq(r.rc, 0), eq(r.out.decode(),
           "getentropy rc=0,0 differ=1 bits_ok=1\nrandom_get 1MiB rc=0 zeros_ok=1\nrandom_get wrap=21\n"
           "arc4random differ=1\n", "stdout")))

    # --- stdin -------------------------------------------------------------------------------
    blob = bytes(range(256)) * 300 + b"\nhello stdin\n"
    h = 1469598103934665603  # independent FNV-1a of the input
    for byte in blob:
        h = ((h ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    want_digest = "len=%d lines=%d fnv=%016x" % (len(blob), blob.count(b"\n"), h)
    S.case("stdin (binary, 76 KiB)", W["stdin"], lambda r: (eq(r.rc, 0), eq(r.out.decode("latin1").splitlines()[0],
           want_digest, "digest")), stdin=blob)
    S.case("stdin (empty)", W["stdin"], lambda r: eq(r.out, b"len=0 lines=0 fnv=%016x\n\n" % 1469598103934665603), stdin=b"")

    # --- compute: memory.grow + IEEE-754 + qsort + write from grown memory ----------------------
    def compute_check(r):
        eq(r.rc, 0)
        lines = r.out.split(b"\n")
        eq(lines[3].startswith(b"nan=1 inf=inf -0=-0 floor=-3 rint=2"), True, "special values")
        eq(lines[4].startswith(b"qsort sorted=1"), True, "qsort")
        eq(len(r.out) > (1 << 20), True, "1 MiB bulk write")
    S.case("compute (48 MiB grow, libm, qsort, 1 MiB write)", W["compute"], compute_check)

    # --- filesystem + sandbox -----------------------------------------------------------------
    def fs_check(r):
        eq(r.rc, 0, "exit")
        o = r.out.decode()
        assert "FAIL" not in o, "guest assertion failed"
        assert o.endswith("done\n"), "guest did not finish"
        for line in ["preopen fd3=/sandbox tag=0", "prestat fd4=8 fd1=8", "dir_name short=37",
                     "size=8890 second=line 1", "stat size=8890 regular=1",
                     "input.txt size=32 first=host provided input", "pread=ABCxyFGH tell=0",
                     "tail=GH seek_neg=-1", "truncated=5", "renumber old=8", "append flag=1", "append cleared=1",
                     "readdir: f1.txt f2.txt f3.txt renamed.txt", "unlink-dir errno=EISDIR",
                     "many: count=300 idsum=44850", "paginated readdir: entries=302 (incl . ..) calls=303",
                     "open escape_file follow -> 76 nofollow -> 32", "create through dangling escape link -> 76",
                     "rename out -> ../stolen: 76", "rename ../secret -> in: 76", "symlink abs target: 76",
                     "link ../secret: 76", "mkdir ../x: 76", "rmdir ..: 76", "unlink ../secret: 76",
                     "stat ../secret: 76 stat escape_link: 76", "stat escape_link nofollow: 0 type=7",
                     "embedded NUL: 44 empty: 44", "inside via link -> 0", "read rc=0 n=6 data=inside close=0",
                     "readlink=inner", "hardlink nlink=2", "fd3 type=3 readdir_right=1",
                     "seek dir -> 8 read dir -> 31", "bad fd write -> 8 close bad -> 8", "open file as dir -> 54",
                     "open missing -> 44 excl existing -> 20", "path_open on non-dir fd -> 54",
                     "sock_accept stdin -> 57"]:
            assert line in o, f"missing line {line!r}"
        for esc in ["../secret.txt", "inner/../../secret.txt", "./../secret.txt", "/etc/passwd",
                    "escape_link/secret.txt", "abs_link/passwd", "inner_link/../../secret.txt",
                    "inner/../inner/../../secret.txt", "..", "../sb"]:
            assert re.search(rf"escape {re.escape(esc)}\s+-> errno 76\n", o), f"escape {esc} not refused with ENOTCAPABLE"
        t = r.tree
        eq(t.get("secret.txt"), ("F", hashlib.sha256(b"TOPSECRET\n").hexdigest()), "secret untouched")
        for outside in ("stolen.txt", "x", "created_outside.txt", "in.txt"):
            assert outside not in t, f"{outside} escaped the sandbox"
        eq(t.get("sb/result.txt"), ("F", hashlib.sha256(b"clever-wasm wasi p1 ok\n").hexdigest()), "result.txt")
        eq(t.get("sb/pos.bin"), ("F", hashlib.sha256(b"ABCxy++").hexdigest()), "pos.bin")
        eq(t.get("sb/out.txt"), ("F", hashlib.sha256("".join(f"line {i}\n" for i in range(1000)).encode()).hexdigest()), "out.txt")
        eq(t.get("sb/inner_link"), ("L", "inner"), "symlink created by guest")
        eq(len([k for k in t if k.startswith("sb/many/")]), 300, "300 files created")
    S.case("filesystem + capability sandbox", W["fs"], fs_check, setup=sandbox_setup)
    S.case("40 open fds (fd table regrowth in path_open)", W["manyfds"],
           lambda r: (eq(r.rc, 0), eq(r.out, b"fds=4..43 bad=0\n")), setup=cwd_setup)

    def dir_setup(spec):
        def setup(tmp):
            d = os.path.join(tmp, "data")
            os.makedirs(d)
            return [spec.replace("HOST", d)], d
        return setup
    S.case("--dir HOST:GUEST (single colon)", W["manyfds"],
           lambda r: (eq(r.rc, 0), eq(len(r.tree), 40, "files in HOST")), args=["/mnt"], setup=dir_setup("HOST:/mnt"))
    S.case("--dir HOST (guest path = host path)", W["manyfds"],
           lambda r: (eq(r.rc, 0), eq(len(r.tree), 40, "files in HOST")), setup=lambda tmp: (
               ["data"], os.makedirs(os.path.join(tmp, "data")) or os.path.join(tmp, "data")),
           args=["data"])  # relative HOST, resolved against the runner's cwd
    S.case("no preopens: fs guest fails cleanly", W["fs"],
           lambda r: (eq(r.rc, 1), eq(r.out.decode().startswith("FAIL"), True, "guest FAIL line")))

    # --- EFAULT / errno edge cases (hand-written WAT) -----------------------------------------
    for fn, want_out in EFAULT_EXPECT.items():
        S.case(f"efault:{fn}", W["efault"], lambda r, w=want_out: (eq(r.rc, 0), eq(r.out.decode().strip(), w)),
               invoke=fn, setup=cwd_setup)

    # --- traps, invoke, reactor, linking ------------------------------------------------------
    S.case("proc_exit(42) from 200 frames deep in _start", W["program"], lambda r: (eq(r.rc, 42), eq(r.out, b"")))
    S.case("reactor: _initialize then invoke", W["program"],
           lambda r: (eq(r.rc, 0), eq(r.out, b"init\n5\n")), invoke="get_g")
    for fn, msg in [("trap_unreachable", "unreachable"), ("trap_div", "divide by zero"), ("trap_oob", "out of bounds memory")]:
        S.case(f"trap:{fn}", W["program"], lambda r, m=msg: (eq(r.rc, 134), eq(m in r.err, True, f"'{m}' in stderr")), invoke=fn)
    S.case("invoke add(i32)", W["program"], lambda r: eq(r.out, b"init\n-2147483648\n"), invoke="add", args=["2147483647", "1"])
    S.case("invoke mul_f64", W["program"], lambda r: eq(r.out, b"init\n0.30000000000000004\n"), invoke="mul_f64", args=["0.1", "3"])
    S.case("invoke div_f32", W["program"], lambda r: eq(r.out, b"init\n0.333333343\n"), invoke="div_f32", args=["1", "3"])
    S.case("invoke neg_i64", W["program"], lambda r: eq(r.out, b"init\n-9223372036854775807\n"), invoke="neg_i64", args=["9223372036854775807"])
    S.case("invoke 70 results (multi-value)", W["multi"],
           lambda r: eq(r.out.decode(), "".join(f"{i * 1000003 - 35}\n" for i in range(70))), invoke="many",
           expect_native=False)  # >8 results: always the interpreter path, even under --jit
    S.case("invoke exit_from_invoke(9)", W["program"], lambda r: (eq(r.rc, 9), eq(r.out, b"init\n")), invoke="exit_from_invoke", args=["9"])
    # link errors are refused before instantiation (no engine runs: check them directly)
    for name, wasm, msg in [("link: wrong fd_write signature", W["badsig"], "incompatible import type"),
                            ("link: unknown module import", W["unknown"], "unknown import: `env::host_magic`")]:
        for mode in ("--jit", "--interp"):
            r = run(a.bin, mode, wasm)
            ok = r.rc == 1 and msg in r.err
            S.cases.append({"name": f"{name} ({mode})", "ok": ok, "rc": r.rc})
            print(f"  {'ok  ' if ok else 'FAIL'} {name + ' (' + mode + ')':<44} rc={r.rc}")
            if not ok:
                S.failures.append(name)
                print("       " + r.err)
    r = run(a.bin, "--jit", W["badstart"])
    ok = r.rc == 1 and "'_start' must have type" in r.err
    S.cases.append({"name": "_start with params refused", "ok": ok, "rc": r.rc})
    print(f"  {'ok  ' if ok else 'FAIL'} {'_start with params refused':<44} rc={r.rc}")
    if not ok:
        S.failures.append("badstart")
    r = run(a.bin, "--jit", W["nomain"])
    ok = r.rc == 1 and "export '_start' not found" in r.err
    S.cases.append({"name": "missing _start", "ok": ok, "rc": r.rc})
    print(f"  {'ok  ' if ok else 'FAIL'} {'missing _start':<44} rc={r.rc}")
    if not ok:
        S.failures.append("missing _start")

    # --- real-world: unmodified zlib 1.3.1 test programs -------------------------------------
    if have_zlib:
        S.case("zlib 1.3.1 test/example.c", W["zlib_example"], lambda r: (eq(r.rc, 0), eq(
               r.out.decode().count("hello, hello!"), 5, "round trips"), eq("large_inflate(): OK" in r.out.decode(), True)),
               args=["foo.gz"], setup=cwd_setup)
        corpus = b"".join(open(os.path.join(ROOT, p), "rb").read() for p in
                          ("jit/wasi_p1.c", "jit/clever_wasm_cli.c", "jit/jit_host.c", "README.md")) * 8

        def gz_check(r):
            eq(r.rc, 0)
            import gzip
            eq(gzip.decompress(r.out), corpus, "host gunzip of guest output")
        S.case(f"minigzip compress stdin ({len(corpus) // 1024} KiB)", W["minigzip"], gz_check, stdin=corpus)
        import gzip as _gz
        packed = _gz.compress(corpus, 6)
        S.case("minigzip -d (host-made .gz)", W["minigzip"], lambda r: (eq(r.rc, 0), eq(r.out, corpus)),
               args=["-d"], stdin=packed)

        def mz_setup(tmp):
            d = os.path.join(tmp, "work")
            os.makedirs(d)
            with open(os.path.join(d, "data.bin"), "wb") as f:
                f.write(corpus)
            return [f"{d}::."], d

        def mz_check(r):
            eq(r.rc, 0)
            assert "data.bin" not in r.tree, "minigzip should replace data.bin"
            assert "data.bin.gz" in r.tree, "data.bin.gz missing"
        S.case("minigzip -9 file (path_open/unlink in sandbox)", W["minigzip"], mz_check, args=["-9", "data.bin"], setup=mz_setup)
    else:
        S.skip("zlib real-world programs", f"zlib sources not found at ZLIB_SRC={ZLIB_SRC}")

    total = len(S.cases)
    passed = sum(1 for c in S.cases if c["ok"])
    dt = time.time() - t0
    print(f"== {passed}/{total} passed, {len(S.skipped)} skipped, {dt:.1f}s"
          f"{' (each case: --jit, --interp' + (', ASan --jit, ASan --interp)' if asan_bin else ')')}")
    if a.json:
        os.makedirs(os.path.dirname(os.path.abspath(a.json)), exist_ok=True)
        json.dump({"passed": passed, "total": total, "skipped": S.skipped, "asan": bool(asan_bin),
                   "binary": os.path.relpath(a.bin, ROOT), "seconds": round(dt, 1), "cases": S.cases},
                  open(a.json, "w"), indent=1)
    sys.exit(0 if passed == total and not (a.require_all and S.skipped) else 1)


if __name__ == "__main__":
    main()
