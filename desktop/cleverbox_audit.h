/* What executable memory does this process have that did not come from a signed file?
 *
 * The answer is read from the kernel's own list of this task's mappings, not from a record of
 * calls: code that a JIT made counts however it got there. Not counted are the pages of the binary
 * and its libraries, which macOS checks against their signature, the system's shared cache, and
 * the page of code that the kernel maps into every process (the commpage). */
#ifndef CLEVERBOX_AUDIT_H
#define CLEVERBOX_AUDIT_H
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

typedef struct {
    uint32_t maps, writable; /* such mappings, and how many of them can be written as well */
    uint64_t bytes;
    uint32_t files;          /* executable mappings of signed files, the cache's not among them */
} ExecAudit;

#define AUDIT_COMMPAGE 0x0000000fffff0000ull /* and up to 64 GiB: _COMM_PAGE_TEXT is there on arm64 */

static ExecAudit exec_audit(void) {
    ExecAudit a = {0};
    size_t cache_len = 0;
    const uint64_t cache = (uint64_t)(uintptr_t)_dyld_get_shared_cache_range(&cache_len);
    mach_vm_address_t at = 0;
    for (natural_t depth = 0;;) {
        mach_vm_size_t size = 0;
        struct vm_region_submap_info_64 i;
        mach_msg_type_number_t n = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &at, &size, &depth, (vm_region_recurse_info_t)&i, &n) != KERN_SUCCESS) break;
        if (i.is_submap) { depth++; continue; }
        const int system = (cache && at >= cache && at < cache + cache_len) || (at >= AUDIT_COMMPAGE && at < 1ull << 36);
        if ((i.protection & VM_PROT_EXECUTE) && !system) {
            char path[PROC_PIDPATHINFO_MAXSIZE];
            struct stat st;
            /* A file that has no name (the JIT's code cache keeps its own) is not a signed binary. */
            int named = proc_regionfilename(getpid(), at, path, sizeof path) > 0 && !stat(path, &st) &&
                        !strstr(path, "/clever-wasm/");
            if (named && !(i.protection & VM_PROT_WRITE)) a.files++;
            else {
                a.maps++;
                a.writable += (i.protection & VM_PROT_WRITE) != 0;
                a.bytes += size;
            }
        }
        at += size;
    }
    return a;
}
#endif
