#import "metal_shim.h"
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Presentation statistics outlive the shim: display callbacks may still be pending when it goes. */
@interface MsPresented : NSObject {
@public
    os_unfair_lock lock;
    double times[256], hundredth;
    uint64_t count;
    _Atomic uint64_t errors;
    _Atomic uint64_t gpu_ns;
    NSMutableArray<id<MTLBuffer>> *staging;    /* chunks whose blits have finished */
}
@end
@implementation MsPresented
- (void)at:(double)t {
    os_unfair_lock_lock(&lock);
    times[count % 256] = t;
    if (++count == 100) hundredth = t;
    os_unfair_lock_unlock(&lock);
}
@end

/* Fixed-function state that Metal keeps outside the pipeline object. */
typedef struct {
    MTLPrimitiveType topology;
    MTLCullMode cull;
    MTLWinding winding;
    float bias, slope, clamp;
} MsRaster;

#define STAGING_CHUNK (4ull << 20)
#define OFFSCREEN 3u

struct MsShim {
    CFTypeRef device, queue, layer, presented, last, window;
    CFTypeRef object[MS_SLOTS];    /* MTLBuffer, MTLTexture, MTLSamplerState, MTLLibrary, pipeline or command buffer */
    CFTypeRef depth[MS_SLOTS];     /* MTLDepthStencilState of a render pipeline */
    CFTypeRef pass[MS_SLOTS];      /* open pass of an encoder slot */
    CFTypeRef up, blit, chunk;     /* uploads since the last commit: command buffer, encoder, staging memory */
    uint64_t chunk_used;
    CFTypeRef drawable, offscreen[OFFSCREEN];
    uint32_t frame;
    MTLSize group[MS_SLOTS];       /* threads per threadgroup; of an open render pass: its size */
    MsRaster raster[MS_SLOTS];
    uint64_t direct_uploads, staged_uploads;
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
        MsPresented *p = [MsPresented new];
        p->staging = [NSMutableArray new];
        s->presented = CFBridgingRetain(p);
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
    if (s->window) {
        @autoreleasepool { ((void (*)(id, SEL))objc_msgSend)((__bridge id)s->window, sel_registerName("close")); }
    }
    CFTypeRef rest[] = {s->drawable, s->offscreen[0], s->offscreen[1], s->offscreen[2], s->chunk, s->last, s->layer, s->window, s->presented, s->queue, s->device};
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

static void commit(MsShim *s, id<MTLCommandBuffer> cb, int timed) {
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

/* Commit the uploads made so far. They come before every command buffer committed later. */
static void flush(MsShim *s) {
    if (!s->up) return;
    if (s->blit) { [(__bridge id<MTLBlitCommandEncoder>)s->blit endEncoding]; CFRelease(s->blit); s->blit = NULL; }
    id<MTLCommandBuffer> cb = CFBridgingRelease(s->up);
    s->up = NULL;
    if (s->chunk) {
        id<MTLBuffer> chunk = CFBridgingRelease(s->chunk);
        MsPresented *p = PRESENTED(s);
        s->chunk = NULL;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            (void)done;
            os_unfair_lock_lock(&p->lock);
            if (p->staging.count < 4) [p->staging addObject:chunk];
            os_unfair_lock_unlock(&p->lock);
        }];
    }
    commit(s, cb, 0);
}

static void track(MsShim *s, id<MTLCommandBuffer> cb, int timed) {
    flush(s);
    commit(s, cb, timed);
}

/* May shared memory be written directly? Only with no upload waiting that would land on top of it. */
static int idle(const MsShim *s) {
    id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)s->last;
    return !s->up && (!cb || cb.status >= MTLCommandBufferStatusCompleted);
}

static id<MTLCommandBuffer> uploads(MsShim *s) {
    if (!s->up) s->up = CFBridgingRetain([(__bridge id<MTLCommandQueue>)s->queue commandBuffer]);
    return (__bridge id<MTLCommandBuffer>)s->up;
}

static id<MTLBlitCommandEncoder> upload_blit(MsShim *s) {
    id<MTLCommandBuffer> cb = uploads(s);
    if (!s->blit) s->blit = CFBridgingRetain([cb blitCommandEncoder]);
    return (__bridge id<MTLBlitCommandEncoder>)s->blit;
}

/* `len` bytes of staging memory for the pending uploads. */
static id<MTLBuffer> stage(MsShim *s, uint64_t len, uint64_t *off) {
    id<MTLDevice> dev = (__bridge id<MTLDevice>)s->device;
    *off = 0;
    if (len > STAGING_CHUNK / 4) return [dev newBufferWithLength:len options:MTLResourceStorageModeShared];
    if (s->chunk && s->chunk_used + len > STAGING_CHUNK) { CFRelease(s->chunk); s->chunk = NULL; }
    if (!s->chunk) {
        MsPresented *p = PRESENTED(s);
        os_unfair_lock_lock(&p->lock);
        id<MTLBuffer> b = p->staging.lastObject;
        if (b) [p->staging removeLastObject];
        os_unfair_lock_unlock(&p->lock);
        if (!b) b = [dev newBufferWithLength:STAGING_CHUNK options:MTLResourceStorageModeShared];
        if (!b) return nil;
        s->chunk = CFBridgingRetain(b);
        s->chunk_used = 0;
    }
    *off = s->chunk_used;
    s->chunk_used += (len + 255) & ~255ull;
    return (__bridge id<MTLBuffer>)s->chunk;
}

/* Ordered with submitted work, as queue.writeBuffer is in WebGPU: while the GPU is busy the bytes
 * travel through a staging buffer and a blit instead of changing memory a running frame reads. */
int ms_write_buffer(MsShim *s, uint32_t slot, uint64_t off, const void *src, uint64_t len) {
    @autoreleasepool {
        id<MTLBuffer> b = OBJ(id<MTLBuffer>, s, slot);
        if (!b || off > b.length || len > b.length - off) return 1;
        if (!len) return 0;
        if (idle(s)) { memcpy((uint8_t *)b.contents + off, src, len); s->direct_uploads++; return 0; }
        uint64_t at;
        id<MTLBuffer> st = stage(s, len, &at);
        id<MTLBlitCommandEncoder> e = upload_blit(s);
        if (!st || !e) return 1;
        memcpy((uint8_t *)st.contents + at, src, len);
        [e copyFromBuffer:st sourceOffset:at toBuffer:b destinationOffset:off size:len];
        s->staged_uploads++;
        return 0;
    }
}

int ms_write_texture(MsShim *s, uint32_t slot, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *src, uint32_t pitch, uint32_t bpp) {
    @autoreleasepool {
        id<MTLTexture> t = OBJ(id<MTLTexture>, s, slot);
        if (!t) return 1;
        MTLRegion r = MTLRegionMake2D(x, y, w, h);
        if (t.storageMode == MTLStorageModeShared && idle(s)) {
            [t replaceRegion:r mipmapLevel:0 withBytes:src bytesPerRow:pitch];
            s->direct_uploads++;
            return 0;
        }
        uint32_t row = w * bpp;
        uint64_t at, tight = (row + 15u) & ~15u;
        id<MTLBuffer> st = stage(s, tight * h, &at);
        id<MTLBlitCommandEncoder> e = upload_blit(s);
        if (!st || !e) return 1;
        uint8_t *to = (uint8_t *)st.contents + at;
        for (uint32_t i = 0; i < h; i++) memcpy(to + i * tight, (const uint8_t *)src + (uint64_t)i * pitch, row);
        [e copyFromBuffer:st sourceOffset:at sourceBytesPerRow:tight sourceBytesPerImage:tight * h sourceSize:MTLSizeMake(w, h, 1)
                toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:r.origin];
        s->staged_uploads++;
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

static MTLPixelFormat pixel_format(uint32_t f) {
    static const MTLPixelFormat map[] = {
        MTLPixelFormatInvalid, MTLPixelFormatRGBA8Unorm, MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float, MTLPixelFormatDepth32Float,
        MTLPixelFormatRGBA16Float, MTLPixelFormatR8Unorm, MTLPixelFormatR32Float, MTLPixelFormatR32Uint, MTLPixelFormatRGBA8Unorm_sRGB,
        MTLPixelFormatBGRA8Unorm_sRGB, MTLPixelFormatRG8Unorm, MTLPixelFormatRGB10A2Unorm, MTLPixelFormatDepth32Float_Stencil8};
    return f < sizeof map / sizeof *map ? map[f] : MTLPixelFormatInvalid;
}
static int is_depth(uint32_t f) { return f == 3 || f == 4 || f == 13; }
static const uint8_t texel_bytes[] = {0, 4, 4, 4, 4, 8, 1, 4, 4, 4, 4, 2, 4, 8};

/* WebGPU textures start as zero; Metal's start as whatever was there. */
static int clear_texture(MsShim *s, id<MTLTexture> t, uint32_t format) {
    if (t.usage & MTLTextureUsageRenderTarget) {
        id<MTLCommandBuffer> cb = uploads(s);
        if (s->blit) { [(__bridge id<MTLBlitCommandEncoder>)s->blit endEncoding]; CFRelease(s->blit); s->blit = NULL; }
        MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
        if (is_depth(format)) {
            d.depthAttachment.texture = t;
            d.depthAttachment.loadAction = MTLLoadActionClear;
            d.depthAttachment.clearDepth = 0;
            d.depthAttachment.storeAction = MTLStoreActionStore;
            if (format == 13) { d.stencilAttachment.texture = t; d.stencilAttachment.loadAction = MTLLoadActionClear; d.stencilAttachment.storeAction = MTLStoreActionStore; }
        } else {
            d.colorAttachments[0].texture = t;
            d.colorAttachments[0].loadAction = MTLLoadActionClear;
            d.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            d.colorAttachments[0].storeAction = MTLStoreActionStore;
        }
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
        [e endEncoding];
        return !e;
    }
    uint64_t row = t.width * texel_bytes[format];
    void *zero = calloc(1, row * t.height);
    if (!zero) return 1;
    if (t.storageMode == MTLStorageModeShared) {       /* nothing on the GPU can use it yet */
        [t replaceRegion:MTLRegionMake2D(0, 0, t.width, t.height) mipmapLevel:0 withBytes:zero bytesPerRow:row];
        free(zero);
        return 0;
    }
    id<MTLBuffer> b = [(__bridge id<MTLDevice>)s->device newBufferWithBytes:zero length:row * t.height options:MTLResourceStorageModeShared];
    free(zero);
    id<MTLBlitCommandEncoder> e = upload_blit(s);
    if (!b || !e) return 1;
    [e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row * t.height sourceSize:MTLSizeMake(t.width, t.height, 1)
            toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    return 0;
}

enum { TU_COPY_SRC = 1, TU_COPY_DST = 2, TU_SAMPLED = 4, TU_STORAGE = 8, TU_RENDER = 16 };

int ms_texture(MsShim *s, uint32_t slot, uint32_t w, uint32_t h, uint32_t format, uint32_t usage) {
    @autoreleasepool {
        if (format >= sizeof texel_bytes || !format) return 1;
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixel_format(format) width:w height:h mipmapped:NO];
        d.usage = (usage & TU_SAMPLED ? MTLTextureUsageShaderRead : 0) | (usage & TU_STORAGE ? MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite : 0) |
                  (usage & TU_RENDER ? MTLTextureUsageRenderTarget : 0);
        /* What only the CPU fills is shared, so an upload is one copy; what the GPU writes is private. */
        d.storageMode = usage & (TU_STORAGE | TU_RENDER) || !(usage & TU_COPY_DST) ? MTLStorageModePrivate : MTLStorageModeShared;
        id<MTLTexture> t = [(__bridge id<MTLDevice>)s->device newTextureWithDescriptor:d];
        if (!t || clear_texture(s, t, format)) return 1;
        return put(s, slot, t);
    }
}

static MTLCompareFunction compare(uint32_t c) { return (MTLCompareFunction)(c ? c - 1 : MTLCompareFunctionNever); }
_Static_assert(MTLCompareFunctionNever == 0 && MTLCompareFunctionLess == 1 && MTLCompareFunctionEqual == 2 && MTLCompareFunctionLessEqual == 3 &&
               MTLCompareFunctionGreater == 4 && MTLCompareFunctionNotEqual == 5 && MTLCompareFunctionGreaterEqual == 6 && MTLCompareFunctionAlways == 7,
               "compare functions are in WebGPU's order");

int ms_sampler(MsShim *s, uint32_t slot, uint32_t desc) {
    @autoreleasepool {
        static const MTLSamplerAddressMode mode[4] = {MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToEdge};
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        d.magFilter = desc & 1 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.minFilter = desc & 2 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.sAddressMode = mode[desc >> 2 & 3];
        d.tAddressMode = mode[desc >> 4 & 3];
        if (desc >> 8) d.compareFunction = compare(desc >> 8);
        return put(s, slot, [(__bridge id<MTLDevice>)s->device newSamplerStateWithDescriptor:d]);
    }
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

/* `constants`: the vertex layout (cw_gpu_vertex_constants); NULL for the other stages. */
static id<MTLFunction> function(MsShim *s, uint32_t lib, const char *name, const uint32_t *constants) {
    static const uint32_t none[24];
    MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
    [v setConstantValues:constants ?: none type:MTLDataTypeUInt withRange:NSMakeRange(0, 24)];
    NSError *e = nil;
    id<MTLFunction> f = [OBJ(id<MTLLibrary>, s, lib) newFunctionWithName:@(name) constantValues:v error:&e];
    if (!f && e) fprintf(stderr, "[metal] %s\n", e.localizedDescription.UTF8String);
    return f;
}

int ms_compute_pipeline(MsShim *s, uint32_t slot, uint32_t lib, const char *fn, const uint32_t wg[3]) {
    @autoreleasepool {
        id<MTLDevice> dev = (__bridge id<MTLDevice>)s->device;
        id<MTLFunction> f = function(s, lib, fn, NULL);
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

static MTLBlendFactor blend_factor(uint32_t f) {
    static const MTLBlendFactor map[32] = {
        MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorSourceColor, MTLBlendFactorOneMinusSourceColor, MTLBlendFactorSourceAlpha,
        MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusDestinationColor, MTLBlendFactorDestinationAlpha,
        MTLBlendFactorOneMinusDestinationAlpha, MTLBlendFactorSourceAlphaSaturated, MTLBlendFactorBlendColor, MTLBlendFactorOneMinusBlendColor};
    return map[f & 31];
}
_Static_assert(MTLBlendOperationAdd == 0 && MTLBlendOperationSubtract == 1 && MTLBlendOperationReverseSubtract == 2 && MTLBlendOperationMin == 3 &&
               MTLBlendOperationMax == 4, "blend operations are in WebGPU's order");

static MTLStencilDescriptor *stencil_face(uint32_t f, uint32_t read, uint32_t write) {
    static const MTLStencilOperation op[8] = {MTLStencilOperationKeep, MTLStencilOperationZero, MTLStencilOperationReplace, MTLStencilOperationInvert,
        MTLStencilOperationIncrementClamp, MTLStencilOperationDecrementClamp, MTLStencilOperationIncrementWrap, MTLStencilOperationDecrementWrap};
    MTLStencilDescriptor *d = [MTLStencilDescriptor new];
    d.stencilCompareFunction = compare(f & 15);
    d.stencilFailureOperation = op[f >> 4 & 7];
    d.depthFailureOperation = op[f >> 8 & 7];
    d.depthStencilPassOperation = op[f >> 12 & 7];
    d.readMask = read & 255;
    d.writeMask = write & 255;
    return d;
}

static float bits_f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

/* `w`: descriptor words of cw_gpu_render_pipeline. */
int ms_render_pipeline(MsShim *s, uint32_t slot, uint32_t vlib, const char *vfn, uint32_t flib, const char *ffn,
                       const uint32_t constants[24], const uint32_t w[48]) {
    @autoreleasepool {
        static const MTLPrimitiveType topology[5] = {MTLPrimitiveTypeTriangle, MTLPrimitiveTypeTriangleStrip, MTLPrimitiveTypeLine, MTLPrimitiveTypeLineStrip, MTLPrimitiveTypePoint};
        id<MTLDevice> dev = (__bridge id<MTLDevice>)s->device;
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = function(s, vlib, vfn, constants);
        d.fragmentFunction = function(s, flib, ffn, NULL);
        if (!d.vertexFunction || !d.fragmentFunction || slot >= MS_SLOTS || w[0] > 8 || w[4] > 4) return 1;
        for (uint32_t i = 0; i < w[0]; i++) {
            MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
            uint32_t mask = w[17 + i * 4], b = w[18 + i * 4];
            c.pixelFormat = pixel_format(w[16 + i * 4]);
            c.writeMask = (mask & 1 ? MTLColorWriteMaskRed : 0) | (mask & 2 ? MTLColorWriteMaskGreen : 0) | (mask & 4 ? MTLColorWriteMaskBlue : 0) |
                          (mask & 8 ? MTLColorWriteMaskAlpha : 0);
            if (!b) continue;
            c.blendingEnabled = YES;
            c.sourceRGBBlendFactor = blend_factor(b);
            c.destinationRGBBlendFactor = blend_factor(b >> 5);
            c.rgbBlendOperation = (MTLBlendOperation)(b >> 10 & 7);
            c.sourceAlphaBlendFactor = blend_factor(b >> 13);
            c.destinationAlphaBlendFactor = blend_factor(b >> 18);
            c.alphaBlendOperation = (MTLBlendOperation)(b >> 23 & 7);
        }
        MTLDepthStencilDescriptor *z = [MTLDepthStencilDescriptor new];
        z.depthCompareFunction = MTLCompareFunctionAlways;
        if (w[1]) {
            d.depthAttachmentPixelFormat = pixel_format(w[1]);
            if (w[1] == 13) d.stencilAttachmentPixelFormat = pixel_format(w[1]);
            z.depthWriteEnabled = w[2] != 0;
            z.depthCompareFunction = compare(w[3]);
            if (w[12] | w[13]) {
                z.frontFaceStencil = stencil_face(w[12], w[10], w[11]);
                z.backFaceStencil = stencil_face(w[13], w[10], w[11]);
            }
        }
        NSError *e = nil;
        id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e];
        id<MTLDepthStencilState> ds = [dev newDepthStencilStateWithDescriptor:z];
        if (!p) fprintf(stderr, "[metal] %s\n", e.localizedDescription.UTF8String);
        if (!p || !ds) return 1;
        s->raster[slot] = (MsRaster){topology[w[4]], w[5] == 1 ? MTLCullModeFront : w[5] == 2 ? MTLCullModeBack : MTLCullModeNone,
                                     w[6] ? MTLWindingClockwise : MTLWindingCounterClockwise,   /* WebGPU's default; Metal's is clockwise */
                                     (float)(int32_t)w[7], bits_f32(w[8]), bits_f32(w[9])};
        if (s->depth[slot]) CFRelease(s->depth[slot]);
        s->depth[slot] = CFBridgingRetain(ds);
        return put(s, slot, p);
    }
}

void ms_drop(MsShim *s, uint32_t slot) {
    if (slot >= MS_SLOTS) return;
    if (s->pass[slot]) ms_end_pass(s, slot);   /* Metal asserts if an open encoder is released */
    if (s->object[slot]) CFRelease(s->object[slot]);
    if (s->depth[slot]) CFRelease(s->depth[slot]);
    s->object[slot] = s->depth[slot] = NULL;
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

int ms_begin_render(MsShim *s, uint32_t enc, const uint32_t w[72]) {
    @autoreleasepool {
        if (enc >= MS_SLOTS || s->pass[enc] || w[0] > 8) return 1;
        MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> any = nil;
        for (uint32_t i = 0; i < w[0]; i++) {
            const uint32_t *a = w + 8 + i * 8;
            id<MTLTexture> t = OBJ(id<MTLTexture>, s, a[0] & 0xFFFu);
            if (!t) return 1;
            any = t;
            d.colorAttachments[i].texture = t;
            d.colorAttachments[i].loadAction = a[1] ? MTLLoadActionLoad : MTLLoadActionClear;
            d.colorAttachments[i].clearColor = MTLClearColorMake(bits_f32(a[2]), bits_f32(a[3]), bits_f32(a[4]), bits_f32(a[5]));
            d.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        if (w[1]) {
            id<MTLTexture> t = OBJ(id<MTLTexture>, s, w[1] & 0xFFFu);
            if (!t) return 1;
            any = t;
            d.depthAttachment.texture = t;
            d.depthAttachment.loadAction = w[2] ? MTLLoadActionLoad : MTLLoadActionClear;
            d.depthAttachment.clearDepth = bits_f32(w[3]);
            d.depthAttachment.storeAction = MTLStoreActionStore;
            if (t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
                d.stencilAttachment.texture = t;
                d.stencilAttachment.loadAction = w[4] ? MTLLoadActionLoad : MTLLoadActionClear;
                d.stencilAttachment.clearStencil = w[5];
                d.stencilAttachment.storeAction = MTLStoreActionStore;
            }
        }
        s->group[enc] = MTLSizeMake(any.width, any.height, 1);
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

/* Word offsets of a resolved draw, GO_* in webgpu_state.clvr. */
enum { GO_PIPE = 0, GO_NA = 1, GO_NB = 2, GO_SKIP = 3, GO_SCISSOR = 4, GO_VIEWPORT = 6, GO_SREF = 9, GO_BLEND = 10, GO_INDEX = 12, GO_ARG = 15,
       GO_STAGE_A = 16, GO_STAGE_B = 144, GO_VB = 272 };

/* Binding words: slot + 1, offset, size, kind << 8 | Metal index. Kinds 1..3 are buffers, 4 and 5
 * textures, 6 and 7 samplers. */
#define BIND(set_buffer, set_texture, set_sampler, set_bytes, words, count)                                \
    do {                                                                                                  \
        uint32_t sizes[16] = {0};                                                                         \
        for (uint64_t i_ = 0; i_ < (count) && i_ < 32; i_++) {                                            \
            const uint64_t *b_ = (words) + i_ * 4;                                                        \
            uint32_t slot_ = (uint32_t)b_[0] - 1, at_ = b_[3] & 255, kind_ = (uint32_t)(b_[3] >> 8);      \
            if (kind_ <= 3) { [e set_buffer:OBJ(id<MTLBuffer>, s, slot_) offset:b_[1] atIndex:at_]; sizes[at_ & 15] = (uint32_t)b_[2]; } \
            else if (kind_ <= 5) [e set_texture:OBJ(id<MTLTexture>, s, slot_) atIndex:at_];               \
            else [e set_sampler:OBJ(id<MTLSamplerState>, s, slot_) atIndex:at_];                          \
        }                                                                                                 \
        [e set_bytes:sizes length:sizeof sizes atIndex:MS_SIZES_INDEX];                                   \
    } while (0)

static id<MTLComputeCommandEncoder> bind_compute(MsShim *s, uint32_t enc, MsDraw d) {
    id<MTLComputeCommandEncoder> e = (__bridge id<MTLComputeCommandEncoder>)s->pass[enc];
    [e setComputePipelineState:OBJ(id<MTLComputePipelineState>, s, (uint32_t)d[GO_PIPE] - 1)];
    BIND(setBuffer, setTexture, setSamplerState, setBytes, d + GO_STAGE_A, d[GO_NA]);
    return e;
}

int ms_dispatch(MsShim *s, uint32_t enc, MsDraw d, const uint32_t n[3]) {
    if (!n[0] || !n[1] || !n[2]) return 0;
    [bind_compute(s, enc, d) dispatchThreadgroups:MTLSizeMake(n[0], n[1], n[2]) threadsPerThreadgroup:s->group[d[GO_PIPE] - 1]];
    return 0;
}

int ms_dispatch_indirect(MsShim *s, uint32_t enc, MsDraw d, uint64_t off) {
    [bind_compute(s, enc, d) dispatchThreadgroupsWithIndirectBuffer:OBJ(id<MTLBuffer>, s, (uint32_t)d[GO_ARG] - 1) indirectBufferOffset:off
                                              threadsPerThreadgroup:s->group[d[GO_PIPE] - 1]];
    return 0;
}

static id<MTLRenderCommandEncoder> bind_render(MsShim *s, uint32_t enc, MsDraw d, MTLPrimitiveType *topology) {
    id<MTLRenderCommandEncoder> e = (__bridge id<MTLRenderCommandEncoder>)s->pass[enc];
    uint32_t pipe = (uint32_t)d[GO_PIPE] - 1;
    const MsRaster *r = &s->raster[pipe];
    *topology = r->topology;
    [e setRenderPipelineState:OBJ(id<MTLRenderPipelineState>, s, pipe)];
    [e setDepthStencilState:(__bridge id<MTLDepthStencilState>)s->depth[pipe]];
    [e setFrontFacingWinding:r->winding];
    [e setCullMode:r->cull];
    [e setDepthBias:r->bias slopeScale:r->slope clamp:r->clamp];
    [e setStencilReferenceValue:(uint32_t)d[GO_SREF]];
    [e setBlendColorRed:bits_f32((uint32_t)d[GO_BLEND]) green:bits_f32((uint32_t)(d[GO_BLEND] >> 32))
                   blue:bits_f32((uint32_t)d[GO_BLEND + 1]) alpha:bits_f32((uint32_t)(d[GO_BLEND + 1] >> 32))];
    [e setScissorRect:(MTLScissorRect){d[GO_SCISSOR] >> 32, d[GO_SCISSOR + 1] >> 32, (uint32_t)d[GO_SCISSOR], (uint32_t)d[GO_SCISSOR + 1]}];
    MTLViewport v = {0, 0, s->group[enc].width, s->group[enc].height, 0, 1};
    if (d[GO_VIEWPORT + 1])
        v = (MTLViewport){bits_f32((uint32_t)d[GO_VIEWPORT]), bits_f32((uint32_t)(d[GO_VIEWPORT] >> 32)), bits_f32((uint32_t)d[GO_VIEWPORT + 1]),
                          bits_f32((uint32_t)(d[GO_VIEWPORT + 1] >> 32)), bits_f32((uint32_t)d[GO_VIEWPORT + 2]), bits_f32((uint32_t)(d[GO_VIEWPORT + 2] >> 32))};
    [e setViewport:v];
    BIND(setVertexBuffer, setVertexTexture, setVertexSamplerState, setVertexBytes, d + GO_STAGE_A, d[GO_NA]);
    BIND(setFragmentBuffer, setFragmentTexture, setFragmentSamplerState, setFragmentBytes, d + GO_STAGE_B, d[GO_NB]);
    uint32_t last[8] = {0};
    for (uint32_t i = 0; i < 8; i++) {
        const uint64_t *b = d + GO_VB + i * 3;
        if (!b[0]) continue;
        [e setVertexBuffer:OBJ(id<MTLBuffer>, s, (uint32_t)b[0] - 1) offset:b[1] atIndex:MS_VERTEX_BASE + i];
        last[i] = (uint32_t)b[2];
    }
    [e setVertexBytes:last length:sizeof last atIndex:MS_LAST_INDEX];
    return e;
}

int ms_draw(MsShim *s, uint32_t enc, MsDraw d, uint32_t vcount, uint32_t icount, uint32_t vfirst, uint32_t ifirst) {
    MTLPrimitiveType t;
    if (!vcount || !icount || d[GO_SKIP]) return 0;
    [bind_render(s, enc, d, &t) drawPrimitives:t vertexStart:vfirst vertexCount:vcount instanceCount:icount baseInstance:ifirst];
    return 0;
}

int ms_draw_indexed(MsShim *s, uint32_t enc, MsDraw d, uint32_t count, uint32_t icount, int32_t base, uint32_t ifirst) {
    MTLPrimitiveType t;
    if (!count || !icount || d[GO_SKIP]) return 0;
    [bind_render(s, enc, d, &t) drawIndexedPrimitives:t indexCount:count indexType:d[GO_INDEX + 2] == 1 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32
                                         indexBuffer:OBJ(id<MTLBuffer>, s, (uint32_t)d[GO_INDEX] - 1) indexBufferOffset:d[GO_INDEX + 1]
                                       instanceCount:icount baseVertex:base baseInstance:ifirst];
    return 0;
}

int ms_draw_indirect(MsShim *s, uint32_t enc, MsDraw d, uint64_t off) {
    MTLPrimitiveType t;
    if (d[GO_SKIP]) return 0;
    [bind_render(s, enc, d, &t) drawPrimitives:t indirectBuffer:OBJ(id<MTLBuffer>, s, (uint32_t)d[GO_ARG] - 1) indirectBufferOffset:off];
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

int ms_copy_to_texture(MsShim *s, uint32_t enc, uint32_t buf, uint64_t off, uint32_t pitch, uint32_t tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    @autoreleasepool {
        id<MTLBlitCommandEncoder> e = [OBJ(id<MTLCommandBuffer>, s, enc) blitCommandEncoder];
        if (!e) return 1;
        [e copyFromBuffer:OBJ(id<MTLBuffer>, s, buf) sourceOffset:off sourceBytesPerRow:pitch sourceBytesPerImage:(NSUInteger)pitch * h sourceSize:MTLSizeMake(w, h, 1)
                toTexture:OBJ(id<MTLTexture>, s, tex) destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(x, y, 0)];
        [e endEncoding];
        return 0;
    }
}

int ms_copy_texture_texture(MsShim *s, uint32_t enc, uint32_t a, uint32_t ax, uint32_t ay, uint32_t b, uint32_t bx, uint32_t by, uint32_t w, uint32_t h) {
    @autoreleasepool {
        id<MTLBlitCommandEncoder> e = [OBJ(id<MTLCommandBuffer>, s, enc) blitCommandEncoder];
        if (!e) return 1;
        [e copyFromTexture:OBJ(id<MTLTexture>, s, a) sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(ax, ay, 0) sourceSize:MTLSizeMake(w, h, 1)
                 toTexture:OBJ(id<MTLTexture>, s, b) destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(bx, by, 0)];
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
    @autoreleasepool { flush(s); }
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
        if (!s->layer) {
            uint32_t k = s->frame++ % OFFSCREEN;
            id<MTLTexture> t = (__bridge id<MTLTexture>)s->offscreen[k];
            if (!t || t.width != s->surface_w || t.height != s->surface_h) {
                if (ms_texture(s, slot, s->surface_w, s->surface_h, 2, TU_COPY_SRC | TU_SAMPLED | TU_RENDER)) return 1;
                if (s->offscreen[k]) CFRelease(s->offscreen[k]);
                s->offscreen[k] = CFRetain(s->object[slot]);
                return 0;
            }
            return put(s, slot, t);
        }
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

int ms_offscreen_read(MsShim *s, void *bgra) {
    @autoreleasepool {
        id<MTLTexture> t = s->layer || !s->frame ? nil : (__bridge id<MTLTexture>)s->offscreen[(s->frame - 1) % OFFSCREEN];
        if (!t || ms_wait(s)) return 1;
        NSUInteger pitch = t.width * 4;
        id<MTLBuffer> b = [(__bridge id<MTLDevice>)s->device newBufferWithLength:pitch * t.height options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [(__bridge id<MTLCommandQueue>)s->queue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        if (!b || !e) return 1;
        [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(t.width, t.height, 1)
                  toBuffer:b destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:pitch * t.height];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return 1;
        memcpy(bgra, b.contents, pitch * t.height);
        return 0;
    }
}

/* ---- Window ---- */

/* AppKit through the runtime: the library that the app links needs no second copy of its UI code. */
#define SEND(ret, obj, sel, types, ...) ((ret(*) types)objc_msgSend)((obj), sel_registerName(sel), ##__VA_ARGS__)

int ms_window_open(MsShim *s, uint32_t w, uint32_t h, const char *title) {
    @autoreleasepool {
        if (s->window || !dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_LAZY)) return 1;
        id app = SEND(id, (id)NSClassFromString(@"NSApplication"), "sharedApplication", (id, SEL));
        if (!app) return 1;
        SEND(BOOL, app, "setActivationPolicy:", (id, SEL, NSInteger), 0);
        SEND(void, app, "finishLaunching", (id, SEL));
        id screen = SEND(id, (id)NSClassFromString(@"NSScreen"), "mainScreen", (id, SEL));
        if (!screen) return 1;
        double scale = SEND(double, screen, "backingScaleFactor", (id, SEL));
        CGRect r = CGRectMake(0, 0, w / scale, h / scale);
        id win = SEND(id, (id)NSClassFromString(@"NSWindow"), "alloc", (id, SEL));
        win = SEND(id, win, "initWithContentRect:styleMask:backing:defer:", (id, SEL, CGRect, NSUInteger, NSUInteger, BOOL), r, 1 | 2 | 4, 2, NO);
        if (!win) return 1;
        SEND(void, win, "setReleasedWhenClosed:", (id, SEL, BOOL), NO);
        SEND(void, win, "setTitle:", (id, SEL, id), @(title));
        id view = SEND(id, win, "contentView", (id, SEL));
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.contentsScale = scale;
        layer.frame = r;
        SEND(void, view, "setLayer:", (id, SEL, id), layer);
        SEND(void, view, "setWantsLayer:", (id, SEL, BOOL), YES);
        SEND(void, win, "center", (id, SEL));
        SEND(void, win, "makeKeyAndOrderFront:", (id, SEL, id), nil);
        SEND(void, app, "activateIgnoringOtherApps:", (id, SEL, BOOL), YES);
        ms_set_layer(s, (__bridge void *)layer);
        ms_surface_size(s, w, h);
        s->window = CFBridgingRetain(win);
        ms_window_pump(s);
        return 0;
    }
}

void ms_window_pump(MsShim *s) {
    if (!s->window) return;
    @autoreleasepool {
        id app = SEND(id, (id)NSClassFromString(@"NSApplication"), "sharedApplication", (id, SEL));
        for (int i = 0; i < 64; i++) {
            id ev = SEND(id, app, "nextEventMatchingMask:untilDate:inMode:dequeue:", (id, SEL, NSUInteger, id, id, BOOL), NSUIntegerMax, nil, NSDefaultRunLoopMode, YES);
            if (!ev) break;
            SEND(void, app, "sendEvent:", (id, SEL, id), ev);
        }
        [CATransaction flush];
    }
}

double ms_window_refresh(MsShim *s) {
    if (!s->window) return 0;
    id screen = SEND(id, (__bridge id)s->window, "screen", (id, SEL));
    return screen ? (double)SEND(NSInteger, screen, "maximumFramesPerSecond", (id, SEL)) : 0;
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
    out->steady_fps = n > 100 && last > p->hundredth ? (double)(n - 100) / (last - p->hundredth) : 0;
    out->direct_uploads = s->direct_uploads;
    out->staged_uploads = s->staged_uploads;
}
