// WGSL -> MSL command line driver and Metal acceptance check for src/webgpu_wgsl_msl.clvr.
//
//   wgslc [--msl] [--metal] [--fuzz N] [--seed S] FILE.wgsl ...
//
//   --msl     print the generated MSL
//   --metal   compile it with the system Metal compiler (a shader we accept must be accepted)
//   --fuzz N  also compile N mutations of each file; mutants that pass our checks go to Metal too
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cw_wgsl.h"

static uint8_t msl[1 << 20];
static uint32_t refl[1024];
static uint32_t *arena;

static uint64_t rng = 1;
static uint32_t rnd(uint32_t n) {
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (uint32_t)((rng >> 16) % n);
}

static NSString *metal_error(id<MTLDevice> dev, size_t len) {
    NSString *src = [[NSString alloc] initWithBytes:msl length:len encoding:NSUTF8StringEncoding];
    MTLCompileOptions *opt = [MTLCompileOptions new];
    opt.mathMode = MTLMathModeSafe;
    opt.languageVersion = MTLLanguageVersion3_0;
    NSError *err = nil;
    id<MTLLibrary> lib = src ? [dev newLibraryWithSource:src options:opt error:&err] : nil;
    return lib ? nil : (err.localizedDescription ?: @"MSL is not UTF-8");
}

// Token-level mutation: splice, delete, duplicate or replace a short run of the source.
static size_t mutate(const uint8_t *in, size_t n, uint8_t *out, size_t cap) {
    static const char *const bits[] = {"0", "1u", "-1", "4294967295", "0x7fffffff", "1.5", "vec3<f32>", "array<", ">", "(", ")", "{", "}",
        "i32", "u32", "&", "*", ".x", ".xyz", "[0]", "[i]", "break;", "continue;", "loop", "if", "/", "%", "<<", ";", ",", "ptr<", "@location(0)"};
    memcpy(out, in, n);
    for (uint32_t k = 1 + rnd(3); k && n > 8; k--) {
        size_t a = rnd((uint32_t)n), len = 1 + rnd(12);
        if (a + len > n) len = n - a;
        switch (rnd(4)) {
        case 0: memmove(out + a, out + a + len, n - a - len); n -= len; break;
        case 1: if (n + len < cap) { memmove(out + a + len, out + a, n - a); n += len; } break;
        case 2: {
            const char *t = bits[rnd(sizeof bits / sizeof *bits)];
            size_t m = strlen(t);
            if (n + m < cap) { memmove(out + a + m, out + a, n - a); memcpy(out + a, t, m); n += m; }
            break;
        }
        default: out[a] = (uint8_t)(rnd(8) ? 32 + rnd(95) : rnd(256));
        }
    }
    return n;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        int show = 0, metal = 0, fuzz = 0, bad = 0;
        arena = calloc(cw_wgsl_arena_words(), 4);
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--msl")) { show = 1; continue; }
            if (!strcmp(argv[i], "--metal")) { metal = 1; continue; }
            if (!strcmp(argv[i], "--fuzz") && i + 1 < argc) { fuzz = atoi(argv[++i]); continue; }
            if (!strcmp(argv[i], "--seed") && i + 1 < argc) { rng = strtoull(argv[++i], NULL, 0) * 2 + 1; continue; }
            NSData *d = [NSData dataWithContentsOfFile:@(argv[i])];
            if (!d) { fprintf(stderr, "%s: cannot read\n", argv[i]); return 2; }
            uint32_t rc = cw_wgsl_compile(d.bytes, d.length, msl, sizeof msl, arena, cw_wgsl_arena_words(), refl, 1024);
            if (rc) { printf("%s:%u:%u: error %u\n", argv[i], refl[5], refl[6], rc); bad++; continue; }
            if (show) { fwrite(msl, 1, refl[1], stdout); putchar('\n'); }
            NSString *e = metal ? metal_error(dev, refl[1]) : nil;
            printf("%s: ok, %u bytes of MSL, %u bindings, %u entry points%s\n", argv[i], refl[1], refl[2], refl[3], metal ? (e ? ", Metal: REJECTED" : ", Metal: accepted") : "");
            if (e) { printf("%s\n", e.UTF8String); bad++; }
            if (!fuzz) continue;
            size_t cap = d.length * 2 + 256;
            uint8_t *buf = malloc(cap);
            int accepted = 0, rejected = 0;
            for (int k = 0; k < fuzz; k++) @autoreleasepool {
                size_t n = mutate(d.bytes, d.length, buf, cap);
                if (cw_wgsl_compile(buf, n, msl, sizeof msl, arena, cw_wgsl_arena_words(), refl, 1024)) continue;
                accepted++;
                NSString *fe = metal ? metal_error(dev, refl[1]) : nil;
                if (fe) {
                    rejected++;
                    if (rejected <= 3) {
                        NSString *p = [NSString stringWithFormat:@"/tmp/wgslc-reject-%d-%d.wgsl", getpid(), rejected];
                        if (getenv("WGSLC_KEEP")) [[NSData dataWithBytes:buf length:n] writeToFile:p atomically:NO];
                        printf("  mutant accepted by us, rejected by Metal%s%s: %.300s\n", getenv("WGSLC_KEEP") ? " " : "", getenv("WGSLC_KEEP") ? p.UTF8String : "", fe.UTF8String);
                    }
                }
            }
            printf("%s: fuzz %d mutants, %d accepted, %d of those rejected by Metal, 0 crashes\n", argv[i], fuzz, accepted, rejected);
            free(buf);
        }
        return bad ? 1 : 0;
    }
}
