#import "metal_shim.h"
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Presentation statistics outlive the shim: display callbacks may still be pending when it goes. */
@interface MsPresented : NSObject {
@public
    os_unfair_lock lock;
    double times[256];
    uint64_t count;
    _Atomic uint64_t errors;
    _Atomic uint64_t gpu_ns;
}
@end
@implementation MsPresented
- (void)at:(double)t {
    os_unfair_lock_lock(&lock);
    times[count % 256] = t;
    count++;
    os_unfair_lock_unlock(&lock);
}
@end

struct MsShim {
    CFTypeRef device, queue, layer, presented, last;
    CFTypeRef object[MS_SLOTS];    /* MTLBuffer, MTLTexture, MTLLibrary, pipeline or command buffer */
    CFTypeRef pass[MS_SLOTS];      /* open pass of an encoder slot */
    CFTypeRef drawable;
    MTLSize group[MS_SLOTS];
    uint32_t surface_w, surface_h;
    uint64_t seen_errors;
    char name[128];
};

#define OBJ(type, s, i) ((__bridge type)((i) < MS_SLOTS ? (s)->object[i] : NULL))
#define PRESENTED(s) ((__bridge MsPresented *)(s)->presented)

static int put(MsShim *s, uint32_t slot, id obj) {
    if (slot >= MS_SLOTS || !obj) return 1;
    if (s->object[slot]) CFRelease(s->object[slot]);
    s->object[slot] = CFBridgingRetain(obj);
    return 0;
}

MsShim *ms_create(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        /* More command buffers than encoder slots: open encoders alone can never block the queue. */
        id<MTLCommandQueue> q = [dev newCommandQueueWithMaxCommandBufferCount:2 * MS_SLOTS];
        MsShim *s = q ? calloc(1, sizeof *s) : NULL;
        if (!s) return NULL;
        s->device = CFBridgingRetain(dev);
        s->queue = CFBridgingRetain(q);
        s->presented = CFBridgingRetain([MsPresented new]);
        snprintf(s->name, sizeof s->name, "%s", dev.name.UTF8String);
        s->surface_w = 1280;
        s->surface_h = 720;
        return s;
    }
}

void ms_free(MsShim *s) {
    if (!s) return;
    ms_wait(s);
    for (uint32_t i = 0; i < MS_SLOTS; i++) ms_drop(s, i);
    CFTypeRef rest[] = {s->drawable, s->last, s->layer, s->presented, s->queue, s->device};
    for (size_t i = 0; i < sizeof rest / sizeof *rest; i++)
        if (rest[i]) CFRelease(rest[i]);
    free(s);
}

const char *ms_device_name(const MsShim *s) { return s->name; }

/* ---- Resources ---- */

int ms_buffer(MsShim *s, uint32_t slot, uint64_t size) {
    return put(s, slot, [(__bridge id<MTLDevice>)s->device newBufferWithLength:size options:MTLResourceStorageModeShared]);
}

int ms_buffer_nocopy(MsShim *s, uint32_t slot, void *pages, uint64_t size) {
    size_t page = (size_t)getpagesize();
    if ((uintptr_t)pages % page || size % page || !size) return 1;
    id<MTLBuffer> b = [(__bridge id<MTLDevice>)s->device newBufferWithBytesNoCopy:pages length:size
                                                                          options:MTLResourceStorageModeShared deallocator:nil];
    return put(s, slot, b);
}

int ms_buffer_is_nocopy(const MsShim *s, uint32_t slot, const void *pages) {
    id<MTLBuffer> b = OBJ(id<MTLBuffer>, s, slot);
    return b && b.contents == pages;
}

static void track(MsShim *s, id<MTLCommandBuffer> cb, int timed) {
    MsPresented *p = PRESENTED(s);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.status == MTLCommandBufferStatusError) {
            atomic_fetch_add(&p->errors, 1);
            fprintf(stderr, "[metal] %s\n", done.error.localizedDescription.UTF8String);
        }
        if (timed) atomic_store(&p->gpu_ns, (uint64_t)((done.GPUEndTime - done.GPUStartTime) * 1e9));
    }];
    [cb commit];
    if (s->last) CFRelease(s->last);
    s->last = CFBridgingRetain(cb);
}

static int idle(const MsShim *s) {
    id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)s->last;
    return !cb || cb.status >= MTLCommandBufferStatusCompleted;
}

/* Ordered with submitted work, as queue.writeBuffer is in WebGPU: while the GPU is busy the bytes
 * travel through a staging buffer and a blit instead of changing memory a running frame reads. */
int ms_write_buffer(MsShim *s, uint32_t slot, uint64_t off, const void *src, uint64_t len) {
    @autoreleasepool {
        id<MTLBuffer> b = OBJ(id<MTLBuffer>, s, slot);
        if (!b || off > b.length || len > b.length - off) return 1;
        if (!len) return 0;
        if (idle(s)) { memcpy((uint8_t *)b.contents + off, src, len); return 0; }
        id<MTLBuffer> staging = [(__bridge id<MTLDevice>)s->device newBufferWithBytes:src length:len options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [(__bridge id<MTLCommandQueue>)s->queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        if (!staging || !e) return 1;
        [e copyFromBuffer:staging sourceOffset:0 toBuffer:b destinationOffset:off size:len];
        [e endEncoding];
        track(s, cb, 0);
        return 0;
    }
}

int ms_read_buffer(MsShim *s, uint32_t slot, uint64_t off, void *dst, uint64_t len) {
    id<MTLBuffer> b = OBJ(id<MTLBuffer>, s, slot);
    if (!b || off > b.length || len > b.length - off) return 1;
    int rc = ms_wait(s);
    memmove(dst, (const uint8_t *)b.contents + off, len);
    return rc;
}

static MTLPixelFormat pixel_format(uint32_t f) { return f == 2 ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm; }

int ms_texture(MsShim *s, uint32_t slot, uint32_t w, uint32_t h, uint32_t format) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixel_format(format) width:w height:h mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModePrivate;
    return put(s, slot, [(__bridge id<MTLDevice>)s->device newTextureWithDescriptor:d]);
}

int ms_library(MsShim *s, uint32_t slot, const uint8_t *msl, size_t len, char *err, size_t errlen) {
    @autoreleasepool {
        NSString *src = [[NSString alloc] initWithBytes:msl length:len encoding:NSUTF8StringEncoding];
        MTLCompileOptions *opt = [MTLCompileOptions new];
        opt.languageVersion = MTLLanguageVersion3_0;
        opt.mathMode = MTLMathModeSafe;      /* NaN and infinity behave; results are reproducible */
        NSError *e = nil;
        id<MTLLibrary> lib = src ? [(__bridge id<MTLDevice>)s->device newLibraryWithSource:src options:opt error:&e] : nil;
        if (!lib && err && errlen) snprintf(err, errlen, "%s", e.localizedDescription.UTF8String ?: "not UTF-8");
        return put(s, slot, lib);
    }
}

static id<MTLFunction> function(MsShim *s, uint32_t lib, const char *name) {
    return [OBJ(id<MTLLibrary>, s, lib) newFunctionWithName:@(name)];
}

int ms_compute_pipeline(MsShim *s, uint32_t slot, uint32_t lib, const char *fn, const uint32_t wg[3]) {
    @autoreleasepool {
        id<MTLDevice> dev = (__bridge id<MTLDevice>)s->device;
        id<MTLFunction> f = function(s, lib, fn);
        if (!f || slot >= MS_SLOTS) return 1;
        MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
        d.computeFunction = f;
        d.maxTotalThreadsPerThreadgroup = (NSUInteger)wg[0] * wg[1] * wg[2];
        NSError *e = nil;
        id<MTLComputePipelineState> p = [dev newComputePipelineStateWithDescriptor:d options:0 reflection:nil error:&e];
        if (!p) { fprintf(stderr, "[metal] %s\n", e.localizedDescription.UTF8String); return 1; }
        if (p.maxTotalThreadsPerThreadgroup < d.maxTotalThreadsPerThreadgroup ||
            p.staticThreadgroupMemoryLength > dev.maxThreadgroupMemoryLength) return 1;
        s->group[slot] = MTLSizeMake(wg[0], wg[1], wg[2]);
        return put(s, slot, p);
    }
}

static MTLVertexFormat vertex_format(uint32_t f) {
    uint32_t n = (f & 7u) - 1u;
    switch (f >> 3) {
    case 2: return MTLVertexFormatInt + n;
    case 3: return MTLVertexFormatUInt + n;
    case 4: return MTLVertexFormatFloat + n;
    default: return MTLVertexFormatInvalid;
    }
}
_Static_assert(MTLVertexFormatFloat4 == MTLVertexFormatFloat + 3 && MTLVertexFormatInt4 == MTLVertexFormatInt + 3 &&
               MTLVertexFormatUInt4 == MTLVertexFormatUInt + 3, "vertex formats are consecutive");

int ms_render_pipeline(MsShim *s, uint32_t slot, uint32_t vlib, const char *vfn, uint32_t flib, const char *ffn,
                       const MsVertexBuffer *vb, uint32_t nvb, uint32_t format) {
    @autoreleasepool {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = function(s, vlib, vfn);
        d.fragmentFunction = function(s, flib, ffn);
        d.colorAttachments[0].pixelFormat = pixel_format(format);
        if (!d.vertexFunction || !d.fragmentFunction) return 1;
        if (nvb) {
            MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
            for (uint32_t i = 0; i < nvb; i++) {
                v.layouts[MS_VERTEX_BASE + i].stride = vb[i].stride;
                v.layouts[MS_VERTEX_BASE + i].stepFunction = vb[i].per_instance ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
                for (uint32_t k = 0; k < vb[i].nattr; k++) {
                    MTLVertexAttributeDescriptor *a = v.attributes[vb[i].attr[k].location];
                    a.format = vertex_format(vb[i].attr[k].format);
                    a.offset = vb[i].attr[k].offset;
                    a.bufferIndex = MS_VERTEX_BASE + i;
                }
            }
            d.vertexDescriptor = v;
        }
        NSError *e = nil;
        id<MTLRenderPipelineState> p = [(__bridge id<MTLDevice>)s->device newRenderPipelineStateWithDescriptor:d error:&e];
        if (!p) fprintf(stderr, "[metal] %s\n", e.localizedDescription.UTF8String);
        return put(s, slot, p);
    }
}

void ms_drop(MsShim *s, uint32_t slot) {
    if (slot >= MS_SLOTS) return;
    if (s->pass[slot]) ms_end_pass(s, slot);   /* Metal asserts if an open encoder is released */
    if (s->object[slot]) CFRelease(s->object[slot]);
    s->object[slot] = NULL;
}

/* ---- Commands ---- */

int ms_encoder(MsShim *s, uint32_t slot) {
    @autoreleasepool { return put(s, slot, [(__bridge id<MTLCommandQueue>)s->queue commandBuffer]); }
}

static int open_pass(MsShim *s, uint32_t enc, id<MTLCommandEncoder> e) {
    if (!e) return 1;
    s->pass[enc] = CFBridgingRetain(e);
    return 0;
}

int ms_begin_compute(MsShim *s, uint32_t enc) {
    @autoreleasepool {
        if (enc >= MS_SLOTS || s->pass[enc]) return 1;
        return open_pass(s, enc, [OBJ(id<MTLCommandBuffer>, s, enc) computeCommandEncoder]);
    }
}

int ms_begin_render(MsShim *s, uint32_t enc, uint32_t tex, int load, const double c[4]) {
    @autoreleasepool {
        id<MTLTexture> t = OBJ(id<MTLTexture>, s, tex);
        if (enc >= MS_SLOTS || s->pass[enc] || !t) return 1;
        MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
        d.colorAttachments[0].texture = t;
        d.colorAttachments[0].loadAction = load ? MTLLoadActionLoad : MTLLoadActionClear;
        d.colorAttachments[0].clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]);
        d.colorAttachments[0].storeAction = MTLStoreActionStore;
        return open_pass(s, enc, [OBJ(id<MTLCommandBuffer>, s, enc) renderCommandEncoderWithDescriptor:d]);
    }
}

int ms_end_pass(MsShim *s, uint32_t enc) {
    if (enc >= MS_SLOTS || !s->pass[enc]) return 1;
    [(__bridge id<MTLCommandEncoder>)s->pass[enc] endEncoding];
    CFRelease(s->pass[enc]);
    s->pass[enc] = NULL;
    return 0;
}

int ms_dispatch(MsShim *s, uint32_t enc, uint32_t pipe, MsBindings b, const uint32_t n[3]) {
    id<MTLComputeCommandEncoder> e = (__bridge id<MTLComputeCommandEncoder>)s->pass[enc];
    uint32_t sizes[16] = {0};
    [e setComputePipelineState:OBJ(id<MTLComputePipelineState>, s, pipe)];
    for (uint32_t i = 0; i < 16; i++) {
        if (!b[i * 3]) continue;
        [e setBuffer:OBJ(id<MTLBuffer>, s, b[i * 3] - 1) offset:b[i * 3 + 1] atIndex:i];
        sizes[i] = (uint32_t)b[i * 3 + 2];
    }
    [e setBytes:sizes length:sizeof sizes atIndex:MS_SIZES_INDEX];
    if (n[0] && n[1] && n[2]) [e dispatchThreadgroups:MTLSizeMake(n[0], n[1], n[2]) threadsPerThreadgroup:s->group[pipe]];
    return 0;
}

int ms_draw(MsShim *s, uint32_t enc, uint32_t pipe, MsBindings v, MsBindings f, const uint64_t *vb,
            uint32_t vcount, uint32_t icount, uint32_t vfirst, uint32_t ifirst) {
    id<MTLRenderCommandEncoder> e = (__bridge id<MTLRenderCommandEncoder>)s->pass[enc];
    uint32_t vs[16] = {0}, fs[16] = {0};
    [e setRenderPipelineState:OBJ(id<MTLRenderPipelineState>, s, pipe)];
    [e setFrontFacingWinding:MTLWindingCounterClockwise];   /* WebGPU's default; Metal's is clockwise */
    for (uint32_t i = 0; i < 16; i++) {
        if (v[i * 3]) { [e setVertexBuffer:OBJ(id<MTLBuffer>, s, v[i * 3] - 1) offset:v[i * 3 + 1] atIndex:i]; vs[i] = (uint32_t)v[i * 3 + 2]; }
        if (f[i * 3]) { [e setFragmentBuffer:OBJ(id<MTLBuffer>, s, f[i * 3] - 1) offset:f[i * 3 + 1] atIndex:i]; fs[i] = (uint32_t)f[i * 3 + 2]; }
    }
    for (uint32_t i = 0; i < 4; i++)
        if (vb[i * 2]) [e setVertexBuffer:OBJ(id<MTLBuffer>, s, vb[i * 2] - 1) offset:vb[i * 2 + 1] atIndex:MS_VERTEX_BASE + i];
    [e setVertexBytes:vs length:sizeof vs atIndex:MS_SIZES_INDEX];
    [e setFragmentBytes:fs length:sizeof fs atIndex:MS_SIZES_INDEX];
    if (vcount && icount) [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:vfirst vertexCount:vcount instanceCount:icount baseInstance:ifirst];
    return 0;
}

int ms_copy_texture(MsShim *s, uint32_t enc, uint32_t tex, uint32_t buf, uint64_t off, uint32_t pitch) {
    @autoreleasepool {
        id<MTLTexture> t = OBJ(id<MTLTexture>, s, tex);
        id<MTLBlitCommandEncoder> e = [OBJ(id<MTLCommandBuffer>, s, enc) blitCommandEncoder];
        if (!e || !t) return 1;
        [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(t.width, t.height, 1)
                  toBuffer:OBJ(id<MTLBuffer>, s, buf) destinationOffset:off destinationBytesPerRow:pitch destinationBytesPerImage:(NSUInteger)pitch * t.height];
        [e endEncoding];
        return 0;
    }
}

int ms_submit(MsShim *s, uint32_t enc) {
    @autoreleasepool {
        id<MTLCommandBuffer> cb = OBJ(id<MTLCommandBuffer>, s, enc);
        if (!cb || s->pass[enc]) return 1;
        track(s, cb, 1);
        ms_drop(s, enc);
        return 0;
    }
}

int ms_wait(MsShim *s) {
    if (s->last) [(__bridge id<MTLCommandBuffer>)s->last waitUntilCompleted];
    uint64_t n = atomic_load(&PRESENTED(s)->errors);
    int bad = n != s->seen_errors;
    s->seen_errors = n;
    return bad;
}

/* ---- Display ---- */

void ms_set_layer(MsShim *s, void *layer) {
    CAMetalLayer *l = (__bridge CAMetalLayer *)layer;
    l.device = (__bridge id<MTLDevice>)s->device;
    l.pixelFormat = MTLPixelFormatBGRA8Unorm;
    l.framebufferOnly = NO;          /* a guest may copy its surface into a buffer */
    l.maximumDrawableCount = 3;
    l.displaySyncEnabled = YES;      /* nextDrawable paces the guest at the panel's refresh rate */
    l.allowsNextDrawableTimeout = YES;
    if (s->layer) CFRelease(s->layer);
    s->layer = layer ? CFRetain(layer) : NULL;
}

void ms_surface_size(MsShim *s, uint32_t w, uint32_t h) {
    s->surface_w = w < 1 ? 1 : w > 8192 ? 8192 : w;
    s->surface_h = h < 1 ? 1 : h > 8192 ? 8192 : h;
}

void ms_surface_get(const MsShim *s, uint32_t *w, uint32_t *h) { *w = s->surface_w; *h = s->surface_h; }

int ms_surface_acquire(MsShim *s, uint32_t slot) {
    @autoreleasepool {
        if (!s->layer) return ms_texture(s, slot, s->surface_w, s->surface_h, 2);
        CAMetalLayer *l = (__bridge CAMetalLayer *)s->layer;
        if (l.drawableSize.width != s->surface_w || l.drawableSize.height != s->surface_h) l.drawableSize = CGSizeMake(s->surface_w, s->surface_h);
        id<CAMetalDrawable> d = [l nextDrawable];
        if (!d) return 1;
        if (s->drawable) CFRelease(s->drawable);
        s->drawable = CFBridgingRetain(d);
        return put(s, slot, d.texture);
    }
}

int ms_surface_present(MsShim *s, uint32_t slot) {
    @autoreleasepool {
        MsPresented *p = PRESENTED(s);
        id<MTLCommandBuffer> cb = [(__bridge id<MTLCommandQueue>)s->queue commandBuffer];
        if (!cb) return 1;
        id<CAMetalDrawable> d = (__bridge id<CAMetalDrawable>)s->drawable;
        if (d) {
            [d addPresentedHandler:^(id<MTLDrawable> shown) { if (shown.presentedTime > 0) [p at:shown.presentedTime]; }];
            [cb presentDrawable:d];
            CFRelease(s->drawable);
            s->drawable = NULL;
        } else {
            [cb addCompletedHandler:^(id<MTLCommandBuffer> done) { [p at:done.GPUEndTime]; }];
        }
        track(s, cb, 0);
        ms_drop(s, slot);
        return 0;
    }
}

void ms_stats(const MsShim *s, MsStats *out) {
    MsPresented *p = PRESENTED(s);
    os_unfair_lock_lock(&p->lock);
    uint64_t n = p->count, k = 0;
    double now = CACurrentMediaTime(), last = n ? p->times[(n - 1) % 256] : 0, first = last;
    while (k < n && k < 256 && p->times[(n - 1 - k) % 256] > now - 1) first = p->times[(n - 1 - k++) % 256];
    os_unfair_lock_unlock(&p->lock);
    out->presented = n;
    /* while frames keep coming: their mean interval; once they stop: what the last second really had */
    out->fps = now - last > 0.1 ? (double)k : k > 1 && last > first ? (double)(k - 1) / (last - first) : 0;
    out->gpu_ms = (double)atomic_load(&p->gpu_ns) / 1e6;
    out->gpu_errors = atomic_load(&p->errors);
}
