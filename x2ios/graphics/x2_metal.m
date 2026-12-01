/* Metal resource/transfer/clear/presentation backend. CPU executable code is
 * linked into the app; this file does not generate or translate CPU code. */
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CommonCrypto/CommonDigest.h>
#include "x2_gpu.h"
void x2_com_contention(uint64_t *ns, uint64_t *waits);   /* x2_com.c */
#include <os/lock.h>
#include <mach/mach_time.h>
#include "x2/env.h"
#include "x2_bc.h"
#include "x2_depth24.h"
#include "x2_dxbc.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <math.h>
#include <float.h>

static id<MTLDevice> g_device;
static id<MTLCommandQueue> g_queue;
static CAMetalLayer *g_layer;
/* Pipeline and depth states are small; a bounded cache recompiled evicted
 * pipelines every frame once a scene used more than its limit. */
static NSMutableDictionary *g_pipelines;
static NSMutableDictionary *g_depth_states;
static id<MTLRenderPipelineState> g_present_pipeline;
static NSMutableArray *g_active_queries;
static NSMutableDictionary *g_null_textures;
static NSMutableDictionary *g_null_buffers;   /* one cleared texel per component type */
static NSMutableSet *g_null_traced;
static id<MTLBuffer> g_zero_constants;
static id<MTLSamplerState> g_default_sampler;
static id<MTLBuffer> g_visibility, g_query_marker;
/* Visibility counts: one 8-byte slot per draw while occlusion queries are active. */
enum { VISIBILITY_SLOTS=65536 };
static uint32_t g_visibility_next;
static BOOL g_render_counting;
static _Thread_local char g_error[512];
@interface X2MetalResource : NSObject {
    /* The last SRV view key and its texture (bind_stage): most resources are
     * sampled through one view, so the dictionary below is rarely needed. */
    @public uint64_t lastSrvKey[8];
    /* The last SRV of a plain color texture (no depth copy, no BC decode),
     * whose storage never changes: the view and shader dimension it was
     * validated for, and the view texture.  A repeat skips validation. */
    @public x2_gpu_texture_view fastView; uint32_t fastExpected; id<MTLTexture> fastTexture;
    /* The last texture-buffer view (buffer_texture_for_view) and its key;
     * cleared with bufferTextures when the buffer is renamed. */
    @public uint64_t bufTexKey; id<MTLTexture> bufTexture;
}
@property(nonatomic, strong) id<MTLTexture> lastSrvTexture;
@property(nonatomic, strong) id<MTLBuffer> buffer;
@property(nonatomic, strong) id<MTLTexture> texture;
/* A CPU-readable staging texture can share its texels with this buffer. */
@property(nonatomic, strong) id<MTLBuffer> readbackBuffer;
@property(nonatomic) NSUInteger readbackPitch;
@property(nonatomic) uint64_t readbackWriteFrame;
@property(nonatomic) x2_gpu_desc desc;
/* Guest transfers always use the original BC blocks. Decoded GPU textures
 * belong to the host and are cached by the typed interpretation of a view. */
@property(nonatomic) BOOL bcFallback;
@property(nonatomic, strong) NSMutableArray *bcBlocks;
@property(nonatomic, strong) NSMutableDictionary *bcTextures;
@property(nonatomic) uint64_t contentVersion;
@property(nonatomic, strong) NSMutableDictionary *depthViews;
/* Serial of the last buffer use or GPU write. Staging textures also record
 * their writer here. Replaced buffers wait in spares for their last use. */
@property(nonatomic) uint64_t useSerial, writeSerial;
@property(nonatomic, strong) NSMutableArray *spares;
@property(nonatomic, strong) NSMutableDictionary *srvViews;
/* Texture-buffer views of a structured/raw SRV, keyed by byte offset, pixel
 * format and component type. Views share the MTLBuffer storage, so they are
 * dropped whenever a map-discard renames the buffer. */
@property(nonatomic, strong) NSMutableDictionary *bufferTextures;
/* The version (X2MetalVersion) the buffer currently uses; nil until the first
 * rename.  spares holds the replaced versions. */
@property(nonatomic, strong) id version;
/* Render-target views in a format other than the texture's (typeless
 * textures), by pixel format: one Metal view per format for the resource's
 * lifetime, so consecutive draws see the same attachment and share a pass. */
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, id<MTLTexture>> *rtvViews;
@end
@implementation X2MetalResource
@end
/* One memory of a buffer (see buffer_version in x2_gpu.h).  A version is out
 * (handed to the guest, not yet used), current, or a spare; a spare is reused
 * once no hold remains and the GPU finished its last use. */
enum { X2_VERSION_OUT, X2_VERSION_CURRENT, X2_VERSION_SPARE };
@interface X2MetalVersion : NSObject
@property(nonatomic, strong) id<MTLBuffer> buffer;
@property(nonatomic, weak) X2MetalResource *owner;
@property(nonatomic) uint64_t serial;
@property(nonatomic) int holds, state;
@end
@implementation X2MetalVersion
@end
/* Shader binding metadata, parsed once when the shader loads. */
enum { X2_BIND_CBV=1, X2_BIND_SRV, X2_BIND_SAMPLER, X2_BIND_SRV_BUFFER, X2_BIND_UAV_TEXTURE, X2_BIND_UAV_BUFFER };
/* Which encoder entry points bind_stage uses. */
enum { X2_STAGE_FRAGMENT=0, X2_STAGE_VERTEX=1, X2_STAGE_COMPUTE=2 };
enum { X2_SAMPLED_FLOAT=1, X2_SAMPLED_INT, X2_SAMPLED_UINT };
/* atomic: buffer slot of the device buffer that aliases a buffer UAV for its
 * atomics (UINT32_MAX when the shader has none). */
typedef struct { uint8_t kind, depth, sampled; uint32_t slot, metal, dimension, size, atomic; } x2_binding;
static const char *const k_sampled_names[]={"","float","int","uint"};
@interface X2MetalShader : NSObject
@property(nonatomic, strong) id<MTLLibrary> library;
@property(nonatomic, strong) id<MTLFunction> function;
@property(nonatomic, strong) id<MTLFunction> depth24Function;
@property(nonatomic, strong) id<MTLFunction> dualSourceFunction;
@property(nonatomic, strong) id<MTLFunction> dualSourceDepth24Function;
@property(nonatomic, strong) NSDictionary *interface;
@property(nonatomic, strong) NSString *key;
@property(nonatomic) uint64_t serial;
@property(nonatomic, strong) NSData *bindings;
@property(nonatomic, strong) id<MTLComputePipelineState> computePipeline;   /* compute shaders */
@property(nonatomic) MTLSize threadgroup;                                   /* compute shaders */
@end
@implementation X2MetalShader
@end
@interface X2MetalLayout : NSObject
@property(nonatomic, strong) NSArray *elements;
@property(nonatomic) uint64_t serial;
@property(nonatomic) uint32_t slotMask;
@end
@implementation X2MetalLayout
@end
/* A clear waiting for the next render pass (X2_DEFER_CLEARS=1).  On a tile
 * GPU a clear pass stores the whole attachment and the following pass loads
 * it back; folding the clear into the next pass's load action removes both.
 * A pending clear is encoded as its own pass, exactly as before, before any
 * other encoder starts or the command buffer is committed, so every other
 * access keeps its order. */
@interface X2PendingClear : NSObject
@property(nonatomic, strong) id<MTLTexture> texture;
@property(nonatomic) NSUInteger level, slice;
@property(nonatomic) BOOL depth;             /* depth/stencil attachment instead of color */
@property(nonatomic) uint32_t flags;         /* depth: 1 = depth, 2 = stencil */
@property(nonatomic) MTLClearColor color;
@property(nonatomic) double depthValue;
@property(nonatomic) uint32_t stencil;
@end
@implementation X2PendingClear
@end
/* A cached pipeline with the vertex buffer slot mapping it was built for. */
@interface X2MetalPipeline : NSObject { @public int slots[32]; uint32_t classes[32]; }
@property(nonatomic, strong) id<MTLRenderPipelineState> state;
@end
@implementation X2MetalPipeline
@end
/* Unique per shader/layout object, so a freed object's address cannot alias
 * a new one inside a pipeline key. */
static uint64_t g_object_serial;
@interface X2MetalSampler : NSObject
@property(nonatomic, strong) id<MTLSamplerState> sampler;
@end
@implementation X2MetalSampler
@end
@interface X2MetalQuery : NSObject
@property(nonatomic) uint32_t type;
@property(nonatomic) uint64_t samples, stamp, beginStamp;
@property(nonatomic) BOOL active, ready, disjoint;
/* Results resolve asynchronously: occlusion counts sum per-draw visibility
 * slots once the command holding End completes; timestamp and event queries
 * use the completion of the command buffer committed at End. */
@property(nonatomic, strong) NSMutableData *slots;
@property(nonatomic) uint64_t endSerial;
@property(nonatomic, strong) id<MTLCommandBuffer> command;
@property(nonatomic) NSInteger sample;   /* TIMESTAMP: slot in g_ts_buffer, -1 when not sampled */
@end
@implementation X2MetalQuery
@end

static int failed(const char *message)
{ snprintf(g_error, sizeof g_error, "%s", message); return 0; }
static const char *last_error(void) { return g_error; }
/* Commands are encoded in order into one open command buffer, as D3D11's
 * immediate context executes them, and committed only at Present or when the
 * CPU needs a result. Consecutive draws to the same attachments share one
 * render encoder. D3D11 device methods may run on loader threads, so every
 * entry point that encodes holds the recursive backend lock. */
static pthread_mutex_t g_lock;
static void unlock_backend(int *unused) { (void)unused; pthread_mutex_unlock(&g_lock); }
/* Waits for the lock held by another thread, reported every 600 frames. */
static uint64_t g_backend_contended_ns, g_backend_contended_n;
static void lock_backend(void)
{
    if (!pthread_mutex_trylock(&g_lock)) return;
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_lock(&g_lock);
    g_backend_contended_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    g_backend_contended_n++;
}
#define BACKEND_LOCK lock_backend(); int backend_lock_ __attribute__((cleanup(unlock_backend)))=0; (void)backend_lock_
static id<MTLCommandBuffer> g_cmd, g_last_cmd;
static id<MTLRenderCommandEncoder> g_render;
static id<MTLTexture> g_render_colors[8], g_render_depth;
static NSUInteger g_render_place[18];   /* level, slice of 8 colors, then depth */
/* What draw() last set on g_render.  D3D11 draws restate everything, but most
 * of it repeats the previous draw; every Metal set call costs a driver entry
 * and resource-list work, so only changes are sent.  Raw pointers suffice:
 * command buffers retain what an encoder references, so an address cannot be
 * reused by another object while g_render lives.  Reset with each encoder. */
enum { RC_BUFFERS=31, RC_TEXTURES=128, RC_SAMPLERS=16 };
typedef struct {
    BOOL valid;                     /* fixed-function fields below are set */
    const void *pipeline, *depth_state;
    uint32_t stencil_ref, winding, cull, fill, clip;
    float blend[4], bias[3];
    MTLViewport viewport;
    MTLScissorRect scissor;
    const void *buffers[2][RC_BUFFERS]; NSUInteger offsets[2][RC_BUFFERS];
    const void *textures[2][RC_TEXTURES];
    const void *samplers[2][RC_SAMPLERS];
} x2_render_cache;
static x2_render_cache g_rc;
static uint64_t g_rc_sets, g_rc_skips;
static NSMutableArray *g_frames;
static uint64_t g_serial;
static _Atomic uint64_t g_completed;
static pthread_mutex_t g_completion_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_completion_changed = PTHREAD_COND_INITIALIZER;
static _Atomic unsigned g_completion_waiters;
static _Atomic uint64_t g_pending_buffers;
static _Atomic uint64_t g_gpu_execution_ns;
static uint64_t g_open_staging;
static x2_perf_gpu g_perf_gpu;
static BOOL g_readback_trace;
static uint64_t g_readback_frame;
static char g_async_error[512];
/* X2_GFX_TRACE: waits for the GPU, reported per 60 presents. */
static uint64_t g_submit_ns, g_submits, g_pipeline_builds;
/* Pipeline (PSO) compilation.  Render and compute pipelines are compiled from
 * the offline AIR when first needed; that last step to GPU code runs on the
 * draw thread.  A binary archive shipped as shaders/x2_pso.metallib (built
 * offline by metal-tt from harvested descriptors) supplies finished GPU code;
 * X2_PSO_HARVEST=1 records every pipeline created into an archive written to
 * Documents/x2_pso_harvest.metallib, the input for that offline step. */
static uint64_t g_pso_ns, g_pso_count, g_pso_harvested, g_pso_saved;
static id<MTLBinaryArchive> g_pso_archive, g_pso_harvest;
static void pso_init(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSError *error=nil;
        NSURL *shipped=[[NSBundle mainBundle] URLForResource:@"x2_pso" withExtension:@"metallib" subdirectory:@"shaders"];
        if (shipped) {
            MTLBinaryArchiveDescriptor *d=[MTLBinaryArchiveDescriptor new]; d.url=shipped;
            g_pso_archive=[g_device newBinaryArchiveWithDescriptor:d error:&error];
            fprintf(stderr,"x2 Metal: PSO archive %s%s\n",g_pso_archive?"loaded":"rejected: ",
                    g_pso_archive?"":error.localizedDescription.UTF8String);
        }
        const char *h=getenv("X2_PSO_HARVEST");
        if (h && h[0]=='1') {
            g_pso_harvest=[g_device newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&error];
            fprintf(stderr,"x2 Metal: PSO harvest %s\n",g_pso_harvest?"on":error.localizedDescription.UTF8String);
        }
    });
}
static void pso_save(void)
{
    if (!g_pso_harvest || g_pso_harvested==g_pso_saved) return;
    NSError *error=nil;
    NSString *docs=NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSURL *url=[NSURL fileURLWithPath:[docs stringByAppendingPathComponent:@"x2_pso_harvest.metallib"]];
    if ([g_pso_harvest serializeToURL:url error:&error]) g_pso_saved=g_pso_harvested;
    fprintf(stderr,"x2 Metal: PSO harvest saved %llu pipelines%s%s\n",(unsigned long long)g_pso_harvested,
            error?": ":"",error?error.localizedDescription.UTF8String:"");
}
/* X2_GFX_TRACE draw phases: checks, pipeline, view preparation, encoder, binding+draw. */
static uint64_t g_phase_ns[5], g_phase_mark, g_lock_wait_ns;
#define PHASE(i) do { uint64_t phase_now=now_ns(); g_phase_ns[i]+=phase_now-g_phase_mark; g_phase_mark=phase_now; } while (0)
static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static id<MTLCommandBuffer> command(void)
{
    if (!g_cmd) {
        g_cmd=[g_queue commandBuffer]; if (!g_cmd) return nil;
        ++g_serial;
    }
    return g_cmd;
}
/* Why render passes end: a count per source line that closed an open pass
 * (x4, plus a sub-reason at the draw site), printed every 600 frames.  On a
 * tile GPU every pass break stores and reloads its attachments. */
#define X2_BREAK_LINES 4096
static uint32_t g_break_count[X2_BREAK_LINES*4];
static unsigned g_break_sub;
#define end_render() end_render_at(__LINE__)
/* Attachment traffic (bytes, summed over passes and printed every 600
 * frames): what Load/Store actions move between memory and tile memory, and
 * the part of it spent on attachments no draw in the pass touched (depth or
 * stencil with both tests off, colors no draw wrote). */
static uint64_t g_att_load, g_att_store, g_att_idle_depth, g_att_idle_color, g_att_idle_depth_n, g_att_idle_color_n;
static uint64_t g_pass_depth_bytes, g_pass_color_bytes[8];
static BOOL g_pass_depth_used; static unsigned g_pass_colors_written;
static unsigned format_bytes(MTLPixelFormat f)
{
    switch (f) {
    case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint: case MTLPixelFormatA8Unorm: return 1;
    case MTLPixelFormatR16Float: case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Uint: case MTLPixelFormatRG8Unorm: case MTLPixelFormatDepth16Unorm: return 2;
    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRG32Float: case MTLPixelFormatRG32Uint: return 8;
    case MTLPixelFormatRGBA32Float: case MTLPixelFormatRGBA32Uint: return 16;
    case MTLPixelFormatDepth32Float_Stencil8: return 5;
    default: return 4;
    }
}
static void end_pass_traffic(void)
{
    if (g_pass_depth_bytes && !g_pass_depth_used) { g_att_idle_depth+=g_pass_depth_bytes; g_att_idle_depth_n++; }
    BOOL idle=NO;
    for (unsigned i=0;i<8;i++) if (g_pass_color_bytes[i] && !(g_pass_colors_written>>i&1)) { g_att_idle_color+=g_pass_color_bytes[i]; idle=YES; }
    g_att_idle_color_n+=idle;
    g_pass_depth_bytes=0; memset(g_pass_color_bytes,0,sizeof g_pass_color_bytes); g_pass_depth_used=NO; g_pass_colors_written=0;
}
static void end_render_at(unsigned line)
{
    if (!g_render) return;
    end_pass_traffic();
    if (line<X2_BREAK_LINES) g_break_count[line*4+(g_break_sub&3)]++;
    g_break_sub=0;
    [g_render endEncoding]; g_render=nil; g_render_depth=nil; g_render_counting=NO; g_rc.valid=NO;
    for (unsigned i=0;i<8;i++) g_render_colors[i]=nil;
}
static NSMutableArray<X2PendingClear *> *g_pending_clears;
static uint64_t g_render_passes, g_clear_passes, g_clears_merged;
/* Draws encoded since the last commit.  X2_COMMIT_DRAWS=<n> commits the open
 * command buffer at the first pass boundary after n draws, so the GPU starts
 * on the frame while the CPU still encodes the rest (otherwise most of a
 * frame waits for the commit at Present).  0 or unset: off. */
static uint64_t g_draws_since_commit;
static uint64_t commit_draws(void)
{
    static long long n=-1;
    if (n<0) { const char *e=getenv("X2_COMMIT_DRAWS"); n=e?strtoll(e,NULL,10):0; if (n<0) n=0; }
    return (uint64_t)n;
}
static BOOL defer_clears(void)
{
    static int on=-1;
    if (on<0) { const char *e=getenv("X2_DEFER_CLEARS"); on=e && e[0]=='1'; }
    return on;
}
static void clear_attachment(MTLRenderPassDescriptor *pass, X2PendingClear *c)
{
    if (!c.depth) {
        MTLRenderPassColorAttachmentDescriptor *a=pass.colorAttachments[0];
        a.texture=c.texture; a.level=c.level; a.slice=c.slice;
        a.loadAction=MTLLoadActionClear; a.storeAction=MTLStoreActionStore; a.clearColor=c.color;
        return;
    }
    pass.depthAttachment.texture=c.texture; pass.depthAttachment.level=c.level; pass.depthAttachment.slice=c.slice;
    pass.depthAttachment.loadAction=(c.flags&1)?MTLLoadActionClear:MTLLoadActionLoad;
    pass.depthAttachment.storeAction=MTLStoreActionStore; pass.depthAttachment.clearDepth=c.depthValue;
    if (c.texture.pixelFormat==MTLPixelFormatDepth32Float_Stencil8) {
        pass.stencilAttachment.texture=c.texture; pass.stencilAttachment.level=c.level; pass.stencilAttachment.slice=c.slice;
        pass.stencilAttachment.loadAction=(c.flags&2)?MTLLoadActionClear:MTLLoadActionLoad;
        pass.stencilAttachment.storeAction=MTLStoreActionStore; pass.stencilAttachment.clearStencil=c.stencil;
    }
}
static id<MTLCommandBuffer> command(void);
/* ---- GPU time per pass (X2_GPU_PASS_PROFILE=1) ----
 * Every 240 frames one whole frame is sampled: each render and compute pass
 * gets GPU timestamps at its start and end (stage-boundary counters).  Passes
 * are grouped by what they draw into (size, formats) and the first shader,
 * averaged over the sampled frames, and the most expensive groups are printed
 * every 5 samples.  Xcode's frame capture needs a Mac; this needs nothing. */
static BOOL pending(uint64_t serial);
enum { PP_MAX=1024 };
typedef struct { uint64_t sig; uint32_t draws; char label[136]; } pp_pass;
typedef struct { uint64_t sig; double ticks; uint64_t passes, draws; char label[136]; } pp_group;
static id<MTLCounterSampleBuffer> g_pp_buffer;
static pp_pass g_pp[PP_MAX];
static uint32_t g_pp_n, g_pp_cur=UINT32_MAX;
static BOOL g_pp_capturing, g_pp_pending;
static uint64_t g_pp_pending_serial, g_pp_frames, g_pp_presents;
static pp_group g_pp_groups[512];
static uint32_t g_pp_ngroups;
static MTLTimestamp g_pp_cpu0, g_pp_gpu0;
static double g_pp_span_ticks, g_pp_idle_ticks;
static void pp_init(void)
{
    const char *e=getenv("X2_GPU_PASS_PROFILE");
    if (!e || e[0]!='1') return;
    if (![g_device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
        fprintf(stderr,"x2 Metal: pass profile unavailable (no stage-boundary counter sampling)\n"); return;
    }
    id<MTLCounterSet> set=nil;
    for (id<MTLCounterSet> cs in g_device.counterSets) if ([cs.name isEqualToString:MTLCommonCounterSetTimestamp]) set=cs;
    if (!set) { fprintf(stderr,"x2 Metal: pass profile unavailable (no timestamp counter set)\n"); return; }
    MTLCounterSampleBufferDescriptor *d=[MTLCounterSampleBufferDescriptor new];
    d.counterSet=set; d.storageMode=MTLStorageModeShared; d.sampleCount=2*PP_MAX;
    NSError *err=nil;
    g_pp_buffer=[g_device newCounterSampleBufferWithDescriptor:d error:&err];
    if (!g_pp_buffer) { fprintf(stderr,"x2 Metal: pass profile: %s\n",err.localizedDescription.UTF8String); return; }
    [g_device sampleTimestamps:&g_pp_cpu0 gpuTimestamp:&g_pp_gpu0];
    fprintf(stderr,"x2 Metal: pass profile on (one frame in 240)\n");
}
/* A new pass in the sampled frame: returns its sample index pair base, or -1. */
static long pp_begin(const char *label, uint64_t sig)
{
    if (!g_pp_capturing || g_pp_n>=PP_MAX) { g_pp_cur=UINT32_MAX; return -1; }
    pp_pass *p=&g_pp[g_pp_n];
    p->sig=sig; p->draws=0;
    snprintf(p->label,sizeof p->label,"%s",label);
    g_pp_cur=g_pp_n;
    return 2*(long)g_pp_n++;
}
static void pp_render(MTLRenderPassDescriptor *pass, const char *label, uint64_t sig)
{
    long k=pp_begin(label,sig);
    if (k<0) return;
    MTLRenderPassSampleBufferAttachmentDescriptor *a=pass.sampleBufferAttachments[0];
    a.sampleBuffer=g_pp_buffer;
    a.startOfVertexSampleIndex=(NSUInteger)k; a.endOfVertexSampleIndex=MTLCounterDontSample;
    a.startOfFragmentSampleIndex=MTLCounterDontSample; a.endOfFragmentSampleIndex=(NSUInteger)k+1;
}
static id<MTLComputeCommandEncoder> pp_compute(id<MTLCommandBuffer> cmd, const char *label, uint64_t sig)
{
    long k=pp_begin(label,sig);
    if (k<0) return [cmd computeCommandEncoder];
    MTLComputePassDescriptor *d=[MTLComputePassDescriptor computePassDescriptor];
    MTLComputePassSampleBufferAttachmentDescriptor *a=d.sampleBufferAttachments[0];
    a.sampleBuffer=g_pp_buffer; a.startOfEncoderSampleIndex=(NSUInteger)k; a.endOfEncoderSampleIndex=(NSUInteger)k+1;
    return [cmd computeCommandEncoderWithDescriptor:d];
}
static int pp_by_ticks(const void *a, const void *b)
{
    const pp_group *x=a, *y=b;
    return x->ticks<y->ticks ? 1 : x->ticks>y->ticks ? -1 : 0;
}
/* Called by present: resolve a finished sample, start the next one. */
static void pp_frame(void)
{
    if (!g_pp_buffer) return;
    if (g_pp_capturing) {               /* the sampled frame ends at this present */
        g_pp_capturing=NO; g_pp_pending=YES; g_pp_pending_serial=g_serial;
        return;
    }
    if (g_pp_pending && !pending(g_pp_pending_serial)) {
        g_pp_pending=NO;
        NSData *data=g_pp_n?[g_pp_buffer resolveCounterRange:NSMakeRange(0,2*g_pp_n)]:nil;
        const MTLCounterResultTimestamp *ts=data.bytes;
        /* Per pass, in encoding (= completion) order: busy = end - max(start,
         * previous end); a start after the previous end is an idle bubble
         * (the GPU waited for the CPU to commit).  A tile GPU overlaps
         * passes, so start-to-end alone is mostly waiting.  Start samples
         * not written in this frame keep stale values from an earlier one
         * and are recognized by lying far before the frame. */
        uint64_t lo=UINT64_MAX;
        for (uint32_t k=0;ts && k<g_pp_n && 2*k+1<data.length/sizeof *ts;k++) {
            uint64_t b=ts[2*k+1].timestamp;
            if (b!=MTLCounterErrorValue && b && b<lo) lo=b;
        }
        uint64_t first=0, last=0, prev=0;
        for (uint32_t k=0;ts && lo!=UINT64_MAX && k<g_pp_n && 2*k+1<data.length/sizeof *ts;k++) {
            uint64_t a=ts[2*k].timestamp, b=ts[2*k+1].timestamp;
            if (b==MTLCounterErrorValue || b==0) continue;
            BOOL fresh=a!=MTLCounterErrorValue && a && a<=b && a+200000000ull>=lo;
            uint64_t from=prev;
            if (fresh && (!prev || a>prev)) {
                if (prev) g_pp_idle_ticks+=(double)(a-prev);
                from=a;
            }
            if (!from || b<from) { if (b>prev) prev=b; if (!first) first=b; continue; }
            uint64_t dt=b-from;
            if (!first) first=from;
            prev=b; last=b;
            uint32_t g=0;
            while (g<g_pp_ngroups && g_pp_groups[g].sig!=g_pp[k].sig) g++;
            if (g==g_pp_ngroups) {
                if (g_pp_ngroups==512) continue;
                memset(&g_pp_groups[g],0,sizeof g_pp_groups[g]);
                g_pp_groups[g].sig=g_pp[k].sig;
                memcpy(g_pp_groups[g].label,g_pp[k].label,sizeof g_pp_groups[g].label);
                g_pp_ngroups++;
            }
            g_pp_groups[g].ticks+=(double)dt; g_pp_groups[g].passes++; g_pp_groups[g].draws+=g_pp[k].draws;
        }
        if (last>first) g_pp_span_ticks+=(double)(last-first);
        g_pp_frames++;
        if (g_pp_frames%5==0) {
            /* GPU ticks to ns against the CPU timestamp (nanoseconds). */
            MTLTimestamp cpu1, gpu1; [g_device sampleTimestamps:&cpu1 gpuTimestamp:&gpu1];
            double ns_per_tick=gpu1>g_pp_gpu0 ? (double)(cpu1-g_pp_cpu0)/(double)(gpu1-g_pp_gpu0) : 1.0;
            double total=0;
            for (uint32_t g=0;g<g_pp_ngroups;g++) total+=g_pp_groups[g].ticks;
            qsort(g_pp_groups,g_pp_ngroups,sizeof *g_pp_groups,pp_by_ticks);
            fprintf(stderr,"x2 Metal: pass profile over %llu frames: busy %.2f ms/frame, idle bubbles %.2f ms, first-to-last %.2f ms (%.3f ns/tick)\n",
                    (unsigned long long)g_pp_frames,total*ns_per_tick/1e6/g_pp_frames,g_pp_idle_ticks*ns_per_tick/1e6/g_pp_frames,
                    g_pp_span_ticks*ns_per_tick/1e6/g_pp_frames,ns_per_tick);
            for (uint32_t g=0;g<g_pp_ngroups && g<25;g++)
                fprintf(stderr,"  %6.2f ms %5.1f%%  passes %.1f draws %.1f  %s\n",
                        g_pp_groups[g].ticks*ns_per_tick/1e6/g_pp_frames,100.0*g_pp_groups[g].ticks/(total>0?total:1),
                        (double)g_pp_groups[g].passes/g_pp_frames,(double)g_pp_groups[g].draws/g_pp_frames,g_pp_groups[g].label);
            g_pp_ngroups=0; g_pp_frames=0; g_pp_span_ticks=0; g_pp_idle_ticks=0;
        }
    }
    if (!g_pp_pending && ++g_pp_presents%240==0) { g_pp_capturing=YES; g_pp_n=0; }
}

/* Encode one clear as its own pass (the behaviour without deferral). */
static int encode_clear(X2PendingClear *c)
{
    MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
    clear_attachment(pass,c);
    if (g_pp_capturing) {
        char label[136];
        snprintf(label,sizeof label,"clear %lux%lu fmt %lu",(unsigned long)c.texture.width,(unsigned long)c.texture.height,
                 (unsigned long)c.texture.pixelFormat);
        pp_render(pass,label,0xC1EA000000000000ull^((uint64_t)c.texture.width<<32)^((uint64_t)c.texture.height<<16)^c.texture.pixelFormat);
    }
    end_render();
    id<MTLRenderCommandEncoder> encoder=[command() renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return failed("could not allocate Metal clear encoder");
    [encoder endEncoding];
    g_clear_passes++;
    return 1;
}
/* Before any encoder other than a render pass that takes them over. */
static int flush_clears(void)
{
    if (!g_pending_clears.count) return 1;
    NSArray<X2PendingClear *> *all=g_pending_clears;
    g_pending_clears=nil;
    int ok=1;
    for (X2PendingClear *c in all) ok&=encode_clear(c);
    return ok;
}
static int clear_now_or_later(X2PendingClear *c)
{
    end_render();
    if (!defer_clears()) return encode_clear(c);
    if (!g_pending_clears) g_pending_clears=[NSMutableArray array];
    for (NSUInteger i=0;i<g_pending_clears.count;i++) {
        X2PendingClear *old=g_pending_clears[i];
        if (old.texture!=c.texture || old.level!=c.level || old.slice!=c.slice || old.depth!=c.depth) continue;
        if (c.depth) {   /* keep the aspect the new clear does not cover */
            if (!(c.flags&1) && (old.flags&1)) { c.flags|=1; c.depthValue=old.depthValue; }
            if (!(c.flags&2) && (old.flags&2)) { c.flags|=2; c.stencil=old.stencil; }
        }
        [g_pending_clears removeObjectAtIndex:i];
        break;
    }
    [g_pending_clears addObject:c];
    return 1;
}
/* A render pass about to start on these attachments takes over their pending clears. */
static void take_clears(MTLRenderPassDescriptor *pass, uint32_t ncolor)
{
    if (!g_pending_clears.count) return;
    NSMutableArray<X2PendingClear *> *rest=[NSMutableArray array];
    for (X2PendingClear *c in g_pending_clears) {
        BOOL taken=NO;
        if (!c.depth) {
            for (uint32_t i=0;i<ncolor && !taken;i++) {
                MTLRenderPassColorAttachmentDescriptor *a=pass.colorAttachments[i];
                if (a.texture==c.texture && a.level==c.level && a.slice==c.slice) {
                    a.loadAction=MTLLoadActionClear; a.clearColor=c.color; taken=YES;
                }
            }
        } else if (pass.depthAttachment.texture==c.texture && pass.depthAttachment.level==c.level &&
                   pass.depthAttachment.slice==c.slice) {
            if (c.flags&1) { pass.depthAttachment.loadAction=MTLLoadActionClear; pass.depthAttachment.clearDepth=c.depthValue; }
            if ((c.flags&2) && pass.stencilAttachment.texture==c.texture) {
                pass.stencilAttachment.loadAction=MTLLoadActionClear; pass.stencilAttachment.clearStencil=c.stencil;
            }
            if (!(c.flags&2) || pass.stencilAttachment.texture==c.texture) taken=YES;
        }
        if (taken) g_clears_merged++; else [rest addObject:c];
    }
    g_pending_clears=rest;
}
static int command_error(void)
{
    @synchronized (g_queue) {
        if (!g_async_error[0]) return 1;
        failed(g_async_error); g_async_error[0]=0; return 0;
    }
}
static int flush(BOOL wait, enum x2_gpu_sync reason)
{
    BOOL measure = x2_perf_get_mode() == X2_PERF_FULL;
    flush_clears();
    end_render();
    if (g_cmd) {
        uint64_t serial = g_serial;
        uint64_t staging = g_open_staging;
        g_open_staging = 0;
        if (staging) x2_perf_adjust_memory(X2_PERF_COMMITTED_STAGING, (int64_t)staging);
        atomic_fetch_add_explicit(&g_pending_buffers, 1, memory_order_relaxed);
        [g_cmd addCompletedHandler:^(id<MTLCommandBuffer> done) {
            if (done.status==MTLCommandBufferStatusError) @synchronized (g_queue) {
                if (!g_async_error[0]) snprintf(g_async_error,sizeof g_async_error,"%s",done.error.localizedDescription.UTF8String ?: "Metal command failed");
            }
            if (measure && x2_perf_get_mode() == X2_PERF_FULL) {
                CFTimeInterval start = done.GPUStartTime, end = done.GPUEndTime;
                if (start > 0 && end >= start)
                    atomic_fetch_add_explicit(&g_gpu_execution_ns, (uint64_t)((end - start) * 1e9), memory_order_relaxed);
            }
            if (staging) x2_perf_adjust_memory(X2_PERF_COMMITTED_STAGING, -(int64_t)staging);
            atomic_fetch_sub_explicit(&g_pending_buffers, 1, memory_order_relaxed);
            uint64_t seen=atomic_load(&g_completed);
            while (seen<serial && !atomic_compare_exchange_weak(&g_completed,&seen,serial)) {}
            if (atomic_load(&g_completion_waiters)) {
                pthread_mutex_lock(&g_completion_lock);
                pthread_cond_broadcast(&g_completion_changed);
                pthread_mutex_unlock(&g_completion_lock);
            }
        }];
        [g_cmd commit];
        g_last_cmd=g_cmd; g_cmd=nil; g_submits++; g_draws_since_commit=0;
        if (measure) g_perf_gpu.submits[reason]++;
    }
    if (wait && g_last_cmd) {
        uint64_t start=now_ns(); [g_last_cmd waitUntilCompleted];
        uint64_t elapsed=now_ns()-start;
        g_submit_ns+=elapsed;
        if (measure) g_perf_gpu.wait_ns[reason]+=elapsed;
    }
    return command_error();
}
static void take_perf(x2_perf_gpu *stats)
{
    BACKEND_LOCK;
    *stats = g_perf_gpu;
    memset(&g_perf_gpu, 0, sizeof g_perf_gpu);
    stats->allocated_bytes = g_device.currentAllocatedSize;
    stats->staging_bytes = g_open_staging + x2_perf_memory_bytes(X2_PERF_COMMITTED_STAGING);
    stats->pending_buffers = atomic_load_explicit(&g_pending_buffers, memory_order_relaxed);
    stats->execution_ns = atomic_exchange_explicit(&g_gpu_execution_ns, 0, memory_order_relaxed);
}
static BOOL pending(uint64_t serial) { return serial>atomic_load(&g_completed); }
static int wait_for_readback_writer(uint64_t serial)
{
    if (!pending(serial)) return command_error();
    /* A committed writer can complete independently of newer work in the
     * open buffer. Commit only when the writer itself is still open. */
    if (g_cmd && serial==g_serial && !flush(NO, X2_SYNC_READBACK)) return 0;
    uint64_t start=now_ns();
    pthread_mutex_lock(&g_completion_lock);
    atomic_fetch_add(&g_completion_waiters,1);
    while (pending(serial)) pthread_cond_wait(&g_completion_changed,&g_completion_lock);
    atomic_fetch_sub(&g_completion_waiters,1);
    pthread_mutex_unlock(&g_completion_lock);
    uint64_t elapsed=now_ns()-start;
    g_submit_ns+=elapsed;
    if (x2_perf_get_mode() == X2_PERF_FULL) g_perf_gpu.wait_ns[X2_SYNC_READBACK]+=elapsed;
    return command_error();
}

#define blit_encoder() blit_encoder_at(__LINE__)
static id<MTLBlitCommandEncoder> blit_encoder_at(unsigned line)
{
    flush_clears(); end_render_at(line); id<MTLBlitCommandEncoder> blit=[command() blitCommandEncoder];
    if (!blit) failed("could not allocate Metal blit encoder");
    return blit;
}
/* D3D11 TIMESTAMP queries sampled on the GPU timeline.  A timestamp is "the
 * GPU reached this point of the stream".  Taking it from the completion of a
 * command buffer committed at End (the fallback) also counts the time the
 * render thread spends translating the following command lists into Metal --
 * work the PC does while recording deferred contexts, outside the GPU
 * timeline -- and costs a commit per query (Sekiro: 2 timestamps a frame read
 * as a 33-39 ms span against about 20 ms of GPU work; its periodic draw
 * distance changes turned out to follow frame rate, not this span, and frame
 * time did not change measurably).  Here End adds a tiny blit pass whose end is sampled
 * (stage-boundary counters), with no commit; ticks convert to ns against
 * sampleTimestamps.  The blit depends on nothing, so a tile GPU may finish it
 * while the previous pass still runs: a stamp can be early by up to that
 * pass's tail. */
enum { TS_SLOTS=4096 };
static id<MTLCounterSampleBuffer> g_ts_buffer;
static BOOL g_ts_tried;
static uint32_t g_ts_next;
static MTLTimestamp g_ts_cpu0, g_ts_gpu0, g_ts_cal_cpu;
static double g_ts_ratio=1.0;
static BOOL ts_init(void)
{
    if (g_ts_tried) return g_ts_buffer!=nil;
    g_ts_tried=YES;
    const char *e=getenv("X2_TIMESTAMP_COMMIT");
    if (e && e[0]=='1') return NO;                       /* diagnostic: old completion-time stamps */
    if (![g_device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
        fprintf(stderr,"x2 Metal: timestamp queries use command completion (no stage-boundary sampling)\n"); return NO;
    }
    id<MTLCounterSet> set=nil;
    for (id<MTLCounterSet> cs in g_device.counterSets) if ([cs.name isEqualToString:MTLCommonCounterSetTimestamp]) set=cs;
    if (!set) { fprintf(stderr,"x2 Metal: timestamp queries use command completion (no timestamp counter set)\n"); return NO; }
    MTLCounterSampleBufferDescriptor *d=[MTLCounterSampleBufferDescriptor new];
    d.counterSet=set; d.storageMode=MTLStorageModeShared; d.sampleCount=TS_SLOTS;
    NSError *err=nil;
    g_ts_buffer=[g_device newCounterSampleBufferWithDescriptor:d error:&err];
    if (!g_ts_buffer) { fprintf(stderr,"x2 Metal: timestamp sample buffer: %s\n",err.localizedDescription.UTF8String); return NO; }
    [g_device sampleTimestamps:&g_ts_cpu0 gpuTimestamp:&g_ts_gpu0];
    g_ts_cal_cpu=g_ts_cpu0;
    return YES;
}
static uint64_t ts_ns(uint64_t tick)
{
    MTLTimestamp cpu=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (cpu-g_ts_cal_cpu>1000000000ull) {            /* refine the tick rate about once a second */
        MTLTimestamp c1, g1; [g_device sampleTimestamps:&c1 gpuTimestamp:&g1];
        if (g1>g_ts_gpu0 && c1>g_ts_cpu0) g_ts_ratio=(double)(c1-g_ts_cpu0)/(double)(g1-g_ts_gpu0);
        g_ts_cal_cpu=cpu;
    }
    double d=((double)tick-(double)g_ts_gpu0)*g_ts_ratio;
    return (uint64_t)((double)g_ts_cpu0+d);
}
static int ts_mark(X2MetalQuery *q)
{
    NSUInteger k=g_ts_next++%TS_SLOTS;
    flush_clears(); end_render_at(__LINE__);
    MTLBlitPassDescriptor *d=[MTLBlitPassDescriptor blitPassDescriptor];
    MTLBlitPassSampleBufferAttachmentDescriptor *a=d.sampleBufferAttachments[0];
    a.sampleBuffer=g_ts_buffer; a.startOfEncoderSampleIndex=MTLCounterDontSample; a.endOfEncoderSampleIndex=k;
    id<MTLBlitCommandEncoder> e=[command() blitCommandEncoderWithDescriptor:d];
    if (!e) return failed("could not allocate Metal blit encoder for a timestamp");
    [e fillBuffer:g_query_marker range:NSMakeRange(0,4) value:0]; [e endEncoding];
    q.sample=(NSInteger)k; q.endSerial=g_serial; q.command=g_cmd;
    return 1;
}
static void *create_query(uint32_t type)
{
    @autoreleasepool {
        if (type!=0 && type!=1 && type!=2 && type!=3 && type!=5) { failed("unsupported GPU query type"); return NULL; }
        if (!g_query_marker) g_query_marker=[g_device newBufferWithLength:4 options:MTLResourceStorageModeShared];
        if (!g_query_marker) { failed("query marker buffer allocation failed"); return NULL; }
        if (type==1 || type==5) {
            if (![g_device supportsFamily:MTLGPUFamilyApple3] && ![g_device supportsFamily:MTLGPUFamilyMac1]) {
                failed("GPU does not support counting visibility queries"); return NULL;
            }
        }
        if (!g_active_queries) g_active_queries=[NSMutableArray array];
        X2MetalQuery *q=[X2MetalQuery new]; q.type=type; q.sample=-1;
        return (void *)CFBridgingRetain(q);
    }
}
static void destroy_query(void *handle)
{
    if (!handle) return;
    X2MetalQuery *q=CFBridgingRelease(handle); [g_active_queries removeObjectIdenticalTo:q];
}
static int begin_query(void *handle)
{
    BACKEND_LOCK;
    @autoreleasepool {
        X2MetalQuery *q=(__bridge X2MetalQuery *)handle;
        if (!q || q.active || (q.type!=1 && q.type!=3 && q.type!=5)) return failed("query Begin requires an inactive range query");
        q.active=YES; q.ready=NO; q.samples=0; q.disjoint=NO; q.slots=[NSMutableData data]; q.command=nil;
        if (q.type==1 || q.type==5) [g_active_queries addObject:q];
        return 1;
    }
}
static int end_query(void *handle)
{
    BACKEND_LOCK;
    @autoreleasepool {
        X2MetalQuery *q=(__bridge X2MetalQuery *)handle;
        if (!q || ((q.type==1 || q.type==3 || q.type==5) && !q.active)) return failed("query End requires Begin for this query type");
        if (q.type==1 || q.type==5) {
            [g_active_queries removeObjectIdenticalTo:q];
            /* The newest command buffer, open or already committed: the
             * query's draws are in it or in an earlier one.  (0 when no
             * buffer was open made a query whose draws were committed but
             * not yet executed read as complete, with every slot still 0:
             * the game culled objects it thought hidden -- distant geometry
             * flickered.) */
            q.endSerial=g_serial;
        } else if (q.type==2 && ts_init()) {
            if (!ts_mark(q)) return 0;
        } else if (q.type==3 && ts_init()) {
            /* DISJOINT carries no GPU value (frequency 1e9, never disjoint):
             * it only has to read as pending until the GPU passes End. */
            q.endSerial=g_serial; q.command=nil; q.sample=-1;
        } else {
            /* Commit without waiting, so the command buffer's completion
             * marks this point of the stream. Metal timestamps are
             * monotonic, so a disjoint interval never occurs. */
            id<MTLBlitCommandEncoder> encoder=blit_encoder(); if (!encoder) return 0;
            [encoder fillBuffer:g_query_marker range:NSMakeRange(0,4) value:0]; [encoder endEncoding];
            q.command=g_cmd; q.sample=-1;
            if (!flush(NO, X2_SYNC_QUERY_END)) return 0;
        }
        q.active=NO; q.ready=YES; return 1;
    }
}
/* Returns 1 with data written, 2 while the GPU has not reached End (D3D11
 * S_FALSE), 0 on error. A null data pointer only polls. As GetData without
 * DONOTFLUSH does, a result still in the open command buffer is committed. */
/* Occlusion results read since the last report: how many were zero, and how
 * many small (1..16 samples; engines commonly treat "a few samples" as
 * occluded).  X2_OCCLUSION_ALL_VISIBLE=1 (diagnostic) reports every occlusion
 * query as fully visible -- a count of at least 1<<20, since a game may compare
 * the count against a threshold rather than against zero: geometry that
 * appears only with it set is culled by our results. */
static uint64_t g_occ_reads, g_occ_zero, g_occ_small, g_occ_nodraw;   /* nodraw: no draw recorded between Begin and End */
/* Visibility slots of the draws X2_OCC_TRACE printed; their queries' results are printed when read. */
static uint32_t g_occ_trace_slots[64]; static unsigned g_occ_trace_nslots;
/* Per visibility slot: samples x2_occlusion_count counted for that draw, and
 * whether the draw was counted that way (then Metal's value is not used). */
static id<MTLBuffer> g_occ_counts;
static uint8_t g_occ_ours[65536];
static int read_query(void *handle,void *data,uint32_t size)
{
    BACKEND_LOCK;
    X2MetalQuery *q=(__bridge X2MetalQuery *)handle;
    uint32_t expected=q.type==3?16:(q.type==0 || q.type==5)?4:8;
    if (!q || !q.ready || (data && size!=expected)) return failed("query data is not ready or has the wrong size");
    if (q.type==1 || q.type==5) {
        if (g_cmd && q.endSerial==g_serial && !flush(NO, X2_SYNC_QUERY_READ)) return 0;
        if (pending(q.endSerial)) return 2;
        uint64_t samples=0; const uint32_t *slot=q.slots.bytes;
        for (NSUInteger i=0;i<q.slots.length/4;i++) {
            uint64_t v; memcpy(&v,(const uint8_t *)g_visibility.contents+slot[i]*8,8);
            samples+=g_occ_ours[slot[i]]?((const uint32_t *)g_occ_counts.contents)[slot[i]]:v;
        }
        X2_ENV_ONCE(all_visible, "X2_OCCLUSION_ALL_VISIBLE");
        if (all_visible && samples<(1u<<20)) samples=1u<<20;
        q.samples=samples;
        if (data && g_occ_trace_nslots) {
            for (NSUInteger i=0;i<q.slots.length/4;i++) for (unsigned k=0;k<g_occ_trace_nslots;k++)
                if (slot[i]==g_occ_trace_slots[k]) {
                    fprintf(stderr,"x2 Metal: traced query #%u slot %u draws %lu samples %llu\n",k,slot[i],(unsigned long)(q.slots.length/4),(unsigned long long)samples);
                    g_occ_trace_slots[k]=UINT32_MAX;
                }
        }
        if (data) {
            g_occ_reads++;
            if (!q.slots.length) g_occ_nodraw++;
            else if (!samples) g_occ_zero++;
            else if (samples<=16) g_occ_small++;
        }
    } else if ((q.type==2 && q.sample>=0) || (q.type==3 && !q.command)) {
        if (g_cmd && q.endSerial==g_serial && !flush(NO, X2_SYNC_QUERY_READ)) return 0;
        if (pending(q.endSerial)) return 2;
        if (q.type==2) {
            NSData *r=[g_ts_buffer resolveCounterRange:NSMakeRange((NSUInteger)q.sample,1)];
            uint64_t t=r.length>=sizeof(MTLCounterResultTimestamp)?((const MTLCounterResultTimestamp *)r.bytes)->timestamp:MTLCounterErrorValue;
            if (t!=MTLCounterErrorValue && t) q.stamp=ts_ns(t);
            else {
                double time=q.command.GPUEndTime;
                if (!isfinite(time) || time<=0 || time>=18446744073.0) return failed("GPU timestamp sample and completion time are unavailable");
                q.stamp=(uint64_t)(time*1000000000.0+0.5);
            }
        }
    } else if (q.command) {
        if (q.command.status<MTLCommandBufferStatusCompleted) return 2;
        if (q.command.status==MTLCommandBufferStatusError) return failed("GPU query command failed");
        double time=q.command.GPUEndTime;
        if (!isfinite(time) || time<=0 || time>=18446744073.0) return failed("GPU completion timestamp is unavailable or out of range");
        q.stamp=(uint64_t)(time*1000000000.0+0.5);
    }
    if (!data) return 1;
    memset(data,0,size);
    uint64_t result=q.type==2?q.stamp:q.type==3?1000000000ull:q.type==0?1:q.type==5?(q.samples!=0):q.samples;
    memcpy(data,&result,size<8?size:8);
    if (q.type==3) { uint32_t disjoint=q.disjoint; memcpy((char *)data+8,&disjoint,4); }
    return 1;
}
static MTLPixelFormat pixel_format(uint32_t format)
{
    switch (format) {
    case 2: return MTLPixelFormatRGBA32Float;
    case 10: return MTLPixelFormatRGBA16Float;
    case 16: return MTLPixelFormatRG32Float;
    case 19: case 20: return MTLPixelFormatDepth32Float_Stencil8;
    case 21: case 39: return MTLPixelFormatR32Float;
    case 22: return MTLPixelFormatR8Uint;
    case 24: return MTLPixelFormatRGB10A2Unorm;
    case 26: return MTLPixelFormatRG11B10Float;
    case 27: case 28: return MTLPixelFormatRGBA8Unorm;
    case 29: return MTLPixelFormatRGBA8Unorm_sRGB;
    case 30: return MTLPixelFormatRGBA8Uint;
    case 31: return MTLPixelFormatRGBA8Snorm;
    case 32: return MTLPixelFormatRGBA8Sint;
    case 34: return MTLPixelFormatRG16Float;
    case 35: return MTLPixelFormatRG16Unorm;
    case 36: return MTLPixelFormatRG16Uint;
    case 37: return MTLPixelFormatRG16Snorm;
    case 38: return MTLPixelFormatRG16Sint;
    case 40: return MTLPixelFormatDepth32Float;
    case 41: return MTLPixelFormatR32Float;
    case 42: return MTLPixelFormatR32Uint;
    case 43: return MTLPixelFormatR32Sint;
    case 44: case 45: return MTLPixelFormatDepth32Float_Stencil8;
    case 46: return MTLPixelFormatR32Float;
    case 47: return MTLPixelFormatR8Uint;
    case 49: return MTLPixelFormatRG8Unorm;
    case 50: return MTLPixelFormatRG8Uint;
    case 51: return MTLPixelFormatRG8Snorm;
    case 52: return MTLPixelFormatRG8Sint;
    case 54: return MTLPixelFormatR16Float;
    case 53: return MTLPixelFormatR16Unorm;
    case 55: return MTLPixelFormatDepth16Unorm;
    case 56: return MTLPixelFormatR16Unorm;
    case 57: return MTLPixelFormatR16Uint;
    case 58: return MTLPixelFormatR16Snorm;
    case 61: return MTLPixelFormatR8Unorm;
    case 62: return MTLPixelFormatR8Uint;
    case 63: return MTLPixelFormatR8Snorm;
    case 64: return MTLPixelFormatR8Sint;
    case 65: return MTLPixelFormatA8Unorm;
    case 71: return MTLPixelFormatBC1_RGBA;
    case 72: return MTLPixelFormatBC1_RGBA_sRGB;
    case 74: return MTLPixelFormatBC2_RGBA;
    case 75: return MTLPixelFormatBC2_RGBA_sRGB;
    case 77: return MTLPixelFormatBC3_RGBA;
    case 78: return MTLPixelFormatBC3_RGBA_sRGB;
    case 80: return MTLPixelFormatBC4_RUnorm;
    case 81: return MTLPixelFormatBC4_RSnorm;
    case 83: return MTLPixelFormatBC5_RGUnorm;
    case 84: return MTLPixelFormatBC5_RGSnorm;
    case 87: case 88: case 90: case 92: return MTLPixelFormatBGRA8Unorm;
    case 91: case 93: return MTLPixelFormatBGRA8Unorm_sRGB;
    case 95: return MTLPixelFormatBC6H_RGBUfloat;
    case 96: return MTLPixelFormatBC6H_RGBFloat;
    case 98: return MTLPixelFormatBC7_RGBAUnorm;
    case 99: return MTLPixelFormatBC7_RGBAUnorm_sRGB;
    default: return MTLPixelFormatInvalid;
    }
}
/* Same block layout as the D3D front end, in bytes. */
static unsigned block_width(uint32_t format) { return x2_bc_family(format) ? 4 : 1; }
static unsigned pixel_bytes(uint32_t format)
{
    if (format == 2) return 16;
    if (format == 10 || format == 16 || (format>=19 && format<=22)) return 8;
    if (format == 49 || format == 53 || format == 54 || format == 55 || format == 56 || format == 57 || format == 58) return 2;
    if (format == 61 || format == 62 || format == 65) return 1;
    if (block_width(format) == 4) return x2_bc_block_bytes(format);
    return 4;
}
static BOOL is_depth_format(MTLPixelFormat format)
{
    return format==MTLPixelFormatDepth16Unorm || format==MTLPixelFormatDepth32Float ||
           format==MTLPixelFormatDepth32Float_Stencil8;
}

static void make_readback_texture(X2MetalResource *r, MTLPixelFormat pixel)
{
    x2_gpu_desc d=r.desc;
    if (d.usage!=3 || d.cpu!=0x20000 || d.bind || d.misc || d.kind!=3 ||
        !d.width || !d.height || d.depth!=1 || d.samples!=1 || d.mips!=1 || d.array!=1 ||
        !g_device.hasUnifiedMemory || x2_bc_family(d.format) || is_depth_format(pixel)) return;
    /* Leave depth/stencil views and formats without byte-identical CPU
     * transfer layouts on the existing format-conversion path. */
    if (d.format==21 || d.format==22 || d.format==46 || d.format==47 ||
        (d.format>=50 && d.format<=52) || d.format==63 || d.format==64) return;
    NSUInteger alignment=[g_device minimumLinearTextureAlignmentForPixelFormat:pixel];
    NSUInteger row=(NSUInteger)d.width*pixel_bytes(d.format);
    if (!alignment || row>NSUIntegerMax-(alignment-1)) return;
    NSUInteger pitch=(row+alignment-1)/alignment*alignment;
    if (pitch>g_device.maxBufferLength/d.height) return;
    id<MTLBuffer> buffer=[g_device newBufferWithLength:pitch*d.height options:MTLResourceStorageModeShared];
    if (!buffer) return;
    MTLTextureDescriptor *td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixel
                                                                      width:d.width height:d.height mipmapped:NO];
    td.storageMode=MTLStorageModeShared;
    td.usage=MTLTextureUsagePixelFormatView;
    id<MTLTexture> texture=[buffer newTextureWithDescriptor:td offset:0 bytesPerRow:pitch];
    if (!texture) return;
    if (!d.initialized) memset(buffer.contents,0,buffer.length);
    r.texture=texture;
    r.readbackBuffer=buffer;
    r.readbackPitch=pitch;
}

static void mark_texture_write(X2MetalResource *r)
{
    if (r.readbackBuffer || (g_readback_trace && r.desc.usage==3 && (r.desc.cpu&0x20000))) {
        r.writeSerial=g_serial;
        r.readbackWriteFrame=g_readback_frame;
    }
}

static void subresource(X2MetalResource *r, uint32_t sub, NSUInteger *mip, NSUInteger *slice)
{ *mip = sub % r.desc.mips; *slice = sub / r.desc.mips; }
static MTLSize size_of(X2MetalResource *r, NSUInteger mip)
{
    x2_gpu_desc d = r.desc;
    return MTLSizeMake(MAX(1u, d.width >> mip), MAX(1u, d.height >> mip), MAX(1u, d.depth >> mip));
}
/* DXGI typeless formats: the only resources whose views may use another
 * format (a fully typed resource's views must use its own format). */
static BOOL dxgi_typeless(uint32_t f)
{
    switch (f) {
    case 1: case 5: case 9: case 15: case 19: case 23: case 27: case 33: case 39: case 44: case 48: case 53: case 60:
    case 70: case 73: case 76: case 79: case 82: case 87: case 88: case 90: case 92: case 94: case 97: return YES;
    default: return NO;
    }
}
/* Only typeless textures get MTLTextureUsagePixelFormatView.  On Apple GPUs
 * the flag can disable optimizations such as lossless compression (Apple's
 * documentation), and every render pass loads and stores its attachments
 * (about 1.4 GB per frame in one title; measured on M5: GPU busy -7%).  A
 * D3D11 resource of a typed format only has views of that format.
 * X2_FORMAT_VIEW_ALL=1 sets the flag on every texture (comparison).
 * view_format_check logs a view that changes the format of a texture
 * without the flag; Metal does not allow it. */
static BOOL format_view_all(void)
{
    static int on=-1;
    if (on<0) { const char *e=getenv("X2_FORMAT_VIEW_ALL"); on=e && e[0]=='1'; }
    return on;
}
static void view_format_check(id<MTLTexture> t, MTLPixelFormat f, const char *site)
{
    if (!t || f==t.pixelFormat || (t.usage&MTLTextureUsagePixelFormatView)) return;
    static uint32_t seen[64]; static unsigned n;
    uint32_t key=(uint32_t)t.pixelFormat<<16|(uint32_t)f;
    for (unsigned i=0;i<n;i++) if (seen[i]==key) return;
    if (n<64) seen[n++]=key;
    fprintf(stderr,"x2 Metal: format view %lu -> %lu at %s on a texture without PixelFormatView\n",(unsigned long)t.pixelFormat,(unsigned long)f,site);
}
static id<MTLTexture> make_texture(const x2_gpu_desc *d, uint32_t format)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.pixelFormat = pixel_format(format); td.width = d->width; td.height = d->height; td.depth = d->depth;
    if (d->bind&0x40) {
        if (format==39) td.pixelFormat=MTLPixelFormatDepth32Float;
        if (format==53) td.pixelFormat=MTLPixelFormatDepth16Unorm;
    }
    td.mipmapLevelCount = d->mips; td.arrayLength = d->array; td.sampleCount = d->samples;
    td.textureType = d->kind == 2 ? (d->array > 1 ? MTLTextureType1DArray : MTLTextureType1D) :
        d->kind == 4 ? MTLTextureType3D : d->samples > 1 ?
        (d->array > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample) :
        d->array > 1 ? MTLTextureType2DArray : MTLTextureType2D;
    if (d->misc&4) { td.textureType=d->array==6?MTLTextureTypeCube:MTLTextureTypeCubeArray; td.arrayLength=d->array/6; }
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsagePixelFormatView;
    if (!format_view_all() && !dxgi_typeless(d->format) && !(d->bind&0x40)) td.usage = 0;
    /* Presentation may sample a color render target even when the guest did
     * not request a shader-resource view of its swapchain buffer. */
    if (d->bind & (8 | 0x20)) td.usage |= MTLTextureUsageShaderRead;
    if (d->bind & (0x20 | 0x40)) td.usage |= MTLTextureUsageRenderTarget;
    if (d->bind & 0x80) td.usage |= MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    return [g_device newTextureWithDescriptor:td];
}
static BOOL is_depth(id<MTLTexture> texture);
static BOOL has_stencil(id<MTLTexture> texture);
/* Resources created without initial data read as zero on Windows drivers,
 * and games depend on it (DXVK's D3D11Initializer clears them the same way);
 * Metal leaves new private textures undefined. Renderable textures get a
 * clear pass per level, slice and depth plane, others a copy from a zero
 * buffer; both are ordered before any later upload in the open command buffer. */
static int zero_texture(X2MetalResource *r)
{
    id<MTLTexture> t=r.texture;
    NSUInteger slices=t.arrayLength*(t.textureType==MTLTextureTypeCube || t.textureType==MTLTextureTypeCubeArray ? 6 : 1);
    if ((t.usage & MTLTextureUsageRenderTarget) && t.textureType!=MTLTextureType1D && t.textureType!=MTLTextureType1DArray) {
        flush_clears();
        end_render();
        for (NSUInteger mip=0;mip<t.mipmapLevelCount;mip++) {
            NSUInteger planes=t.textureType==MTLTextureType3D ? MAX((NSUInteger)1,t.depth>>mip) : 1;
            for (NSUInteger slice=0;slice<slices;slice++) for (NSUInteger plane=0;plane<planes;plane++) {
                MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
                if (is_depth(t)) {
                    pass.depthAttachment.texture=t; pass.depthAttachment.level=mip; pass.depthAttachment.slice=slice;
                    pass.depthAttachment.loadAction=MTLLoadActionClear; pass.depthAttachment.clearDepth=0;
                    pass.depthAttachment.storeAction=MTLStoreActionStore;
                    if (has_stencil(t)) {
                        pass.stencilAttachment.texture=t; pass.stencilAttachment.level=mip; pass.stencilAttachment.slice=slice;
                        pass.stencilAttachment.loadAction=MTLLoadActionClear; pass.stencilAttachment.clearStencil=0;
                        pass.stencilAttachment.storeAction=MTLStoreActionStore;
                    }
                } else {
                    MTLRenderPassColorAttachmentDescriptor *a=pass.colorAttachments[0];
                    a.texture=t; a.level=mip; a.slice=slice; a.depthPlane=plane;
                    a.loadAction=MTLLoadActionClear; a.clearColor=MTLClearColorMake(0,0,0,0); a.storeAction=MTLStoreActionStore;
                }
                id<MTLRenderCommandEncoder> encoder=[command() renderCommandEncoderWithDescriptor:pass];
                if (!encoder) return failed("could not allocate a zero-fill render encoder");
                [encoder endEncoding];
            }
        }
        return 1;
    }
    unsigned bw=block_width(r.desc.format), unit=pixel_bytes(r.desc.format);
    MTLSize top=size_of(r,0);
    NSUInteger pitch=(top.width+bw-1)/bw*unit, image=pitch*((top.height+bw-1)/bw);
    id<MTLBuffer> zero=[g_device newBufferWithLength:image*top.depth options:MTLResourceStorageModeShared];
    if (!zero) return failed("zero-fill staging allocation failed");
    memset(zero.contents,0,zero.length);
    id<MTLBlitCommandEncoder> blit=blit_encoder(); if (!blit) return 0;
    g_open_staging += zero.length;
    for (NSUInteger mip=0;mip<t.mipmapLevelCount;mip++) {
        MTLSize size=size_of(r,mip);
        NSUInteger row=(size.width+bw-1)/bw*unit, rows=(size.height+bw-1)/bw;
        for (NSUInteger slice=0;slice<slices;slice++)
            [blit copyFromBuffer:zero sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row*rows sourceSize:size
                       toTexture:t destinationSlice:slice destinationLevel:mip destinationOrigin:MTLOriginMake(0,0,0)];
    }
    [blit endEncoding];
    return 1;
}
static BOOL is_depth(id<MTLTexture> texture)
{ return is_depth_format(texture.pixelFormat); }
static BOOL has_stencil(id<MTLTexture> texture)
{ return texture.pixelFormat==MTLPixelFormatDepth32Float_Stencil8; }
static BOOL is_depth24(X2MetalResource *r) { return r && (r.desc.format==44 || r.desc.format==45); }
static void *create_resource(const x2_gpu_desc *d)
{
    @autoreleasepool {
        static dispatch_once_t reported;
        dispatch_once(&reported, ^{
            fprintf(stderr,"x2 Metal: device=%s arch=%s unified=%d BC=%d recommended=%llu maxBuffer=%llu\n",
                g_device.name.UTF8String,g_device.architecture.name.UTF8String,(int)g_device.hasUnifiedMemory,(int)g_device.supportsBCTextureCompression,
                (unsigned long long)g_device.recommendedMaxWorkingSetSize,(unsigned long long)g_device.maxBufferLength);
        });
        X2MetalResource *r = [X2MetalResource new]; r.desc = *d;
        if (d->kind == 1) {
            /* Shaders that index constants dynamically declare the full 64 KiB;
             * D3D11 reads past the bound buffer as zero. Back constant buffers
             * with a zero-filled maximum-size allocation; D3D-visible sizes
             * and transfers still use desc.width. */
            NSUInteger length=(d->bind&4) && d->width<65536?65536:d->width;
            r.buffer = [g_device newBufferWithLength:length options:MTLResourceStorageModeShared];
            if (!r.buffer) { failed("Metal buffer allocation failed"); return NULL; }
            if (length>d->width) memset((uint8_t *)r.buffer.contents+d->width,0,length-d->width);
            if (!d->initialized) memset(r.buffer.contents,0,d->width);
        } else {
            /* A scalar fragment depth replaces all samples. Until the shader
             * adapter has a verified sample-frequency path, reject MS D24. */
            if (is_depth24(r) && d->samples!=1) { failed("multisampled D24 requires per-sample quantization"); return NULL; }
            if (d->misc&4) {
                if (d->kind!=3 || d->array%6 || d->samples!=1 || d->width!=d->height) { failed("invalid cube texture resource"); return NULL; }
            }
            if (![g_device supportsTextureSampleCount:d->samples]) { failed("unsupported texture sample count"); return NULL; }
            /* Typeless BC4/5/6 can have signed and unsigned views of the same
             * blocks. Keep separate decoded interpretations even on BC GPUs. */
            r.bcFallback=x2_bc_family(d->format) && (!g_device.supportsBCTextureCompression || x2_bc_typeless(d->format));
            if (r.bcFallback) {
                if (d->samples!=1 || (d->bind&(0x20|0x40|0x80))) { failed("BC textures cannot be multisampled or GPU writable"); return NULL; }
                r.bcBlocks=[NSMutableArray array]; r.bcTextures=[NSMutableDictionary dictionary];
                for (NSUInteger i=0;i<(NSUInteger)d->mips*d->array;i++) [r.bcBlocks addObject:NSNull.null];
            } else {
                MTLPixelFormat pixel=pixel_format(d->format);
                if (pixel==MTLPixelFormatInvalid) { snprintf(g_error,sizeof g_error,"unsupported DXGI format %u",d->format); return NULL; }
                make_readback_texture(r,pixel);
                if (!r.texture) r.texture=make_texture(d,d->format);
                if (!r.texture) { failed("Metal texture allocation failed"); return NULL; }
                if (!d->initialized && !r.readbackBuffer) {
                    BACKEND_LOCK;
                    if (!zero_texture(r)) return NULL;
                }
            }
        }
        return (void *)CFBridgingRetain(r);
    }
}
static void destroy_resource(void *handle)
{ if (handle) { id object = CFBridgingRelease(handle); (void)object; } }

static int texture_region(X2MetalResource *r, uint32_t sub, const x2_gpu_box *box,
                          MTLOrigin *origin, MTLSize *size)
{
    if (sub>=(NSUInteger)r.desc.mips*r.desc.array) return failed("texture subresource out of bounds");
    MTLSize full=size_of(r,sub%r.desc.mips);
    *origin=MTLOriginMake(box?box->left:0,box?box->top:0,box?box->front:0);
    if (box && (box->right<box->left || box->bottom<box->top || box->back<box->front ||
                box->right>full.width || box->bottom>full.height || box->back>full.depth))
        return failed("texture region out of bounds");
    *size=box?MTLSizeMake(box->right-box->left,box->bottom-box->top,box->back-box->front):full;
    if (x2_bc_family(r.desc.format) && (origin->x%4 || origin->y%4 ||
        ((origin->x+size->width)%4 && origin->x+size->width!=full.width) ||
        ((origin->y+size->height)%4 && origin->y+size->height!=full.height)))
        return failed("BC texture region is not aligned to its blocks or mip edge");
    return 1;
}
static NSMutableData *bc_blocks(X2MetalResource *r, uint32_t sub)
{
    if (sub>=r.bcBlocks.count) { failed("BC subresource out of bounds"); return nil; }
    if (r.bcBlocks[sub]==NSNull.null) {
        MTLSize size=size_of(r,sub%r.desc.mips);
        NSUInteger row=((size.width+3)/4)*x2_bc_block_bytes(r.desc.format), rows=(size.height+3)/4;
        if (row>NSUIntegerMax/rows || row*rows>NSUIntegerMax/size.depth) { failed("BC texture size overflow"); return nil; }
        r.bcBlocks[sub]=[NSMutableData dataWithLength:row*rows*size.depth];
    }
    return r.bcBlocks[sub];
}
static int upload_plane(id<MTLTexture> texture, NSUInteger mip, NSUInteger slice, MTLOrigin origin,
                         MTLSize size, id<MTLBuffer> staging, NSUInteger pitch, NSUInteger image, MTLBlitOption options)
{
    id<MTLBlitCommandEncoder> blit=blit_encoder(); if (!blit) return 0;
    [blit copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:image sourceSize:size
              toTexture:texture destinationSlice:slice destinationLevel:mip destinationOrigin:origin options:options];
    g_open_staging += staging.length;
    [blit endEncoding]; return 1;
}
static int upload_staging(id<MTLTexture> texture, NSUInteger mip, NSUInteger slice, MTLOrigin origin,
                          MTLSize size, id<MTLBuffer> staging, NSUInteger pitch, NSUInteger image)
{ return upload_plane(texture,mip,slice,origin,size,staging,pitch,image,MTLBlitOptionNone); }
static id<MTLBuffer> download_plane(X2MetalResource *r, uint32_t sub, NSUInteger unit, MTLBlitOption options)
{
    NSUInteger mip,slice; subresource(r,sub,&mip,&slice); MTLSize size=size_of(r,mip);
    NSUInteger pitch=(size.width*unit+255)&~(NSUInteger)255, image=pitch*size.height;
    id<MTLBuffer> staging=[g_device newBufferWithLength:image*size.depth options:MTLResourceStorageModeShared];
    if (!staging) { failed("depth readback staging allocation failed"); return nil; }
    id<MTLBlitCommandEncoder> blit=blit_encoder(); if (!blit) return nil;
    [blit copyFromTexture:r.texture sourceSlice:slice sourceLevel:mip sourceOrigin:MTLOriginMake(0,0,0) sourceSize:size
                toBuffer:staging destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:image options:options];
    g_open_staging += staging.length;
    [blit endEncoding]; return flush(YES, X2_SYNC_READBACK)?staging:nil;
}
static int upload(void *handle, uint32_t sub, const x2_gpu_box *box, const void *bytes, uint32_t row, uint32_t depth);
static id<MTLTexture> depth_texture_for_view(X2MetalResource *r, uint32_t format)
{
    uint32_t source=r.desc.format;
    BOOL valid=(source==39 && format==41) || (source==53 && format==56) ||
               (source==19 && (format==21 || format==22)) || (source==44 && (format==46 || format==47));
    if (!valid) { failed("incompatible depth resource shader view"); return nil; }
    if (r.desc.samples!=1) { failed("multisampled depth shader views require a per-sample transfer path"); return nil; }
    if (!r.depthViews) r.depthViews=[NSMutableDictionary dictionary];
    NSArray *cached=r.depthViews[@(format)];
    if (cached && [cached[0] unsignedLongLongValue]==r.contentVersion) return cached[1];
    /* An ordinary D3D texture instruction reads (R,0,0,1) for depth, or
     * (0,G,0,1) for a stencil view. Materialize the exact plane in a typed
     * color texture so its MSL texture declaration remains correct. The
     * planes are copied on the GPU in command order: a CPU round trip per
     * depth write stalled every frame. D24 depth is stored as float32 values
     * already quantized by shaders, clears and uploads, so the depth plane
     * equals the former decode of the packed readback. */
    x2_gpu_desc desc=r.desc; desc.bind=8; desc.format=(format==21 || format==46)?41:(format==22 || format==47)?62:format;
    id<MTLTexture> sampled=cached?cached[1]:make_texture(&desc,desc.format);
    if (!sampled) { failed("depth shader view texture allocation failed"); return nil; }
    BOOL stencil=format==22 || format==47;
    MTLBlitOption option=has_stencil(r.texture)?(stencil?MTLBlitOptionStencilFromDepthStencil:MTLBlitOptionDepthFromDepthStencil):MTLBlitOptionNone;
    NSUInteger unit=pixel_bytes(desc.format);
    id<MTLBlitCommandEncoder> blit=blit_encoder(); if (!blit) return nil;
    for (uint32_t sub=0;sub<desc.mips*desc.array;sub++) {
        NSUInteger mip,slice; subresource(r,sub,&mip,&slice); MTLSize size=size_of(r,mip);
        NSUInteger pitch=(size.width*unit+255)&~(NSUInteger)255, image=pitch*size.height;
        id<MTLBuffer> plane=[g_device newBufferWithLength:image*size.depth options:MTLResourceStorageModePrivate];
        if (!plane) { [blit endEncoding]; failed("depth view plane allocation failed"); return nil; }
        g_open_staging += plane.length;
        [blit copyFromTexture:r.texture sourceSlice:slice sourceLevel:mip sourceOrigin:MTLOriginMake(0,0,0) sourceSize:size
                     toBuffer:plane destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:image options:option];
        [blit copyFromBuffer:plane sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:image sourceSize:size
                   toTexture:sampled destinationSlice:slice destinationLevel:mip destinationOrigin:MTLOriginMake(0,0,0)];
    }
    [blit endEncoding];
    r.depthViews[@(format)]=@[@(r.contentVersion),sampled];
    return sampled;
}
static int bc_decode_upload(X2MetalResource *r, id<MTLTexture> texture, uint32_t mode, uint32_t sub,
                            MTLOrigin origin, MTLSize size)
{
    if (!size.width || !size.height || !size.depth) return 1;
    NSMutableData *blocks=bc_blocks(r,sub); if (!blocks) return 0;
    MTLSize full=size_of(r,sub%r.desc.mips);
    NSUInteger rawRow=((full.width+3)/4)*x2_bc_block_bytes(mode), rawImage=rawRow*((full.height+3)/4);
    const uint8_t *source=(const uint8_t *)blocks.bytes+origin.z*rawImage+(origin.y/4)*rawRow+(origin.x/4)*x2_bc_block_bytes(mode);
    NSUInteger pitch=(size.width*x2_bc_pixel_bytes(mode)+255)&~(NSUInteger)255, image=pitch*size.height;
    id<MTLBuffer> staging=[g_device newBufferWithLength:image*size.depth options:MTLResourceStorageModeShared];
    if (!staging) return failed("BC decode staging allocation failed");
    if (!x2_bc_decode(mode,(uint32_t)size.width,(uint32_t)size.height,(uint32_t)size.depth,
                      source,rawRow,rawImage,staging.contents,pitch,image)) return failed("BC decode failed");
    return upload_staging(texture,sub%r.desc.mips,sub/r.desc.mips,origin,size,staging,pitch,image);
}
static id<MTLTexture> texture_for_view(X2MetalResource *r, uint32_t format)
{
    if (is_depth(r.texture)) return depth_texture_for_view(r,format);
    if (!r.bcFallback) return r.texture;
    if (x2_bc_family(format)!=x2_bc_family(r.desc.format)) { failed("BC view has an incompatible format family"); return nil; }
    NSNumber *mode=@(x2_bc_mode(format)); id<MTLTexture> texture=r.bcTextures[mode];
    if (!texture) {
        /* Storage is linear. sRGB views of RGBA8 perform conversion in the
         * sampling unit, after block decode and before texture filtering. */
        x2_gpu_desc desc=r.desc;
        texture=make_texture(&desc,x2_bc_decoded_format(mode.unsignedIntValue));
        if (!texture) { failed("decoded BC texture allocation failed"); return nil; }
        for (NSUInteger sub=0;sub<r.bcBlocks.count;sub++) if (r.bcBlocks[sub]!=NSNull.null) {
            if (!bc_decode_upload(r,texture,mode.unsignedIntValue,(uint32_t)sub,MTLOriginMake(0,0,0),size_of(r,sub%r.desc.mips))) return nil;
        }
        r.bcTextures[mode]=texture;
    }
    return texture;
}
/* Versions have their own lock, not the backend lock: deferred contexts map
 * dynamic buffers on game threads while the immediate context replays draws
 * under the backend lock, and waiting for a draw on every Map showed up as
 * the game threads' main mutex wait.  The functions below up to upload() run
 * under it.  Only the immediate context's thread switches a buffer's
 * current memory (use_version, upload), which is also the thread that draws. */
static os_unfair_lock g_version_lock=OS_UNFAIR_LOCK_INIT;
static void unlock_versions(int *unused) { (void)unused; os_unfair_lock_unlock(&g_version_lock); }
#define VERSION_LOCK os_unfair_lock_lock(&g_version_lock); int version_lock_ __attribute__((cleanup(unlock_versions)))=0; (void)version_lock_
/* The buffer's current memory moves to the spares, tagged with its last use. */
static void retire_current(X2MetalResource *r)
{
    X2MetalVersion *old=r.version;
    if (!old) { old=[X2MetalVersion new]; old.buffer=r.buffer; old.owner=r; }
    old.serial=r.useSerial; old.state=X2_VERSION_SPARE;
    if (!r.spares) r.spares=[NSMutableArray array];
    [r.spares addObject:old];
}
static X2MetalVersion *take_spare(X2MetalResource *r)
{
    for (NSUInteger i=0;i<r.spares.count;i++) {
        X2MetalVersion *v=r.spares[i];
        if (v.holds || pending(v.serial)) continue;
        [r.spares removeObjectAtIndex:i];
        v.state=X2_VERSION_OUT;
        return v;
    }
    return nil;
}
static X2MetalVersion *new_version(X2MetalResource *r)
{
    X2MetalVersion *v=take_spare(r);
    if (v) return v;
    v=[X2MetalVersion new];
    /* New Metal buffers are zero-filled, so bytes past the D3D size stay zero. */
    v.buffer=[g_device newBufferWithLength:r.buffer.length options:MTLResourceStorageModeShared];
    if (!v.buffer) { failed("Metal buffer version allocation failed"); return nil; }
    v.owner=r; v.state=X2_VERSION_OUT;
    return v;
}
static void make_current(X2MetalResource *r, X2MetalVersion *v)
{
    retire_current(r);
    v.state=X2_VERSION_CURRENT;
    r.version=v; r.buffer=v.buffer; r.useSerial=r.writeSerial=0;
    /* Cached texture-buffer views reference the old storage. */
    r.bufferTextures=nil; r->bufTexture=nil;
}
static void *buffer_version(void *handle, void **contents)
{
    VERSION_LOCK;
    X2MetalResource *r=(__bridge X2MetalResource *)handle;
    if (!r.buffer) { failed("buffer version of a texture"); return NULL; }
    X2MetalVersion *v=new_version(r);
    if (!v) return NULL;
    v.holds=1;
    *contents=v.buffer.contents;
    return (void *)CFBridgingRetain(v);
}
static int use_version(void *handle, void *version)
{
    VERSION_LOCK;
    X2MetalResource *r=(__bridge X2MetalResource *)handle;
    X2MetalVersion *v=(__bridge X2MetalVersion *)version;
    if (v.owner!=r) return failed("buffer version belongs to another buffer");
    if (r.version==v) return 1;
    if (v.state==X2_VERSION_SPARE) [r.spares removeObjectIdenticalTo:v];
    make_current(r,v);
    return 1;
}
static void *version_contents(void *handle, void *version)
{
    VERSION_LOCK;
    X2MetalResource *r=(__bridge X2MetalResource *)handle;
    if (!version) return r.buffer.contents;
    X2MetalVersion *v=(__bridge X2MetalVersion *)version;
    return v.owner==r ? v.buffer.contents : NULL;
}
static void hold_version(void *version, int delta)
{
    VERSION_LOCK;
    if (delta>0) { ((__bridge X2MetalVersion *)version).holds++; CFRetain(version); return; }
    X2MetalVersion *v=CFBridgingRelease(version);
    if (--v.holds) return;
    /* Never used: it becomes a spare at once. */
    X2MetalResource *r=v.owner;
    if (v.state==X2_VERSION_OUT && r) {
        v.serial=0; v.state=X2_VERSION_SPARE;
        if (!r.spares) r.spares=[NSMutableArray array];
        [r.spares addObject:v];
    }
}

static int upload(void *handle, uint32_t sub, const x2_gpu_box *box, const void *bytes, uint32_t row, uint32_t depth)
{
    BACKEND_LOCK;
    @autoreleasepool {
        X2MetalResource *r = (__bridge X2MetalResource *)handle;
        if (!bytes) return failed("null upload source");
        if (r.buffer) {
            uint32_t left = box ? box->left : 0, right = box ? box->right : r.desc.width;
            if (right > r.desc.width || left > right) return failed("buffer upload out of range");
            if (pending(r.useSerial)) {
                /* Earlier commands still read this buffer. Rename it so they
                 * keep the old contents (as DXMT does for discarding maps).
                 * Spares come from the same resource, so bytes past the D3D
                 * size stay zero. */
                BOOL partial=left || right<r.desc.width;
                if (partial && pending(r.writeSerial) && !flush(YES, X2_SYNC_UPLOAD)) return 0;
                VERSION_LOCK;
                X2MetalVersion *fresh=new_version(r);
                if (!fresh) return 0;
                if (partial) memcpy(fresh.buffer.contents,r.buffer.contents,r.desc.width);
                make_current(r,fresh);
            }
            memcpy((uint8_t *)r.buffer.contents + left, bytes, right - left); return 1;
        }
        MTLOrigin origin; MTLSize size;
        if (!texture_region(r,sub,box,&origin,&size)) return 0;
        if (!size.width || !size.height || !size.depth) return 1;
        NSUInteger mip, slice; subresource(r, sub, &mip, &slice);
        r.contentVersion++;
        unsigned bw = block_width(r.desc.format), unit = pixel_bytes(r.desc.format);
        NSUInteger rows = (size.height + bw-1)/bw, useful = (size.width + bw-1)/bw*unit;
        NSUInteger pitch = (useful+255)&~(NSUInteger)255, image = pitch*rows;
        if (row < useful || (size.depth > 1 && depth < row*rows)) return failed("texture upload pitch is too small");
        if (has_stencil(r.texture)) {
            for (NSUInteger plane=0;plane<2;plane++) {
                NSUInteger component=plane?1:4, planePitch=(size.width*component+255)&~(NSUInteger)255, planeImage=planePitch*size.height;
                id<MTLBuffer> staging=[g_device newBufferWithLength:planeImage*size.depth options:MTLResourceStorageModeShared];
                if (!staging) return failed("packed depth upload staging allocation failed");
                for (NSUInteger z=0;z<size.depth;z++) for (NSUInteger y=0;y<size.height;y++) for (NSUInteger x=0;x<size.width;x++) {
                    uint8_t *dest=(uint8_t *)staging.contents+z*planeImage+y*planePitch+x*component;
                    const uint8_t *source=(const uint8_t *)bytes+z*depth+y*row+x*unit;
                    if (is_depth24(r)) {
                        uint32_t packed; memcpy(&packed,source,4);
                        if (plane) *dest=(uint8_t)(packed>>24);
                        else { float value=x2_depth24_float(packed); memcpy(dest,&value,4); }
                    } else memcpy(dest,source+(plane?4:0),component);
                }
                if (!upload_plane(r.texture,mip,slice,origin,size,staging,planePitch,planeImage,
                                  plane?MTLBlitOptionStencilFromDepthStencil:MTLBlitOptionDepthFromDepthStencil)) return 0;
            }
            return 1;
        }
        if (r.bcFallback) {
            NSMutableData *blocks=bc_blocks(r,sub); if (!blocks) return 0;
            MTLSize full=size_of(r,mip); NSUInteger rawRow=((full.width+3)/4)*unit, rawImage=rawRow*((full.height+3)/4);
            for (NSUInteger z=0;z<size.depth;z++) for (NSUInteger y=0;y<rows;y++)
                memcpy((uint8_t *)blocks.mutableBytes+(z+origin.z)*rawImage+(y+origin.y/4)*rawRow+origin.x/4*unit,
                       (const uint8_t *)bytes+z*depth+y*row,useful);
            for (NSNumber *mode in r.bcTextures)
                if (!bc_decode_upload(r,r.bcTextures[mode],mode.unsignedIntValue,sub,origin,size)) return 0;
            return 1;
        }
        id<MTLBuffer> staging = [g_device newBufferWithLength:image*size.depth options:MTLResourceStorageModeShared];
        if (!staging) return failed("upload staging allocation failed");
        for (NSUInteger z = 0; z < size.depth; z++) for (NSUInteger y = 0; y < rows; y++)
            memcpy((uint8_t *)staging.contents+z*image+y*pitch, (const uint8_t *)bytes+z*depth+y*row, useful);
        if (!upload_staging(r.texture,mip,slice,origin,size,staging,pitch,image)) return 0;
        mark_texture_write(r);
        return 1;
    }
}
static int download_inner(void *handle, uint32_t sub, void *bytes, uint32_t row, uint32_t depth)
{
    @autoreleasepool {
        X2MetalResource *r = (__bridge X2MetalResource *)handle;
        if (!bytes) return failed("null download destination");
        if (r.buffer) {
            if (pending(r.writeSerial) && !flush(YES, X2_SYNC_READBACK)) return 0;
            memcpy(bytes, r.buffer.contents, r.desc.width); return 1;
        }
        MTLOrigin origin; MTLSize checked;
        if (!texture_region(r,sub,NULL,&origin,&checked)) return 0;
        if (r.desc.samples!=1) return failed("multisample texture readback requires a per-sample transfer path");
        NSUInteger mip, slice; subresource(r, sub, &mip, &slice);
        MTLSize size = size_of(r, mip); unsigned bw = block_width(r.desc.format), unit = pixel_bytes(r.desc.format);
        NSUInteger rows = (size.height+bw-1)/bw, useful = (size.width+bw-1)/bw*unit;
        NSUInteger pitch = (useful+255)&~(NSUInteger)255, image = pitch*rows;
        if (row<useful || (size.depth>1 && depth<row*rows)) return failed("texture download pitch is too small");
        if (r.readbackBuffer) {
            if (!wait_for_readback_writer(r.writeSerial)) return 0;
            const uint8_t *source=r.readbackBuffer.contents;
            for (NSUInteger y=0;y<rows;y++)
                memcpy((uint8_t *)bytes+y*row,source+y*r.readbackPitch,useful);
            return 1;
        }
        if (has_stencil(r.texture)) {
            id<MTLBuffer> planes[2]={download_plane(r,sub,4,MTLBlitOptionDepthFromDepthStencil),
                                    download_plane(r,sub,1,MTLBlitOptionStencilFromDepthStencil)};
            if (!planes[0] || !planes[1]) return 0;
            NSUInteger pitches[2]={(size.width*4+255)&~(NSUInteger)255,(size.width+255)&~(NSUInteger)255};
            for (NSUInteger z=0;z<size.depth;z++) for (NSUInteger y=0;y<size.height;y++) for (NSUInteger x=0;x<size.width;x++) {
                uint8_t *dest=(uint8_t *)bytes+z*depth+y*row+x*unit;
                const uint8_t *source=(const uint8_t *)planes[0].contents+(z*size.height+y)*pitches[0]+x*4;
                uint8_t stencil=((const uint8_t *)planes[1].contents)[(z*size.height+y)*pitches[1]+x];
                if (is_depth24(r)) {
                    float value; memcpy(&value,source,4); uint32_t packed=x2_depth24_encode(value)|((uint32_t)stencil<<24);
                    memcpy(dest,&packed,4);
                } else {
                    memcpy(dest,source,4); dest[4]=stencil;
                    memset(dest+5,0,3); /* DXGI's unused X24 bits have no value semantics. */
                }
            }
            return 1;
        }
        if (r.bcFallback) {
            NSMutableData *blocks=bc_blocks(r,sub); if (!blocks) return 0;
            for (NSUInteger z=0;z<size.depth;z++) for (NSUInteger y=0;y<rows;y++)
                memcpy((uint8_t *)bytes+z*depth+y*row,(const uint8_t *)blocks.bytes+z*useful*rows+y*useful,useful);
            return 1;
        }
        id<MTLBuffer> staging = [g_device newBufferWithLength:image*size.depth options:MTLResourceStorageModeShared];
        if (!staging) return failed("readback staging allocation failed");
        id<MTLBlitCommandEncoder> blit = blit_encoder(); if (!blit) return 0;
        [blit copyFromTexture:r.texture sourceSlice:slice sourceLevel:mip sourceOrigin:MTLOriginMake(0,0,0) sourceSize:size
                    toBuffer:staging destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:image];
        g_open_staging += staging.length;
        [blit endEncoding]; if (!flush(YES, X2_SYNC_READBACK)) return 0;
        for (NSUInteger z = 0; z < size.depth; z++) for (NSUInteger y = 0; y < rows; y++)
            memcpy((uint8_t *)bytes+z*depth+y*row, (const uint8_t *)staging.contents+z*image+y*pitch, useful);
        return 1;
    }
}
static int download(void *handle, uint32_t sub, void *bytes, uint32_t row, uint32_t depth, enum x2_download_reason reason)
{
    BACKEND_LOCK;
    if (!g_readback_trace) return download_inner(handle, sub, bytes, row, depth);
    static const char *const reasons[X2_DOWNLOAD_COUNT] = {
        [X2_DOWNLOAD_MAP] = "map", [X2_DOWNLOAD_DEPTH_COPY] = "depth-copy",
        [X2_DOWNLOAD_BC_COPY] = "bc-copy", [X2_DOWNLOAD_PROBE] = "probe"
    };
    static uint64_t seen[X2_DOWNLOAD_COUNT], waits[X2_DOWNLOAD_COUNT];
    X2MetalResource *r = (__bridge X2MetalResource *)handle;
    uint64_t completed = atomic_load(&g_completed);
    uint64_t start = now_ns(), baseWait = g_submit_ns, baseCommits = g_submits;
    int ok = download_inner(handle, sub, bytes, row, depth);
    uint64_t elapsed = now_ns() - start, waited = g_submit_ns - baseWait;
    uint64_t index = ++seen[reason];
    waits[reason] += waited;
    if (index <= 8 || index % 120 == 0) {
        MTLSize size = r.buffer ? MTLSizeMake(r.desc.width,1,1) : size_of(r, sub % r.desc.mips);
        fprintf(stderr, "x2 readback: %s #%llu gpu=%p dxgi=%u metal=%lu sub=%u size=%lux%lux%lu "
                "row=%u slice=%u shared=%d writer=%llu completed=%llu age=%llu "
                "commits=%llu wait=%.3fms total=%.3fms avg-wait=%.3fms ok=%d\n",
                reasons[reason], (unsigned long long)index, handle, r.desc.format, (unsigned long)r.texture.pixelFormat,
                sub, (unsigned long)size.width, (unsigned long)size.height, (unsigned long)size.depth, row, depth,
                r.readbackBuffer!=nil, (unsigned long long)r.writeSerial, (unsigned long long)completed,
                (unsigned long long)(r.writeSerial ? g_readback_frame-r.readbackWriteFrame : 0),
                (unsigned long long)(g_submits - baseCommits), waited / 1e6, elapsed / 1e6,
                waits[reason] / (1e6 * index), ok);
    }
    return ok;
}
static int copy_resource(void *dh, uint32_t ds, uint32_t x, uint32_t y, uint32_t z, void *sh, uint32_t ss, const x2_gpu_box *box)
{
    BACKEND_LOCK;
    @autoreleasepool {
        X2MetalResource *dst = (__bridge X2MetalResource *)dh, *src = (__bridge X2MetalResource *)sh;
        if (is_depth(src.texture) || is_depth(dst.texture)) {
            if (src.desc.samples!=1 || dst.desc.samples!=1) return failed("multisample depth copy is not implemented");
            MTLOrigin origin; MTLSize size;
            if (!texture_region(src,ss,box,&origin,&size)) return 0;
            if (!size.width || !size.height || !size.depth) return 1;
            if (src.texture.pixelFormat==dst.texture.pixelFormat) {
                /* Same physical depth/stencil format: an ordered GPU blit. The
                 * CPU round trip below stalled the frame on every copy. */
                if (size.width>UINT32_MAX-x || size.height>UINT32_MAX-y || size.depth>UINT32_MAX-z) return failed("depth copy offset overflow");
                x2_gpu_box target={x,y,z,x+(uint32_t)size.width,y+(uint32_t)size.height,z+(uint32_t)size.depth};
                MTLOrigin targetOrigin; MTLSize targetSize;
                if (!texture_region(dst,ds,&target,&targetOrigin,&targetSize)) return 0;
                NSUInteger sm,sl,dm,dl; subresource(src,ss,&sm,&sl); subresource(dst,ds,&dm,&dl);
                id<MTLBlitCommandEncoder> blit=blit_encoder(); if (!blit) return 0;
                [blit copyFromTexture:src.texture sourceSlice:sl sourceLevel:sm sourceOrigin:origin sourceSize:size
                            toTexture:dst.texture destinationSlice:dl destinationLevel:dm destinationOrigin:MTLOriginMake(x,y,z)];
                [blit endEncoding];
                dst.contentVersion++;
                return 1;
            }
            if (!size.width || !size.height || !size.depth) return 1;
            if (pixel_bytes(src.desc.format)!=pixel_bytes(dst.desc.format)) return failed("depth copy pixel sizes differ");
            if (size.width>UINT32_MAX-x || size.height>UINT32_MAX-y || size.depth>UINT32_MAX-z) return failed("depth copy offset overflow");
            MTLSize full=size_of(src,ss%src.desc.mips); NSUInteger unit=pixel_bytes(src.desc.format), row=full.width*unit,image=row*full.height;
            NSMutableData *raw=[NSMutableData dataWithLength:image*full.depth];
            if (!download(sh,ss,raw.mutableBytes,(uint32_t)row,(uint32_t)image,X2_DOWNLOAD_DEPTH_COPY)) return 0;
            x2_gpu_box target={x,y,z,x+(uint32_t)size.width,y+(uint32_t)size.height,z+(uint32_t)size.depth};
            return upload(dh,ds,&target,(const uint8_t *)raw.bytes+origin.z*image+origin.y*row+origin.x*unit,(uint32_t)row,(uint32_t)image);
        }
        if (dst.bcFallback || src.bcFallback) {
            if (x2_bc_family(src.desc.format)!=x2_bc_family(dst.desc.format)) return failed("BC copy has incompatible format families");
            MTLOrigin origin; MTLSize size;
            if (!texture_region(src,ss,box,&origin,&size)) return 0;
            if (!size.width || !size.height || !size.depth) return 1;
            if (size.width>UINT32_MAX-x || size.height>UINT32_MAX-y || size.depth>UINT32_MAX-z) return failed("BC copy offset overflow");
            x2_gpu_box target={x,y,z,x+(uint32_t)size.width,y+(uint32_t)size.height,z+(uint32_t)size.depth};
            MTLOrigin targetOrigin; MTLSize targetSize;
            if (!texture_region(dst,ds,&target,&targetOrigin,&targetSize)) return 0;
            MTLSize full=size_of(src,ss%src.desc.mips);
            NSUInteger unit=x2_bc_block_bytes(src.desc.format), row=((full.width+3)/4)*unit, image=row*((full.height+3)/4);
            NSMutableData *blocks=src.bcFallback?bc_blocks(src,ss):[NSMutableData dataWithLength:image*full.depth];
            if (!blocks || (!src.bcFallback && !download(sh,ss,blocks.mutableBytes,(uint32_t)row,(uint32_t)image,X2_DOWNLOAD_BC_COPY))) return 0;
            return upload(dh,ds,&target,(const uint8_t *)blocks.bytes+origin.z*image+origin.y/4*row+origin.x/4*unit,
                          (uint32_t)row,(uint32_t)image);
        }
        if (dst.buffer && src.buffer) {
            NSUInteger left = box ? box->left : 0, right = box ? box->right : src.desc.width;
            if (left > right || right > src.desc.width || x > dst.desc.width || right-left > dst.desc.width-x)
                return failed("buffer copy out of range");
            id<MTLBlitCommandEncoder> blit = blit_encoder(); if (!blit) return 0;
            [blit copyFromBuffer:src.buffer sourceOffset:left toBuffer:dst.buffer destinationOffset:x size:right-left];
            [blit endEncoding]; src.useSerial=dst.useSerial=dst.writeSerial=g_serial; return 1;
        } else if (dst.texture && src.texture) {
            id<MTLBlitCommandEncoder> blit = blit_encoder(); if (!blit) return 0;
            NSUInteger sm, sl, dm, dl; subresource(src, ss, &sm, &sl); subresource(dst, ds, &dm, &dl);
            MTLSize size = box ? MTLSizeMake(box->right-box->left, box->bottom-box->top, box->back-box->front) : size_of(src,sm);
            MTLOrigin origin = MTLOriginMake(box ? box->left : 0, box ? box->top : 0, box ? box->front : 0);
            [blit copyFromTexture:src.texture sourceSlice:sl sourceLevel:sm sourceOrigin:origin sourceSize:size
                       toTexture:dst.texture destinationSlice:dl destinationLevel:dm destinationOrigin:MTLOriginMake(x,y,z)];
            [blit endEncoding]; dst.contentVersion++; mark_texture_write(dst); return 1;
        } else return failed("cannot copy a buffer to a texture with CopyResource");
    }
}
static id<MTLTexture> color_texture_for_view(X2MetalResource *r, uint32_t format)
{
    MTLPixelFormat pixel=pixel_format(format);
    if (!r.texture || is_depth(r.texture) || pixel==MTLPixelFormatInvalid) { failed("invalid color render target view"); return nil; }
    if (pixel==r.texture.pixelFormat) return r.texture;
    NSNumber *key=@(pixel);
    id<MTLTexture> view=r.rtvViews[key];
    if (view) return view;
    view_format_check(r.texture,pixel,"rtv");
    view=[r.texture newTextureViewWithPixelFormat:pixel];
    if (!view) { failed("Metal render target view format is incompatible"); return nil; }
    if (!r.rtvViews) r.rtvViews=[NSMutableDictionary dictionary];
    r.rtvViews[key]=view;
    return view;
}
static int clear_color(void *handle, uint32_t sub, uint32_t format, const float color[4])
{
    BACKEND_LOCK;
    @autoreleasepool {
        X2MetalResource *r = (__bridge X2MetalResource *)handle;
        id<MTLTexture> target=color_texture_for_view(r,format); if (!target) return 0;
        NSUInteger mip, slice; subresource(r,sub,&mip,&slice);
        X2PendingClear *c=[X2PendingClear new];
        c.texture=target; c.level=mip; c.slice=slice;
        c.color=MTLClearColorMake(color[0],color[1],color[2],color[3]);
        return clear_now_or_later(c);
    }
}
static int clear_depth(void *handle, uint32_t sub, uint32_t flags, float depth, uint8_t stencil)
{
    BACKEND_LOCK;
    @autoreleasepool {
        X2MetalResource *r=(__bridge X2MetalResource *)handle;
        if (!is_depth(r.texture) || (flags&~3u)) return failed("invalid depth/stencil clear");
        if (!(flags&1) && (!(flags&2) || !has_stencil(r.texture))) return 1;
        MTLOrigin origin; MTLSize size;
        if (!texture_region(r,sub,NULL,&origin,&size)) return 0;
        NSUInteger mip,slice; subresource(r,sub,&mip,&slice);
        if (!(depth>=0)) depth=0; if (depth>1) depth=1;
        if (is_depth24(r)) depth=x2_depth24_float(x2_depth24_encode(depth));
        X2PendingClear *c=[X2PendingClear new];
        c.texture=r.texture; c.level=mip; c.slice=slice; c.depth=YES;
        c.flags=flags&(has_stencil(r.texture)?3u:1u); c.depthValue=depth; c.stencil=stencil;
        r.contentVersion++;
        return clear_now_or_later(c);
    }
}
static id<MTLLibrary> builtin_library(void)
{
    static id<MTLLibrary> library;
    if (!library) {
        NSURL *url=[[NSBundle mainBundle] URLForResource:@"x2_builtin" withExtension:@"metallib" subdirectory:@"shaders"];
        NSError *error=nil;
        if (url) library=[g_device newLibraryWithURL:url error:&error];
        if (!library) failed(error.localizedDescription.UTF8String ?: "offline Metal support library is missing");
    }
    return library;
}
static id<MTLRenderPipelineState> present_pipeline(void)
{
    if (g_present_pipeline) return g_present_pipeline;
    id<MTLLibrary> library=builtin_library();
    if (!library) return nil;
    NSError *error=nil;
    MTLRenderPipelineDescriptor *pipeline=[MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction=[library newFunctionWithName:@"x2_present_vs"];
    pipeline.fragmentFunction=[library newFunctionWithName:@"x2_present_ps"];
    if (!pipeline.vertexFunction || !pipeline.fragmentFunction) { failed("offline presentation entry is missing"); return nil; }
    pipeline.colorAttachments[0].pixelFormat=MTLPixelFormatBGRA8Unorm;
    g_present_pipeline=[g_device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    if (!g_present_pipeline) failed(error.localizedDescription.UTF8String ?: "presentation pipeline could not compile");
    return g_present_pipeline;
}
static int present(void *handle, uint32_t interval)
{
    BACKEND_LOCK;
    pp_frame();
    static uint64_t frames, last_ns, last_submit_ns, last_submits, last_builds;
    static uint64_t present_count, pso_reported, passes_seen, clears_seen, merged_seen;
    if (present_count%600==599) {
        fprintf(stderr,"x2 Metal: per frame render passes %.1f, clear passes %.1f, clears merged %.1f (defer=%d) backbuffer %lux%lu\n",
                (g_render_passes-passes_seen)/600.0,(g_clear_passes-clears_seen)/600.0,(g_clears_merged-merged_seen)/600.0,
                (int)defer_clears(),(unsigned long)((__bridge X2MetalResource *)handle).texture.width,
                (unsigned long)((__bridge X2MetalResource *)handle).texture.height);
        passes_seen=g_render_passes; clears_seen=g_clear_passes; merged_seen=g_clears_merged;
        fprintf(stderr,"x2 Metal: per frame binding sets %.1f, repeated bindings skipped %.1f\n",g_rc_sets/600.0,g_rc_skips/600.0);
        fprintf(stderr,"x2 Metal: per frame occlusion results read %.1f, no draw %.1f, zero %.1f, 1..16 samples %.1f\n",g_occ_reads/600.0,g_occ_nodraw/600.0,g_occ_zero/600.0,g_occ_small/600.0);
        fprintf(stderr,"x2 Metal: per frame attachment MB load %.1f store %.1f; untouched depth %.1f MB in %.1f passes, unwritten colors %.1f MB in %.1f passes\n",
                g_att_load/6e8,g_att_store/6e8,g_att_idle_depth/6e8,g_att_idle_depth_n/600.0,g_att_idle_color/6e8,g_att_idle_color_n/600.0);
        g_att_load=g_att_store=g_att_idle_depth=g_att_idle_color=g_att_idle_depth_n=g_att_idle_color_n=0;
        g_rc_sets=g_rc_skips=0; g_occ_reads=g_occ_zero=g_occ_small=g_occ_nodraw=0;
        uint64_t com_ns, com_n;
        x2_com_contention(&com_ns, &com_n);
        fprintf(stderr,"x2 Metal: per frame lock waits: backend %.2f ms (%.1f), COM table %.2f ms (%.1f)\n",
                g_backend_contended_ns/6e8,g_backend_contended_n/600.0,com_ns/6e8,com_n/600.0);
        g_backend_contended_ns=g_backend_contended_n=0;
        /* Top pass-break sites since the last report (line.sub: at the draw
         * site 1 = other depth, 2 = other mip/slice, 3 = other colors). */
        char text[512]; int at=0;
        for (int k=0;k<10;k++) {
            unsigned best=0;
            for (unsigned i=1;i<X2_BREAK_LINES*4;i++) if (g_break_count[i]>g_break_count[best]) best=i;
            if (!g_break_count[best]) break;
            at+=snprintf(text+at,sizeof text-at," %u.%u=%.1f",best/4,best%4,g_break_count[best]/600.0);
            g_break_count[best]=0;
            if (at>=(int)sizeof text) break;
        }
        memset(g_break_count,0,sizeof g_break_count);
        fprintf(stderr,"x2 Metal: pass breaks per frame by line:%s\n",at?text:" none");
    }
    if (++present_count%600==0 && g_pso_count!=pso_reported) {
        fprintf(stderr,"x2 Metal: PSO created %llu, compile total %.1f ms\n",
                (unsigned long long)g_pso_count,g_pso_ns/1e6);
        pso_reported=g_pso_count;
        pso_save();
    }
    X2_ENV_ONCE(trace, "X2_GFX_TRACE");
    if (trace && trace[0]=='1' && ++frames%60==0) {
        uint64_t now=now_ns();
        if (last_ns) fprintf(stderr,"x2 Metal: commits/frame=%.1f GPU wait share=%.0f%% pipelines built=%llu total=%lu\n",
                             (double)(g_submits-last_submits)/60.0,100.0*(double)(g_submit_ns-last_submit_ns)/(double)(now-last_ns),
                             (unsigned long long)(g_pipeline_builds-last_builds),(unsigned long)g_pipelines.count);
        if (last_ns) fprintf(stderr,"x2 Metal: draw ms/frame checks=%.1f pipeline=%.1f views=%.1f encoder=%.1f bind+draw=%.1f lock=%.1f\n",
                             g_phase_ns[0]/6e7,g_phase_ns[1]/6e7,g_phase_ns[2]/6e7,g_phase_ns[3]/6e7,g_phase_ns[4]/6e7,g_lock_wait_ns/6e7);
        memset(g_phase_ns,0,sizeof g_phase_ns); g_lock_wait_ns=0;
        last_ns=now; last_submit_ns=g_submit_ns; last_submits=g_submits; last_builds=g_pipeline_builds;
    }
    @autoreleasepool {
        X2MetalResource *r = (__bridge X2MetalResource *)handle;
        if (!g_layer) return failed("Metal layer is not attached");
        if (!r.texture || r.texture.textureType!=MTLTextureType2D || r.texture.sampleCount!=1)
            return failed("presentation requires a single-sample 2D backbuffer");
        MTLPixelFormat format=r.texture.pixelFormat;
        if (format!=MTLPixelFormatBGRA8Unorm && format!=MTLPixelFormatBGRA8Unorm_sRGB &&
            format!=MTLPixelFormatRGBA8Unorm && format!=MTLPixelFormatRGBA8Unorm_sRGB)
            return failed("presentation currently supports RGBA8/BGRA8 backbuffers");
        g_layer.drawableSize = CGSizeMake(r.texture.width, r.texture.height);
        BOOL measure = x2_perf_get_mode() == X2_PERF_FULL;
        uint64_t drawable_start=measure ? now_ns() : 0;
        id<CAMetalDrawable> drawable = [g_layer nextDrawable];
        if (measure) g_perf_gpu.wait_ns[X2_SYNC_DRAWABLE]+=now_ns()-drawable_start;
        if (!drawable) return failed("Metal drawable unavailable (application may be in background)");
        flush_clears();
        end_render();
        id<MTLCommandBuffer> cmd = command(); if (!cmd) return failed("could not allocate Metal command buffer");
        if (format==g_layer.pixelFormat) {
            id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
            if (!blit) return failed("could not allocate Metal blit encoder");
            [blit copyFromTexture:r.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                  sourceSize:MTLSizeMake(r.texture.width,r.texture.height,1) toTexture:drawable.texture
            destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
            [blit endEncoding];
        } else {
            id<MTLTexture> source=r.texture;
            /* Present scans out stored values. Avoid an sRGB decode while
             * reading a gamma-encoded backbuffer into the linear UNORM layer. */
            MTLPixelFormat linear=format==MTLPixelFormatBGRA8Unorm_sRGB?MTLPixelFormatBGRA8Unorm:
                format==MTLPixelFormatRGBA8Unorm_sRGB?MTLPixelFormatRGBA8Unorm:format;
            if (linear!=format) { view_format_check(source,linear,"present"); source=[source newTextureViewWithPixelFormat:linear]; }
            if (!source) return failed("presentation linear texture view could not be created");
            id<MTLRenderPipelineState> pipeline=present_pipeline(); if (!pipeline) return 0;
            MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture=drawable.texture;
            pass.colorAttachments[0].loadAction=MTLLoadActionDontCare;
            pass.colorAttachments[0].storeAction=MTLStoreActionStore;
            id<MTLRenderCommandEncoder> encoder=[cmd renderCommandEncoderWithDescriptor:pass];
            if (!encoder) return failed("presentation render encoder could not be created");
            [encoder setRenderPipelineState:pipeline]; [encoder setFragmentTexture:source atIndex:0];
            [encoder setViewport:(MTLViewport){0,0,(double)source.width,(double)source.height,0,1}];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encoder endEncoding];
        }
#if TARGET_OS_SIMULATOR
        (void)interval; [cmd presentDrawable:drawable];   /* pc-nojit-ios: not available in the Simulator */
#else
        if (interval) [cmd presentDrawable:drawable afterMinimumDuration:(double)interval/60.0];
        else [cmd presentDrawable:drawable];
#endif
        if (!flush(NO, X2_SYNC_PRESENT)) return 0;
        /* Keep at most two frames queued ahead of the GPU.  X2_FRAMES_IN_FLIGHT=1
         * (diagnostic) waits for each frame before the next starts: content
         * that changes with it was overwritten while the GPU still read it. */
        [g_frames addObject:cmd];
        X2_ENV_ONCE(in_flight_env, "X2_FRAMES_IN_FLIGHT");
        NSUInteger in_flight=in_flight_env && in_flight_env[0]>='1' && in_flight_env[0]<='3' ? (NSUInteger)(in_flight_env[0]-'0') : 3;
        while (g_frames.count>in_flight-1) {
            uint64_t start=now_ns(); [g_frames[0] waitUntilCompleted];
            uint64_t elapsed=now_ns()-start;
            g_submit_ns+=elapsed;
            if (measure) g_perf_gpu.wait_ns[X2_SYNC_FRAME_QUEUE]+=elapsed;
            [g_frames removeObjectAtIndex:0];
        }
        if (!command_error()) return 0;
        if (g_readback_trace) ++g_readback_frame;
        return 1;
    }
}
static NSString *shader_key(const void *dxbc, size_t length)
{
    if (length>UINT32_MAX) { failed("DXBC is too large"); return nil; }
    unsigned char digest[CC_SHA256_DIGEST_LENGTH]; CC_SHA256(dxbc,(CC_LONG)length,digest);
    char key[65]; for (unsigned i=0;i<sizeof digest;i++) snprintf(key+2*i,3,"%02x",digest[i]);
    return [NSString stringWithUTF8String:key];
}
/* Offline shaders ship either as shaders/<key>.metallib + .json, or packed in
 * shaders/x2_shaders.pack (one file keeps signing and installation fast):
 * "X2SP", version 1, count, then per entry a 64-byte hex key and u64 offset /
 * u32 size for the library and for the metadata, all little-endian. */
static NSData *g_pack;
static NSDictionary *g_pack_index;   /* key -> @[lib offset, lib size, json offset, json size] */
static void open_pack(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSURL *url=[[NSBundle mainBundle] URLForResource:@"x2_shaders" withExtension:@"pack" subdirectory:@"shaders"];
        NSData *data=url?[NSData dataWithContentsOfURL:url options:NSDataReadingMappedAlways error:NULL]:nil;
        const uint8_t *p=data.bytes; uint32_t version=0, count=0;
        if (data.length<12 || memcmp(p,"X2SP",4)) return;
        memcpy(&version,p+4,4); memcpy(&count,p+8,4);
        if (version!=1 || count>(data.length-12)/88) return;
        NSMutableDictionary *index=[NSMutableDictionary dictionaryWithCapacity:count];
        for (uint32_t i=0;i<count;i++) {
            const uint8_t *e=p+12+88ull*i; uint64_t lib,json; uint32_t libSize,jsonSize;
            memcpy(&lib,e+64,8); memcpy(&libSize,e+72,4); memcpy(&json,e+76,8); memcpy(&jsonSize,e+84,4);
            if (lib>data.length || libSize>data.length-lib || json>data.length || jsonSize>data.length-json) return;
            NSString *key=[[NSString alloc] initWithBytes:e length:64 encoding:NSASCIIStringEncoding];
            if (key) index[key]=@[@(lib),@(libSize),@(json),@(jsonSize)];
        }
        g_pack=data; g_pack_index=index;
    });
}
static NSData *packed(NSString *key, BOOL library)
{
    open_pack();
    NSArray *entry=g_pack_index[key]; if (!entry) return nil;
    NSUInteger at=library?0:2;
    return [g_pack subdataWithRange:NSMakeRange([entry[at] unsignedLongLongValue],[entry[at+1] unsignedIntValue])];
}
static NSDictionary *shader_interface(NSString *key)
{
    NSURL *url=[[NSBundle mainBundle] URLForResource:key withExtension:@"json" subdirectory:@"shaders"];
    NSData *data=url?[NSData dataWithContentsOfURL:url]:packed(key,NO);
    id metadata=data?[NSJSONSerialization JSONObjectWithData:data options:0 error:NULL]:nil;
    NSDictionary *interface=[metadata isKindOfClass:NSDictionary.class]?metadata[@"interface"]:nil;
    if (![interface isKindOfClass:NSDictionary.class] || [interface[@"abi_version"] unsignedIntValue]!=2 ||
        ![interface[@"inputs"] isKindOfClass:NSArray.class] || ![interface[@"outputs"] isKindOfClass:NSArray.class]) {
        snprintf(g_error,sizeof g_error,"offline shader metadata missing or incompatible: %s",key.UTF8String);
        return nil;
    }
    return interface;
}
static void *load_shader(const void *dxbc, size_t length, uint32_t stage)
{
    @autoreleasepool {
        /* 9 = vertex, 13 = pixel, 14 = compute (D3D11 front-end object kinds). */
        if (stage != 9 && stage != 13 && stage != 14) { failed("only vertex, pixel and compute shaders are implemented"); return NULL; }
        NSString *key=shader_key(dxbc,length); if (!key) return NULL;
        NSDictionary *interface=shader_interface(key);
        if (!interface) {
            /* Bring-up: preserve the exact bytecode the pack lacks so the
             * offline pipeline can translate it (the plain dump can miss
             * shaders created late in startup). */
            const char *home=getenv("HOME");
            if (home) {
                char dir[1024], path[1200];
                snprintf(dir,sizeof dir,"%s/Documents/shader_missed",home);
                mkdir(dir,0755);
                snprintf(path,sizeof path,"%s/%s.dxbc",dir,key.UTF8String);
                FILE *f=fopen(path,"wb");
                if (f) { fwrite(dxbc,1,length,f); fclose(f); }
            }
            return NULL;
        }
        if (![interface[@"stage"] isEqualToString:stage==9?@"vs":stage==13?@"ps":@"cs"]) { failed("shader metadata stage mismatch"); return NULL; }
        NSURL *url = [[NSBundle mainBundle] URLForResource:key
                                           withExtension:@"metallib" subdirectory:@"shaders"];
        /* Bring-up fallback when no offline Metal compiler is available: ship
         * the equivalent MSL source and let Metal compile it on device.  This
         * is GPU shader compilation, not host CPU code generation. */
        NSURL *metalURL = [[NSBundle mainBundle] URLForResource:key
                                                 withExtension:@"metal" subdirectory:@"shaders"];
        NSData *packedLibrary=url?nil:packed(key,YES);
        if (!url && !packedLibrary && !metalURL) { snprintf(g_error,sizeof g_error,"offline shader cache missing: %s",key.UTF8String); return NULL; }
        NSError *error = nil; X2MetalShader *s = [X2MetalShader new];
        s.interface=interface;
        s.key=key; s.serial=++g_object_serial;
        NSMutableData *table=[NSMutableData data];
        for (NSDictionary *binding in interface[@"bindings"]) {
            x2_binding b={0}; NSString *kind=binding[@"kind"];
            b.slot=[binding[@"d3d_slot"] unsignedIntValue]; b.metal=[binding[@"metal_slot"] unsignedIntValue];
            if ([kind isEqualToString:@"cbv"]) {
                if (b.slot>=14 || b.metal>=31) { failed("invalid constant buffer metadata"); return NULL; }
                b.kind=X2_BIND_CBV; b.size=[binding[@"size"] unsignedIntValue];
            } else if ([kind isEqualToString:@"srv_texture"]) {
                if (b.slot>=128 || b.metal>=128) { failed("invalid texture metadata"); return NULL; }
                if (!binding[@"depth"]) { failed("shader texture typing metadata is missing; rebuild shaders"); return NULL; }
                b.kind=X2_BIND_SRV; b.depth=[binding[@"depth"] boolValue];
                b.dimension=binding[@"dimension"]?[binding[@"dimension"] unsignedIntValue]:4;
                NSString *sampled=binding[@"sampled"];
                b.sampled=[sampled isEqualToString:@"float"]?X2_SAMPLED_FLOAT:[sampled isEqualToString:@"int"]?X2_SAMPLED_INT:
                          [sampled isEqualToString:@"uint"]?X2_SAMPLED_UINT:0;
            } else if ([kind isEqualToString:@"srv_buffer"]) {
                if (b.slot>=128 || b.metal>=128) { failed("invalid buffer SRV metadata"); return NULL; }
                NSString *sampled=binding[@"sampled"];
                b.sampled=[sampled isEqualToString:@"float"]?X2_SAMPLED_FLOAT:[sampled isEqualToString:@"int"]?X2_SAMPLED_INT:
                          [sampled isEqualToString:@"uint"]?X2_SAMPLED_UINT:0;
                if (!b.sampled) { failed("shader buffer typing metadata is missing; rebuild shaders"); return NULL; }
                b.kind=X2_BIND_SRV_BUFFER;
            } else if ([kind isEqualToString:@"sampler"]) {
                if (b.slot>=16 || b.metal>=16) { failed("invalid sampler metadata"); return NULL; }
                b.kind=X2_BIND_SAMPLER;
            } else if ([kind isEqualToString:@"uav_texture"] || [kind isEqualToString:@"uav_buffer"]) {
                if (stage!=14 || b.slot>=8 || b.metal>=128) { failed("invalid UAV metadata"); return NULL; }
                BOOL buffer=[kind isEqualToString:@"uav_buffer"];
                b.kind=buffer?X2_BIND_UAV_BUFFER:X2_BIND_UAV_TEXTURE;
                b.dimension=buffer?1:[binding[@"dimension"] unsignedIntValue];
                NSString *sampled=binding[@"sampled"];
                b.sampled=[sampled isEqualToString:@"float"]?X2_SAMPLED_FLOAT:[sampled isEqualToString:@"int"]?X2_SAMPLED_INT:
                          [sampled isEqualToString:@"uint"]?X2_SAMPLED_UINT:0;
                if (!b.sampled) { failed("UAV typing metadata is missing; rebuild shaders"); return NULL; }
                b.atomic=binding[@"atomic_slot"]?[binding[@"atomic_slot"] unsignedIntValue]:UINT32_MAX;
                if (b.atomic!=UINT32_MAX && (!buffer || b.atomic>=31)) { failed("invalid UAV atomic buffer metadata"); return NULL; }
            } else { failed("unsupported shader binding metadata"); return NULL; }
            [table appendBytes:&b length:sizeof b];
        }
        s.bindings=table;
        if (metalURL) {
            NSString *source=[NSString stringWithContentsOfURL:metalURL encoding:NSUTF8StringEncoding error:&error];
            if (source) s.library=[g_device newLibraryWithSource:source options:nil error:&error];
        } else if (url) s.library = [g_device newLibraryWithURL:url error:&error];
        else {
            /* The block keeps the mapped pack alive for the dispatch data. */
            NSData *keep=packedLibrary;
            dispatch_data_t bytes=dispatch_data_create(keep.bytes,keep.length,NULL,^{ (void)keep; });
            s.library = [g_device newLibraryWithData:bytes error:&error];
        }
        if (!s.library) { failed(error.localizedDescription.UTF8String ?: "could not load metallib"); return NULL; }
        s.function = [s.library newFunctionWithName:@"main0"];
        MTLFunctionType expected = stage == 9 ? MTLFunctionTypeVertex : stage == 13 ? MTLFunctionTypeFragment : MTLFunctionTypeKernel;
        if (!s.function || s.function.functionType != expected) { failed("offline shader stage mismatch"); return NULL; }
        if (stage == 14) {
            /* Metal takes the D3D [numthreads] size from the host at dispatch. */
            NSArray *tg=interface[@"threadgroup"];
            if (![tg isKindOfClass:NSArray.class] || tg.count!=3) { failed("compute shader metadata has no threadgroup size"); return NULL; }
            s.threadgroup=MTLSizeMake([tg[0] unsignedIntegerValue],[tg[1] unsignedIntegerValue],[tg[2] unsignedIntegerValue]);
            pso_init();
            MTLComputePipelineDescriptor *cd=[MTLComputePipelineDescriptor new];
            cd.computeFunction=s.function;
            if (g_pso_archive) cd.binaryArchives=@[g_pso_archive];
            uint64_t t0=now_ns();
            s.computePipeline=[g_device newComputePipelineStateWithDescriptor:cd options:MTLPipelineOptionNone reflection:nil error:&error];
            g_pso_ns+=now_ns()-t0; g_pso_count++;
            if (s.computePipeline && g_pso_harvest && [g_pso_harvest addComputePipelineFunctionsWithDescriptor:cd error:nil]) g_pso_harvested++;
            if (!s.computePipeline) { failed(error.localizedDescription.UTF8String ?: "compute pipeline creation failed"); return NULL; }
            if (s.threadgroup.width*s.threadgroup.height*s.threadgroup.depth>s.computePipeline.maxTotalThreadsPerThreadgroup) {
                failed("compute threadgroup exceeds the device limit"); return NULL;
            }
            return (void *)CFBridgingRetain(s);
        }
        NSString *depth24=stage==9 && [interface[@"depth24_passthrough"] boolValue]?@"x2_depth24_passthrough":interface[@"depth24_entry"];
        if (depth24) {
            s.depth24Function=[s.library newFunctionWithName:depth24];
            if (!s.depth24Function || s.depth24Function.functionType!=MTLFunctionTypeFragment) {
                failed("offline D24 shader entry is missing or incompatible"); return NULL;
            }
        }
        if (interface[@"dual_source_entry"]) {
            s.dualSourceFunction=[s.library newFunctionWithName:interface[@"dual_source_entry"]];
            if (!s.dualSourceFunction || s.dualSourceFunction.functionType!=MTLFunctionTypeFragment) {
                failed("offline dual-source shader entry is missing or incompatible"); return NULL;
            }
        }
        if (interface[@"dual_source_depth24_entry"]) {
            s.dualSourceDepth24Function=[s.library newFunctionWithName:interface[@"dual_source_depth24_entry"]];
            if (!s.dualSourceDepth24Function || s.dualSourceDepth24Function.functionType!=MTLFunctionTypeFragment) {
                failed("offline D24 dual-source shader entry is missing or incompatible"); return NULL;
            }
        }
        return (void *)CFBridgingRetain(s);
    }
}
/* DXGI_FORMAT values used by D3D11 input layouts.  Scaleform UI meshes use
 * 16-bit signed and unorm components (14/38/35), which the first bring-up
 * mapping missed and therefore dropped their draws. */
static MTLVertexFormat vertex_format(uint32_t format)
{
    switch (format) {
    case 2:return MTLVertexFormatFloat4;
    case 3:return MTLVertexFormatUInt4;
    case 4:return MTLVertexFormatInt4;
    case 6:return MTLVertexFormatFloat3;
    case 7:return MTLVertexFormatUInt3;
    case 8:return MTLVertexFormatInt3;
    case 10:return MTLVertexFormatHalf4;
    case 11:return MTLVertexFormatUShort4Normalized;
    case 12:return MTLVertexFormatUShort4;
    case 13:return MTLVertexFormatShort4Normalized;
    case 14:return MTLVertexFormatShort4;
    case 16:return MTLVertexFormatFloat2;
    case 17:return MTLVertexFormatUInt2;
    case 18:return MTLVertexFormatInt2;
    case 24:return MTLVertexFormatUInt1010102Normalized;
    case 26:return MTLVertexFormatFloatRG11B10;
    case 28:case 29:return MTLVertexFormatUChar4Normalized;
    case 30:return MTLVertexFormatUChar4;
    case 31:return MTLVertexFormatChar4Normalized;
    case 32:return MTLVertexFormatChar4;
    case 34:return MTLVertexFormatHalf2;
    case 35:return MTLVertexFormatUShort2Normalized;
    case 36:return MTLVertexFormatUShort2;
    case 37:return MTLVertexFormatShort2Normalized;
    case 38:return MTLVertexFormatShort2;
    case 41:return MTLVertexFormatFloat;
    case 42:return MTLVertexFormatUInt;
    case 43:return MTLVertexFormatInt;
    case 49:return MTLVertexFormatUChar2Normalized;
    case 50:return MTLVertexFormatUChar2;
    case 51:return MTLVertexFormatChar2Normalized;
    case 52:return MTLVertexFormatChar2;
    /* 53 R16_TYPELESS, 55 D16_UNORM and 60 R8_TYPELESS are not input-assembler
     * formats; the single-channel 16/8-bit formats start at 56 and 61. */
    case 54:return MTLVertexFormatHalf;
    case 56:return MTLVertexFormatUShortNormalized;
    case 57:return MTLVertexFormatUShort;
    case 58:return MTLVertexFormatShortNormalized;
    case 59:return MTLVertexFormatShort;
    case 61:return MTLVertexFormatUCharNormalized;
    case 62:return MTLVertexFormatUChar;
    case 63:return MTLVertexFormatCharNormalized;
    case 64:return MTLVertexFormatChar;
    case 87:case 88:case 91:case 93:return MTLVertexFormatUChar4Normalized_BGRA;
    default:return MTLVertexFormatInvalid;
    }
}
static unsigned vertex_bytes(uint32_t format)
{
    switch (format) {
    case 2:case 3:case 4:return 16;
    case 6:case 7:case 8:return 12;
    case 10:case 11:case 12:case 13:case 14:case 16:case 17:case 18:return 8;
    case 49:case 50:case 51:case 52:case 54:case 56:case 57:case 58:case 59:return 2;
    case 61:case 62:case 63:case 64:return 1;
    default:return 4;
    }
}
static void *create_layout(const void *dxbc, size_t length, const x2_gpu_input_element *elements, uint32_t count)
{
    @autoreleasepool {
        x2_dxbc_input inputs[32]; uint32_t n=0;
        const char *error=x2_dxbc_inputs(dxbc,length,inputs,32,&n);
        if (error) { failed(error); return NULL; }
        NSMutableArray *attributes=[NSMutableArray array];
        for (uint32_t index=0;index<n;index++) {
            NSString *semantic=[NSString stringWithUTF8String:inputs[index].semantic];
            if (!semantic) { failed("invalid DXBC input semantic encoding"); return NULL; }
            NSDictionary *input=@{@"semantic":semantic,
                @"index":@(inputs[index].index),@"attribute":@(inputs[index].attribute)};
            const x2_gpu_input_element *e=NULL;
            for (uint32_t i=0;i<count;i++) {
                NSString *name=[NSString stringWithUTF8String:elements[i].semantic];
                if (name && [name caseInsensitiveCompare:input[@"semantic"]]==NSOrderedSame && elements[i].index==[input[@"index"] unsignedIntValue]) {
                    if (e) { failed("duplicate vertex input semantic"); return NULL; } e=elements+i;
                }
            }
            /* D3D11 supplies zero for inputs the layout omits; the MSL only
             * declares attributes the shader actually consumes. */
            if (!e) continue;
            if (e->input_class>1 || (!e->input_class && e->step_rate) || e->slot>=32 || vertex_format(e->format)==MTLVertexFormatInvalid) {
                snprintf(g_error,sizeof g_error,"unsupported vertex input: format=%u slot=%u class=%u rate=%u",e->format,e->slot,e->input_class,e->step_rate); return NULL;
            }
            for (NSDictionary *prior in attributes) if ([prior[@"slot"] unsignedIntValue]==e->slot &&
                ([prior[@"class"] unsignedIntValue]!=e->input_class || [prior[@"rate"] unsignedIntValue]!=e->step_rate)) {
                failed("input slot has inconsistent instance classification or rate"); return NULL;
            }
            [attributes addObject:@{@"attribute":input[@"attribute"],@"semantic":input[@"semantic"],@"index":input[@"index"],
                @"slot":@(e->slot),@"format":@(e->format),@"offset":@(e->offset),@"class":@(e->input_class),@"rate":@(e->step_rate)}];
        }
        X2MetalLayout *layout=[X2MetalLayout new]; layout.elements=attributes; layout.serial=++g_object_serial;
        for (NSDictionary *e in attributes) layout.slotMask|=1u<<[e[@"slot"] unsignedIntValue];
        return (void *)CFBridgingRetain(layout);
    }
}
static MTLSamplerAddressMode address_mode(uint32_t mode)
{
    switch (mode) {
    case 1:return MTLSamplerAddressModeRepeat;
    case 2:return MTLSamplerAddressModeMirrorRepeat;
    case 3:return MTLSamplerAddressModeClampToEdge;
    default:return (MTLSamplerAddressMode)-1;
    }
}
static void *create_sampler(const x2_gpu_sampler_desc *d)
{
    @autoreleasepool {
        /* Be permissive: the game uses extended filter combinations for some
         * post effects.  Unknown bits are ignored and unknown address modes
         * clamp; a working sampler is always better than a null state during
         * bring-up (draws are skipped anyway until the shader pack exists). */
        BOOL comparison=(d->filter&0x80)!=0;
        MTLSamplerAddressMode au=address_mode(d->address_u), av=address_mode(d->address_v), aw=address_mode(d->address_w);
        if (au==(MTLSamplerAddressMode)-1) au=MTLSamplerAddressModeClampToEdge;
        if (av==(MTLSamplerAddressMode)-1) av=MTLSamplerAddressModeClampToEdge;
        if (aw==(MTLSamplerAddressMode)-1) aw=MTLSamplerAddressModeClampToEdge;
        MTLSamplerDescriptor *desc=[MTLSamplerDescriptor new];
        desc.minFilter=(d->filter&0x10)?MTLSamplerMinMagFilterLinear:MTLSamplerMinMagFilterNearest;
        desc.magFilter=(d->filter&4)?MTLSamplerMinMagFilterLinear:MTLSamplerMinMagFilterNearest;
        desc.mipFilter=(d->filter&1)?MTLSamplerMipFilterLinear:MTLSamplerMipFilterNearest;
        desc.maxAnisotropy=(d->filter&0x40)?MAX((NSUInteger)1,d->anisotropy):1;
        desc.compareFunction=comparison&&d->comparison>=1&&d->comparison<=8
            ?(MTLCompareFunction)(d->comparison-1):MTLCompareFunctionNever;
        desc.sAddressMode=au; desc.tAddressMode=av; desc.rAddressMode=aw;
        desc.lodMinClamp=d->min_lod; desc.lodMaxClamp=d->max_lod;
        X2MetalSampler *s=[X2MetalSampler new]; s.sampler=[g_device newSamplerStateWithDescriptor:desc];
        if (!s.sampler) { failed("Metal sampler creation failed"); return NULL; }
        return (void *)CFBridgingRetain(s);
    }
}
/* D3D11 defines every read through a null SRV as zero in all components,
 * alpha included. Metal needs a texture of the declared type, so a cleared
 * RGBA texture of the matching dimension and component type stands in. */
static id<MTLTexture> null_texture(uint32_t dimension, uint8_t sampled)
{
    NSNumber *key=@(dimension*4+sampled);
    id<MTLTexture> cached=g_null_textures[key]; if (cached) return cached;
    MTLTextureDescriptor *td=[MTLTextureDescriptor new]; NSUInteger slices=1;
    switch (dimension) {
    case 2:td.textureType=MTLTextureType1D; break; case 3:td.textureType=MTLTextureType1DArray; break;
    case 4:td.textureType=MTLTextureType2D; break; case 5:td.textureType=MTLTextureType2DArray; break;
    case 8:td.textureType=MTLTextureType3D; break;
    case 9:td.textureType=MTLTextureTypeCube; slices=6; break; case 10:td.textureType=MTLTextureTypeCubeArray; slices=6; break;
    default:failed("null SRV of a multisampled dimension is not implemented"); return nil;
    }
    if (sampled==X2_SAMPLED_FLOAT) td.pixelFormat=MTLPixelFormatRGBA8Unorm;
    else if (sampled==X2_SAMPLED_UINT) td.pixelFormat=MTLPixelFormatRGBA8Uint;
    else if (sampled==X2_SAMPLED_INT) td.pixelFormat=MTLPixelFormatRGBA8Sint;
    else { failed("shader texture component metadata is missing; rebuild shaders"); return nil; }
    td.width=td.height=td.depth=1; td.usage=MTLTextureUsageShaderRead; td.storageMode=MTLStorageModeShared;
    id<MTLTexture> texture=[g_device newTextureWithDescriptor:td];
    if (!texture) { failed("null SRV texture allocation failed"); return nil; }
    static const uint8_t zero[4];
    for (NSUInteger slice=0;slice<slices;slice++)
        [texture replaceRegion:MTLRegionMake3D(0,0,0,1,1,1) mipmapLevel:0 slice:slice withBytes:zero bytesPerRow:4 bytesPerImage:4];
    g_null_textures[key]=texture; return texture;
}
/* A D3D11 read through a null buffer SRV returns zero. Metal needs a texture
 * buffer of the declared component type; one cleared texel suffices because
 * out-of-range reads clamp or return zero. */
static id<MTLTexture> null_buffer_texture(uint8_t sampled)
{
    NSNumber *key=@(sampled);
    id<MTLTexture> cached=g_null_buffers[key]; if (cached) return cached;
    MTLPixelFormat format=sampled==X2_SAMPLED_UINT?MTLPixelFormatR32Uint:
                          sampled==X2_SAMPLED_INT?MTLPixelFormatR32Sint:MTLPixelFormatR32Float;
    MTLTextureDescriptor *td=[MTLTextureDescriptor new];
    td.textureType=MTLTextureTypeTextureBuffer; td.pixelFormat=format;
    td.width=1; td.height=1; td.depth=1; td.usage=MTLTextureUsageShaderRead;
    td.storageMode=MTLStorageModeShared;
    id<MTLBuffer> zero=[g_device newBufferWithLength:16 options:MTLResourceStorageModeShared];
    if (!zero) { failed("null buffer SRV allocation failed"); return nil; }
    memset(zero.contents,0,16);
    /* A texture buffer's bytesPerRow is its width times the texel size. */
    id<MTLTexture> texture=[zero newTextureWithDescriptor:td offset:0 bytesPerRow:4];
    if (!texture) { failed("null buffer SRV texture allocation failed"); return nil; }
    g_null_buffers[key]=texture; return texture;
}
/* Structured and raw SRVs are exposed to SPIR-V as R32 texel buffers. The
 * D3D view's FirstElement is in elements; the shader addresses bytes relative
 * to that base, so the texel buffer starts at FirstElement * stride. Views
 * share the MTLBuffer storage and are cached per resource. */
static id<MTLTexture> buffer_texture_for_view(X2MetalResource *r, const x2_gpu_texture_view *view, uint8_t sampled)
{
    if (!r.buffer) { failed("buffer SRV resource has no Metal storage"); return nil; }
    uint32_t stride=r.desc.stride?r.desc.stride:4;
    if (stride&3u) { failed("structured buffer stride is not four-byte aligned"); return nil; }
    NSUInteger offset=(NSUInteger)view->first_mip*stride;
    if (offset>r.buffer.length) { failed("buffer SRV first element exceeds the buffer"); return nil; }
    NSUInteger texels=(r.buffer.length-offset)/4;
    if (texels>UINT32_MAX) texels=UINT32_MAX;
    if (!texels) { failed("empty buffer SRV"); return nil; }
    MTLPixelFormat format=sampled==X2_SAMPLED_UINT?MTLPixelFormatR32Uint:
                          sampled==X2_SAMPLED_INT?MTLPixelFormatR32Sint:MTLPixelFormatR32Float;
    /* Integer key: offset, format (< 256), sampled type (< 4); bit 11 marks UAVs. */
    uint64_t packed=(uint64_t)offset<<12 | (uint64_t)format<<2 | sampled;
    if (r->bufTexture && r->bufTexKey==packed) return r->bufTexture;
    NSNumber *key=@(packed);
    if (!r.bufferTextures) r.bufferTextures=[NSMutableDictionary dictionary];
    id<MTLTexture> cached=r.bufferTextures[key];
    if (cached) { r->bufTexKey=packed; r->bufTexture=cached; return cached; }
    /* Metal validates texture buffers with an assertion, not an error return:
     * the offset must meet the device's alignment for the format, and
     * bytesPerRow must be the whole row (width x 4 bytes for R32). */
    NSUInteger align=[g_device minimumTextureBufferAlignmentForPixelFormat:format];
    if (align && offset%align) { failed("buffer SRV first element is not aligned for a Metal texture buffer"); return nil; }
    MTLTextureDescriptor *td=[MTLTextureDescriptor new];
    td.textureType=MTLTextureTypeTextureBuffer; td.pixelFormat=format;
    td.width=texels; td.height=1; td.depth=1; td.usage=MTLTextureUsageShaderRead;
    td.storageMode=r.buffer.storageMode;
    id<MTLTexture> texture=[r.buffer newTextureWithDescriptor:td offset:offset bytesPerRow:texels*4];
    if (!texture) { failed("buffer texture view creation failed"); return nil; }
    r.bufferTextures[key]=texture; r->bufTexKey=packed; r->bufTexture=texture; return texture;
}
static void trace_substitute(X2MetalShader *shader, BOOL vertex, const char *kind, uint32_t slot, const char *detail)
{
    X2_ENV_ONCE(trace, "X2_GFX_TRACE");
    if (!trace) return;
    NSArray *key=@[shader.key,@(vertex),@(kind),@(slot)];
    if ([g_null_traced containsObject:key]) return;
    [g_null_traced addObject:key];
    fprintf(stderr,"x2 Metal: %s shader=%s %s slot=%u %s\n",kind,shader.key.UTF8String,vertex?"vs":"ps",slot,detail);
}
static const char *stage_name(int which) { return which==X2_STAGE_VERTEX?"vs":which==X2_STAGE_COMPUTE?"cs":"ps"; }
/* True when the render-stage slot already holds the object (g_rc); records it
 * otherwise.  Compute encoders and slots outside the cache always bind. */
static inline BOOL rc_same(const void **slots, NSUInteger count, id encoder, int which, NSUInteger index, const void *object)
{
    if (which==X2_STAGE_COMPUTE || encoder!=g_render || index>=count) return NO;
    if (slots[index]==object) { g_rc_skips++; return YES; }
    slots[index]=object; g_rc_sets++; return NO;
}
static void stage_buffer(id encoder, int which, id<MTLBuffer> buffer, NSUInteger index)
{
    if (!encoder) return;
    if (which!=X2_STAGE_COMPUTE && encoder==g_render && index<RC_BUFFERS) {
        if (g_rc.buffers[which][index]==(__bridge const void *)buffer && !g_rc.offsets[which][index]) { g_rc_skips++; return; }
        g_rc.buffers[which][index]=(__bridge const void *)buffer; g_rc.offsets[which][index]=0; g_rc_sets++;
    }
    if (which==X2_STAGE_COMPUTE) [(id<MTLComputeCommandEncoder>)encoder setBuffer:buffer offset:0 atIndex:index];
    else if (which==X2_STAGE_VERTEX) [(id<MTLRenderCommandEncoder>)encoder setVertexBuffer:buffer offset:0 atIndex:index];
    else [(id<MTLRenderCommandEncoder>)encoder setFragmentBuffer:buffer offset:0 atIndex:index];
}
static void stage_texture(id encoder, int which, id<MTLTexture> texture, NSUInteger index)
{
    if (!encoder) return;
    if (rc_same(g_rc.textures[which&1],RC_TEXTURES,encoder,which,index,(__bridge const void *)texture)) return;
    if (which==X2_STAGE_COMPUTE) [(id<MTLComputeCommandEncoder>)encoder setTexture:texture atIndex:index];
    else if (which==X2_STAGE_VERTEX) [(id<MTLRenderCommandEncoder>)encoder setVertexTexture:texture atIndex:index];
    else [(id<MTLRenderCommandEncoder>)encoder setFragmentTexture:texture atIndex:index];
}
static void stage_sampler(id encoder, int which, id<MTLSamplerState> sampler, NSUInteger index)
{
    if (!encoder) return;
    if (rc_same(g_rc.samplers[which&1],RC_SAMPLERS,encoder,which,index,(__bridge const void *)sampler)) return;
    if (which==X2_STAGE_COMPUTE) [(id<MTLComputeCommandEncoder>)encoder setSamplerState:sampler atIndex:index];
    else if (which==X2_STAGE_VERTEX) [(id<MTLRenderCommandEncoder>)encoder setVertexSamplerState:sampler atIndex:index];
    else [(id<MTLRenderCommandEncoder>)encoder setFragmentSamplerState:sampler atIndex:index];
}
static int bind_uav(id encoder, X2MetalShader *shader, const x2_binding *binding, const x2_gpu_texture_view *uavs);
static int bind_stage(id encoder, X2MetalShader *shader, const x2_gpu_stage *stage, int which, const x2_gpu_texture_view *uavs)
{
    BOOL vertex=which==X2_STAGE_VERTEX;
    const x2_binding *table=shader.bindings.bytes; NSUInteger bindings=shader.bindings.length/sizeof *table;
    for (NSUInteger index=0;index<bindings;index++) {
        const x2_binding *binding=table+index; uint32_t slot=binding->slot, metal=binding->metal;
        if (binding->kind==X2_BIND_CBV) {
            X2MetalResource *r=(__bridge X2MetalResource *)stage->constant_buffers[slot];
            NSUInteger need=binding->size; id<MTLBuffer> buffer=r.buffer;
            char detail[64]=""; if (!r || buffer.length<need) snprintf(detail,sizeof detail,"declared=%lu bound=%lu",(unsigned long)need,(unsigned long)buffer.length);
            if (!r) {
                /* D3D11 reads a null constant buffer as zero. */
                if (need>g_zero_constants.length) return failed("constant buffer declaration exceeds the D3D11 limit");
                buffer=g_zero_constants; trace_substitute(shader,vertex,"null CBV",slot,detail);
            } else if (!buffer) {
                snprintf(g_error,sizeof g_error,"constant buffer slot holds a texture: shader=%s %s slot=%u",
                         shader.key.UTF8String,stage_name(which),slot); return 0;
            } else if (buffer.length<need) {
                /* Reads past the bound range return zero in D3D11; Metal does
                 * not bound-check, so draw from a zero-padded copy. Draws wait
                 * for completion, so the shared contents are current here. */
                id<MTLBuffer> padded=[g_device newBufferWithLength:need options:MTLResourceStorageModeShared];
                if (!padded) return failed("padded constant buffer allocation failed");
                memcpy(padded.contents,buffer.contents,buffer.length); memset((uint8_t *)padded.contents+buffer.length,0,need-buffer.length);
                buffer=padded; trace_substitute(shader,vertex,"short CBV",slot,detail);
            }
            if (r) r.useSerial=g_serial;
            stage_buffer(encoder,which,buffer,metal);
        } else if (binding->kind==X2_BIND_SRV) {
            x2_gpu_texture_view view=stage->textures[slot]; X2MetalResource *r=(__bridge X2MetalResource *)view.resource;
            BOOL depthTexture=binding->depth; uint32_t expected=binding->dimension;
            if (!r) {
                if (depthTexture) {
                    snprintf(g_error,sizeof g_error,"null comparison SRV is not implemented: shader=%s %s slot=%u",
                             shader.key.UTF8String,stage_name(which),slot); return 0;
                }
                id<MTLTexture> zero=null_texture(expected,binding->sampled); if (!zero) return 0;
                char detail[64]; snprintf(detail,sizeof detail,"dimension=%u sampled=%s",expected,k_sampled_names[binding->sampled]);
                trace_substitute(shader,vertex,"null SRV",slot,detail);
                stage_texture(encoder,which,zero,metal);
                continue;
            }
            if (!depthTexture && r->fastTexture && r->fastExpected==expected && !memcmp(&r->fastView,&view,sizeof view)) {
                stage_texture(encoder,which,r->fastTexture,metal);
                continue;
            }
            if (depthTexture && (!is_depth(r.texture) || (view.format!=21 && view.format!=41 && view.format!=46 && view.format!=56)))
                return failed("comparison sampling requires a supported depth SRV storage format");
            id<MTLTexture> storage=depthTexture?r.texture:texture_for_view(r,view.format);
            if (!storage && r.texture) return 0; /* the view helper recorded the cause */
            if (!storage) {
                snprintf(g_error,sizeof g_error,"SRV resource has no texture storage: shader=%s %s slot=%u view=%u format=%u resource kind=%u",
                         shader.key.UTF8String,stage_name(which),slot,view.dimension,view.format,r.desc.kind); return 0;
            }
            if (view.dimension!=expected || view.first_mip>=storage.mipmapLevelCount) {
                snprintf(g_error,sizeof g_error,"SRV does not match shader: shader=%s %s slot=%u declared=%u view=%u format=%u "
                         "mips=%u+%u resource kind=%u format=%u mips=%u array=%u samples=%u",shader.key.UTF8String,stage_name(which),slot,
                         expected,view.dimension,view.format,view.first_mip,view.mip_count,r.desc.kind,r.desc.format,r.desc.mips,
                         r.desc.array,r.desc.samples); return 0;
            }
            MTLTextureType type;
            switch (view.dimension) {
            case 2:type=MTLTextureType1D; break; case 3:type=MTLTextureType1DArray; break;
            case 4:type=MTLTextureType2D; break; case 5:type=MTLTextureType2DArray; break;
            case 6:type=MTLTextureType2DMultisample; break; case 7:type=MTLTextureType2DMultisampleArray; break;
            case 8:type=MTLTextureType3D; break; case 9:type=MTLTextureTypeCube; break; case 10:type=MTLTextureTypeCubeArray; break;
            default:return failed("unsupported shader resource view dimension");
            }
            NSUInteger count=MIN(view.mip_count,storage.mipmapLevelCount-view.first_mip);
            if (!count) return failed("empty SRV mip range");
            NSUInteger slices=r.desc.kind==4?1:r.desc.array;
            if (!view.slice_count || view.first_slice>slices || view.slice_count>slices-view.first_slice) return failed("SRV slice range out of bounds");
            MTLPixelFormat format=depthTexture?storage.pixelFormat:pixel_format(r.bcFallback?x2_bc_decoded_format(view.format):view.format);
            /* Views are cached on the resource by storage object and range. */
            uint64_t view_key[8]={(uint64_t)(uintptr_t)(__bridge const void *)storage,format,type,view.first_mip,count,
                                  view.first_slice,view.slice_count,view.format==22 || view.format==47};
            id<MTLTexture> texture=nil;
            if (r.lastSrvTexture && !memcmp(r->lastSrvKey,view_key,sizeof view_key)) texture=r.lastSrvTexture;
            NSData *cache_key=texture?nil:[NSData dataWithBytes:view_key length:sizeof view_key];
            if (!texture) texture=r.srvViews[cache_key];
            if (!texture) {
                if (type==storage.textureType && format==storage.pixelFormat && !view.first_mip && count==storage.mipmapLevelCount &&
                    !view.first_slice && view.slice_count==slices) texture=storage;
                else if (view_format_check(storage,format,"srv"),1) texture=[storage newTextureViewWithPixelFormat:format textureType:type
                    levels:NSMakeRange(view.first_mip,count) slices:NSMakeRange(view.first_slice,view.slice_count)];
                if (view_key[7] && texture) texture=[texture newTextureViewWithPixelFormat:format textureType:type
                    levels:NSMakeRange(0,count) slices:NSMakeRange(0,view.slice_count)
                    swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero,MTLTextureSwizzleRed,MTLTextureSwizzleZero,MTLTextureSwizzleOne)];
                if (!texture) return failed("Metal SRV texture view creation failed");
                if (!r.srvViews) r.srvViews=[NSMutableDictionary dictionary];
                r.srvViews[cache_key]=texture;
            }
            if (r.lastSrvTexture!=texture) { memcpy(r->lastSrvKey,view_key,sizeof view_key); r.lastSrvTexture=texture; }
            /* texture_for_view returned the resource's own texture: the view
             * depends only on the inputs compared by the fast path above. */
            if (!depthTexture && !r.bcFallback && storage==r.texture && !is_depth(storage)) {
                r->fastView=view; r->fastExpected=expected; r->fastTexture=texture;
            }
            stage_texture(encoder,which,texture,metal);
        } else if (binding->kind==X2_BIND_SRV_BUFFER) {
            x2_gpu_texture_view view=stage->textures[slot]; X2MetalResource *r=(__bridge X2MetalResource *)view.resource;
            id<MTLTexture> texture;
            if (!r) {
                texture=null_buffer_texture(binding->sampled); if (!texture) return 0;
                char detail[48]; snprintf(detail,sizeof detail,"sampled=%s",k_sampled_names[binding->sampled]);
                trace_substitute(shader,vertex,"null buffer SRV",slot,detail);
            } else {
                texture=buffer_texture_for_view(r,&view,binding->sampled);
                if (!texture) {
                    snprintf(g_error,sizeof g_error,"buffer SRV binding failed: shader=%s %s slot=%u stride=%u first=%u length=%lu",
                             shader.key.UTF8String,stage_name(which),slot,r.desc.stride,view.first_mip,
                             (unsigned long)r.buffer.length);
                    return 0;
                }
                r.useSerial=g_serial;
            }
            stage_texture(encoder,which,texture,metal);
        } else if (binding->kind==X2_BIND_UAV_TEXTURE || binding->kind==X2_BIND_UAV_BUFFER) {
            if (!uavs) return failed("UAV binding outside a compute dispatch");
            if (!bind_uav(encoder,shader,binding,uavs)) return 0;
        } else {
            X2MetalSampler *s=(__bridge X2MetalSampler *)stage->samplers[slot];
            id<MTLSamplerState> sampler=s.sampler;
            if (!sampler) { sampler=g_default_sampler; trace_substitute(shader,vertex,"null sampler",slot,"default state"); }
            stage_sampler(encoder,which,sampler,metal);
        }
    }
    return 1;
}
static id<MTLDepthStencilState> depth_state(const x2_gpu_draw *d, X2MetalResource *depth)
{
    x2_gpu_depth_desc desc=d->depth_state; desc.reserved=0;
    if (!desc.enable) { desc.comparison=8; desc.write_mask=0; }
    if (desc.comparison<1 || desc.comparison>8 || desc.write_mask>1) { failed("invalid depth state"); return nil; }
    if (d->depth_flags&1) desc.write_mask=0;
    if (!has_stencil(depth.texture)) desc.stencil_enable=0;
    if (d->depth_flags&2) desc.stencil_write_mask=0;
    /* Draws run under the backend lock; the memo needs no other lock. */
    static x2_gpu_depth_desc memo_desc[16]; static __strong id<MTLDepthStencilState> memo_state[16];
    unsigned slot=(desc.comparison*7u+desc.write_mask*3u+desc.stencil_enable*5u+desc.front.comparison+desc.stencil_write_mask)&15u;
    if (memo_state[slot] && !memcmp(&memo_desc[slot],&desc,sizeof desc)) return memo_state[slot];
    NSData *key=[NSData dataWithBytes:&desc length:sizeof desc];
    @synchronized(g_depth_states) {
        id<MTLDepthStencilState> state=g_depth_states[key];
        if (!state) {
            MTLDepthStencilDescriptor *sd=[MTLDepthStencilDescriptor new];
            sd.depthCompareFunction=desc.enable?(MTLCompareFunction)(desc.comparison-1):MTLCompareFunctionAlways;
            sd.depthWriteEnabled=desc.enable && desc.write_mask;
            if (desc.stencil_enable) {
                MTLStencilDescriptor *faces[2]; x2_gpu_stencil_face input[2]={desc.front,desc.back};
                for (unsigned i=0;i<2;i++) {
                    x2_gpu_stencil_face f=input[i];
                    if (f.comparison<1 || f.comparison>8 || f.fail<1 || f.fail>8 ||
                        f.depth_fail<1 || f.depth_fail>8 || f.pass<1 || f.pass>8) { failed("invalid stencil state"); return nil; }
                    faces[i]=[MTLStencilDescriptor new];
                    faces[i].stencilCompareFunction=(MTLCompareFunction)(f.comparison-1);
                    faces[i].stencilFailureOperation=(MTLStencilOperation)(f.fail-1);
                    faces[i].depthFailureOperation=(MTLStencilOperation)(f.depth_fail-1);
                    faces[i].depthStencilPassOperation=(MTLStencilOperation)(f.pass-1);
                    faces[i].readMask=desc.stencil_read_mask; faces[i].writeMask=desc.stencil_write_mask;
                }
                sd.frontFaceStencil=faces[0]; sd.backFaceStencil=faces[1];
            }
            state=[g_device newDepthStencilStateWithDescriptor:sd];
            if (!state) { failed("Metal depth/stencil state allocation failed"); return nil; }
            g_depth_states[key]=state;
        }
        memo_desc[slot]=desc; memo_state[slot]=state;
        return state;
    }
}
static int blend_factor(uint32_t value, BOOL alpha, MTLBlendFactor *out)
{
    switch (value) {
    case 1:*out=MTLBlendFactorZero; break; case 2:*out=MTLBlendFactorOne; break;
    case 3:*out=MTLBlendFactorSourceColor; break; case 4:*out=MTLBlendFactorOneMinusSourceColor; break;
    case 5:*out=MTLBlendFactorSourceAlpha; break; case 6:*out=MTLBlendFactorOneMinusSourceAlpha; break;
    case 7:*out=MTLBlendFactorDestinationAlpha; break; case 8:*out=MTLBlendFactorOneMinusDestinationAlpha; break;
    case 9:*out=MTLBlendFactorDestinationColor; break; case 10:*out=MTLBlendFactorOneMinusDestinationColor; break;
    case 11:*out=MTLBlendFactorSourceAlphaSaturated; break;
    case 14:*out=alpha?MTLBlendFactorBlendAlpha:MTLBlendFactorBlendColor; break;
    case 15:*out=alpha?MTLBlendFactorOneMinusBlendAlpha:MTLBlendFactorOneMinusBlendColor; break;
    case 16:*out=MTLBlendFactorSource1Color; break; case 17:*out=MTLBlendFactorOneMinusSource1Color; break;
    case 18:*out=MTLBlendFactorSource1Alpha; break; case 19:*out=MTLBlendFactorOneMinusSource1Alpha; break;
    default:return failed("dual-source or invalid blend factor requires shader output mapping");
    }
    return 1;
}
/* A shared fragment entry writes no color when D3D11 binds a NULL PS. */
static id<MTLFunction> depth_only_function(void)
{
    static id<MTLFunction> function;
    if (!function) function=[builtin_library() newFunctionWithName:@"x2_depth_only"];
    if (!function) failed("offline depth-only fragment entry is missing");
    return function;
}
static X2MetalPipeline *build_pipeline(const x2_gpu_draw *d, X2MetalShader *vs, X2MetalShader *ps, id<MTLFunction> fragment,
                                       X2MetalLayout *layout, const x2_gpu_blend_target *normalized, __unsafe_unretained id<MTLTexture> const *colors,
                                       uint32_t ncolor, X2MetalResource *depth, X2MetalResource *attachment)
{
#define RETURN_FAILED(message) do { failed(message); return nil; } while (0)
    for (NSDictionary *input in ps.interface[@"inputs"]) {
        BOOL matched=NO;
        for (NSDictionary *output in vs.interface[@"outputs"]) {
            if ([input[@"location"] unsignedIntValue]==[output[@"location"] unsignedIntValue] &&
                [input[@"index"] unsignedIntValue]==[output[@"index"] unsignedIntValue] &&
                [input[@"semantic"] caseInsensitiveCompare:output[@"semantic"]]==NSOrderedSame &&
                ([input[@"mask"] unsignedIntValue]&~[output[@"mask"] unsignedIntValue])==0) { matched=YES; break; }
        }
        if (!matched) RETURN_FAILED("VS/PS signatures do not match at their D3D register locations");
    }
    MTLRenderPipelineDescriptor *pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = vs.function; pipeline.fragmentFunction = fragment;
    X2MetalPipeline *entry=[X2MetalPipeline new]; int *slots=entry->slots; uint32_t *classes=entry->classes;
    for (unsigned i=0;i<32;i++) { slots[i]=-1; classes[i]=0; }
    uint32_t next=[vs.interface[@"buffer_count"] unsignedIntValue];
    NSMutableArray *active_attributes=[NSMutableArray array];
    if ([vs.interface[@"vertex_inputs"] count] && !layout) RETURN_FAILED("vertex shader requires an input layout");
    for (NSDictionary *input in vs.interface[@"vertex_inputs"]) {
        BOOL matched=NO;
        for (NSDictionary *e in layout.elements) {
            if ([input[@"attribute"] unsignedIntValue]==[e[@"attribute"] unsignedIntValue] &&
                [input[@"index"] unsignedIntValue]==[e[@"index"] unsignedIntValue] &&
                [input[@"semantic"] caseInsensitiveCompare:e[@"semantic"]]==NSOrderedSame) { matched=YES; [active_attributes addObject:e]; break; }
        }
        if (!matched) continue;   /* omitted shader inputs read zero in D3D11 */
    }
    if (active_attributes.count) {
        MTLVertexDescriptor *vd=[MTLVertexDescriptor vertexDescriptor];
        for (NSDictionary *e in active_attributes) {
            uint32_t attribute=[e[@"attribute"] unsignedIntValue],slot=[e[@"slot"] unsignedIntValue];
            if (slot>=32 || attribute>=31) RETURN_FAILED("vertex layout slot out of range");
            if (slots[slot]<0) {
                if (next>=31 || !d->vertex_buffers[slot].resource) RETURN_FAILED("vertex buffer unavailable or binding limit reached");
                slots[slot]=(int)next++;
                vd.layouts[slots[slot]].stride=d->vertex_buffers[slot].stride;
                classes[slot]=[e[@"class"] unsignedIntValue]; uint32_t rate=[e[@"rate"] unsignedIntValue];
                BOOL constant=!d->vertex_buffers[slot].stride || (classes[slot] && !rate);
                vd.layouts[slots[slot]].stepFunction=constant?MTLVertexStepFunctionConstant:classes[slot]?MTLVertexStepFunctionPerInstance:MTLVertexStepFunctionPerVertex;
                vd.layouts[slots[slot]].stepRate=constant?0:classes[slot]?rate:1;
            }
            vd.attributes[attribute].format=vertex_format([e[@"format"] unsignedIntValue]);
            vd.attributes[attribute].offset=[e[@"offset"] unsignedIntValue]; vd.attributes[attribute].bufferIndex=slots[slot];
            if (!d->vertex_buffers[slot].stride) {
                NSUInteger end=vd.attributes[attribute].offset+vertex_bytes([e[@"format"] unsignedIntValue]);
                vd.layouts[slots[slot]].stride=MAX(vd.layouts[slots[slot]].stride,(end+3)&~(NSUInteger)3);
            }
        }
        pipeline.vertexDescriptor=vd;
    }
    for (uint32_t i=0;i<ncolor;i++) {
        if (!colors[i]) continue;
        pipeline.colorAttachments[i].pixelFormat=colors[i].pixelFormat;
        x2_gpu_blend_target blend=normalized[i];
        MTLBlendFactor source,destination,sourceAlpha,destinationAlpha;
        if (!blend_factor(blend.source,NO,&source) || !blend_factor(blend.destination,NO,&destination) ||
            !blend_factor(blend.source_alpha,YES,&sourceAlpha) || !blend_factor(blend.destination_alpha,YES,&destinationAlpha)) return nil;
        MTLRenderPipelineColorAttachmentDescriptor *ca=pipeline.colorAttachments[i];
        ca.blendingEnabled=blend.enable; ca.sourceRGBBlendFactor=source; ca.destinationRGBBlendFactor=destination;
        ca.sourceAlphaBlendFactor=sourceAlpha; ca.destinationAlphaBlendFactor=destinationAlpha;
        ca.rgbBlendOperation=(MTLBlendOperation)(blend.operation-1); ca.alphaBlendOperation=(MTLBlendOperation)(blend.operation_alpha-1);
        ca.writeMask=((blend.write_mask&1)?MTLColorWriteMaskRed:0)|((blend.write_mask&2)?MTLColorWriteMaskGreen:0)|
                     ((blend.write_mask&4)?MTLColorWriteMaskBlue:0)|((blend.write_mask&8)?MTLColorWriteMaskAlpha:0);
    }
    if (d->blend.alpha_to_coverage && ps && !ps.interface[@"writes_coverage"])
        RETURN_FAILED("alpha-to-coverage requires current shader coverage metadata; rebuild shaders");
    pipeline.alphaToCoverageEnabled=d->blend.alpha_to_coverage && ![ps.interface[@"writes_coverage"] boolValue];
    pipeline.depthAttachmentPixelFormat=depth?depth.texture.pixelFormat:MTLPixelFormatInvalid;
    pipeline.stencilAttachmentPixelFormat=has_stencil(depth.texture)?depth.texture.pixelFormat:MTLPixelFormatInvalid;
    pipeline.rasterSampleCount = attachment.texture.sampleCount;
    NSError *error=nil;
    pso_init();
    if (g_pso_archive) pipeline.binaryArchives=@[g_pso_archive];
    uint64_t t0=now_ns();
    entry.state=[g_device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    g_pso_ns+=now_ns()-t0; g_pso_count++;
    if (!entry.state) { failed(error.localizedDescription.UTF8String ?: "Metal pipeline creation failed"); return nil; }
    if (g_pso_harvest && [g_pso_harvest addRenderPipelineFunctionsWithDescriptor:pipeline error:&error]) g_pso_harvested++;
    return entry;
#undef RETURN_FAILED
}
/* Everything a render pipeline and its vertex descriptor depend on. */
typedef struct { uint64_t vs, ps, layout; uint32_t colors[8], depth, samples, d24, a2c, variant, blend[8][8], strides[32]; } x2_pipeline_key;
static int draw(const x2_gpu_draw *d)
{
    uint64_t lock_start=now_ns();
    BACKEND_LOCK;
    g_phase_mark=now_ns(); g_lock_wait_ns+=g_phase_mark-lock_start;
    @autoreleasepool {
        /* r and color name the first bound render target; size, sample
         * count and scissor bounds follow it, as all bound targets must match. */
        if (d->target_count>8) return failed("more than eight render targets");
        uint32_t ncolor=d->target_count;
        __unsafe_unretained id<MTLTexture> colors[8]={nil};
        id<MTLTexture> owned[8]={nil};
        X2MetalResource *r=nil; uint32_t r_sub=0; id<MTLTexture> color=nil;
        for (uint32_t i=0;i<ncolor;i++) {
            X2MetalResource *t=(__bridge X2MetalResource *)d->targets[i];
            if (!t) continue;
            owned[i]=color_texture_for_view(t,d->target_formats[i]);
            if (!owned[i]) return 0;
            colors[i]=owned[i];
            if (!r) { r=t; r_sub=d->target_subs[i]; color=owned[i]; }
            else if (owned[i].sampleCount!=color.sampleCount ||
                     size_of(t,d->target_subs[i]%t.desc.mips).width!=size_of(r,r_sub%r.desc.mips).width ||
                     size_of(t,d->target_subs[i]%t.desc.mips).height!=size_of(r,r_sub%r.desc.mips).height)
                return failed("render target sizes or sample counts differ");
        }
        X2MetalResource *depth = (__bridge X2MetalResource *)d->depth;
        X2MetalShader *vs = (__bridge X2MetalShader *)d->vertex_shader;
        X2MetalShader *ps = (__bridge X2MetalShader *)d->pixel_shader;
        /* X2_D24_PLAIN=1 (measurement only): draw D24 targets as plain float
         * depth, without the depth-writing fragment variant, to see what the
         * D24 emulation costs on the GPU.  Depth bias units are then wrong. */
        static int d24_plain=-1;
        if (d24_plain<0) { const char *e=getenv("X2_D24_PLAIN"); d24_plain=e && e[0]=='1'; }
        BOOL d24=is_depth24(depth) && !d24_plain;
        id<MTLFunction> fragment=d24?(ps?ps.depth24Function:vs.depth24Function):ps.function;
        if (d24 && ps && [ps.interface[@"early_fragment_tests"] boolValue])
            return failed("D24 with explicit early fragment tests requires an early-test implementation");
        if (d24 && !fragment && ps) {
            /* Bring-up fallback: the plain entry writes unquantized depth, so
             * equal-depth effects can shimmer, but the pass still renders. */
            static BOOL warned;
            if (!warned) { warned=YES; fprintf(stderr,"x2 Metal: D24 variant missing; using the plain pixel entry\n"); }
            fragment=ps.function;
        }
        if (!fragment) fragment=depth_only_function();
        if (!fragment) return failed("no fragment function available for a depth-only draw");
        if ((!r.texture && !depth.texture) || !vs.function) return failed("draw requires a color or depth attachment and a VS");
        X2_ENV_ONCE(gfx_trace, "X2_GFX_TRACE");
        if (gfx_trace) {
            static NSMutableSet *pairs;
            if (!pairs) pairs=[NSMutableSet set];
            NSString *pair=[NSString stringWithFormat:@"%@/%@",vs.key,ps?ps.key:@"-"];
            if (![pairs containsObject:pair]) {
                [pairs addObject:pair];
                fprintf(stderr,"x2 Metal: draw pair vs=%s ps=%s targets=%u\n",
                        vs.key.UTF8String,ps?ps.key.UTF8String:"-",ncolor);
            }
        }
        if (depth && !is_depth(depth.texture)) return failed("depth attachment has a non-depth format");
        X2MetalResource *attachment=r?:depth;
        if (!d->count || !d->instances) return 1;
        uint32_t activeMask=attachment.desc.samples>=32?UINT32_MAX:(1u<<attachment.desc.samples)-1;
        if (!(d->sample_mask&activeMask)) return 1;
        if ((d->sample_mask&activeMask)!=activeMask) return failed("partial multisample masks require shader coverage support");
        const x2_gpu_raster_desc *raster=&d->raster;
        if ((raster->fill!=2 && raster->fill!=3) || raster->cull<1 || raster->cull>3) return failed("invalid rasterizer fill or cull mode");
        /* Metal's bias units depend on the physical depth representation.
         * In particular D24 is stored as float32. Do not map its integer bias
         * directly until the primitive-level conversion is implemented. */
        if ((d->topology==2 || d->topology==3) && (raster->multisample || raster->antialiased_line))
            return failed("antialiased or quadrilateral line rasterization is not implemented");
        MTLScissorRect scissor={0,0,0,0};
        if (raster->scissor) {
            MTLSize size=size_of(attachment,(r?r_sub:d->depth_sub)%attachment.desc.mips);
            int64_t left=MAX(0,d->scissor.left),top=MAX(0,d->scissor.top);
            int64_t right=MIN((int64_t)size.width,d->scissor.right),bottom=MIN((int64_t)size.height,d->scissor.bottom);
            if (left>=right || top>=bottom) return 1;
            scissor=(MTLScissorRect){(NSUInteger)left,(NSUInteger)top,(NSUInteger)(right-left),(NSUInteger)(bottom-top)};
        }
        if (r && depth && (r.texture.sampleCount!=depth.texture.sampleCount ||
            size_of(r,r_sub%r.desc.mips).width!=size_of(depth,d->depth_sub%depth.desc.mips).width ||
            size_of(r,r_sub%r.desc.mips).height!=size_of(depth,d->depth_sub%depth.desc.mips).height))
            return failed("color and depth attachment sizes or sample counts differ");
        MTLPrimitiveType primitive;
        switch (d->topology) {
        case 1: primitive = MTLPrimitiveTypePoint; break;
        case 2: primitive = MTLPrimitiveTypeLine; break;
        case 3: primitive = MTLPrimitiveTypeLineStrip; break;
        case 4: primitive = MTLPrimitiveTypeTriangle; break;
        case 5: primitive = MTLPrimitiveTypeTriangleStrip; break;
        default: return failed("unsupported primitive topology");
        }
        X2MetalLayout *layout=(__bridge X2MetalLayout *)d->input_layout;
        /* Without IndependentBlendEnable every target uses target 0's state. */
        x2_gpu_blend_target blends[8]; memset(blends,0,sizeof blends);
        BOOL dual=NO;
        for (uint32_t i=0;i<ncolor;i++) {
            if (!colors[i]) continue;
            x2_gpu_blend_target blend=d->blend.targets[d->blend.independent?i:0];
            if (!blend.enable) { blend.source=blend.source_alpha=2; blend.destination=blend.destination_alpha=1; blend.operation=blend.operation_alpha=1; }
            if (blend.operation<1 || blend.operation>5 || blend.operation_alpha<1 || blend.operation_alpha>5 || (blend.write_mask&~15)) return failed("invalid blend operation or write mask");
            /* MIN/MAX do not use factors. Normalize ignored values in the cache. */
            if (blend.operation>=4) { blend.source=2; blend.destination=1; }
            if (blend.operation_alpha>=4) { blend.source_alpha=2; blend.destination_alpha=1; }
            /* SRC1 factors read the shader's second output as color(0) index(1). */
            uint32_t factors[4]={blend.source,blend.destination,blend.source_alpha,blend.destination_alpha};
            for (unsigned f=0;f<4;f++) if (factors[f]>=16 && factors[f]<=19) dual=YES;
            blends[i]=blend;
        }
        if (dual && (ncolor!=1 || !colors[0])) return failed("dual-source blending requires render target 0 alone");
        if (dual) {
            fragment=ps?(d24?ps.dualSourceDepth24Function:ps.dualSourceFunction):nil;
            if (!fragment) return failed("dual-source blend needs the shader's offline dual-source entry; rebuild the shader cache");
        }
        /* A draw an occlusion query counts must run the depth test.  With no
         * pixel shader, every color write masked off and no depth or stencil
         * write, the draw has no visible effect and Apple GPUs skip it: the
         * visibility count stays zero although D3D11 counts the samples that
         * pass (measured: zero for any comparison but ALWAYS).  Give it a real
         * but neutral write instead -- target 0 blended as src*0 + dst*1. */
        /* A draw an occlusion query counts, without a pixel shader: count the
         * samples that pass depth/stencil ourselves (x2_occlusion_count), since
         * Metal's visibility count reads 0 for these once a real depth test is
         * on (see x2_depth_only.metal).  The result adds g_occ_counts[slot]. */
        BOOL occ_count=NO;
        X2_ENV_ONCE(occ_metal_only, "X2_OCC_METAL_COUNT");
        if (g_active_queries.count && !ps && !d24 && !dual && !occ_metal_only) {
            static id<MTLFunction> counter;
            if (!counter) counter=[builtin_library() newFunctionWithName:@"x2_occlusion_count"];
            if (!counter) return failed("offline occlusion count fragment entry is missing");
            fragment=counter; occ_count=YES;
        } else if (g_active_queries.count && ps) {
            static BOOL warned;
            if (!warned) { warned=YES; fprintf(stderr,"x2 Metal: occlusion query around a draw with a pixel shader: counted by Metal visibility results\n"); }
        }
        /* Binary key of everything the pipeline and its vertex descriptor
         * depend on, including the stride of every slot the layout names. */
        PHASE(0);
        x2_pipeline_key key_bytes;
        memset(&key_bytes,0,sizeof key_bytes);
        key_bytes.vs=vs.serial; key_bytes.ps=ps.serial; key_bytes.layout=layout.serial;
        key_bytes.depth=depth?(uint32_t)depth.texture.pixelFormat:0;
        key_bytes.samples=(uint32_t)attachment.texture.sampleCount; key_bytes.d24=d24; key_bytes.a2c=d->blend.alpha_to_coverage;
        key_bytes.variant=occ_count;   /* same VS/PS/state, different fragment function */
        for (uint32_t i=0;i<ncolor;i++) if (colors[i]) {
            const x2_gpu_blend_target *b=&blends[i];
            uint32_t blend_fields[8]={b->enable,b->source,b->destination,b->operation,b->source_alpha,
                                      b->destination_alpha,b->operation_alpha,b->write_mask};
            key_bytes.colors[i]=(uint32_t)colors[i].pixelFormat;
            memcpy(key_bytes.blend[i],blend_fields,sizeof blend_fields);
        }
        for (unsigned i=0;i<32;i++) if (layout.slotMask&(1u<<i)) key_bytes.strides[i]=d->vertex_buffers[i].stride;
        /* Direct-mapped memo in front of the dictionary: no allocation or
         * lock for a pipeline seen recently (draws hold the backend lock). */
        static x2_pipeline_key memo_key[64]; static __strong X2MetalPipeline *memo_entry[64];
        uint64_t h=key_bytes.vs*0x9E3779B97F4A7C15ull ^ key_bytes.ps*0xC2B2AE3D27D4EB4Full ^ key_bytes.layout*0x165667B19E3779F9ull;
        for (unsigned i=0;i<8;i++) h=(h^key_bytes.colors[i]^((uint64_t)key_bytes.blend[i][0]<<32|key_bytes.blend[i][1]<<8|key_bytes.blend[i][7]))*0x100000001B3ull;
        unsigned slot=(unsigned)(h>>58);
        X2MetalPipeline *entry=nil;
        if (memo_entry[slot] && !memcmp(&memo_key[slot],&key_bytes,sizeof key_bytes)) entry=memo_entry[slot];
        if (!entry) {
            NSData *key=[NSData dataWithBytes:&key_bytes length:sizeof key_bytes];
            @synchronized (g_pipelines) { entry=g_pipelines[key]; }
            if (!entry) {
                entry=build_pipeline(d,vs,ps,fragment,layout,blends,colors,ncolor,depth,attachment);
                if (!entry) return 0;
                @synchronized (g_pipelines) { g_pipelines[key]=entry; }
                g_pipeline_builds++;
            }
            memo_key[slot]=key_bytes; memo_entry[slot]=entry;
        }
        id<MTLRenderPipelineState> state=entry.state;
        const int *slots=entry->slots; const uint32_t *classes=entry->classes;
        PHASE(1);
        id<MTLDepthStencilState> ds=nil;
        if (depth) {
            /* X2_OCC_DEPTH_ALWAYS=1 (diagnostic): draws inside an occlusion
             * query pass the depth test, separating "the box rasterizes no
             * samples" from "the depth test rejects them". */
            X2_ENV_ONCE(occ_always, "X2_OCC_DEPTH_ALWAYS");
            /* X2_OCC_CMP=<D3D11_COMPARISON value 1..8> (diagnostic): the depth
             * comparison of draws inside an occlusion query. */
            static int occ_cmp=-1;
            if (occ_cmp<0) { const char *e=getenv("X2_OCC_CMP"); occ_cmp=e?atoi(e):0; }
            if ((occ_always || (occ_cmp>=1 && occ_cmp<=8)) && g_active_queries.count) {
                x2_gpu_draw copy=*d; copy.depth_state.comparison=occ_always?8:(uint32_t)occ_cmp;
                ds=depth_state(&copy,depth);
            } else ds=depth_state(d,depth);
            if (!ds) return 0;
        }
        /* Resolve shader views first: materializing a depth or decoded BC view
         * encodes transfers, which must not interrupt the render encoder. The
         * views are cached, so the binding pass below reuses them. */
        if (!bind_stage(nil,vs,&d->vs,X2_STAGE_VERTEX,NULL) || (ps && !bind_stage(nil,ps,&d->ps,X2_STAGE_FRAGMENT,NULL))) return 0;
        PHASE(2);
        BOOL visibility=g_active_queries.count!=0;
        if (visibility) {
            /* X2_OCC_TRACE=1 (diagnostic): the state of the first draws made
             * while an occlusion query is open, to compare against what the
             * query's sample count implies. */
            /* X2_OCC_TRACE=<n>: skip the first n such draws, then print 64. */
            static long occ_skip=-2, occ_traced;
            if (occ_skip==-2) { const char *e=getenv("X2_OCC_TRACE"); occ_skip=e?atol(e):-1; }
            if (occ_skip>0) occ_skip--;
            else if (occ_skip==0 && occ_traced < 64) {
                /* X2_OCC_DEPTH_DUMP=1: before the first traced draw, write the
                 * depth plane the query tests against to
                 * Documents/x2_occ_depth.bin (u32 width, height, row pitch,
                 * then rows of float32), to project the traced boxes onto. */
                X2_ENV_ONCE(occ_dump, "X2_OCC_DEPTH_DUMP");
                if (occ_dump && !occ_traced && depth && is_depth(depth.texture)) {
                    id<MTLBuffer> plane=download_plane(depth,d->depth_sub,4,MTLBlitOptionDepthFromDepthStencil);
                    NSUInteger mip,slice; subresource(depth,d->depth_sub,&mip,&slice); MTLSize sz=size_of(depth,mip);
                    char path[1100]; const char *home=getenv("HOME");
                    snprintf(path,sizeof path,"%s/Documents/x2_occ_depth.bin",home?home:".");
                    FILE *f=plane?fopen(path,"wb"):NULL;
                    if (f) {
                        uint32_t head[3]={(uint32_t)sz.width,(uint32_t)sz.height,(uint32_t)((sz.width*4+255)&~(NSUInteger)255)};
                        fwrite(head,sizeof head,1,f); fwrite(plane.contents,(size_t)head[2]*head[1],1,f); fclose(f);
                        fprintf(stderr,"x2 Metal: occlusion depth dumped to %s (%ux%u)\n",path,head[0],head[1]);
                    } else fprintf(stderr,"x2 Metal: occlusion depth dump failed: %s\n",g_error);
                }
                occ_traced++;
                if (g_occ_trace_nslots<64) g_occ_trace_slots[g_occ_trace_nslots++]=g_visibility_next%VISIBILITY_SLOTS;
                fprintf(stderr,"x2 Metal: query draw vs=%s ps=%s colors=%u depth=%lu d24=%d dtest=%u cmp=%u dwrite=%u flags=%u "
                        "stencil=%u cull=%u fill=%u vp=%.0fx%.0f@%.0f,%.0f z=%.3f..%.3f count=%u inst=%u topo=%u att=%lux%lu\n",
                        vs.key.UTF8String,ps?ps.key.UTF8String:"-",ncolor,depth?(unsigned long)depth.texture.pixelFormat:0ul,d24,
                        d->depth_state.enable,d->depth_state.comparison,d->depth_state.write_mask,d->depth_flags,
                        d->depth_state.stencil_enable,raster->cull,raster->fill,d->viewport.width,d->viewport.height,
                        d->viewport.x,d->viewport.y,d->viewport.near_z,d->viewport.far_z,d->count,d->instances,d->topology,
                        (unsigned long)attachment.texture.width,(unsigned long)attachment.texture.height);
                fprintf(stderr,"x2 Metal:   raster bias=%d slope=%g clamp=%g depth_clip=%u front_ccw=%u scissor=%u sample_mask=%#x stencil_ref=%u "
                        "blend0 en=%u mask=%u blend1 en=%u mask=%u indep=%u fmt0=%lu fmt1=%lu\n",
                        raster->depth_bias,raster->slope_bias,raster->bias_clamp,raster->depth_clip,raster->front_ccw,
                        raster->scissor,d->sample_mask,d->stencil_ref,
                        d->blend.targets[0].enable,d->blend.targets[0].write_mask,d->blend.targets[1].enable,d->blend.targets[1].write_mask,
                        d->blend.independent,colors[0]?(unsigned long)colors[0].pixelFormat:0ul,colors[1]?(unsigned long)colors[1].pixelFormat:0ul);
                for (NSDictionary *e in layout.elements) {
                    uint32_t sl=[e[@"slot"] unsignedIntValue], off=[e[@"offset"] unsignedIntValue];
                    X2MetalResource *b=sl<32?(__bridge X2MetalResource *)d->vertex_buffers[sl].resource:nil;
                    uint64_t at=sl<32?d->vertex_buffers[sl].offset+off:0;
                    const float *f=(b.buffer && at+16<=b.buffer.length)?(const float *)((const uint8_t *)b.buffer.contents+at):NULL;
                    fprintf(stderr,"x2 Metal:   input %s%u attr=%u slot=%u dxgi=%u off=%u class=%u | vb %p stride=%u boff=%u first=(%g %g %g %g)\n",
                            [e[@"semantic"] UTF8String],[e[@"index"] unsignedIntValue],[e[@"attribute"] unsignedIntValue],sl,
                            [e[@"format"] unsignedIntValue],off,[e[@"class"] unsignedIntValue],(__bridge void *)b.buffer,
                            sl<32?d->vertex_buffers[sl].stride:0,sl<32?d->vertex_buffers[sl].offset:0,
                            f?f[0]:0.f,f?f[1]:0.f,f?f[2]:0.f,f?f[3]:0.f);
                }
                if (d->indexed) {
                    X2MetalResource *ib=(__bridge X2MetalResource *)d->index_buffer;
                    uint64_t at=d->index_offset+(uint64_t)d->start*(d->index_format==57?2:4);
                    char idx[160]=""; int ia=0;
                    for (unsigned k=0;k<14 && ib.buffer && at+(k+1)*(d->index_format==57?2:4)<=ib.buffer.length;k++) {
                        const uint8_t *q=(const uint8_t *)ib.buffer.contents+at;
                        unsigned v=d->index_format==57?((const uint16_t *)q)[k]:((const uint32_t *)q)[k];
                        ia+=snprintf(idx+ia,sizeof idx-ia," %u",v);
                    }
                    fprintf(stderr,"x2 Metal:   index fmt=%u off=%u start=%u base_vertex=%d first_instance=%u indices:%s\n",
                            d->index_format,d->index_offset,d->start,d->base_vertex,d->first_instance,idx);
                }
                X2MetalResource *cb=(__bridge X2MetalResource *)d->vs.constant_buffers[0];
                X2MetalResource *vb=(__bridge X2MetalResource *)d->vertex_buffers[0].resource;
                const float *m=cb.buffer.length>=64?(const float *)cb.buffer.contents:NULL;
                const float *p=NULL;
                uint64_t at=d->vertex_buffers[0].offset+(d->indexed?0:(uint64_t)d->start*d->vertex_buffers[0].stride);
                if (vb.buffer && at+16<=vb.buffer.length) p=(const float *)((const uint8_t *)vb.buffer.contents+at);
                fprintf(stderr,"x2 Metal:   cb0 %p len=%lu m=[%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g] "
                        "vb %p off=%u stride=%u v0=(%g %g %g %g) start=%u indexed=%u\n",
                        (__bridge void *)cb.buffer,(unsigned long)cb.buffer.length,
                        m?m[0]:0.f,m?m[1]:0.f,m?m[2]:0.f,m?m[3]:0.f,m?m[4]:0.f,m?m[5]:0.f,m?m[6]:0.f,m?m[7]:0.f,
                        m?m[8]:0.f,m?m[9]:0.f,m?m[10]:0.f,m?m[11]:0.f,m?m[12]:0.f,m?m[13]:0.f,m?m[14]:0.f,m?m[15]:0.f,
                        (__bridge void *)vb.buffer,d->vertex_buffers[0].offset,d->vertex_buffers[0].stride,
                        p?p[0]:0.f,p?p[1]:0.f,p?p[2]:0.f,p?p[3]:0.f,d->start,d->indexed);
            }
        }
        NSUInteger place[18]; memset(place,0,sizeof place);
        for (uint32_t i=0;i<ncolor;i++) if (colors[i])
            subresource((__bridge X2MetalResource *)d->targets[i],d->target_subs[i],&place[2*i],&place[2*i+1]);
        if (depth) subresource(depth,d->depth_sub,&place[16],&place[17]);
        BOOL same=g_render && g_render_depth==depth.texture && !memcmp(place,g_render_place,sizeof place);
        for (uint32_t i=0;same && i<8;i++) same=g_render_colors[i]==(i<ncolor?colors[i]:nil);
        g_draws_since_commit++;
        if (same && g_pp_cur<g_pp_n) g_pp[g_pp_cur].draws++;
        if (!same) {
            if (g_render) g_break_sub=g_render_depth!=depth.texture ? 1 : memcmp(place,g_render_place,sizeof place) ? 2 : 3;
            end_render();
            if (commit_draws() && g_draws_since_commit>=commit_draws() && g_cmd && !flush(NO, X2_SYNC_SPLIT)) return 0;
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            for (uint32_t i=0;i<ncolor;i++) if (colors[i]) {
                MTLRenderPassColorAttachmentDescriptor *a=pass.colorAttachments[i];
                a.texture=colors[i]; a.level=place[2*i]; a.slice=place[2*i+1];
                a.loadAction=MTLLoadActionLoad; a.storeAction=MTLStoreActionStore;
            }
            if (depth) {
                NSUInteger mip,slice; subresource(depth,d->depth_sub,&mip,&slice);
                pass.depthAttachment.texture=depth.texture; pass.depthAttachment.level=mip; pass.depthAttachment.slice=slice;
                pass.depthAttachment.loadAction=MTLLoadActionLoad; pass.depthAttachment.storeAction=MTLStoreActionStore;
                if (has_stencil(depth.texture)) {
                    pass.stencilAttachment.texture=depth.texture; pass.stencilAttachment.level=mip; pass.stencilAttachment.slice=slice;
                    pass.stencilAttachment.loadAction=MTLLoadActionLoad; pass.stencilAttachment.storeAction=MTLStoreActionStore;
                }
            }
            pass.visibilityResultBuffer=g_visibility;
            if (g_pp_capturing) {
                id<MTLTexture> t0=ncolor&&colors[0]?colors[0]:depth.texture;
                char label[136]; int at=snprintf(label,sizeof label,"draw %lux%lu",(unsigned long)t0.width,(unsigned long)t0.height);
                uint64_t sig=((uint64_t)t0.width<<40)^((uint64_t)t0.height<<24)^(depth?depth.texture.pixelFormat*131u:0);
                for (uint32_t i=0;i<ncolor;i++) if (colors[i]) {
                    at+=snprintf(label+at,sizeof label-at>0?sizeof label-at:0," c%u:%lu",i,(unsigned long)colors[i].pixelFormat);
                    sig=sig*1099511628211ull^colors[i].pixelFormat^i<<8;
                }
                if (depth) at+=snprintf(label+at,sizeof label-at>0?sizeof label-at:0," d:%lu%s",(unsigned long)depth.texture.pixelFormat,d24?"(d24)":"");
                const char *pk=ps?ps.key.UTF8String:"-";
                at+=snprintf(label+at,sizeof label-at>0?sizeof label-at:0," ps %.10s",pk);
                for (const char *q=pk;*q && q<pk+10;q++) sig=sig*31u+(uint8_t)*q;
                pp_render(pass,label,sig);
            }
            take_clears(pass,ncolor);
            for (uint32_t i=0;i<ncolor;i++) if (colors[i]) {
                uint64_t b=(uint64_t)(colors[i].width>>place[2*i] ?: 1)*(colors[i].height>>place[2*i] ?: 1)*format_bytes(colors[i].pixelFormat);
                g_pass_color_bytes[i]=b; g_att_store+=b;
                if (pass.colorAttachments[i].loadAction==MTLLoadActionLoad) g_att_load+=b;
            }
            if (depth) {
                id<MTLTexture> t=depth.texture;
                uint64_t b=(uint64_t)(t.width>>place[16] ?: 1)*(t.height>>place[16] ?: 1)*format_bytes(t.pixelFormat);
                g_pass_depth_bytes=b; g_att_store+=b;
                if (pass.depthAttachment.loadAction==MTLLoadActionLoad) g_att_load+=b;
            }
            if (!flush_clears()) return 0;
            if (!command()) return failed("could not allocate Metal command buffer");
            g_render=[g_cmd renderCommandEncoderWithDescriptor:pass];
            g_render_passes++;
            if (g_pp_capturing && g_pp_cur<g_pp_n) g_pp[g_pp_cur].draws++;
            else g_pp_cur=UINT32_MAX;
            if (!g_render) return failed("could not allocate Metal render encoder");
            memset(&g_rc,0,sizeof g_rc);
            for (uint32_t i=0;i<8;i++) g_render_colors[i]=i<ncolor?colors[i]:nil;
            g_render_depth=depth.texture; memcpy(g_render_place,place,sizeof place);
        }
        id<MTLRenderCommandEncoder> encoder=g_render;
        if (d->depth_state.enable || d->depth_state.stencil_enable) g_pass_depth_used=YES;
        if (ps) for (uint32_t i=0;i<ncolor;i++)
            if (d->blend.targets[d->blend.independent?i:0].write_mask) g_pass_colors_written|=1u<<i;
        PHASE(3);
        {
            if (visibility) {
                uint32_t slot=g_visibility_next++%VISIBILITY_SLOTS;
                memset((uint8_t *)g_visibility.contents+slot*8,0,8);
                ((uint32_t *)g_occ_counts.contents)[slot]=0; g_occ_ours[slot]=occ_count;
                [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:slot*8];
                for (X2MetalQuery *q in g_active_queries) [q.slots appendBytes:&slot length:4];
                g_render_counting=YES;
            } else if (g_render_counting) {
                [encoder setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0]; g_render_counting=NO;
            }
            if (g_rc.pipeline!=(__bridge const void *)state) { [encoder setRenderPipelineState:state]; g_rc.pipeline=(__bridge const void *)state; }
            if (d24) {
                uint32_t slot=ps?[ps.interface[@"depth24_buffer"] unsignedIntValue]:0;
                if (slot>=31) return failed("D24 viewport binding out of range");
                /* D24's unit is 2^-24. The clamp bounds the total bias:
                 * positive is an upper bound, negative a lower bound, 0 none. */
                float clamp=raster->bias_clamp;
                float limits[8]={d->viewport.near_z,d->viewport.far_z,0,0,
                                 (float)raster->depth_bias*0x1p-24f,raster->slope_bias,
                                 clamp<0?clamp:-INFINITY,clamp>0?clamp:INFINITY};
                [encoder setFragmentBytes:limits length:sizeof limits atIndex:slot];
                if (slot<RC_BUFFERS) g_rc.buffers[X2_STAGE_FRAGMENT][slot]=NULL;
            }
            BOOL fixed=g_rc.valid;
            if (!fixed || g_rc.depth_state!=(__bridge const void *)ds) { [encoder setDepthStencilState:ds]; g_rc.depth_state=(__bridge const void *)ds; }
            if (!fixed || g_rc.stencil_ref!=d->stencil_ref) { [encoder setStencilReferenceValue:d->stencil_ref]; g_rc.stencil_ref=d->stencil_ref; }
            if (!fixed || memcmp(g_rc.blend,d->blend_factor,sizeof g_rc.blend)) {
                [encoder setBlendColorRed:d->blend_factor[0] green:d->blend_factor[1] blue:d->blend_factor[2] alpha:d->blend_factor[3]];
                memcpy(g_rc.blend,d->blend_factor,sizeof g_rc.blend);
            }
            for (unsigned i=0;i<32;i++) if (slots[i]>=0) {
                X2MetalResource *buffer=(__bridge X2MetalResource *)d->vertex_buffers[i].resource;
                id<MTLBuffer> mb=buffer.buffer;
                uint64_t offset=d->vertex_buffers[i].offset+(classes[i]?(uint64_t)d->first_instance*d->vertex_buffers[i].stride:0);
                if (!mb || offset>=mb.length) return failed("vertex buffer offset out of range");
                buffer.useSerial=g_serial;
                unsigned at=(unsigned)slots[i];
                if (at<RC_BUFFERS && g_rc.buffers[X2_STAGE_VERTEX][at]==(__bridge const void *)mb) {
                    if (g_rc.offsets[X2_STAGE_VERTEX][at]!=offset) { [encoder setVertexBufferOffset:(NSUInteger)offset atIndex:at]; g_rc.offsets[X2_STAGE_VERTEX][at]=(NSUInteger)offset; }
                    else g_rc_skips++;
                    continue;
                }
                [encoder setVertexBuffer:mb offset:(NSUInteger)offset atIndex:at];
                if (at<RC_BUFFERS) { g_rc.buffers[X2_STAGE_VERTEX][at]=(__bridge const void *)mb; g_rc.offsets[X2_STAGE_VERTEX][at]=(NSUInteger)offset; }
            }
            if (!bind_stage(encoder,vs,&d->vs,X2_STAGE_VERTEX,NULL) || (ps && !bind_stage(encoder,ps,&d->ps,X2_STAGE_FRAGMENT,NULL))) return 0;
            if (occ_count) {
                uint32_t slot=(g_visibility_next-1)%VISIBILITY_SLOTS;   /* assigned just above for this draw */
                [encoder setFragmentBuffer:g_occ_counts offset:slot*4 atIndex:0];
                if (RC_BUFFERS>0) g_rc.buffers[X2_STAGE_FRAGMENT][0]=NULL;
            }
            x2_gpu_viewport v = d->viewport;
            MTLViewport viewport={v.x,v.y,v.width,v.height,v.near_z,v.far_z};
            if (!fixed || memcmp(&g_rc.viewport,&viewport,sizeof viewport)) { [encoder setViewport:viewport]; g_rc.viewport=viewport; }
            uint32_t winding=raster->front_ccw?MTLWindingCounterClockwise:MTLWindingClockwise, cull=raster->cull-1,
                     fill=raster->fill==2?MTLTriangleFillModeLines:MTLTriangleFillModeFill,
                     clip=raster->depth_clip?MTLDepthClipModeClip:MTLDepthClipModeClamp;
            if (!fixed || g_rc.winding!=winding) { [encoder setFrontFacingWinding:(MTLWinding)winding]; g_rc.winding=winding; }
            if (!fixed || g_rc.cull!=cull) { [encoder setCullMode:(MTLCullMode)cull]; g_rc.cull=cull; }
            if (!fixed || g_rc.fill!=fill) { [encoder setTriangleFillMode:(MTLTriangleFillMode)fill]; g_rc.fill=fill; }
            if (!fixed || g_rc.clip!=clip) { [encoder setDepthClipMode:(MTLDepthClipMode)clip]; g_rc.clip=clip; }
            /* D16 and D32F share D3D's bias unit; D24 applies it in the shader above. */
            BOOL hardware=depth && !d24;
            float bias[3]={hardware?(float)raster->depth_bias:0,hardware?raster->slope_bias:0,hardware?raster->bias_clamp:0};
            if (!fixed || memcmp(g_rc.bias,bias,sizeof bias)) {
                [encoder setDepthBias:bias[0] slopeScale:bias[1] clamp:bias[2]]; memcpy(g_rc.bias,bias,sizeof bias);
            }
            if (!raster->scissor) {
                MTLSize size=size_of(attachment,(r?r_sub:d->depth_sub)%attachment.desc.mips);
                scissor=(MTLScissorRect){0,0,size.width,size.height};
            }
            if (!fixed || memcmp(&g_rc.scissor,&scissor,sizeof scissor)) { [encoder setScissorRect:scissor]; g_rc.scissor=scissor; }
            g_rc.valid=YES;
            /* StartInstanceLocation offsets IA data, not SV_InstanceID. Bias the
             * per-instance buffer origins and keep Metal's baseInstance at zero. */
            if (d->indexed) {
                X2MetalResource *indices=(__bridge X2MetalResource *)d->index_buffer;
                NSUInteger unit=d->index_format==57?2:d->index_format==42?4:0;
                uint64_t offset=(uint64_t)d->index_offset+(uint64_t)d->start*unit, bytes=(uint64_t)d->count*unit;
                if (!unit || !indices.buffer || offset%unit || offset>indices.buffer.length || bytes>indices.buffer.length-offset)
                    return failed("index buffer range or format is invalid");
                indices.useSerial=g_serial;
                [encoder drawIndexedPrimitives:primitive indexCount:d->count indexType:unit==2?MTLIndexTypeUInt16:MTLIndexTypeUInt32
                    indexBuffer:indices.buffer indexBufferOffset:(NSUInteger)offset instanceCount:d->instances baseVertex:d->base_vertex baseInstance:0];
            } else [encoder drawPrimitives:primitive vertexStart:d->start vertexCount:d->count instanceCount:d->instances baseInstance:0];
        }
        if (depth) depth.contentVersion++;
        PHASE(4);
        return 1;
    }
}
/* GenerateMips: a blit-encoder mip chain over a same-format view of the
 * requested level and slice range (the approach DXMT uses), ordered with the
 * other commands of the open command buffer. */
static int generate_mips(void *handle, uint32_t format, uint32_t first_mip, uint32_t mips, uint32_t first_slice, uint32_t slices)
{
    BACKEND_LOCK;
    @autoreleasepool {
        X2MetalResource *r=(__bridge X2MetalResource *)handle;
        if (!r.texture || r.bcFallback || is_depth(r.texture)) return failed("GenerateMips needs a filterable color texture");
        if (r.desc.samples!=1) return failed("GenerateMips on a multisample texture");
        if (mips<2) return 1;
        MTLTextureType type=r.texture.textureType;
        BOOL cube=type==MTLTextureTypeCube || type==MTLTextureTypeCubeArray;
        NSUInteger total=r.texture.arrayLength*(cube?6:1);
        MTLPixelFormat pixel=pixel_format(format);
        if (pixel==MTLPixelFormatInvalid) pixel=r.texture.pixelFormat;
        if (first_mip+mips>r.texture.mipmapLevelCount || first_slice+slices>total) return failed("GenerateMips range is outside the texture");
        id<MTLTexture> target=r.texture;
        if (first_mip || mips!=r.texture.mipmapLevelCount || first_slice || slices!=total || pixel!=r.texture.pixelFormat) {
            if (cube) type=MTLTextureType2DArray;
            view_format_check(r.texture,pixel,"view");
            target=[r.texture newTextureViewWithPixelFormat:pixel textureType:type
                                                     levels:NSMakeRange(first_mip,mips) slices:NSMakeRange(first_slice,slices)];
            if (!target) return failed("GenerateMips view allocation failed");
        }
        id<MTLBlitCommandEncoder> blit=blit_encoder(); if (!blit) return 0;
        [blit generateMipmapsForTexture:target];
        [blit endEncoding];
        r.contentVersion++; return 1;
    }
}
/* ---- Compute ---- */
static MTLPixelFormat uav_scratch_format(uint8_t sampled)
{
    return sampled==X2_SAMPLED_UINT?MTLPixelFormatR32Uint:sampled==X2_SAMPLED_INT?MTLPixelFormatR32Sint:MTLPixelFormatR32Float;
}
/* A null UAV discards writes and reads zero: bind a private 1-texel scratch of
 * the declared type. */
static id<MTLTexture> null_uav(uint32_t dimension, uint8_t sampled)
{
    static NSMutableDictionary *cache; if (!cache) cache=[NSMutableDictionary dictionary];
    NSNumber *key=@(dimension*16+sampled);
    id<MTLTexture> t=cache[key]; if (t) return t;
    MTLTextureDescriptor *td=[MTLTextureDescriptor new];
    td.pixelFormat=uav_scratch_format(sampled); td.width=td.height=td.depth=1;
    td.usage=MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite; td.storageMode=MTLStorageModePrivate;
    if (dimension==1) {
        id<MTLBuffer> b=[g_device newBufferWithLength:16 options:MTLResourceStorageModePrivate];
        td.textureType=MTLTextureTypeTextureBuffer; td.storageMode=MTLStorageModePrivate;
        t=[b newTextureWithDescriptor:td offset:0 bytesPerRow:4];
    } else {
        td.textureType=dimension==2?MTLTextureType1D:dimension==3?MTLTextureType1DArray:dimension==5?MTLTextureType2DArray:
                       dimension==8?MTLTextureType3D:MTLTextureType2D;
        t=[g_device newTextureWithDescriptor:td];
    }
    if (t) cache[key]=t;
    return t;
}
/* Buffer UAVs reach SPIR-V as R32 texel buffers, like buffer SRVs.  Structured
 * views start at FirstElement * stride, raw views (flag 1) at FirstElement * 4,
 * typed views at FirstElement * the element size of their format. */
static id<MTLTexture> uav_buffer_texture(X2MetalResource *r, const x2_gpu_texture_view *view, uint8_t sampled)
{
    if (!r.buffer) { failed("buffer UAV resource has no Metal storage"); return nil; }
    uint32_t element=r.desc.stride && !(view->first_slice&1)?r.desc.stride:4;
    if (view->format && !r.desc.stride) {
        MTLPixelFormat f=pixel_format(view->format);
        element=f==MTLPixelFormatR16Uint||f==MTLPixelFormatR16Sint||f==MTLPixelFormatR16Float?2:
                f==MTLPixelFormatR8Uint||f==MTLPixelFormatR8Sint||f==MTLPixelFormatR8Unorm?1:
                f==MTLPixelFormatRGBA32Uint||f==MTLPixelFormatRGBA32Sint||f==MTLPixelFormatRGBA32Float?16:
                f==MTLPixelFormatRG32Uint||f==MTLPixelFormatRG32Sint||f==MTLPixelFormatRG32Float?8:4;
    }
    NSUInteger offset=(NSUInteger)view->first_mip*element;
    if (offset>=r.buffer.length) { failed("buffer UAV first element exceeds the buffer"); return nil; }
    NSUInteger texels=(r.buffer.length-offset)/4;
    if (!texels) { failed("empty buffer UAV"); return nil; }
    MTLPixelFormat format=uav_scratch_format(sampled);
    NSUInteger align=[g_device minimumTextureBufferAlignmentForPixelFormat:format];
    if (align && offset%align) { failed("buffer UAV first element is not aligned for a Metal texture buffer"); return nil; }
    NSNumber *key=@((uint64_t)offset<<12 | 1u<<11 | (uint64_t)format<<2);
    if (!r.bufferTextures) r.bufferTextures=[NSMutableDictionary dictionary];
    id<MTLTexture> cached=r.bufferTextures[key]; if (cached) return cached;
    MTLTextureDescriptor *td=[MTLTextureDescriptor new];
    td.textureType=MTLTextureTypeTextureBuffer; td.pixelFormat=format;
    td.width=texels; td.height=1; td.depth=1; td.usage=MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite;
    td.storageMode=r.buffer.storageMode;
    id<MTLTexture> texture=[r.buffer newTextureWithDescriptor:td offset:offset bytesPerRow:texels*4];
    if (!texture) { failed("buffer UAV texture view creation failed"); return nil; }
    r.bufferTextures[key]=texture; return texture;
}
/* Texture UAVs: one mip, the view's slices; 3D views cover the whole depth of
 * the mip (Metal cannot view a W-slice range). */
static id<MTLTexture> uav_texture(X2MetalResource *r, const x2_gpu_texture_view *view)
{
    if (!r.texture) { failed("texture UAV resource has no Metal texture"); return nil; }
    if (!(r.texture.usage&MTLTextureUsageShaderWrite)) { failed("texture UAV resource was not created with UAV binding"); return nil; }
    MTLTextureType type;
    switch (view->dimension) {
    case 2:type=MTLTextureType1D; break; case 3:type=MTLTextureType1DArray; break;
    case 4:type=MTLTextureType2D; break; case 5:type=MTLTextureType2DArray; break;
    case 8:type=MTLTextureType3D; break;
    default: failed("unsupported UAV dimension"); return nil;
    }
    if (view->first_mip>=r.texture.mipmapLevelCount) { failed("UAV mip slice out of range"); return nil; }
    NSUInteger slices=r.texture.textureType==MTLTextureType3D?1:r.texture.arrayLength;
    NSUInteger first=type==MTLTextureType3D?0:view->first_slice, count=type==MTLTextureType3D?1:view->slice_count;
    if (count==0xFFFFFFFFu || first+count>slices) count=slices>first?slices-first:0;
    if (!count) { failed("UAV slice range out of bounds"); return nil; }
    MTLPixelFormat format=pixel_format(view->format);
    NSString *key=[NSString stringWithFormat:@"uav:%u:%u:%u:%u:%u",(unsigned)format,(unsigned)type,view->first_mip,(unsigned)first,(unsigned)count];
    id<MTLTexture> t=r.srvViews[key]; if (t) return t;
    if (type==r.texture.textureType && format==r.texture.pixelFormat && !view->first_mip && r.texture.mipmapLevelCount==1 &&
        !first && count==slices) t=r.texture;
    else { view_format_check(r.texture,format,"uav"); t=[r.texture newTextureViewWithPixelFormat:format textureType:type levels:NSMakeRange(view->first_mip,1) slices:NSMakeRange(first,count)]; }
    if (!t) { failed("Metal UAV texture view creation failed"); return nil; }
    if (!r.srvViews) r.srvViews=[NSMutableDictionary dictionary];
    r.srvViews[key]=t; return t;
}
static int bind_uav(id encoder, X2MetalShader *shader, const x2_binding *binding, const x2_gpu_texture_view *uavs)
{
    const x2_gpu_texture_view *view=uavs+binding->slot;
    X2MetalResource *r=(__bridge X2MetalResource *)view->resource;
    id<MTLTexture> t;
    if (!r) {
        t=null_uav(binding->dimension,binding->sampled);
        trace_substitute(shader,NO,"null UAV",binding->slot,"scratch");
    } else {
        t=binding->kind==X2_BIND_UAV_BUFFER?uav_buffer_texture(r,view,binding->sampled):uav_texture(r,view);
        if (!t) {
            char cause[160]; snprintf(cause,sizeof cause,"%s",g_error);
            snprintf(g_error,sizeof g_error,"UAV binding failed: shader=%s slot=%u: %s",shader.key.UTF8String,binding->slot,cause);
            return 0;
        }
        /* The dispatch writes: later CPU access and copies must see it. */
        r.useSerial=g_serial; r.writeSerial=g_serial; r.contentVersion++;
    }
    if (!t) return failed("null UAV scratch allocation failed");
    stage_texture(encoder,X2_STAGE_COMPUTE,t,binding->metal);
    if (binding->atomic!=UINT32_MAX && encoder) {
        /* The shader's atomics on this UAV address its memory as a device
         * buffer: the same MTLBuffer the texture buffer views, at its offset. */
        if (!t.buffer) return failed("buffer UAV with atomics has no backing buffer");
        [(id<MTLComputeCommandEncoder>)encoder setBuffer:t.buffer offset:t.bufferOffset atIndex:binding->atomic];
    }
    return 1;
}
static int dispatch_compute(const x2_gpu_dispatch *d)
{
    BACKEND_LOCK;
    @autoreleasepool {
        X2MetalShader *s=(__bridge X2MetalShader *)d->shader;
        if (!s.computePipeline) return failed("dispatch without a compute pipeline");
        X2MetalResource *args=(__bridge X2MetalResource *)d->indirect;
        if (d->indirect && (!args.buffer || d->indirect_offset%4 || d->indirect_offset+12>args.buffer.length))
            return failed("DispatchIndirect arguments are out of the buffer");
        /* Resolve every view first, as draws do: some views are produced with
         * blit encoders, which cannot start while the compute encoder is open. */
        if (!bind_stage(nil,s,&d->cs,X2_STAGE_COMPUTE,d->uavs)) return 0;
        flush_clears();
        end_render();
        id<MTLComputeCommandEncoder> encoder;
        if (g_pp_capturing) {
            char label[136]; snprintf(label,sizeof label,"compute cs %.10s groups %ux%ux%u",s.key.UTF8String,
                                      d->groups[0],d->groups[1],d->groups[2]);
            uint64_t sig=0xC0C0000000000000ull;
            for (const char *q=s.key.UTF8String;q && *q;q++) sig=sig*31u+(uint8_t)*q;
            encoder=command()?pp_compute(g_cmd,label,sig):nil;
        } else encoder=[command() computeCommandEncoder];
        if (!encoder) return failed("compute encoder creation failed");
        int ok=1;
        @try {
            [encoder setComputePipelineState:s.computePipeline];
            ok=bind_stage(encoder,s,&d->cs,X2_STAGE_COMPUTE,d->uavs);
            if (ok && d->indirect) {
                [encoder dispatchThreadgroupsWithIndirectBuffer:args.buffer indirectBufferOffset:d->indirect_offset
                                         threadsPerThreadgroup:s.threadgroup];
                args.useSerial=g_serial;
            } else if (ok) {
                [encoder dispatchThreadgroups:MTLSizeMake(d->groups[0],d->groups[1],d->groups[2]) threadsPerThreadgroup:s.threadgroup];
            }
        } @finally {
            [encoder endEncoding];
        }
        return ok;
    }
}
/* ClearUnorderedAccessView{Uint,Float}: write the four values to every element
 * of the view with a small built-in kernel (texel buffers, 1D/2D arrays, 3D). */
static id<MTLComputePipelineState> clear_pipeline(NSString *name)
{
    static NSMutableDictionary *pipelines;
    id<MTLLibrary> library=builtin_library();
    if (!library) return nil;
    if (!pipelines) pipelines=[NSMutableDictionary dictionary];
    id<MTLComputePipelineState> p=pipelines[name]; if (p) return p;
    id<MTLFunction> f=[library newFunctionWithName:name];
    NSError *error=nil;
    p=f?[g_device newComputePipelineStateWithFunction:f error:&error]:nil;
    if (!p) { failed("UAV clear pipeline creation failed"); return nil; }
    pipelines[name]=p; return p;
}
/* DXGI format to the component type a UAV clear writes. */
static uint8_t dxgi_sampled(uint32_t format)
{
    switch (format) {
    case 3: case 7: case 12: case 17: case 25: case 30: case 36: case 42: case 52: case 57: case 62: return X2_SAMPLED_UINT;
    case 4: case 8: case 14: case 18: case 32: case 38: case 43: case 51: case 59: case 63: return X2_SAMPLED_INT;
    default: return X2_SAMPLED_FLOAT;
    }
}
static int clear_uav(const x2_gpu_texture_view *view, const uint32_t values[4], int is_float)
{
    BACKEND_LOCK;
    @autoreleasepool {
        X2MetalResource *r=(__bridge X2MetalResource *)view->resource;
        if (!r) return 1;
        BOOL buffer=view->dimension==1;
        /* Raw and structured buffers are R32 texel buffers of uint. */
        uint8_t sampled=buffer&&(r.desc.stride||(view->first_slice&1)||!view->format)?X2_SAMPLED_UINT:dxgi_sampled(view->format);
        id<MTLTexture> t=buffer?uav_buffer_texture(r,view,sampled):uav_texture(r,view);
        if (!t) return 0;
        if (!buffer && t.textureType!=MTLTextureType3D) {
            /* The clear kernels take arrays; view a plain 1D/2D texture as one. */
            MTLTextureType arrayType=t.textureType==MTLTextureType1D||t.textureType==MTLTextureType1DArray?
                                     MTLTextureType1DArray:MTLTextureType2DArray;
            if (t.textureType!=arrayType)
                t=[t newTextureViewWithPixelFormat:t.pixelFormat textureType:arrayType levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)];
            if (!t) return failed("UAV clear array view creation failed");
        }
        NSString *suffix=sampled==X2_SAMPLED_UINT?@"uint":sampled==X2_SAMPLED_INT?@"int":@"float";
        NSString *shape=buffer?@"buf":t.textureType==MTLTextureType1DArray?@"1d":t.textureType==MTLTextureType3D?@"3d":@"2d";
        id<MTLComputePipelineState> p=clear_pipeline([NSString stringWithFormat:@"x2_clear_%@_%@",shape,suffix]);
        if (!p) return 0;
        /* ClearUnorderedAccessViewUint on a float format converts each value;
         * ClearUnorderedAccessViewFloat on an integer format does the reverse. */
        uint32_t data[4];
        for (int i=0;i<4;i++) {
            float f; memcpy(&f,&values[i],4);
            if (sampled==X2_SAMPLED_FLOAT) { float v=is_float?f:(float)values[i]; memcpy(&data[i],&v,4); }
            else data[i]=is_float?(uint32_t)(int64_t)f:values[i];
        }
        NSUInteger w=t.width, h=buffer?1:t.textureType==MTLTextureType1DArray?t.arrayLength:t.height;
        NSUInteger z=buffer||t.textureType==MTLTextureType1DArray?1:t.textureType==MTLTextureType3D?t.depth:t.arrayLength;
        flush_clears();
        end_render();
        id<MTLComputeCommandEncoder> encoder=[command() computeCommandEncoder];
        if (!encoder) return failed("compute encoder creation failed");
        [encoder setComputePipelineState:p];
        [encoder setTexture:t atIndex:0];
        [encoder setBytes:data length:sizeof data atIndex:0];
        MTLSize group=buffer?MTLSizeMake(64,1,1):MTLSizeMake(8,8,1);
        [encoder dispatchThreads:MTLSizeMake(w,h,z) threadsPerThreadgroup:group];
        [encoder endEncoding];
        r.useSerial=g_serial; r.writeSerial=g_serial; r.contentVersion++;
        return 1;
    }
}

static const x2_gpu_api API = { "Metal", create_resource, destroy_resource, upload, download, copy_resource,
                               clear_color, present, load_shader, destroy_resource, create_layout, create_sampler, draw, last_error, clear_depth,
                               create_query, destroy_query, begin_query, end_query, read_query, generate_mips,
                               dispatch_compute, clear_uav, take_perf,
                               buffer_version, use_version, version_contents, hold_version };
/* Called on the UI thread before guest startup. */
int x2_metal_attach_layer(void *layer)
{
    X2_ENV_ONCE(readback, "X2_READBACK_TRACE");
    g_readback_trace = readback && !strcmp(readback, "1");
    pthread_mutexattr_t attr; pthread_mutexattr_init(&attr); pthread_mutexattr_settype(&attr,PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_lock,&attr); pthread_mutexattr_destroy(&attr);
    g_device = MTLCreateSystemDefaultDevice(); g_queue = [g_device newCommandQueue];
    g_frames=[NSMutableArray array];
    g_pipelines=[NSMutableDictionary dictionary]; g_depth_states=[NSMutableDictionary dictionary];
    g_present_pipeline=nil;
    g_null_textures=[NSMutableDictionary dictionary]; g_null_traced=[NSMutableSet set];
    g_null_buffers=[NSMutableDictionary dictionary];
    if (!g_device || !g_queue) return failed("Metal device/command queue unavailable");
    /* D3D11 limit: 4096 float4 constants. */
    g_zero_constants=[g_device newBufferWithLength:65536 options:MTLResourceStorageModeShared];
    if (!g_zero_constants) return failed("zero constant buffer allocation failed");
    /* Every render pass carries the visibility buffer, so queries can start inside a shared encoder. */
    g_visibility=[g_device newBufferWithLength:VISIBILITY_SLOTS*8 options:MTLResourceStorageModeShared];
    if (!g_visibility) return failed("visibility buffer allocation failed");
    g_occ_counts=[g_device newBufferWithLength:VISIBILITY_SLOTS*4 options:MTLResourceStorageModeShared];
    if (!g_occ_counts) return failed("occlusion count buffer allocation failed");
    pp_init();
    memset(g_zero_constants.contents,0,65536);
    /* D3D11 default sampler state: trilinear, clamp, LOD range unbounded
     * (Metal clamps the lower bound at 0), no anisotropy or comparison. */
    MTLSamplerDescriptor *sd=[MTLSamplerDescriptor new];
    sd.minFilter=sd.magFilter=MTLSamplerMinMagFilterLinear; sd.mipFilter=MTLSamplerMipFilterLinear;
    sd.sAddressMode=sd.tAddressMode=sd.rAddressMode=MTLSamplerAddressModeClampToEdge;
    sd.lodMinClamp=0; sd.lodMaxClamp=FLT_MAX;
    g_default_sampler=[g_device newSamplerStateWithDescriptor:sd];
    if (!g_default_sampler) return failed("default sampler creation failed");
    g_layer = (__bridge CAMetalLayer *)layer; g_layer.device = g_device;
    g_layer.pixelFormat = MTLPixelFormatBGRA8Unorm; g_layer.framebufferOnly = NO;
    /* The drawable has the backbuffer size; keep its aspect ratio in any view orientation. */
    g_layer.contentsGravity = kCAGravityResizeAspect;
    x2_gpu_install(&API); return 1;
}
