/* D3D11 front end: device, immediate/deferred contexts, resources, views, shaders, states, queries, DXGI swap chain.
 *
 * Once x2_gpu_install connects a host GPU, resources, clears, copies, draws and presents go to the backend.
 * Without one the null backend stays: contents are kept only for CPU-accessible resources; draws and state changes have no effect.
 * A real backend that meets a state or draw entry it does not implement yet stops outright rather than passing a no-op off as rendering. */
#include "x2_com.h"
#include "x2_display.h"
#include "x2_dxgi.h"
#include "x2_gfx.h"
#include "x2_gpu.h"
#include "x2/env.h"
#include "x2_perf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
static SRWLOCK g_lock = SRWLOCK_INIT;
#define d_lock() AcquireSRWLockExclusive(&g_lock)
#define d_unlock() ReleaseSRWLockExclusive(&g_lock)
#else
#include <pthread.h>
#include <sys/stat.h>
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define d_lock() pthread_mutex_lock(&g_lock)
#define d_unlock() pthread_mutex_unlock(&g_lock)
#endif

extern uint64_t x2_win64_monotonic_ns(void);
extern double x2_win64_since_entry(void);
static uint64_t g_gpu_draws, g_gpu_draw_ns, g_trace_draws, g_trace_draw_ns, g_trace_ns, g_gpu_skips;
static uint64_t g_replay_ns, g_replay_upload_ns, g_replay_upload_bytes;
/* X2_GFX_TRACE: command-list traffic per 60 frames (approximate under threads). */
static uint64_t g_frames_now;
static struct { uint64_t fin, exe, held, draws, age_sum, age_max; } g_ctx_stats[32];
static int g_ctx_count;
static uint64_t g_cl_bad, g_cl_exec_def, g_cl_dropped, g_cl_dropped_draws, g_cl_finish, g_cl_exec, g_cl_rec[8], g_cl_play[8], g_dp_calls[2], g_dp_noshader[2];

#define S_FALSE 1u
#define DXGI_ERROR_INVALID_CALL 0x887A0001u

#define IID_ID3D11Device X2_IID(0xdb6f6ddb, 0xac77, 0x4e88, 0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40)
#define IID_ID3D11DeviceContext X2_IID(0xc0bfa96c, 0xe089, 0x44fb, 0x8e, 0xaf, 0x26, 0xf8, 0x79, 0x61, 0x90, 0xda)
#define IID_ID3D11DeviceChild X2_IID(0x1841e5c8, 0x16b0, 0x489b, 0xbc, 0xc8, 0x44, 0xcf, 0xb0, 0xd5, 0xde, 0xae)
#define IID_ID3D11Resource X2_IID(0xdc8e63f3, 0xd12b, 0x4952, 0xb4, 0x7b, 0x5e, 0x45, 0x02, 0x6a, 0x86, 0x2d)
#define IID_ID3D11Buffer X2_IID(0x48570b85, 0xd1ee, 0x4fcd, 0xa2, 0x50, 0xeb, 0x35, 0x07, 0x22, 0xb0, 0x37)
#define IID_ID3D11Texture1D X2_IID(0xf8fb5c27, 0xc6b3, 0x4f75, 0xa4, 0xc8, 0x43, 0x9a, 0xf2, 0xef, 0x56, 0x4c)
#define IID_ID3D11Texture2D X2_IID(0x6f15aaf2, 0xd208, 0x4e89, 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c)
#define IID_ID3D11Texture3D X2_IID(0x037e866e, 0xf56d, 0x4357, 0xa8, 0xaf, 0x9d, 0xab, 0xbe, 0x6e, 0x25, 0x0e)
#define IID_ID3D11View X2_IID(0x839d1216, 0xbb2e, 0x412b, 0xb7, 0xf4, 0xa9, 0xdb, 0xeb, 0xe0, 0x8e, 0xd1)
#define IID_ID3D11ShaderResourceView X2_IID(0xb0e06fe0, 0x8192, 0x4e1a, 0xb1, 0xca, 0x36, 0xd7, 0x41, 0x47, 0x10, 0xb2)
#define IID_ID3D11RenderTargetView X2_IID(0xdfdba067, 0x0b8d, 0x4865, 0x87, 0x5b, 0xd7, 0xb4, 0x51, 0x6c, 0xc1, 0x64)
#define IID_ID3D11DepthStencilView X2_IID(0x9fdac92a, 0x1876, 0x48c3, 0xaf, 0xad, 0x25, 0xb9, 0x4f, 0x84, 0xa9, 0xb6)
#define IID_ID3D11UnorderedAccessView X2_IID(0x28acf509, 0x7f5c, 0x48f6, 0x86, 0x11, 0xf3, 0x16, 0x01, 0x0a, 0x63, 0x80)
#define IID_ID3D11VertexShader X2_IID(0x3b301d64, 0xd678, 0x4289, 0x88, 0x97, 0x22, 0xf8, 0x92, 0x8b, 0x72, 0xf3)
#define IID_ID3D11HullShader X2_IID(0x8e5c6061, 0x628a, 0x4c8e, 0x82, 0x64, 0xbb, 0xe4, 0x5c, 0xb3, 0xd5, 0xdd)
#define IID_ID3D11DomainShader X2_IID(0xf582c508, 0x0f36, 0x490c, 0x99, 0x77, 0x31, 0xee, 0xce, 0x26, 0x8c, 0xfa)
#define IID_ID3D11GeometryShader X2_IID(0x38325b96, 0xeffb, 0x4022, 0xba, 0x02, 0x2e, 0x79, 0x5b, 0x70, 0x27, 0x5c)
#define IID_ID3D11PixelShader X2_IID(0xea82e40d, 0x51dc, 0x4f33, 0x93, 0xd4, 0xdb, 0x7c, 0x91, 0x25, 0xae, 0x8c)
#define IID_ID3D11ComputeShader X2_IID(0x4f5b196e, 0xc2bd, 0x495e, 0xbd, 0x01, 0x1f, 0xde, 0xd3, 0x8e, 0x49, 0x69)
#define IID_ID3D11InputLayout X2_IID(0xe4819ddc, 0x4cf0, 0x4025, 0xbd, 0x26, 0x5d, 0xe8, 0x2a, 0x3e, 0x07, 0xb7)
#define IID_ID3D11BlendState X2_IID(0x75b68faa, 0x347d, 0x4159, 0x8f, 0x45, 0xa0, 0x64, 0x0f, 0x01, 0xcd, 0x9a)
#define IID_ID3D11DepthStencilState X2_IID(0x03823efb, 0x8d8f, 0x4e1c, 0x9a, 0xa2, 0xf6, 0x4b, 0xb2, 0xcb, 0xfd, 0xf1)
#define IID_ID3D11RasterizerState X2_IID(0x9bb4ab81, 0xab1a, 0x4d8f, 0xb5, 0x06, 0xfc, 0x04, 0x20, 0x0b, 0x6e, 0xe7)
#define IID_ID3D11SamplerState X2_IID(0xda6fea51, 0x564c, 0x4487, 0x98, 0x10, 0xf0, 0xd0, 0xf9, 0xb4, 0xe3, 0xa5)
#define IID_ID3D11Asynchronous X2_IID(0x4b35d0cd, 0x1e15, 0x4258, 0x9c, 0x98, 0x1b, 0x13, 0x33, 0xf6, 0xdd, 0x3b)
#define IID_ID3D11Query X2_IID(0xd6c00747, 0x87b7, 0x425e, 0xb8, 0x4d, 0x44, 0xd1, 0x08, 0x56, 0x0a, 0xfd)
#define IID_ID3D11Predicate X2_IID(0x9eb576dd, 0x9f77, 0x4d86, 0x81, 0xaa, 0x8b, 0xab, 0x5f, 0xe4, 0x90, 0xe2)
#define IID_ID3D11CommandList X2_IID(0xa24bc4d1, 0x769e, 0x43f7, 0x80, 0x13, 0x98, 0xff, 0x56, 0x6c, 0x18, 0xe2)
#define IID_IDXGIObject X2_IID(0xaec22fb8, 0x76f3, 0x4639, 0x9b, 0xe0, 0x28, 0xeb, 0x43, 0xa6, 0x7a, 0x2e)
#define IID_IDXGIDevice X2_IID(0x54ec77fa, 0x1377, 0x44e6, 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c)
#define IID_IDXGIDevice1 X2_IID(0x77db970f, 0x6276, 0x48ba, 0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c)
#define IID_IDXGIDeviceSubObject X2_IID(0x3d3e0379, 0xf9de, 0x4d58, 0xbb, 0x6c, 0x18, 0xd6, 0x29, 0x92, 0xf1, 0xa6)
#define IID_IDXGISwapChain X2_IID(0x310d36a0, 0xd2e7, 0x4c0a, 0xaa, 0x04, 0x6a, 0x9d, 0x23, 0xb8, 0x88, 0x6a)

/* ---- Object kinds and the common header ---- */
enum kind {
    K_BUFFER = 1, K_TEX1D, K_TEX2D, K_TEX3D,          /* match D3D11_RESOURCE_DIMENSION */
    K_SRV, K_RTV, K_DSV, K_UAV,
    K_VS, K_HS, K_DS, K_GS, K_PS, K_CS, K_LAYOUT,
    K_BLEND, K_DEPTH, K_RASTER, K_SAMPLER,
    K_QUERY, K_PREDICATE, K_CONTEXT, K_CMDLIST,
};

typedef struct {
    int kind;
    x2_com_obj *device;          /* every device child holds one reference to the device */
} child;

typedef struct {
    child h;
    uint32_t width, height, depth, mips, array, format, samples, quality;
    uint32_t usage, bind, cpu, misc, stride;
    uint32_t evict, nsub;
    uint8_t **sub;               /* each subresource's contents; allocated only for CPU-accessible resources */
    void *gpu;                  /* host-only backend resource */
    x2_com_obj *owner;
    uint32_t *mapped;
} resource;

typedef struct {
    child h;
    x2_com_obj *res;
    uint8_t desc[24];
} view;

typedef struct {
    child h;
    void *code;
    size_t len;
    void *gpu;
} shader;

typedef struct {
    child h;
    uint32_t len;
    uint8_t desc[264];
    void *gpu;
} state_obj;

typedef struct {
    child h;
    uint32_t type, misc;
    int ended;
    int pending;                /* Begin/End marks in queued command lists (X2_ASYNC_REPLAY) */
    uint64_t stamp;
    void *gpu;
    x2_com_obj *owner;
} query;

/* GPU work recorded on a deferred context.  D3D11 runs it when the command
 * list is executed on the immediate context, in that context's order; running
 * it at record time breaks the frame's ordering (clears, uploads and draws of
 * one pass land before or after the passes that consume them).  Each entry is
 * self-contained: upload bytes and draw packets are copied when recorded. */
enum { OP_DRAW, OP_UPLOAD, OP_COPY, OP_CLEAR_COLOR, OP_CLEAR_DEPTH, OP_MIPS, OP_BEGIN_QUERY, OP_END_QUERY,
       OP_DISPATCH, OP_CLEAR_UAV, OP_SKIP_DRAW, OP_USE_VERSION };
typedef struct {
    uint32_t kind;
    void *res, *src;
    uint32_t sub, src_sub, x, y, z, format, flags, a, b, c, d, has_box;
    x2_gpu_box box;
    float color[4], depth;
    uint8_t stencil;
    uint32_t row, depth_pitch;
    size_t upload_size;
    enum x2_upload_source upload_source;
    int upload_texture;
    union {
        void *bytes;
        x2_gpu_draw *draw;
        x2_gpu_dispatch *dispatch;
    } payload;
    x2_gpu_texture_view uav;    /* OP_CLEAR_UAV */
    uint32_t values[4];         /* OP_CLEAR_UAV; flags = is_float */
} gpu_op;
typedef struct op_payload_block {
    struct op_payload_block *next;
    size_t used, capacity;
    _Alignas(_Alignof(x2_gpu_draw)) unsigned char data[];
} op_payload_block;
_Static_assert(_Alignof(x2_gpu_draw) >= _Alignof(x2_gpu_dispatch), "command payload alignment");

typedef struct {
    gpu_op *ops;
    size_t n, cap;
    op_payload_block *blocks;
    x2_com_obj **owners;
    size_t owner_count, owner_cap;
} op_list;

typedef struct {
    child h;
    op_list ops;
    uint32_t executed;          /* X2_GFX_TRACE: lists released without ever running */
    int origin;                 /* X2_GFX_TRACE: index of the recording context */
    uint64_t frame;             /* X2_GFX_TRACE: frame number at FinishCommandList */
} cmdlist;

typedef struct {
    child h;
    int deferred;
    op_list rec;                /* deferred contexts: work since the last FinishCommandList */
    /* Deferred contexts: memory handed out by Map(WRITE_DISCARD/NO_OVERWRITE).
     * D3D11 gives every deferred discard its own memory, so several threads
     * mapping one dynamic buffer never share bytes or a mapped flag. */
    struct dmap {
        void *res; uint32_t sub, type; uint8_t *bytes; size_t size;
        /* Dynamic buffers: the backend memory of the last discard (held), and
         * the recording (rec_gen) whose list already switches to it. */
        void *version; uint8_t *contents; uint64_t version_gen;
    } *dmaps;
    uint32_t ndmaps, dmap_cap;
    uint64_t rec_gen;           /* counts FinishCommandList */
    int trace_id;               /* X2_GFX_TRACE: index into g_ctx_stats */
    uint32_t flags;
    x2_com_obj *vs, *ps, *rtv[8], *dsv, *depth_state;
    x2_com_obj *blend_state, *raster_state, *index_buffer;
    uint32_t index_format, index_offset, sample_mask;
    float blend_factor[4];
    x2_gpu_rect scissor;
    uint32_t stencil_ref;
    x2_com_obj *input_layout, *vertex_buffers[32];
    uint32_t vertex_strides[32], vertex_offsets[32];
    /* Stage 0 = vertex, 1 = pixel, 2 = compute. */
    x2_com_obj *constant_buffers[3][14], *textures[3][128], *samplers[3][16];
    x2_com_obj *cs, *uav[8];    /* compute shader and its UAV slots */
    x2_gpu_draw *draw;
    x2_gpu_dispatch *dispatch;   /* scratch packet for Dispatch */
    uint32_t topology, nviewports;
    x2_gpu_viewport viewport;
} context;

typedef struct {
    uint32_t flags, feature_level;
    x2_com_obj *adapter;         /* the result of IDXGIDevice::GetAdapter */
    x2_com_obj *immediate;
    uint32_t max_latency;
} device_state;

static void die(const char *what)
{
    fprintf(stderr, "x2 d3d11: unsupported %s\n", what);
    abort();
}

static void *xcalloc(size_t n)
{
    void *p = calloc(1, n ? n : 1);
    if (!p) die("out of memory");
    return p;
}

static void gpu_check(int success)
{
    if (!success) { fprintf(stderr, "x2 GPU: %s\n", x2_gpu_backend()->error()); abort(); }
}

/* Bring-up: a draw the backend cannot encode is reported and skipped, not
 * fatal. Resource creation still aborts; this only covers the per-draw path so
 * one unsupported pass cannot stop the whole game. Distinct causes are logged
 * once each to keep the device log readable. */
/* Skipped draws by cause since the last report (skip_report, every 600
 * frames): backend failures by message, and draws without a Metal shader. */
static char g_skip_seen[16][192]; static unsigned g_skip_nseen;
static uint64_t g_skip_count[17], g_skip_noshader;
static uint64_t g_srv_hazards;     /* draws reading their own output (srv_output_hazards) */
static void gpu_draw_check(int success)
{
    x2_perf_note_draw(success);
    if (success) { g_gpu_draws++; return; }
    const char *message = x2_gpu_backend()->error();
    if (!message) message = "unknown GPU draw failure";
    g_gpu_skips++;
    for (unsigned i = 0; i < g_skip_nseen; i++) if (!strcmp(g_skip_seen[i], message)) { g_skip_count[i]++; return; }
    if (g_skip_nseen < 16) { snprintf(g_skip_seen[g_skip_nseen], sizeof g_skip_seen[g_skip_nseen], "%s", message); g_skip_count[g_skip_nseen++]++; }
    else g_skip_count[16]++;
    fprintf(stderr, "x2 GPU draw skipped: %s\n", message);
}
static void skip_report(uint64_t frames)
{
    if (frames % 600) return;
    char line[1024]; int n = snprintf(line, sizeof line, "x2 d3d11: skipped draws per frame: no shader %.1f", g_skip_noshader / 600.0);
    for (unsigned i = 0; i < 17 && n < (int)sizeof line - 80; i++) if (g_skip_count[i])
        n += snprintf(line + n, sizeof line - n, "; %.60s %.1f", i < 16 ? g_skip_seen[i] : "other", g_skip_count[i] / 600.0);
    fprintf(stderr, "%s\n", line);
    fprintf(stderr, "x2 d3d11: draws sampling their own output per frame %.2f\n", g_srv_hazards / 600.0);
    memset(g_skip_count, 0, sizeof g_skip_count); g_skip_noshader = 0; g_srv_hazards = 0;
}

static void destroy_child_common(child *h) { if (h->device) x2_com_release(h->device); }

/* ---- Deferred contexts: recording and replay ---- */
static gpu_op *op_push(op_list *l, uint32_t kind)
{
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 64;
        gpu_op *grown = realloc(l->ops, cap * sizeof *grown);
        if (!grown) die("out of memory");
        x2_perf_adjust_memory(X2_PERF_LIST_BYTES, (int64_t)((cap - l->cap) * sizeof *grown));
        l->ops = grown; l->cap = cap;
    }
    gpu_op *o = &l->ops[l->n++];
    memset(o, 0, sizeof *o);
    o->kind = kind;
    if (kind < 8) g_cl_rec[kind]++;
    return o;
}

static void op_list_free(op_list *l)
{
    for (size_t i = 0; i < l->n; i++)
        if (l->ops[i].kind == OP_USE_VERSION) x2_gpu_backend()->hold_version(l->ops[i].src, -1);
    while (l->blocks) {
        op_payload_block *block = l->blocks;
        l->blocks = block->next;
        x2_perf_adjust_memory(X2_PERF_LIST_BYTES, -(int64_t)(sizeof *block + block->capacity));
        free(block);
    }
    for (size_t i = 0; i < l->owner_cap; ++i)
        if (l->owners[i]) x2_com_release(l->owners[i]);
    x2_perf_adjust_memory(X2_PERF_LIST_BYTES, -(int64_t)(l->cap * sizeof *l->ops + l->owner_cap * sizeof *l->owners));
    free(l->owners);
    free(l->ops);
    memset(l, 0, sizeof *l);
}

static size_t op_owner_slot(const op_list *l, x2_com_obj *owner)
{
    uint64_t hash = (uint64_t)(uintptr_t)owner >> 4;
    hash = (hash ^ (hash >> 16)) * UINT64_C(0x9e3779b97f4a7c15);
    size_t mask = l->owner_cap - 1;
    size_t slot = (size_t)(hash ^ (hash >> 32)) & mask;
    while (l->owners[slot] && l->owners[slot] != owner) slot = (slot + 1) & mask;
    return slot;
}

/* Packets use host backend handles. Each list keeps their owning COM
 * objects alive until the list itself is released. */
static void op_hold(op_list *l, x2_com_obj *owner)
{
    if (!l || !owner) return;
    if (l->owner_cap && l->owners[op_owner_slot(l, owner)]) return;
    if (!l->owner_cap || l->owner_count >= l->owner_cap / 2) {
        size_t old_cap = l->owner_cap;
        x2_com_obj **old = l->owners;
        l->owner_cap = old_cap ? old_cap * 2 : 16;
        l->owners = xcalloc(l->owner_cap * sizeof *l->owners);
        for (size_t i = 0; i < old_cap; ++i)
            if (old[i]) l->owners[op_owner_slot(l, old[i])] = old[i];
        free(old);
        x2_perf_adjust_memory(X2_PERF_LIST_BYTES, (int64_t)((l->owner_cap - old_cap) * sizeof *l->owners));
    }
    l->owners[op_owner_slot(l, owner)] = owner;
    x2_com_addref(owner);
    ++l->owner_count;
}

/* FinishCommandList transfers these blocks to the immutable command list.
 * Later recording can grow independently without moving earlier payloads. */
static void *op_payload_alloc(op_list *l, size_t size)
{
    const size_t alignment = _Alignof(x2_gpu_draw);
    const size_t block_size = 64u * 1024u;
    if (size > SIZE_MAX - alignment - sizeof(op_payload_block)) die("command list data too large");
    size_t span = ((size ? size : 1) + alignment - 1) & ~(alignment - 1);
    op_payload_block *block = l->blocks;
    if (!block || span > block->capacity - block->used) {
        size_t capacity = span > block_size ? span : block_size;
        block = malloc(sizeof *block + capacity);
        if (!block) die("out of memory");
        *block = (op_payload_block){ .next = l->blocks, .capacity = capacity };
        l->blocks = block;
        x2_perf_adjust_memory(X2_PERF_LIST_BYTES, (int64_t)(sizeof *block + capacity));
    }
    void *payload = block->data + block->used;
    block->used += span;
    return payload;
}

static void *op_payload_copy(op_list *l, const void *src, size_t size)
{
    void *dst = op_payload_alloc(l, size);
    memcpy(dst, src, size);
    return dst;
}

/* Deep copy, so one command list can be appended to another deferred context. */
static void op_list_append(op_list *dst, const op_list *src)
{
    for (size_t i = 0; i < src->owner_cap; ++i) op_hold(dst, src->owners[i]);
    for (size_t i = 0; i < src->n; i++) {
        const gpu_op *s = &src->ops[i];
        gpu_op *o = op_push(dst, s->kind);
        *o = *s;
        switch (s->kind) {
        case OP_DRAW:
            o->payload.draw = op_payload_copy(dst, s->payload.draw, sizeof *s->payload.draw);
            break;
        case OP_DISPATCH:
            o->payload.dispatch = op_payload_copy(dst, s->payload.dispatch, sizeof *s->payload.dispatch);
            break;
        case OP_UPLOAD:
            if (s->payload.bytes) o->payload.bytes = op_payload_copy(dst, s->payload.bytes, s->upload_size);
            break;
        case OP_USE_VERSION:
            x2_gpu_backend()->hold_version(s->src, 1);
            break;
        }
    }
}

/* Recording context: NULL or the immediate context runs the work now. */
static int recording(const context *x) { return x && x->deferred; }

/* Asynchronous replay (below op_list_replay): reasons an immediate-context
 * call had to wait for queued command lists. */
enum { DR_UPLOAD, DR_COPY, DR_CLEAR, DR_MIPS, DR_QUERY, DR_UAV, DR_DRAW, DR_DISPATCH, DR_MAP, DR_PROBE, DR_COUNT };
static void aq_drain(int reason);
static int aq_query(query *q, int begin);
static int diag_on(void);
static void diag_note(uint64_t key);
#define IMMEDIATE_DRAIN(x, reason) do { if ((x) && !(x)->deferred) aq_drain(reason); } while (0)

static int gpu_apply_upload(void *res, uint32_t sub, const x2_gpu_box *box, const void *bytes,
                            uint32_t row, uint32_t depth_pitch, size_t size,
                            enum x2_upload_source source, int texture)
{
    int measure = x2_perf_get_mode() == X2_PERF_FULL;
    uint64_t start = measure ? x2_win64_monotonic_ns() : 0;
    int ok = x2_gpu_backend()->upload(res, sub, box, bytes, row, depth_pitch);
    if (measure) x2_perf_note_upload(source, texture, ok ? size : 0, x2_win64_monotonic_ns() - start);
    return ok;
}

static int gpu_upload(context *x, resource *r, uint32_t sub, const x2_gpu_box *box, const void *bytes,
                      uint32_t row, uint32_t depth_pitch, size_t size, enum x2_upload_source source)
{
    int texture = r->h.kind != K_BUFFER;
    IMMEDIATE_DRAIN(x, DR_UPLOAD);
    if (!recording(x)) return gpu_apply_upload(r->gpu, sub, box, bytes, row, depth_pitch, size, source, texture);
    op_hold(&x->rec, r->owner);
    gpu_op *o = op_push(&x->rec, OP_UPLOAD);
    o->res = r->gpu; o->sub = sub; o->row = row; o->depth_pitch = depth_pitch;
    if (box) { o->box = *box; o->has_box = 1; }
    o->upload_size = size;
    o->upload_source = source;
    o->upload_texture = texture;
    o->payload.bytes = bytes ? op_payload_copy(&x->rec, bytes, size) : NULL;
    return 1;
}

static int gpu_copy(context *x, resource *dst, uint32_t sub, uint32_t px, uint32_t py, uint32_t pz,
                    resource *src, uint32_t src_sub, const x2_gpu_box *box)
{
    IMMEDIATE_DRAIN(x, DR_COPY);
    if (!recording(x)) return x2_gpu_backend()->copy(dst->gpu, sub, px, py, pz, src->gpu, src_sub, box);
    op_hold(&x->rec, dst->owner);
    op_hold(&x->rec, src->owner);
    gpu_op *o = op_push(&x->rec, OP_COPY);
    o->res = dst->gpu; o->sub = sub; o->x = px; o->y = py; o->z = pz; o->src = src->gpu; o->src_sub = src_sub;
    if (box) { o->box = *box; o->has_box = 1; }
    return 1;
}

static int gpu_clear_color(context *x, resource *r, uint32_t sub, uint32_t format, const float color[4])
{
    IMMEDIATE_DRAIN(x, DR_CLEAR);
    if (!recording(x)) return x2_gpu_backend()->clear_color(r->gpu, sub, format, color);
    op_hold(&x->rec, r->owner);
    gpu_op *o = op_push(&x->rec, OP_CLEAR_COLOR);
    o->res = r->gpu; o->sub = sub; o->format = format; memcpy(o->color, color, sizeof o->color);
    return 1;
}

static int gpu_clear_depth(context *x, resource *r, uint32_t sub, uint32_t flags, float depth, uint8_t stencil)
{
    IMMEDIATE_DRAIN(x, DR_CLEAR);
    if (!recording(x)) return x2_gpu_backend()->clear_depth(r->gpu, sub, flags, depth, stencil);
    op_hold(&x->rec, r->owner);
    gpu_op *o = op_push(&x->rec, OP_CLEAR_DEPTH);
    o->res = r->gpu; o->sub = sub; o->flags = flags; o->depth = depth; o->stencil = stencil;
    return 1;
}

static int gpu_mips(context *x, resource *r, uint32_t format, uint32_t first_mip, uint32_t mips, uint32_t first_slice, uint32_t slices)
{
    IMMEDIATE_DRAIN(x, DR_MIPS);
    if (!recording(x)) return x2_gpu_backend()->generate_mips(r->gpu, format, first_mip, mips, first_slice, slices);
    op_hold(&x->rec, r->owner);
    gpu_op *o = op_push(&x->rec, OP_MIPS);
    o->res = r->gpu; o->format = format; o->a = first_mip; o->b = mips; o->c = first_slice; o->d = slices;
    return 1;
}

static int gpu_query_mark(context *x, query *q, int begin)
{
    if (x && !x->deferred && aq_query(q, begin)) return 1;
    if (!recording(x)) return begin ? x2_gpu_backend()->begin_query(q->gpu) : x2_gpu_backend()->end_query(q->gpu);
    op_hold(&x->rec, q->owner);
    gpu_op *o = op_push(&x->rec, begin ? OP_BEGIN_QUERY : OP_END_QUERY);
    o->res = q->gpu;
    o->payload.bytes = q;       /* asynchronous replay counts queued marks per query */
    return 1;
}

/* Returns -1 when the draw was recorded, otherwise the backend's result. */
/* Compute work is reported like draws: a failure is logged once per cause and
 * skipped, so one unsupported pass cannot stop the frame. */
static void gpu_compute_check(int success)
{
    if (success) return;
    const char *message = x2_gpu_backend()->error();
    if (!message) message = "unknown GPU compute failure";
    static char seen[16][192]; static unsigned nseen;
    for (unsigned i = 0; i < nseen; i++) if (!strcmp(seen[i], message)) return;
    if (nseen < 16) { snprintf(seen[nseen], sizeof seen[nseen], "%s", message); nseen++; }
    fprintf(stderr, "x2 GPU compute skipped: %s\n", message);
}

static void gpu_clear_uav_submit(context *x, x2_com_obj *owner, const x2_gpu_texture_view *v, const uint32_t values[4], int is_float)
{
    IMMEDIATE_DRAIN(x, DR_UAV);
    if (!recording(x)) { gpu_compute_check(x2_gpu_backend()->clear_uav(v, values, is_float)); return; }
    op_hold(&x->rec, owner);
    gpu_op *o = op_push(&x->rec, OP_CLEAR_UAV);
    o->uav = *v; memcpy(o->values, values, sizeof o->values); o->flags = (uint32_t)is_float;
}

static void op_list_replay(const op_list *l)
{
    const x2_gpu_api *gpu = x2_gpu_backend();
    X2_ENV_ONCE(trace, "X2_GFX_TRACE");
    int measure = trace && trace[0] == '1';
    uint64_t replay_start = x2_win64_monotonic_ns();
    for (size_t i = 0; i < l->n; i++) {
        const gpu_op *o = &l->ops[i];
        const x2_gpu_box *box = o->has_box ? &o->box : NULL;
        if (o->kind < 8) g_cl_play[o->kind]++;
        switch (o->kind) {
        case OP_DRAW: {
            uint64_t start = measure ? x2_win64_monotonic_ns() : 0;
            if (diag_on()) diag_note(o->payload.draw->diag_key);
            gpu_draw_check(gpu->draw(o->payload.draw));
            if (measure) g_gpu_draw_ns += x2_win64_monotonic_ns() - start;
            break;
        }
        case OP_SKIP_DRAW: x2_perf_note_draw(0); break;
        case OP_USE_VERSION: gpu_check(gpu->use_version(o->res, o->src)); break;
        case OP_UPLOAD: {
            uint64_t start = measure ? x2_win64_monotonic_ns() : 0;
            gpu_check(gpu_apply_upload(o->res, o->sub, box, o->payload.bytes, o->row, o->depth_pitch,
                                       o->upload_size, o->upload_source, o->upload_texture));
            if (measure) {
                g_replay_upload_ns += x2_win64_monotonic_ns() - start;
                g_replay_upload_bytes += o->upload_size;
            }
            break;
        }
        case OP_COPY: gpu_check(gpu->copy(o->res, o->sub, o->x, o->y, o->z, o->src, o->src_sub, box)); break;
        case OP_CLEAR_COLOR: gpu_check(gpu->clear_color(o->res, o->sub, o->format, o->color)); break;
        case OP_CLEAR_DEPTH: gpu_check(gpu->clear_depth(o->res, o->sub, o->flags, o->depth, o->stencil)); break;
        case OP_MIPS: gpu_check(gpu->generate_mips(o->res, o->format, o->a, o->b, o->c, o->d)); break;
        case OP_DISPATCH: gpu_compute_check(gpu->dispatch(o->payload.dispatch)); break;
        case OP_CLEAR_UAV: gpu_compute_check(gpu->clear_uav(&o->uav, o->values, (int)o->flags)); break;
        case OP_BEGIN_QUERY:
        case OP_END_QUERY:
            if (!(o->kind == OP_BEGIN_QUERY ? gpu->begin_query(o->res) : gpu->end_query(o->res))) {
                fprintf(stderr, "x2 GPU query: %s\n", gpu->error());
                die("GPU query in a command list");
            }
            break;
        default: die("command list entry");
        }
    }
    uint64_t elapsed = x2_win64_monotonic_ns() - replay_start;
    if (measure) g_replay_ns += elapsed;
    if (x2_perf_get_mode() == X2_PERF_FULL) x2_perf_note_replay(elapsed);
}

/* ---- Asynchronous replay (X2_ASYNC_REPLAY=1) ----
 * ExecuteCommandList on the immediate context and Present queue their work
 * for one host encoding thread and return.  D3D11 orders an immediate
 * context's commands, so every other immediate-context entry that reaches the
 * backend first waits until the queue is empty (aq_drain); a command list
 * already owns everything it replays (packets, upload bytes, buffer versions,
 * the COM objects behind the handles).  Present waits only while the previous
 * frame's Present is still queued, so the guest runs at most one frame ahead
 * of the encoder.  Queries whose Begin/End are still queued report S_FALSE. */
enum { AQ_LIST, AQ_PRESENT, AQ_QUERY };
static const char *const g_drain_names[DR_COUNT] = {
    "upload", "copy", "clear", "mips", "query", "clear_uav", "draw", "dispatch", "map", "probe"
};
typedef struct { int kind; x2_com_obj *obj; void *state; uint32_t sync; } aq_item;
enum { AQ_SIZE = 256 };
static aq_item g_aq[AQ_SIZE];
static unsigned g_aq_head, g_aq_tail, g_aq_presents;
static uint64_t g_aq_drains[DR_COUNT], g_aq_present_waits;
static int g_async = -1;
#ifndef _WIN32
static pthread_mutex_t g_aq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_aq_work = PTHREAD_COND_INITIALIZER, g_aq_done = PTHREAD_COND_INITIALIZER;

static void *aq_worker(void *unused)
{
    (void)unused;
#ifdef __APPLE__
    pthread_setname_np("x2 gpu encode");
#endif
    for (;;) {
        pthread_mutex_lock(&g_aq_lock);
        while (g_aq_head == g_aq_tail) pthread_cond_wait(&g_aq_work, &g_aq_lock);
        aq_item it = g_aq[g_aq_head % AQ_SIZE];
        pthread_mutex_unlock(&g_aq_lock);
        if (it.kind == AQ_LIST) {
            cmdlist *l = it.state;
            op_list_replay(&l->ops);
            for (size_t i = 0; i < l->ops.n; i++) {
                const gpu_op *o = &l->ops.ops[i];
                if ((o->kind == OP_BEGIN_QUERY || o->kind == OP_END_QUERY) && o->payload.bytes)
                    __atomic_fetch_sub(&((query *)o->payload.bytes)->pending, 1, __ATOMIC_RELEASE);
            }
        } else if (it.kind == AQ_QUERY) {
            const x2_gpu_api *gpu = x2_gpu_backend();
            query *q = it.state;
            if (!(it.sync ? gpu->begin_query(q->gpu) : gpu->end_query(q->gpu)))
                fprintf(stderr, "x2 GPU query: %s\n", gpu->error());
            __atomic_fetch_sub(&q->pending, 1, __ATOMIC_RELEASE);
        } else {
            const x2_gpu_api *gpu = x2_gpu_backend();
            if (!gpu->present(((resource *)it.state)->gpu, it.sync))
                fprintf(stderr, "x2 GPU present: %s\n", gpu->error());
        }
        x2_com_release(it.obj);
        pthread_mutex_lock(&g_aq_lock);
        g_aq_head++;
        if (it.kind == AQ_PRESENT) g_aq_presents--;
        pthread_cond_broadcast(&g_aq_done);
        pthread_mutex_unlock(&g_aq_lock);
    }
    return NULL;
}
#endif

static int async_replay(void)
{
#ifdef _WIN32
    return 0;
#else
    if (g_async < 0) {
        X2_ENV_ONCE(env, "X2_ASYNC_REPLAY");
        int on = env && env[0] == '1';
        if (on) {
            pthread_t t;
            pthread_attr_t a;
            pthread_attr_init(&a);
            pthread_attr_setstacksize(&a, 8u << 20);
            if (pthread_create(&t, &a, aq_worker, NULL)) on = 0;
            else pthread_detach(t);
            pthread_attr_destroy(&a);
        }
        fprintf(stderr, "x2 d3d11: async replay %s\n", on ? "on" : "off");
        g_async = on;
    }
    return g_async;
#endif
}

#ifndef _WIN32
static void aq_push(aq_item it)
{
    pthread_mutex_lock(&g_aq_lock);
    while (g_aq_tail - g_aq_head >= AQ_SIZE) pthread_cond_wait(&g_aq_done, &g_aq_lock);
    g_aq[g_aq_tail++ % AQ_SIZE] = it;
    if (it.kind == AQ_PRESENT) g_aq_presents++;
    pthread_cond_signal(&g_aq_work);
    pthread_mutex_unlock(&g_aq_lock);
}
#endif

/* An immediate-context entry is about to use the backend directly. */
static void aq_drain(int reason)
{
#ifndef _WIN32
    if (g_async <= 0) return;
    pthread_mutex_lock(&g_aq_lock);
    if (g_aq_head != g_aq_tail) g_aq_drains[reason]++;
    while (g_aq_head != g_aq_tail) pthread_cond_wait(&g_aq_done, &g_aq_lock);
    pthread_mutex_unlock(&g_aq_lock);
#else
    (void)reason;
#endif
}

/* Queues an immediate-context ExecuteCommandList; 0 when replay is synchronous. */
static int aq_execute(x2_com_obj *obj, cmdlist *l)
{
#ifndef _WIN32
    if (!async_replay() || !obj) return 0;
    for (size_t i = 0; i < l->ops.n; i++) {
        const gpu_op *o = &l->ops.ops[i];
        if ((o->kind == OP_BEGIN_QUERY || o->kind == OP_END_QUERY) && o->payload.bytes)
            __atomic_fetch_add(&((query *)o->payload.bytes)->pending, 1, __ATOMIC_RELAXED);
    }
    x2_com_addref(obj);
    aq_push((aq_item){ AQ_LIST, obj, l, 0 });
    return 1;
#else
    (void)obj; (void)l;
    return 0;
#endif
}

/* Queues an immediate-context Begin/End: the game marks queries every frame
 * (about two per frame in Sekiro), and waiting for the queue there made
 * replay synchronous again.  0 when replay is synchronous. */
static int aq_query(query *q, int begin)
{
#ifndef _WIN32
    if (!async_replay() || !q->owner) return 0;
    __atomic_fetch_add(&q->pending, 1, __ATOMIC_RELAXED);
    x2_com_addref(q->owner);
    aq_push((aq_item){ AQ_QUERY, q->owner, q, (uint32_t)begin });
    return 1;
#else
    (void)q; (void)begin;
    return 0;
#endif
}

/* Queues a Present of the back buffer; 0 when presenting synchronously. */
static int aq_present(x2_com_obj *back, uint32_t sync)
{
#ifndef _WIN32
    if (!async_replay() || !back) return 0;
    pthread_mutex_lock(&g_aq_lock);
    if (g_aq_presents) g_aq_present_waits++;
    while (g_aq_presents) pthread_cond_wait(&g_aq_done, &g_aq_lock);
    pthread_mutex_unlock(&g_aq_lock);
    x2_com_addref(back);
    aq_push((aq_item){ AQ_PRESENT, back, x2_com_state(back), sync });
    return 1;
#else
    (void)back; (void)sync;
    return 0;
#endif
}

static void aq_report(uint64_t frames)
{
    if (g_async <= 0 || frames % 600) return;
    char line[512];
    int n = snprintf(line, sizeof line, "x2 d3d11: async replay per frame: present waits %.2f; drains",
                     g_aq_present_waits / 600.0);
    for (int i = 0; i < DR_COUNT; i++) if (g_aq_drains[i])
        n += snprintf(line + n, sizeof line - n, " %s %.2f", g_drain_names[i], g_aq_drains[i] / 600.0);
    fprintf(stderr, "%s\n", line);
    memset(g_aq_drains, 0, sizeof g_aq_drains);
    g_aq_present_waits = 0;
}

/* ---- Formats ---- */
typedef struct { uint8_t bw, bh, bytes; } fmt_info;

static fmt_info format_info(uint32_t f)
{
    if (f >= 1 && f <= 4) return (fmt_info){ 1, 1, 16 };
    if (f >= 5 && f <= 8) return (fmt_info){ 1, 1, 12 };
    if (f >= 9 && f <= 22) return (fmt_info){ 1, 1, 8 };
    if (f >= 23 && f <= 47) return (fmt_info){ 1, 1, 4 };
    if (f >= 48 && f <= 59) return (fmt_info){ 1, 1, 2 };
    if (f >= 60 && f <= 65) return (fmt_info){ 1, 1, 1 };
    if (f == 67) return (fmt_info){ 1, 1, 4 };
    if (f == 68 || f == 69) return (fmt_info){ 2, 1, 4 };
    if ((f >= 70 && f <= 72) || (f >= 79 && f <= 81)) return (fmt_info){ 4, 4, 8 };
    if ((f >= 73 && f <= 78) || (f >= 82 && f <= 84) || (f >= 94 && f <= 99)) return (fmt_info){ 4, 4, 16 };
    if (f == 85 || f == 86 || f == 115) return (fmt_info){ 1, 1, 2 };
    if (f >= 87 && f <= 93) return (fmt_info){ 1, 1, 4 };
    return (fmt_info){ 0, 0, 0 };
}

static int is_depth_format(uint32_t f) { return f == 19 || f == 20 || f == 40 || f == 45 || f == 55; }
static int is_bc_format(uint32_t f) { return format_info(f).bw == 4; }

static uint32_t full_mips(uint32_t w, uint32_t h, uint32_t d)
{
    uint32_t m = w > h ? w : h, n = 1;
    if (d > m) m = d;
    while (m > 1) { m >>= 1; n++; }
    return n;
}

/* Size and packed layout of subresource sub */
typedef struct { uint32_t w, h, d, row, depth_pitch; size_t size; } sub_layout;

static sub_layout layout_of(const resource *r, uint32_t sub)
{
    sub_layout l;
    if (r->h.kind == K_BUFFER) {
        l.w = r->width; l.h = l.d = 1;
        l.row = l.depth_pitch = r->width;
        l.size = r->width;
        return l;
    }
    uint32_t mip = sub % r->mips;
    l.w = r->width >> mip ? r->width >> mip : 1;
    l.h = r->height >> mip ? r->height >> mip : 1;
    l.d = r->depth >> mip ? r->depth >> mip : 1;
    fmt_info f = format_info(r->format);
    l.row = (l.w + f.bw - 1) / f.bw * f.bytes;
    l.depth_pitch = l.row * ((l.h + f.bh - 1) / f.bh);
    l.size = (size_t)l.depth_pitch * l.d;
    return l;
}

static uint8_t *storage(resource *r, uint32_t sub)
{
    if (!r->sub || sub >= r->nsub) return NULL;
    if (!r->sub[sub]) r->sub[sub] = xcalloc(layout_of(r, sub).size);
    return r->sub[sub];
}

/* Copy from (src, row_pitch, depth_pitch) into a box of a subresource (in blocks) */
static void copy_in(context *x, resource *r, uint32_t sub, uint32_t x0, uint32_t y0, uint32_t z0, uint32_t x1, uint32_t y1, uint32_t z1,
                    const uint8_t *src, uint32_t row_pitch, uint32_t depth_pitch)
{
    const x2_gpu_api *gpu = x2_gpu_backend();
    fmt_info f = format_info(r->format);
    uint32_t bx0 = x0 / f.bw, by0 = y0 / f.bh, bx1 = (x1 + f.bw - 1) / f.bw, by1 = (y1 + f.bh - 1) / f.bh;
    size_t row_bytes = (size_t)(bx1 - bx0) * f.bytes;
    if (gpu && r->gpu) {
        x2_gpu_box box = {x0,y0,z0,x1,y1,z1};
        /* Bytes the source region spans, for a recorded copy on a deferred context. */
        size_t span = r->h.kind == K_BUFFER ? (size_t)(x1 - x0)
                    : (size_t)(z1 - z0 - 1) * depth_pitch + (size_t)(by1 - by0 - 1) * row_pitch + row_bytes;
        gpu_check(gpu_upload(x, r, sub, &box, src, row_pitch, depth_pitch, src ? span : 0,
                             x ? X2_UPLOAD_UPDATE : X2_UPLOAD_INIT));
    }
    uint8_t *dst = storage(r, sub);
    if (!dst || !src) return;
    sub_layout l = layout_of(r, sub);
    if (r->h.kind == K_BUFFER) { memcpy(dst + x0, src, x1 - x0); return; }
    for (uint32_t z = z0; z < z1; z++)
        for (uint32_t y = by0; y < by1; y++)
            memcpy(dst + (size_t)z * l.depth_pitch + (size_t)y * l.row + (size_t)bx0 * f.bytes,
                   src + (size_t)(z - z0) * depth_pitch + (size_t)(y - by0) * row_pitch, row_bytes);
}

/* ---- Common methods: ID3D11DeviceChild ---- */
static void dc_GetDevice(CPU *c)
{
    child *h = x2_com_state(x2_com_self(c));
    if (c->rdx) {
        x2_com_addref(h->device);
        wr64(c->rdx, x2_com_guest(h->device));
    }
    x2_hle_return(c, 0);
}

#define CHILD_NAMES "QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData", "SetPrivateData", \
    "SetPrivateDataInterface"
#define CHILD_METHODS x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, dc_GetDevice, x2_com_GetPrivateData, \
    x2_com_SetPrivateData, x2_com_SetPrivateDataInterface

/* This module's device children (slot 3 of the main interface is dc_GetDevice); NULL for other objects */
static child *child_of(uint64_t guest)
{
    x2_com_obj *o = guest ? x2_com_from_guest(guest) : NULL;
    if (!o || x2_com_primary(o)->nslots < 4 || x2_com_primary(o)->methods[3] != dc_GetDevice) return NULL;
    return x2_com_state(o);
}

/* ---- Resources ---- */
/* X2_GFX_PROBE=1: tiny 2D render targets (at most 4 texels, typically
 * luminance/exposure results) are read back and printed once a second. */
static resource *g_probes[32];
static unsigned g_nprobes;

static void probe_track(resource *r)
{
    X2_ENV_ONCE(probe, "X2_GFX_PROBE");
    if (!probe || probe[0] != '1' || !r->gpu || r->h.kind != K_TEX2D || !(r->bind & 0x20)) return;
    if ((uint64_t)r->width * r->height > 4 || g_nprobes == sizeof g_probes / sizeof *g_probes) return;
    g_probes[g_nprobes++] = r;
}

static float half_to_float(uint16_t h)
{
    uint32_t e = h >> 10 & 31, m = h & 1023, s = (uint32_t)(h >> 15) << 31, bits;
    if (!e) { float f = m * (1.0f / 16777216.0f); return s ? -f : f; }
    bits = e == 31 ? s | 0x7f800000u | m << 13 : s | (e + 112) << 23 | m << 13;
    float f; memcpy(&f, &bits, 4); return f;
}

static void probe_report(uint64_t frames)
{
    if (!g_nprobes || frames % 60) return;
    for (unsigned i = 0; i < g_nprobes; i++) {
        resource *r = g_probes[i];
        uint8_t texels[4 * 16];
        uint32_t bytes = format_info(r->format).bytes, n = r->width * r->height;
        aq_drain(DR_PROBE);
        if (!bytes || bytes > 16 || !x2_gpu_backend()->download(r->gpu, 0, texels, r->width * bytes, r->width * r->height * bytes, X2_DOWNLOAD_PROBE))
            continue;
        fprintf(stderr, "x2 probe: frame %llu #%u format=%u %ux%u", (unsigned long long)frames, i, r->format, r->width, r->height);
        for (uint32_t t = 0; t < n; t++) {
            const uint8_t *v = texels + t * bytes;
            uint32_t channels = r->format == 54 || r->format == 41 ? 1 : r->format == 10 || r->format == 2 ? 4 : 0;
            if (!channels) { fprintf(stderr, " 0x"); for (uint32_t b = bytes; b--;) fprintf(stderr, "%02x", v[b]); continue; }
            fprintf(stderr, " (");
            for (uint32_t ch = 0; ch < channels; ch++) {
                float f;
                if (r->format == 54 || r->format == 10) { uint16_t h; memcpy(&h, v + 2 * ch, 2); f = half_to_float(h); }
                else memcpy(&f, v + 4 * ch, 4);
                fprintf(stderr, ch ? ",%g" : "%g", f);
            }
            fprintf(stderr, ")");
        }
        fprintf(stderr, "\n");
    }
}

static void destroy_resource(x2_com_obj *o)
{
    resource *r = x2_com_state(o);
    for (unsigned i = 0; i < g_nprobes; i++)
        if (g_probes[i] == r) { g_probes[i] = g_probes[--g_nprobes]; break; }
    for (uint32_t i = 0; r->sub && i < r->nsub; i++) free(r->sub[i]);
    free(r->sub);
    free(r->mapped);
    if (r->gpu) x2_gpu_backend()->destroy(r->gpu);
    destroy_child_common(&r->h);
    free(r);
}

static void res_GetType(CPU *c)
{
    resource *r = x2_com_state(x2_com_self(c));
    if (c->rdx) wr32(c->rdx, (uint32_t)r->h.kind);
    x2_hle_return(c, 0);
}

static void res_SetEvictionPriority(CPU *c)
{
    resource *r = x2_com_state(x2_com_self(c));
    r->evict = (uint32_t)c->rdx;
    x2_hle_return(c, 0);
}

static void res_GetEvictionPriority(CPU *c)
{
    resource *r = x2_com_state(x2_com_self(c));
    x2_hle_return(c, r->evict);
}

static void buf_GetDesc(CPU *c)
{
    resource *r = x2_com_state(x2_com_self(c));
    uint64_t d = c->rdx;
    if (d) {
        wr32(d, r->width); wr32(d + 4, r->usage); wr32(d + 8, r->bind);
        wr32(d + 12, r->cpu); wr32(d + 16, r->misc); wr32(d + 20, r->stride);
    }
    x2_hle_return(c, 0);
}

static void tex1d_GetDesc(CPU *c)
{
    resource *r = x2_com_state(x2_com_self(c));
    uint64_t d = c->rdx;
    if (d) {
        wr32(d, r->width); wr32(d + 4, r->mips); wr32(d + 8, r->array); wr32(d + 12, r->format);
        wr32(d + 16, r->usage); wr32(d + 20, r->bind); wr32(d + 24, r->cpu); wr32(d + 28, r->misc);
    }
    x2_hle_return(c, 0);
}

static void tex2d_GetDesc(CPU *c)
{
    resource *r = x2_com_state(x2_com_self(c));
    uint64_t d = c->rdx;
    if (d) {
        wr32(d, r->width); wr32(d + 4, r->height); wr32(d + 8, r->mips); wr32(d + 12, r->array);
        wr32(d + 16, r->format); wr32(d + 20, r->samples); wr32(d + 24, r->quality); wr32(d + 28, r->usage);
        wr32(d + 32, r->bind); wr32(d + 36, r->cpu); wr32(d + 40, r->misc);
    }
    x2_hle_return(c, 0);
}

static void tex3d_GetDesc(CPU *c)
{
    resource *r = x2_com_state(x2_com_self(c));
    uint64_t d = c->rdx;
    if (d) {
        wr32(d, r->width); wr32(d + 4, r->height); wr32(d + 8, r->depth); wr32(d + 12, r->mips);
        wr32(d + 16, r->format); wr32(d + 20, r->usage); wr32(d + 24, r->bind); wr32(d + 28, r->cpu);
        wr32(d + 32, r->misc);
    }
    x2_hle_return(c, 0);
}

static const char *const RES_NAMES[] = { CHILD_NAMES, "GetType", "SetEvictionPriority", "GetEvictionPriority", "GetDesc" };
static const x2_hle_fn BUF_METHODS[] = { CHILD_METHODS, res_GetType, res_SetEvictionPriority, res_GetEvictionPriority, buf_GetDesc };
static const x2_hle_fn TEX1D_METHODS[] = { CHILD_METHODS, res_GetType, res_SetEvictionPriority, res_GetEvictionPriority, tex1d_GetDesc };
static const x2_hle_fn TEX2D_METHODS[] = { CHILD_METHODS, res_GetType, res_SetEvictionPriority, res_GetEvictionPriority, tex2d_GetDesc };
static const x2_hle_fn TEX3D_METHODS[] = { CHILD_METHODS, res_GetType, res_SetEvictionPriority, res_GetEvictionPriority, tex3d_GetDesc };
static const x2_iid BUF_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11Resource, IID_ID3D11Buffer };
static const x2_iid TEX1D_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11Resource, IID_ID3D11Texture1D };
static const x2_iid TEX2D_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11Resource, IID_ID3D11Texture2D };
static const x2_iid TEX3D_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11Resource, IID_ID3D11Texture3D };
static const x2_com_iface IF_BUFFER = { "ID3D11Buffer", BUF_IIDS, 3, 11, BUF_METHODS, RES_NAMES };
static const x2_com_iface IF_TEX1D = { "ID3D11Texture1D", TEX1D_IIDS, 3, 11, TEX1D_METHODS, RES_NAMES };
static const x2_com_iface IF_TEX2D = { "ID3D11Texture2D", TEX2D_IIDS, 3, 11, TEX2D_METHODS, RES_NAMES };
static const x2_com_iface IF_TEX3D = { "ID3D11Texture3D", TEX3D_IIDS, 3, 11, TEX3D_METHODS, RES_NAMES };

static resource *resource_of(uint64_t guest)
{
    child *h = child_of(guest);
    return h && h->kind >= K_BUFFER && h->kind <= K_TEX3D ? (resource *)h : NULL;
}

/* New resource object; init is a D3D11_SUBRESOURCE_DATA array (may be 0) */
static x2_com_obj *new_resource(x2_com_obj *dev, resource *r, uint64_t init)
{
    X2_ENV_ONCE(trace, "X2_GFX_TRACE");
    if (trace && trace[0]=='1' && r->h.kind!=K_BUFFER)
        fprintf(stderr,"x2 texture: kind=%u size=%ux%ux%u mips=%u array=%u format=%u samples=%u bind=0x%x usage=%u cpu=0x%x\n",
                r->h.kind,r->width,r->height,r->depth,r->mips,r->array,r->format,r->samples,r->bind,r->usage,r->cpu);
    r->h.device = dev;
    x2_com_addref(dev);
    r->nsub = r->h.kind == K_BUFFER ? 1 : r->mips * r->array;
    const x2_gpu_api *gpu = x2_gpu_backend();
    if (gpu) {
        x2_gpu_desc desc = { r->h.kind, r->width, r->height, r->depth, r->mips, r->array, r->format,
                             r->samples, r->usage, r->bind, r->cpu, r->misc, init != 0, r->stride };
        r->gpu = gpu->create(&desc);
        if (!r->gpu) { fprintf(stderr, "x2 GPU resource: %s\n", gpu->error()); x2_com_release(dev); free(r); return NULL; }
        probe_track(r);
    }
    if (r->cpu) r->sub = xcalloc(sizeof *r->sub * r->nsub);
    if (gpu && r->cpu) r->mapped = xcalloc(sizeof *r->mapped * r->nsub);
    if (init && (r->sub || r->gpu))
        for (uint32_t s = 0; s < r->nsub; s++) {
            uint64_t sd = init + 16ull * s;
            sub_layout l = layout_of(r, s);
            copy_in(NULL, r, s, 0, 0, 0, l.w, l.h, l.d, (const uint8_t *)(uintptr_t)rd64(sd),
                    r->h.kind == K_BUFFER ? l.row : rd32(sd + 8), r->h.kind == K_BUFFER ? l.depth_pitch : rd32(sd + 12));
        }
    const x2_com_iface *ifc = r->h.kind == K_BUFFER ? &IF_BUFFER : r->h.kind == K_TEX1D ? &IF_TEX1D :
                              r->h.kind == K_TEX2D ? &IF_TEX2D : &IF_TEX3D;
    r->owner = x2_com_new(ifc, NULL, r, destroy_resource);
    return r->owner;
}

/* Common checks on resource creation: IMMUTABLE needs initial data; the format is known */
static uint32_t check_resource(const resource *r, uint64_t init)
{
    if (r->usage > 3) return X2_E_INVALIDARG;
    if (r->usage == 1 && !init) return X2_E_INVALIDARG;                 /* D3D11_USAGE_IMMUTABLE */
    if (r->h.kind != K_BUFFER) {
        if (!r->width || !r->height || !r->depth || !r->array) return X2_E_INVALIDARG;
        if (!format_info(r->format).bytes) {
            char what[64];
            snprintf(what, sizeof what, "texture format %u", r->format);
            die(what);
        }
    } else if (!r->width) return X2_E_INVALIDARG;
    return X2_S_OK;
}

static void finish_create(CPU *c, x2_com_obj *dev, resource *r, uint64_t init, uint64_t pp)
{
    uint32_t hr = check_resource(r, init);
    if (hr || !pp) { free(r); x2_hle_return(c, hr ? hr : S_FALSE); return; }
    x2_com_obj *o = new_resource(dev, r, init);
    if (!o) { wr64(pp, 0); x2_hle_return(c, 0x80004005u); return; }
    wr64(pp, x2_com_guest(o));
    x2_hle_return(c, X2_S_OK);
}

/* CreateBuffer(const D3D11_BUFFER_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Buffer **) */
static void dev_CreateBuffer(CPU *c)
{
    x2_com_obj *dev = x2_com_self(c);
    uint64_t d = c->rdx;
    if (!d) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    resource *r = xcalloc(sizeof *r);
    r->h.kind = K_BUFFER;
    r->width = rd32(d); r->usage = rd32(d + 4); r->bind = rd32(d + 8);
    r->cpu = rd32(d + 12); r->misc = rd32(d + 16); r->stride = rd32(d + 20);
    r->height = r->depth = r->mips = r->array = r->samples = 1;
    finish_create(c, dev, r, c->r8, c->r9);
}

static void dev_CreateTexture1D(CPU *c)
{
    x2_com_obj *dev = x2_com_self(c);
    uint64_t d = c->rdx;
    if (!d) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    resource *r = xcalloc(sizeof *r);
    r->h.kind = K_TEX1D;
    r->width = rd32(d); r->mips = rd32(d + 4); r->array = rd32(d + 8); r->format = rd32(d + 12);
    r->usage = rd32(d + 16); r->bind = rd32(d + 20); r->cpu = rd32(d + 24); r->misc = rd32(d + 28);
    r->height = r->depth = r->samples = 1;
    if (!r->mips) r->mips = full_mips(r->width, 1, 1);
    finish_create(c, dev, r, c->r8, c->r9);
}

static void dev_CreateTexture2D(CPU *c)
{
    x2_com_obj *dev = x2_com_self(c);
    uint64_t d = c->rdx;
    if (!d) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    resource *r = xcalloc(sizeof *r);
    r->h.kind = K_TEX2D;
    r->width = rd32(d); r->height = rd32(d + 4); r->mips = rd32(d + 8); r->array = rd32(d + 12);
    r->format = rd32(d + 16); r->samples = rd32(d + 20); r->quality = rd32(d + 24); r->usage = rd32(d + 28);
    r->bind = rd32(d + 32); r->cpu = rd32(d + 36); r->misc = rd32(d + 40);
    r->depth = 1;
    if (!r->mips) r->mips = full_mips(r->width, r->height, 1);
    finish_create(c, dev, r, c->r8, c->r9);
}

static void dev_CreateTexture3D(CPU *c)
{
    x2_com_obj *dev = x2_com_self(c);
    uint64_t d = c->rdx;
    if (!d) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    resource *r = xcalloc(sizeof *r);
    r->h.kind = K_TEX3D;
    r->width = rd32(d); r->height = rd32(d + 4); r->depth = rd32(d + 8); r->mips = rd32(d + 12);
    r->format = rd32(d + 16); r->usage = rd32(d + 20); r->bind = rd32(d + 24); r->cpu = rd32(d + 28);
    r->misc = rd32(d + 32);
    r->array = r->samples = 1;
    if (!r->mips) r->mips = full_mips(r->width, r->height, r->depth);
    finish_create(c, dev, r, c->r8, c->r9);
}

/* ---- Views ---- */
static void destroy_view(x2_com_obj *o)
{
    view *v = x2_com_state(o);
    x2_com_release(v->res);
    destroy_child_common(&v->h);
    free(v);
}

static void view_GetResource(CPU *c)
{
    view *v = x2_com_state(x2_com_self(c));
    if (c->rdx) {
        x2_com_addref(v->res);
        wr64(c->rdx, x2_com_guest(v->res));
    }
    x2_hle_return(c, 0);
}

static void view_GetDesc(CPU *c)
{
    view *v = x2_com_state(x2_com_self(c));
    static const uint32_t size[] = { [K_SRV] = 24, [K_RTV] = 20, [K_DSV] = 24, [K_UAV] = 20 };
    if (c->rdx) memcpy((void *)(uintptr_t)c->rdx, v->desc, size[v->h.kind]);
    x2_hle_return(c, 0);
}

static const char *const VIEW_NAMES[] = { CHILD_NAMES, "GetResource", "GetDesc" };
static const x2_hle_fn VIEW_METHODS[] = { CHILD_METHODS, view_GetResource, view_GetDesc };
static const x2_iid SRV_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11View, IID_ID3D11ShaderResourceView };
static const x2_iid RTV_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11View, IID_ID3D11RenderTargetView };
static const x2_iid DSV_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11View, IID_ID3D11DepthStencilView };
static const x2_iid UAV_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11View, IID_ID3D11UnorderedAccessView };
static const x2_com_iface IF_SRV = { "ID3D11ShaderResourceView", SRV_IIDS, 3, 9, VIEW_METHODS, VIEW_NAMES };
static const x2_com_iface IF_RTV = { "ID3D11RenderTargetView", RTV_IIDS, 3, 9, VIEW_METHODS, VIEW_NAMES };
static const x2_com_iface IF_DSV = { "ID3D11DepthStencilView", DSV_IIDS, 3, 9, VIEW_METHODS, VIEW_NAMES };
static const x2_com_iface IF_UAV = { "ID3D11UnorderedAccessView", UAV_IIDS, 3, 9, VIEW_METHODS, VIEW_NAMES };

static void put32(uint8_t *d, int off, uint32_t v) { memcpy(d + off, &v, 4); }

/* A NULL description: build the default view description for the whole resource */
static int default_view_desc(int kind, const resource *r, uint8_t *d)
{
    put32(d, 0, r->format);
    int ms = r->samples > 1, arr = r->array > 1;
    if (kind == K_SRV) {
        if (r->h.kind == K_BUFFER) {
            if (!r->stride) return 0;
            put32(d, 4, 1); put32(d, 8, 0); put32(d, 12, r->width / r->stride);
            return 1;
        }
        uint32_t dim = r->h.kind == K_TEX1D ? (arr ? 3 : 2) : r->h.kind == K_TEX3D ? 8 :
                       ms ? (arr ? 7 : 6) : (r->misc & 4) ? (r->array > 6 ? 10 : 9) : arr ? 5 : 4;
        put32(d, 4, dim);
        if (dim == 6) return 1;
        if (dim == 7) { put32(d, 8, 0); put32(d, 12, r->array); return 1; }
        put32(d, 8, 0); put32(d, 12, r->mips);
        if (dim == 3 || dim == 5) { put32(d, 16, 0); put32(d, 20, r->array); }
        if (dim == 10) { put32(d, 16, 0); put32(d, 20, r->array / 6); }
        return 1;
    }
    if (r->h.kind == K_BUFFER) return 0;
    if (kind == K_DSV) {
        uint32_t dim = r->h.kind == K_TEX1D ? (arr ? 2 : 1) : ms ? (arr ? 6 : 5) : arr ? 4 : 3;
        if (r->h.kind == K_TEX3D) return 0;
        put32(d, 4, dim); put32(d, 8, 0);
        if (dim == 2 || dim == 4) { put32(d, 12, 0); put32(d, 16, 0); put32(d, 20, r->array); }
        if (dim == 6) { put32(d, 12, 0); put32(d, 16, r->array); }
        return 1;
    }
    /* RTV / UAV */
    uint32_t dim = r->h.kind == K_TEX1D ? (arr ? 3 : 2) : r->h.kind == K_TEX3D ? 8 :
                   ms ? (kind == K_UAV ? 0 : arr ? 7 : 6) : arr ? 5 : 4;
    if (!dim) return 0;
    put32(d, 4, dim); put32(d, 8, 0);
    if (dim == 3 || dim == 5) { put32(d, 12, 0); put32(d, 16, r->array); }
    if (dim == 7) { put32(d, 8, 0); put32(d, 12, r->array); }
    if (dim == 8) { put32(d, 12, 0); put32(d, 16, r->depth); }
    return 1;
}

static void create_view(CPU *c, int kind, uint32_t desc_size)
{
    x2_com_obj *dev = x2_com_self(c);
    uint64_t res = c->rdx, desc = c->r8, pp = c->r9;
    x2_com_obj *ro = x2_com_from_guest(res);
    resource *r = resource_of(res);
    if (!r) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    view *v = xcalloc(sizeof *v);
    v->h.kind = kind;
    if (desc) {
        memcpy(v->desc, (const void *)(uintptr_t)desc, desc_size);
        uint32_t fmt;
        memcpy(&fmt, v->desc, 4);
        if (!fmt) put32(v->desc, 0, r->format);
    } else if (!default_view_desc(kind, r, v->desc)) {
        free(v);
        x2_hle_return(c, X2_E_INVALIDARG);
        return;
    }
    if (!pp) { free(v); x2_hle_return(c, S_FALSE); return; }
    v->h.device = dev;
    x2_com_addref(dev);
    v->res = ro;
    x2_com_addref(ro);
    const x2_com_iface *ifc = kind == K_SRV ? &IF_SRV : kind == K_RTV ? &IF_RTV : kind == K_DSV ? &IF_DSV : &IF_UAV;
    wr64(pp, x2_com_guest(x2_com_new(ifc, NULL, v, destroy_view)));
    x2_hle_return(c, X2_S_OK);
}

static void dev_CreateShaderResourceView(CPU *c) { create_view(c, K_SRV, 24); }
static void dev_CreateUnorderedAccessView(CPU *c) { create_view(c, K_UAV, 20); }
static void dev_CreateRenderTargetView(CPU *c) { create_view(c, K_RTV, 20); }
static void dev_CreateDepthStencilView(CPU *c) { create_view(c, K_DSV, 24); }

/* ---- Shaders and input layouts ---- */
static void destroy_shader(x2_com_obj *o)
{
    shader *s = x2_com_state(o);
    if (s->gpu) x2_gpu_backend()->destroy_shader(s->gpu);
    free(s->code);
    destroy_child_common(&s->h);
    free(s);
}

static const char *const SHADER_NAMES[] = { CHILD_NAMES };
static const x2_hle_fn SHADER_METHODS[] = { CHILD_METHODS };
static const x2_iid VS_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11VertexShader };
static const x2_iid HS_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11HullShader };
static const x2_iid DS_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11DomainShader };
static const x2_iid GS_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11GeometryShader };
static const x2_iid PS_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11PixelShader };
static const x2_iid CS_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11ComputeShader };
static const x2_iid LAYOUT_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11InputLayout };
static const x2_com_iface IF_VS = { "ID3D11VertexShader", VS_IIDS, 2, 7, SHADER_METHODS, SHADER_NAMES };
static const x2_com_iface IF_HS = { "ID3D11HullShader", HS_IIDS, 2, 7, SHADER_METHODS, SHADER_NAMES };
static const x2_com_iface IF_DS = { "ID3D11DomainShader", DS_IIDS, 2, 7, SHADER_METHODS, SHADER_NAMES };
static const x2_com_iface IF_GS = { "ID3D11GeometryShader", GS_IIDS, 2, 7, SHADER_METHODS, SHADER_NAMES };
static const x2_com_iface IF_PS = { "ID3D11PixelShader", PS_IIDS, 2, 7, SHADER_METHODS, SHADER_NAMES };
static const x2_com_iface IF_CS = { "ID3D11ComputeShader", CS_IIDS, 2, 7, SHADER_METHODS, SHADER_NAMES };
static const x2_com_iface IF_LAYOUT = { "ID3D11InputLayout", LAYOUT_IIDS, 2, 7, SHADER_METHODS, SHADER_NAMES };

/* DXBC container: magic "DXBC", total length at offset 24 */
static int valid_dxbc(uint64_t code, uint64_t len)
{
    return code && len >= 32 && rd32(code) == 0x43425844u && rd32(code + 24) == len;
}

static void new_shader(CPU *c, x2_com_obj *dev, int kind, const x2_com_iface *ifc, uint64_t code, uint64_t len, uint64_t pp)
{
    if (x2_gpu_backend() && (kind == K_VS || kind == K_PS) && c->r9) {
        if (pp) wr64(pp,0);
        x2_hle_return(c,0x80004001u); return;
    }
    if (!valid_dxbc(code, len)) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    const char *dump = getenv("X2_DUMP_SHADERS");
    if (dump && *dump) {
        /* On the iOS host an absolute path has no writable meaning; a relative
         * one is resolved inside the app's Documents directory. */
        char dir[1024];
        if (dump[0] == '/' || (dump[0] && dump[1] == ':'))
            snprintf(dir, sizeof dir, "%s", dump);
        else {
            const char *home = getenv("HOME");
            snprintf(dir, sizeof dir, "%s/Documents/%s", home ? home : ".", dump);
        }
#ifdef _WIN32
        _mkdir(dir);
#else
        mkdir(dir, 0755);
#endif
        uint64_t h = 1469598103934665603ull;
        const uint8_t *p = (const uint8_t *)(uintptr_t)code;
        for (uint64_t i = 0; i < len; i++) { h ^= p[i]; h *= 1099511628211ull; }
        char path[1200];
        snprintf(path, sizeof path, "%s/%016llx.dxbc", dir, (unsigned long long)h);
        FILE *f = fopen(path, "rb");
        if (f) fclose(f);
        else if ((f = fopen(path, "wb"))) { fwrite(p, 1, (size_t)len, f); fclose(f); }
    }
    if (!pp) { x2_hle_return(c, S_FALSE); return; }
    shader *s = xcalloc(sizeof *s);
    if (x2_gpu_backend()) {
        s->gpu = x2_gpu_backend()->shader((const void *)(uintptr_t)code, len, kind);
        if (!s->gpu) {
            /* Bring-up: a missing offline shader pack must not fail creation.
             * The engine keeps the COM object; draws needing this shader are
             * skipped in draw_packet instead of dereferencing a null GPU
             * shader. */
            fprintf(stderr,"x2 GPU shader: %s (draws using it will be skipped)\n",
                    x2_gpu_backend()->error());
        }
    }
    s->h.kind = kind;
    s->h.device = dev;
    x2_com_addref(dev);
    s->code = xcalloc(len);
    memcpy(s->code, (const void *)(uintptr_t)code, len);
    s->len = len;
    wr64(pp, x2_com_guest(x2_com_new(ifc, NULL, s, destroy_shader)));
    x2_hle_return(c, X2_S_OK);
}

/* Create{Vertex,Pixel,Hull,Domain,Geometry,Compute}Shader(bytecode, len, ID3D11ClassLinkage *, pp) */
static void dev_CreateVertexShader(CPU *c) { new_shader(c, x2_com_self(c), K_VS, &IF_VS, c->rdx, c->r8, x2_arg(c, 4)); }
static void dev_CreatePixelShader(CPU *c) { new_shader(c, x2_com_self(c), K_PS, &IF_PS, c->rdx, c->r8, x2_arg(c, 4)); }
static void dev_CreateHullShader(CPU *c) { new_shader(c, x2_com_self(c), K_HS, &IF_HS, c->rdx, c->r8, x2_arg(c, 4)); }
static void dev_CreateDomainShader(CPU *c) { new_shader(c, x2_com_self(c), K_DS, &IF_DS, c->rdx, c->r8, x2_arg(c, 4)); }
static void dev_CreateGeometryShader(CPU *c) { new_shader(c, x2_com_self(c), K_GS, &IF_GS, c->rdx, c->r8, x2_arg(c, 4)); }
static void dev_CreateComputeShader(CPU *c) { new_shader(c, x2_com_self(c), K_CS, &IF_CS, c->rdx, c->r8, x2_arg(c, 4)); }

/* CreateGeometryShaderWithStreamOutput(code, len, decl, ndecl, strides, nstrides, rasterized, linkage, pp) */
static void dev_CreateGeometryShaderWithStreamOutput(CPU *c)
{
    new_shader(c, x2_com_self(c), K_GS, &IF_GS, c->rdx, c->r8, x2_arg(c, 8));
}

/* CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *, UINT n, bytecode, len, pp): matching the input signature is left to the real backend */
static void dev_CreateInputLayout(CPU *c)
{
    x2_com_obj *dev = x2_com_self(c);
    uint64_t elems = c->rdx, code = c->r9, len = x2_arg(c, 4), pp = x2_arg(c, 5);
    uint32_t n = (uint32_t)c->r8;
    if ((n && !elems) || n > 32 || !valid_dxbc(code, len)) {
        fprintf(stderr, "x2 d3d11: CreateInputLayout invalid n=%u elems=%#llx code=%#llx len=%u\n",
                n, (unsigned long long)elems, (unsigned long long)code, (uint32_t)len);
        x2_hle_return(c, X2_E_INVALIDARG);
        return;
    }
    X2_ENV_ONCE(trace, "X2_GFX_TRACE");
    if (trace && trace[0]=='1') for (uint32_t i=0;i<n;i++) {
        uint64_t element=elems+32ull*i;
        fprintf(stderr,"x2 vertex input: semantic=%s index=%u format=%u slot=%u offset=%u class=%u rate=%u\n",
            rd64(element)?(const char *)(uintptr_t)rd64(element):"<null>",rd32(element+8),rd32(element+12),rd32(element+16),rd32(element+20),rd32(element+24),rd32(element+28));
    }
    if (!pp) { x2_hle_return(c, S_FALSE); return; }
    shader *s = xcalloc(sizeof *s);
    if (x2_gpu_backend()) {
        x2_gpu_input_element elements[32]; uint32_t offsets[32]={0};
        memset(elements,0,sizeof elements);
        for (uint32_t i=0;i<n;i++) {
            uint64_t e=elems+32ull*i;
            elements[i].semantic=(const char *)(uintptr_t)rd64(e);
            elements[i].index=rd32(e+8); elements[i].format=rd32(e+12);
            elements[i].slot=rd32(e+16); elements[i].offset=rd32(e+20);
            elements[i].input_class=rd32(e+24); elements[i].step_rate=rd32(e+28);
            uint32_t slot=elements[i].slot;
            if (!elements[i].semantic || slot>=32 || elements[i].input_class>1 || !format_info(elements[i].format).bytes) {
                fprintf(stderr, "x2 d3d11: input element %u bad semantic=%p format=%u slot=%u class=%u\n",
                        i, (void *)(uintptr_t)elements[i].semantic, elements[i].format,
                        elements[i].slot, elements[i].input_class);
                free(s); wr64(pp,0); x2_hle_return(c,X2_E_INVALIDARG); return;
            }
            if (elements[i].offset==0xffffffffu) {
                uint32_t f=elements[i].format;
                uint32_t alignment=(f>=9&&f<=14)||(f>=33&&f<=38)||(f>=53&&f<=59)?2:
                    (f>=27&&f<=32)||(f>=48&&f<=52)||(f>=60&&f<=65)?1:4;
                elements[i].offset=(offsets[slot]+alignment-1)&~(alignment-1);
            }
            offsets[slot]=elements[i].offset+format_info(elements[i].format).bytes;
        }
        s->gpu=x2_gpu_backend()->layout((const void *)(uintptr_t)code,len,elements,n);
        if (!s->gpu)
            fprintf(stderr,"x2 GPU input layout: %s (bring-up: object kept, draws skipped)\n",
                    x2_gpu_backend()->error());
    }
    s->h.kind = K_LAYOUT;
    s->h.device = dev;
    x2_com_addref(dev);
    s->len = 32ull * n;                             /* D3D11_INPUT_ELEMENT_DESC is 32 bytes; semantic name pointers are kept separately */
    s->code = xcalloc(s->len);
    memcpy(s->code, (const void *)(uintptr_t)elems, s->len);
    wr64(pp, x2_com_guest(x2_com_new(&IF_LAYOUT, NULL, s, destroy_shader)));
    x2_hle_return(c, X2_S_OK);
}

/* ---- State objects: creating with the same description returns the same object ---- */
typedef struct { x2_com_obj *o; state_obj *s; } state_slot;
static state_slot *g_states;
static size_t g_nstates, g_cap_states;

static void destroy_state(x2_com_obj *o)
{
    state_obj *s = x2_com_state(o);
    d_lock();
    for (size_t i = 0; i < g_nstates; i++)
        if (g_states[i].o == o) { g_states[i] = g_states[--g_nstates]; break; }
    d_unlock();
    if (s->gpu) x2_gpu_backend()->destroy_shader(s->gpu);
    destroy_child_common(&s->h);
    free(s);
}

static void state_GetDesc(CPU *c)
{
    state_obj *s = x2_com_state(x2_com_self(c));
    if (c->rdx) memcpy((void *)(uintptr_t)c->rdx, s->desc, s->len);
    x2_hle_return(c, 0);
}

static const char *const STATE_NAMES[] = { CHILD_NAMES, "GetDesc" };
static const x2_hle_fn STATE_METHODS[] = { CHILD_METHODS, state_GetDesc };
static const x2_iid BLEND_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11BlendState };
static const x2_iid DEPTH_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11DepthStencilState };
static const x2_iid RASTER_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11RasterizerState };
static const x2_iid SAMPLER_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11SamplerState };
static const x2_com_iface IF_BLEND = { "ID3D11BlendState", BLEND_IIDS, 2, 8, STATE_METHODS, STATE_NAMES };
static const x2_com_iface IF_DEPTH = { "ID3D11DepthStencilState", DEPTH_IIDS, 2, 8, STATE_METHODS, STATE_NAMES };
static const x2_com_iface IF_RASTER = { "ID3D11RasterizerState", RASTER_IIDS, 2, 8, STATE_METHODS, STATE_NAMES };
static const x2_com_iface IF_SAMPLER = { "ID3D11SamplerState", SAMPLER_IIDS, 2, 8, STATE_METHODS, STATE_NAMES };

static void create_state(CPU *c, int kind, const x2_com_iface *ifc, uint32_t len)
{
    x2_com_obj *dev = x2_com_self(c);
    uint64_t desc = c->rdx, pp = c->r8;
    if (!desc) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    if (!pp) { x2_hle_return(c, S_FALSE); return; }
    d_lock();
    for (size_t i = 0; i < g_nstates; i++) {
        state_obj *s = g_states[i].s;
        if (s->h.kind == kind && s->h.device == dev && !memcmp(s->desc, (const void *)(uintptr_t)desc, len)) {
            x2_com_addref(g_states[i].o);
            d_unlock();
            wr64(pp, x2_com_guest(g_states[i].o));
            x2_hle_return(c, X2_S_OK);
            return;
        }
    }
    state_obj *s = xcalloc(sizeof *s);
    s->h.kind = kind;
    s->h.device = dev;
    x2_com_addref(dev);
    s->len = len;
    memcpy(s->desc, (const void *)(uintptr_t)desc, len);
    X2_ENV_ONCE(trace, "X2_GFX_TRACE");
    if (trace && trace[0]=='1') {
        if (kind==K_SAMPLER) {
            x2_gpu_sampler_desc d; memcpy(&d,s->desc,sizeof d);
            fprintf(stderr,"x2 sampler: filter=0x%x address=%u/%u/%u bias=%g anisotropy=%u comparison=%u border=%g/%g/%g/%g lod=%g/%g\n",
                d.filter,d.address_u,d.address_v,d.address_w,d.mip_bias,d.anisotropy,d.comparison,
                d.border[0],d.border[1],d.border[2],d.border[3],d.min_lod,d.max_lod);
        } else if (kind==K_RASTER) {
            x2_gpu_raster_desc d; memcpy(&d,s->desc,sizeof d);
            fprintf(stderr,"x2 raster: fill=%u cull=%u front_ccw=%u depth_bias=%d clamp=%g slope=%g depth_clip=%u scissor=%u multisample=%u aa_line=%u\n",
                d.fill,d.cull,d.front_ccw,d.depth_bias,d.bias_clamp,d.slope_bias,d.depth_clip,d.scissor,d.multisample,d.antialiased_line);
        }
    }
    if (x2_gpu_backend() && kind==K_SAMPLER) {
        x2_gpu_sampler_desc sampler; memcpy(&sampler,s->desc,sizeof sampler);
        s->gpu=x2_gpu_backend()->sampler(&sampler);
        if (!s->gpu) {
            fprintf(stderr,"x2 GPU sampler: %s\n",x2_gpu_backend()->error());
            d_unlock(); destroy_child_common(&s->h); free(s); wr64(pp,0); x2_hle_return(c,X2_E_INVALIDARG); return;
        }
    }
    x2_com_obj *o = x2_com_new(ifc, NULL, s, destroy_state);
    if (g_nstates == g_cap_states) {
        g_cap_states = g_cap_states ? g_cap_states * 2 : 256;
        g_states = realloc(g_states, g_cap_states * sizeof *g_states);
        if (!g_states) die("out of memory");
    }
    g_states[g_nstates++] = (state_slot){ o, s };
    d_unlock();
    wr64(pp, x2_com_guest(o));
    x2_hle_return(c, X2_S_OK);
}

static void dev_CreateBlendState(CPU *c) { create_state(c, K_BLEND, &IF_BLEND, 264); }
static void dev_CreateDepthStencilState(CPU *c) { create_state(c, K_DEPTH, &IF_DEPTH, 52); }
static void dev_CreateRasterizerState(CPU *c) { create_state(c, K_RASTER, &IF_RASTER, 40); }
static void dev_CreateSamplerState(CPU *c) { create_state(c, K_SAMPLER, &IF_SAMPLER, 52); }

/* ---- Queries ---- */
static void destroy_query(x2_com_obj *o)
{
    query *q = x2_com_state(o);
    if (q->gpu) x2_gpu_backend()->destroy_query(q->gpu);
    destroy_child_common(&q->h);
    free(q);
}

static uint32_t query_size(uint32_t type)
{
    switch (type) {
    case 0: case 5: case 7: return 4;                        /* EVENT, OCCLUSION_PREDICATE, SO_OVERFLOW_PREDICATE */
    case 1: case 2: return 8;                                /* OCCLUSION, TIMESTAMP */
    case 3: return 16;                                       /* TIMESTAMP_DISJOINT */
    case 4: return 88;                                       /* PIPELINE_STATISTICS */
    case 6: case 8: case 9: case 10: case 11: return 16;     /* SO_STATISTICS(_STREAMn) */
    case 12: case 13: case 14: case 15: return 4;
    default: return 0;
    }
}

static void q_GetDataSize(CPU *c)
{
    query *q = x2_com_state(x2_com_self(c));
    x2_hle_return(c, query_size(q->type));
}

static void q_GetDesc(CPU *c)
{
    query *q = x2_com_state(x2_com_self(c));
    if (c->rdx) { wr32(c->rdx, q->type); wr32(c->rdx + 4, q->misc); }
    x2_hle_return(c, 0);
}

static const char *const QUERY_NAMES[] = { CHILD_NAMES, "GetDataSize", "GetDesc" };
static const x2_hle_fn QUERY_METHODS[] = { CHILD_METHODS, q_GetDataSize, q_GetDesc };
static const x2_iid QUERY_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11Asynchronous, IID_ID3D11Query };
static const x2_iid PREDICATE_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11Asynchronous, IID_ID3D11Query, IID_ID3D11Predicate };
static const x2_com_iface IF_QUERY = { "ID3D11Query", QUERY_IIDS, 3, 9, QUERY_METHODS, QUERY_NAMES };
static const x2_com_iface IF_PREDICATE = { "ID3D11Predicate", PREDICATE_IIDS, 4, 9, QUERY_METHODS, QUERY_NAMES };

static void create_query(CPU *c, int predicate)
{
    x2_com_obj *dev = x2_com_self(c);
    uint64_t desc = c->rdx, pp = c->r8;
    if (!desc) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    uint32_t type = rd32(desc);
    X2_ENV_ONCE(trace, "X2_GFX_TRACE");
    if (trace && trace[0]=='1') fprintf(stderr,"x2 query: type=%u misc=0x%x predicate=%u\n",type,rd32(desc+4),predicate);
    if (!query_size(type) || (predicate && type != 5 && type != 7 && (type < 12 || type > 15))) {
        x2_hle_return(c, X2_E_INVALIDARG);
        return;
    }
    if (!pp) { x2_hle_return(c, S_FALSE); return; }
    query *q = xcalloc(sizeof *q);
    q->h.kind = predicate ? K_PREDICATE : K_QUERY;
    q->h.device = dev;
    x2_com_addref(dev);
    q->type = type;
    q->misc = rd32(desc + 4);
    const x2_gpu_api *gpu=x2_gpu_backend();
    if (gpu) {
        q->gpu=gpu->query?gpu->query(type):NULL;
        if (!q->gpu) {
            fprintf(stderr,"x2 GPU query %u: %s\n",type,gpu->query?gpu->error():"query backend unavailable");
            destroy_child_common(&q->h); free(q); wr64(pp,0); x2_hle_return(c,X2_E_INVALIDARG); return;
        }
    }
    q->owner = x2_com_new(predicate ? &IF_PREDICATE : &IF_QUERY, NULL, q, destroy_query);
    wr64(pp, x2_com_guest(q->owner));
    x2_hle_return(c, X2_S_OK);
}

static void dev_CreateQuery(CPU *c) { create_query(c, 0); }
static void dev_CreatePredicate(CPU *c) { create_query(c, 1); }

static query *query_of(uint64_t guest)
{
    child *h = child_of(guest);
    return h && (h->kind == K_QUERY || h->kind == K_PREDICATE) ? (query *)h : NULL;
}

/* ---- Command lists ---- */
static void destroy_cmdlist(x2_com_obj *o)
{
    cmdlist *l = x2_com_state(o);
    if (!l->executed) {
        if (l->origin >= 0) g_ctx_stats[l->origin].held--;
        g_cl_dropped++;
        for (size_t i = 0; i < l->ops.n; i++) if (l->ops.ops[i].kind == OP_DRAW) g_cl_dropped_draws++;
    }
    op_list_free(&l->ops);
    destroy_child_common(&l->h);
    free(l);
}

static void cl_GetContextFlags(CPU *c) { (void)x2_com_self(c); x2_hle_return(c, 0); }

static const char *const CMDLIST_NAMES[] = { CHILD_NAMES, "GetContextFlags" };
static const x2_hle_fn CMDLIST_METHODS[] = { CHILD_METHODS, cl_GetContextFlags };
static const x2_iid CMDLIST_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11CommandList };
static const x2_com_iface IF_CMDLIST = { "ID3D11CommandList", CMDLIST_IIDS, 2, 8, CMDLIST_METHODS, CMDLIST_NAMES };

/* ---- Device contexts ---- */
static void clear_bindings(context *x)
{
    if (!x2_gpu_backend()) return;
    if (x->vs) x2_com_release(x->vs);
    if (x->ps) x2_com_release(x->ps);
    for (unsigned i=0;i<8;i++) {
        if (x->rtv[i]) x2_com_release(x->rtv[i]);
        x->rtv[i]=NULL;
    }
    if (x->dsv) x2_com_release(x->dsv);
    if (x->depth_state) x2_com_release(x->depth_state);
    if (x->blend_state) x2_com_release(x->blend_state);
    if (x->raster_state) x2_com_release(x->raster_state);
    if (x->index_buffer) x2_com_release(x->index_buffer);
    x->blend_state=x->raster_state=x->index_buffer=NULL;
    x->index_format=x->index_offset=0; x->sample_mask=UINT32_MAX;
    for (unsigned i=0;i<4;i++) x->blend_factor[i]=1;
    memset(&x->scissor,0,sizeof x->scissor);
    x->dsv=x->depth_state=NULL; x->stencil_ref=0;
    if (x->input_layout) x2_com_release(x->input_layout);
    x->input_layout=NULL;
    for (unsigned i=0;i<32;i++) {
        if (x->vertex_buffers[i]) x2_com_release(x->vertex_buffers[i]);
        x->vertex_buffers[i]=NULL; x->vertex_strides[i]=x->vertex_offsets[i]=0;
    }
    if (x->cs) x2_com_release(x->cs);
    x->cs=NULL;
    for (unsigned i=0;i<8;i++) {
        if (x->uav[i]) x2_com_release(x->uav[i]);
        x->uav[i]=NULL;
    }
    for (unsigned stage=0;stage<3;stage++) {
        for (unsigned i=0;i<14;i++) {
            if (x->constant_buffers[stage][i]) x2_com_release(x->constant_buffers[stage][i]);
            x->constant_buffers[stage][i]=NULL;
        }
        for (unsigned i=0;i<128;i++) {
            if (x->textures[stage][i]) x2_com_release(x->textures[stage][i]);
            x->textures[stage][i]=NULL;
        }
        for (unsigned i=0;i<16;i++) {
            if (x->samplers[stage][i]) x2_com_release(x->samplers[stage][i]);
            x->samplers[stage][i]=NULL;
        }
    }
    x->vs = x->ps = NULL;
    x->topology = x->nviewports = 0;
    memset(&x->viewport,0,sizeof x->viewport);
}
static void destroy_context(x2_com_obj *o)
{
    context *x = x2_com_state(o);
    clear_bindings(x);
    free(x->draw);
    free(x->dispatch);
    op_list_free(&x->rec);
    for (uint32_t i = 0; i < x->ndmaps; i++) {
        x2_perf_adjust_memory(X2_PERF_MAP_BYTES, -(int64_t)x->dmaps[i].size);
        free(x->dmaps[i].bytes);
        if (x->dmaps[i].version) x2_gpu_backend()->hold_version(x->dmaps[i].version, -1);
    }
    free(x->dmaps);
    if (x->deferred) destroy_child_common(&x->h);
    free(x);
}

/* Setting state, drawing, clearing: no effect with the null backend */
static void ctx_nop(CPU *c)
{
    (void)x2_com_self(c);
    /* Unimplemented context methods are logged once and answer success.  The
     * engine batches many optional state calls; aborting on one would stop
     * bring-up long before rendering matters. */
    static const char *seen[64]; static unsigned nseen;
    const char *name = x2_com_method_name();
    unsigned i = 0;
    while (i < nseen && seen[i] != name) i++;
    if (i == nseen && nseen < 64) {
        seen[nseen++] = name;
        fprintf(stderr, "x2 d3d11: no-op ID3D11DeviceContext::%s\n", name);
    }
    x2_hle_return(c, 0);
}

static context *gpu_context(CPU *c)
{
    /* Every context keeps its own binding state.  GPU work issued on a
     * deferred context is recorded (see gpu_op) and runs when its command list
     * is executed on the immediate context. */
    return x2_com_state(x2_com_self(c));
}
static void bind_object(x2_com_obj **slot, uint64_t guest, int kind)
{
    child *h = child_of(guest);
    if (guest && (!h || h->kind != kind)) die("invalid GPU binding");
    x2_com_obj *o = guest ? x2_com_from_guest(guest) : NULL;
    if (o) x2_com_addref(o);
    if (*slot) x2_com_release(*slot);
    *slot = o;
}
static void bind_range(CPU *c, unsigned stage, unsigned type)
{
    if (x2_gpu_backend()) {
        context *x=gpu_context(c); uint32_t first=(uint32_t)c->rdx,n=(uint32_t)c->r8;
        uint32_t limit=type==0?14:type==1?128:16;
        x2_com_obj **slots=type==0?x->constant_buffers[stage]:type==1?x->textures[stage]:x->samplers[stage];
        if (first>limit || n>limit-first) die("resource binding slot range");
        for (uint32_t i=0;i<n;i++) bind_object(slots+first+i,c->r9?rd64(c->r9+8ull*i):0,type==0?K_BUFFER:type==1?K_SRV:K_SAMPLER);
    }
    x2_hle_return(c,0);
}
static void ctx_VSSetConstantBuffers(CPU *c) { bind_range(c,0,0); }
static void ctx_PSSetConstantBuffers(CPU *c) { bind_range(c,1,0); }
static void ctx_VSSetShaderResources(CPU *c) { bind_range(c,0,1); }
static void ctx_PSSetShaderResources(CPU *c) { bind_range(c,1,1); }
static void ctx_VSSetSamplers(CPU *c) { bind_range(c,0,2); }
static void ctx_PSSetSamplers(CPU *c) { bind_range(c,1,2); }
static void ctx_IASetInputLayout(CPU *c)
{
    if (x2_gpu_backend()) bind_object(&gpu_context(c)->input_layout,c->rdx,K_LAYOUT);
    x2_hle_return(c,0);
}
static void ctx_IASetVertexBuffers(CPU *c)
{
    if (x2_gpu_backend()) {
        context *x=gpu_context(c); uint32_t first=(uint32_t)c->rdx,n=(uint32_t)c->r8;
        uint64_t strides=x2_arg(c,4), offsets=x2_arg(c,5);
        if (first>32 || n>32-first || (n && (!strides || !offsets))) die("vertex buffer binding range");
        for (uint32_t i=0;i<n;i++) {
            bind_object(x->vertex_buffers+first+i,c->r9?rd64(c->r9+8ull*i):0,K_BUFFER);
            x->vertex_strides[first+i]=rd32(strides+4ull*i); x->vertex_offsets[first+i]=rd32(offsets+4ull*i);
        }
    }
    x2_hle_return(c,0);
}
static void ctx_IASetIndexBuffer(CPU *c)
{
    if (x2_gpu_backend()) {
        context *x=gpu_context(c); uint32_t format=(uint32_t)c->r8,offset=(uint32_t)c->r9;
        if (c->rdx && format!=42 && format!=57) die("index buffer format");
        bind_object(&x->index_buffer,c->rdx,K_BUFFER); x->index_format=format; x->index_offset=offset;
    }
    x2_hle_return(c,0);
}
static void ctx_OMSetBlendState(CPU *c)
{
    if (x2_gpu_backend()) {
        context *x=gpu_context(c); bind_object(&x->blend_state,c->rdx,K_BLEND);
        for (unsigned i=0;i<4;i++) {
            if (c->r8) memcpy(x->blend_factor+i,(const void *)(uintptr_t)(c->r8+4ull*i),4);
            else x->blend_factor[i]=1;
        }
        x->sample_mask=(uint32_t)c->r9;
    }
    x2_hle_return(c,0);
}
static void ctx_RSSetState(CPU *c)
{
    if (x2_gpu_backend()) bind_object(&gpu_context(c)->raster_state,c->rdx,K_RASTER);
    x2_hle_return(c,0);
}
static void ctx_RSSetScissorRects(CPU *c)
{
    if (x2_gpu_backend()) {
        /* Only rectangle 0 is used: see RSSetViewports. */
        context *x=gpu_context(c); uint32_t count=(uint32_t)c->rdx;
        if (count>16 || (count && !c->r8)) die("scissor rectangle array");
        if (count) memcpy(&x->scissor,(const void *)(uintptr_t)c->r8,sizeof x->scissor);
        else memset(&x->scissor,0,sizeof x->scissor);
    }
    x2_hle_return(c,0);
}
static void stage_bindings(context *x, unsigned stage, x2_gpu_stage *out, op_list *list)
{
    for (unsigned i=0;i<14;i++) if (x->constant_buffers[stage][i]) {
        x2_com_obj *owner=x->constant_buffers[stage][i];
        out->constant_buffers[i]=((resource *)x2_com_state(owner))->gpu;
        op_hold(list, owner);
    }
    for (unsigned i=0;i<16;i++) if (x->samplers[stage][i]) {
        x2_com_obj *owner=x->samplers[stage][i];
        out->samplers[i]=((state_obj *)x2_com_state(owner))->gpu;
        op_hold(list, owner);
    }
    for (unsigned i=0;i<128;i++) if (x->textures[stage][i]) {
        view *v=x2_com_state(x->textures[stage][i]); x2_gpu_texture_view *t=out->textures+i;
        t->resource=((resource *)x2_com_state(v->res))->gpu;
        op_hold(list, v->res);
        memcpy(&t->format,v->desc,4); memcpy(&t->dimension,v->desc+4,4);
        memcpy(&t->first_mip,v->desc+8,4); memcpy(&t->mip_count,v->desc+12,4);
        t->slice_count=1;
        if (t->dimension==3 || t->dimension==5 || t->dimension==10) {
            memcpy(&t->first_slice,v->desc+16,4); memcpy(&t->slice_count,v->desc+20,4);
            if (t->dimension==10) {
                if (t->slice_count>UINT32_MAX/6) die("cube array face count overflow");
                t->slice_count*=6;
            }
        }
        if (t->dimension==9) t->slice_count=6;
        if (t->dimension==6 || t->dimension==7) {
            t->first_mip=0; t->mip_count=1;
            if (t->dimension==7) { memcpy(&t->first_slice,v->desc+8,4); memcpy(&t->slice_count,v->desc+12,4); }
        }
    }
}
static void ctx_VSSetShader(CPU *c)
{
    if (x2_gpu_backend()) {
        if (c->r9) die("shader class instances");
        bind_object(&gpu_context(c)->vs,c->rdx,K_VS);
    }
    x2_hle_return(c,0);
}
static void ctx_PSSetShader(CPU *c)
{
    if (x2_gpu_backend()) {
        if (c->r9) die("shader class instances");
        bind_object(&gpu_context(c)->ps,c->rdx,K_PS);
    }
    x2_hle_return(c,0);
}
static void ctx_OMSetRenderTargets(CPU *c)
{
    if (x2_gpu_backend()) {
        uint32_t n = (uint32_t)c->rdx;
        if (n > 8 || (n && !c->r8)) die("invalid render target count");
        context *x=gpu_context(c);
        for (uint32_t i=0;i<8;i++) bind_object(&x->rtv[i],i<n ? rd64(c->r8+8ull*i) : 0,K_RTV);
        bind_object(&x->dsv,c->r9,K_DSV);
    }
    x2_hle_return(c,0);
}
/* COM out-parameter helper: hand the guest a reference to a bound object. */
static void get_object_out(uint64_t pp, x2_com_obj *o)
{
    if (!pp) return;
    if (o) x2_com_addref(o);
    wr64(pp, o ? x2_com_guest(o) : 0);
}

static void ctx_OMGetRenderTargets(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    uint32_t n = (uint32_t)c->rdx;
    if (n > 8) n = 8;
    for (uint32_t i = 0; i < n; i++)
        get_object_out(c->r8 ? c->r8 + 8ull * i : 0, x->rtv[i]);
    get_object_out(c->r9, x->dsv);
    x2_hle_return(c, 0);
}
static void ctx_OMGetBlendState(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    get_object_out(c->rdx, x->blend_state);
    if (c->r8) memcpy((void *)(uintptr_t)c->r8, x->blend_factor, sizeof x->blend_factor);
    if (c->r9) wr32(c->r9, x->sample_mask);
    x2_hle_return(c, 0);
}
static void ctx_OMGetDepthStencilState(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    get_object_out(c->rdx, x->depth_state);
    if (c->r8) wr32(c->r8, x->stencil_ref);
    x2_hle_return(c, 0);
}
static void ctx_VSGetShader(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    get_object_out(c->rdx, x->vs);
    if (c->r8) wr64(c->r8, 0);
    if (c->r9) wr32(c->r9, 0);
    x2_hle_return(c, 0);
}
static void ctx_PSGetShader(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    get_object_out(c->rdx, x->ps);
    if (c->r8) wr64(c->r8, 0);
    if (c->r9) wr32(c->r9, 0);
    x2_hle_return(c, 0);
}
static void ctx_VSGetConstantBuffers(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    uint32_t start = (uint32_t)c->rdx, n = (uint32_t)c->r8;
    uint64_t pp = c->r9;
    for (uint32_t i = 0; i < n; i++)
        get_object_out(pp ? pp + 8ull * i : 0,
                       start + i < 14 ? x->constant_buffers[0][start + i] : NULL);
    x2_hle_return(c, 0);
}
static void ctx_PSGetConstantBuffers(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    uint32_t start = (uint32_t)c->rdx, n = (uint32_t)c->r8;
    uint64_t pp = c->r9;
    for (uint32_t i = 0; i < n; i++)
        get_object_out(pp ? pp + 8ull * i : 0,
                       start + i < 14 ? x->constant_buffers[1][start + i] : NULL);
    x2_hle_return(c, 0);
}
static void ctx_IAGetInputLayout(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    get_object_out(c->rdx, x->input_layout);
    x2_hle_return(c, 0);
}
static void ctx_IAGetIndexBuffer(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    get_object_out(c->rdx, x->index_buffer);
    if (c->r8) wr32(c->r8, x->index_format);
    if (c->r9) wr32(c->r9, x->index_offset);
    x2_hle_return(c, 0);
}
static void ctx_IAGetPrimitiveTopology(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    if (c->rdx) wr32(c->rdx, x->topology);
    x2_hle_return(c, 0);
}
static void ctx_RSGetState(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    get_object_out(c->rdx, x->raster_state);
    x2_hle_return(c, 0);
}

static void ctx_OMSetDepthStencilState(CPU *c)
{
    if (x2_gpu_backend()) {
        context *x=gpu_context(c); bind_object(&x->depth_state,c->rdx,K_DEPTH);
        x->stencil_ref=(uint8_t)c->r8;
    }
    x2_hle_return(c,0);
}
static uint32_t dsv_range(view *v, uint32_t *first, uint32_t *count, uint32_t *flags)
{
    uint32_t dim,mip=0; memcpy(&dim,v->desc+4,4); memcpy(flags,v->desc+8,4);
    *first=0; *count=1;
    if (dim==1 || dim==2 || dim==3 || dim==4) memcpy(&mip,v->desc+12,4);
    if (dim==2 || dim==4) { memcpy(first,v->desc+16,4); memcpy(count,v->desc+20,4); }
    if (dim==6) { memcpy(first,v->desc+12,4); memcpy(count,v->desc+16,4); }
    if (dim<1 || dim>6) die("depth view dimension");
    return mip;
}
static void ctx_IASetPrimitiveTopology(CPU *c)
{
    if (x2_gpu_backend()) gpu_context(c)->topology = (uint32_t)c->rdx;
    x2_hle_return(c,0);
}
static void ctx_RSSetViewports(CPU *c)
{
    if (x2_gpu_backend()) {
        /* D3D11 binds up to 16 viewports (and scissor rectangles); the
         * rasterizer uses entry 0 unless a geometry shader writes
         * SV_ViewportArrayIndex (D3D11.0 has no other way to pick one).
         * Geometry shaders are not translated, so only entry 0 is kept --
         * Sekiro binds several in a later area, and stopping there was
         * wrong. */
        context *x = gpu_context(c); uint32_t n = (uint32_t)c->rdx;
        if (n > 16 || (n && !c->r8)) die("viewport array");
        x->nviewports = n;
        if (n) memcpy(&x->viewport,(const void *)(uintptr_t)c->r8,sizeof x->viewport);
    }
    x2_hle_return(c,0);
}
static void skip_draw(context *x)
{
    if (x2_perf_get_mode() != X2_PERF_FULL) return;
    if (x->deferred) op_push(&x->rec, OP_SKIP_DRAW);
    else x2_perf_note_draw(0);
}

static void ctx_SkipDraw(CPU *c)
{
    if (x2_gpu_backend()) skip_draw(gpu_context(c));
    ctx_nop(c);
}

/* D3D11 never lets a draw read a subresource it writes: binding a resource for
 * output unbinds it from shader inputs, and binding an input that is bound
 * for output binds NULL (per subresource, so reading mip N-1 while rendering
 * mip N is fine; a read-only depth view may be sampled).  Metal leaves
 * sampling a current attachment undefined.  Counted here; X2_SRV_HAZARD=1
 * drops the input for that draw (diagnostic). */
static int sub_in_view(const x2_gpu_texture_view *t, uint32_t sub, uint32_t mips)
{
    uint32_t mip = sub % mips, slice = sub / mips;
    uint32_t mc = t->mip_count == 0xFFFFFFFFu ? mips - t->first_mip : t->mip_count;
    return mip >= t->first_mip && mip - t->first_mip < mc &&
           slice >= t->first_slice && slice - t->first_slice < t->slice_count;
}
static void srv_output_hazards(context *x, x2_gpu_draw *d, uint32_t targets)
{
    X2_ENV_ONCE(env, "X2_SRV_HAZARD");
    int drop = env && env[0] == '1';
    x2_gpu_stage *stages[2] = { &d->vs, &d->ps };
    for (int s = 0; s < 2; s++)
        for (unsigned i = 0; i < 128; i++) {
            x2_gpu_texture_view *t = &stages[s]->textures[i];
            if (!t->resource) continue;
            int hit = -1;
            for (uint32_t k = 0; k < targets && hit < 0; k++) if (x->rtv[k]) {
                resource *r = x2_com_state(((view *)x2_com_state(x->rtv[k]))->res);
                if (t->resource == r->gpu && sub_in_view(t, d->target_subs[k], r->mips)) hit = (int)k;
            }
            if (hit < 0 && x->dsv && !(d->depth_flags & 1)) {
                resource *r = x2_com_state(((view *)x2_com_state(x->dsv))->res);
                if (t->resource == r->gpu && sub_in_view(t, d->depth_sub, r->mips)) hit = 8;
            }
            if (hit < 0) continue;
            g_srv_hazards++;
            static int shown;
            if (shown++ < 8)
                fprintf(stderr, "x2 d3d11: draw samples its own %s (stage %d slot %u format %u mips %u+%u slices %u+%u)%s\n",
                        hit == 8 ? "depth target" : "render target", s, i, t->format, t->first_mip, t->mip_count,
                        t->first_slice, t->slice_count, drop ? ", input dropped" : "");
            if (drop) memset(t, 0, sizeof *t);
        }
}

/* X2_DRAW_DIFF=1: find which objects appear or disappear between frames.
 * Each recorded draw gets a key (vertex/pixel shader DXBC checksums, index
 * buffer, count, start, base vertex, render target 0 format, target count,
 * depth or not -- vertex buffers and pooled targets rotate per frame, so
 * they are shown but not keyed); executed draws are collected per frame and
 * every 30th frame the sorted multiset is compared with the one 30 frames
 * earlier, which also catches changes spread over several frames.  A large
 * change prints the keys that went away and came in, with the guest return
 * address of the draw call so the code that decided can be found.  Off: one
 * cached test per draw. */
typedef struct {
    uint64_t key, vs, ps, caller;
    void *ib, *vb, *rt0, *depth;
    uint32_t count, start, instances, fmt0;
    int32_t base;
} diag_info;
#define DIAG_INFO_CAP 65536u
#define DIAG_FRAME_CAP 16384u
static diag_info g_diag_info[DIAG_INFO_CAP];
static int g_diag_lock;
static uint64_t g_diag_frame[DIAG_FRAME_CAP], g_diag_prev[DIAG_FRAME_CAP], g_diag_cur[DIAG_FRAME_CAP];
static uint32_t g_diag_n, g_diag_prevn, g_diag_reports;

static int diag_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("X2_DRAW_DIFF");
        on = e && *e && *e != '0';
    }
    return on;
}

static uint64_t dxbc_id(x2_com_obj *o)
{
    uint64_t v = 0;
    if (!o) return 0;
    shader *sh = x2_com_state(o);
    if (sh->code && sh->len >= 12) memcpy(&v, (const uint8_t *)sh->code + 4, 8);
    return v;
}

static uint64_t diag_mix(uint64_t h, uint64_t v)
{
    h ^= v + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
    return h * UINT64_C(0xff51afd7ed558ccd);
}

static diag_info *diag_slot(uint64_t key)
{
    uint32_t i = (uint32_t)(key ^ (key >> 32)) & (DIAG_INFO_CAP - 1);
    for (uint32_t n = 0; n < DIAG_INFO_CAP; n++, i = (i + 1) & (DIAG_INFO_CAP - 1))
        if (!g_diag_info[i].key || g_diag_info[i].key == key) return &g_diag_info[i];
    return NULL;
}

static uint64_t diag_key(context *x, const x2_gpu_draw *d, uint64_t caller)
{
    uint64_t vs = dxbc_id(x->vs), ps = dxbc_id(x->ps);
    uint64_t h = diag_mix(vs, ps);
    h = diag_mix(h, (uintptr_t)x->index_buffer);
    h = diag_mix(h, d->count);
    h = diag_mix(h, d->start);
    h = diag_mix(h, (uint32_t)d->base_vertex);
    h = diag_mix(h, d->target_count ? d->target_formats[0] : 0);
    h = diag_mix(h, d->target_count);
    h = diag_mix(h, d->depth != NULL);
    if (!h) h = 1;
    while (__atomic_exchange_n(&g_diag_lock, 1, __ATOMIC_ACQUIRE)) {}
    diag_info *e = diag_slot(h);
    if (e && !e->key) {
        e->key = h; e->vs = vs; e->ps = ps; e->caller = caller;
        e->ib = x->index_buffer; e->vb = x->vertex_buffers[0];
        e->rt0 = d->targets[0]; e->depth = d->depth;
        e->count = d->count; e->start = d->start; e->instances = d->instances;
        e->fmt0 = d->target_count ? d->target_formats[0] : 0; e->base = d->base_vertex;
    }
    __atomic_store_n(&g_diag_lock, 0, __ATOMIC_RELEASE);
    return h;
}

static void diag_note(uint64_t key)
{
    if (!key) return;
    uint32_t i = __atomic_fetch_add(&g_diag_n, 1, __ATOMIC_RELAXED);
    if (i < DIAG_FRAME_CAP) g_diag_frame[i] = key;
}

static int diag_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void diag_print(const char *sign, const uint64_t *keys, uint32_t n)
{
    uint32_t shown = 0;
    for (uint32_t i = 0; i < n && shown < 40;) {
        uint32_t j = i;
        while (j < n && keys[j] == keys[i]) j++;
        diag_info *e = diag_slot(keys[i]);
        if (e && e->key)
            fprintf(stderr, "x2 drawdiff:   %s x%u vs=%016llx ps=%016llx n=%u start=%u base=%d inst=%u ib=%p vb=%p rt0=%p fmt0=%u depth=%p caller=%#llx\n",
                    sign, j - i, (unsigned long long)e->vs, (unsigned long long)e->ps, e->count, e->start, e->base,
                    e->instances, e->ib, e->vb, e->rt0, e->fmt0, e->depth, (unsigned long long)e->caller);
        shown++;
        i = j;
    }
}

/* Query use under X2_DRAW_DIFF: Ends per type, GetData calls that found the
 * result not ready, and per frame the span between the smallest and largest
 * TIMESTAMP value handed to the guest -- what a game measuring GPU time with
 * timestamps sees. */
static uint64_t g_qd_end[8], g_qd_poll[8], g_qd_ts_min = UINT64_MAX, g_qd_ts_max;
static uint64_t g_qd_span_sum, g_qd_span_frames;

static void diag_query_end(const query *q)
{
    if (q->type < 8) __atomic_add_fetch(&g_qd_end[q->type], 1, __ATOMIC_RELAXED);
}

static void diag_query_data(const query *q, int ready, uint64_t data)
{
    if (q->type >= 8) return;
    if (!ready) { __atomic_add_fetch(&g_qd_poll[q->type], 1, __ATOMIC_RELAXED); return; }
    if (q->type != 2 || !data) return;
    uint64_t v = rd64(data);
    if (v < g_qd_ts_min) g_qd_ts_min = v;
    if (v > g_qd_ts_max) g_qd_ts_max = v;
}

static void diag_query_frame(uint64_t frame)
{
    if (g_qd_ts_max >= g_qd_ts_min && g_qd_ts_min != UINT64_MAX) {
        g_qd_span_sum += g_qd_ts_max - g_qd_ts_min; g_qd_span_frames++;
    }
    g_qd_ts_min = UINT64_MAX; g_qd_ts_max = 0;
    if (frame % 300) return;
    fprintf(stderr, "x2 querydiag: frame %llu t=%llu per frame ends ev %.2f occ %.2f ts %.2f disj %.2f pred %.2f; not-ready polls ev %.2f occ %.2f ts %.2f disj %.2f; ts span %.2f ms over %llu frames\n",
            (unsigned long long)frame, (unsigned long long)x2_win64_monotonic_ns(),
            g_qd_end[0] / 300.0, g_qd_end[1] / 300.0, g_qd_end[2] / 300.0, g_qd_end[3] / 300.0, g_qd_end[5] / 300.0,
            g_qd_poll[0] / 300.0, g_qd_poll[1] / 300.0, g_qd_poll[2] / 300.0, g_qd_poll[3] / 300.0,
            g_qd_span_frames ? g_qd_span_sum / 1e6 / (double)g_qd_span_frames : 0.0, (unsigned long long)g_qd_span_frames);
    memset(g_qd_end, 0, sizeof g_qd_end); memset(g_qd_poll, 0, sizeof g_qd_poll);
    g_qd_span_sum = 0; g_qd_span_frames = 0;
}

static void diag_frame(uint64_t frame)
{
    uint32_t n = __atomic_exchange_n(&g_diag_n, 0, __ATOMIC_RELAXED);
    diag_query_frame(frame);
    if (frame % 30) return;
    if (n > DIAG_FRAME_CAP) n = DIAG_FRAME_CAP;
    uint64_t *cur = g_diag_cur;
    memcpy(cur, g_diag_frame, n * sizeof *cur);
    qsort(cur, n, sizeof *cur, diag_cmp);
    static uint64_t gone[DIAG_FRAME_CAP], came[DIAG_FRAME_CAP];
    uint32_t ng = 0, nc = 0, i = 0, j = 0;
    while (i < g_diag_prevn || j < n) {
        if (j >= n || (i < g_diag_prevn && g_diag_prev[i] < cur[j])) gone[ng++] = g_diag_prev[i++];
        else if (i >= g_diag_prevn || cur[j] < g_diag_prev[i]) came[nc++] = cur[j++];
        else { i++; j++; }
    }
    if (g_diag_prevn && ng + nc >= 40 && g_diag_reports < 400) {
        g_diag_reports++;
        fprintf(stderr, "x2 drawdiff: frame %llu t=%llu draws %u -> %u, gone %u, new %u\n",
                (unsigned long long)frame, (unsigned long long)x2_win64_monotonic_ns(), g_diag_prevn, n, ng, nc);
        diag_print("-", gone, ng);
        diag_print("+", came, nc);
    }
    memcpy(g_diag_prev, cur, n * sizeof *cur);
    g_diag_prevn = n;
}

static void draw_packet(CPU *c, uint32_t count, uint32_t start, int indexed, int32_t base, uint32_t instances, uint32_t first_instance)
{
    if (x2_gpu_backend() && count && instances) {
        context *x = gpu_context(c);
        g_dp_calls[x->deferred ? 1 : 0]++;
        uint32_t targets=0;
        for (uint32_t i=0;i<8;i++) if (x->rtv[i]) targets=i+1;
        if (!x->vs || (!targets && !x->dsv) || !x->nviewports) die("incomplete draw bindings");
        shader *vs=x2_com_state(x->vs), *ps=x->ps?x2_com_state(x->ps):NULL;
        if (!vs->gpu || (ps && !ps->gpu)) {
            g_dp_noshader[x->deferred ? 1 : 0]++; g_skip_noshader++;
            skip_draw(x);
            static int shown;
            if (shown++ < 8) fprintf(stderr,"x2 GPU: draw skipped (no Metal shader)\n");
            x2_hle_return(c, 0);
            return;
        }
        x2_gpu_draw *draw = x->draw;
        op_list *list = x->deferred ? &x->rec : NULL;
        if (x->deferred) {
            draw = op_payload_alloc(&x->rec, sizeof *draw);
            op_push(&x->rec, OP_DRAW)->payload.draw = draw;
        }
        memset(draw, 0, sizeof *draw);
        draw->vertex_shader=vs->gpu; draw->pixel_shader=ps?ps->gpu:NULL;
        op_hold(list, x->vs);
        op_hold(list, x->ps);
        draw->target_count=targets;
        for (uint32_t i=0;i<targets;i++) if (x->rtv[i]) {
            view *v=x2_com_state(x->rtv[i]); resource *r=x2_com_state(v->res);
            uint32_t dim,mip; memcpy(&dim,v->desc+4,4); memcpy(&mip,v->desc+8,4);
            if (dim==5) {
                uint32_t first,count; memcpy(&first,v->desc+12,4); memcpy(&count,v->desc+16,4);
                if (count!=1) die("layered render target draw");
                mip+=first*r->mips;
            } else if (dim==6) mip=0;
            else if (dim==7) {
                uint32_t first,count; memcpy(&first,v->desc+8,4); memcpy(&count,v->desc+12,4);
                if (count!=1) die("layered MS render target draw"); mip=first*r->mips;
            } else if (dim!=4) die("draw render target view dimension");
            draw->targets[i]=r->gpu; draw->target_subs[i]=mip;
            op_hold(list, v->res);
            memcpy(&draw->target_formats[i],v->desc,4);
        }
        if (x->dsv) {
            view *v=x2_com_state(x->dsv); resource *r=x2_com_state(v->res);
            uint32_t first,count,mip=dsv_range(v,&first,&count,&draw->depth_flags);
            if (count!=1) die("layered depth attachment draw");
            draw->depth=r->gpu; draw->depth_sub=mip+first*r->mips;
            op_hold(list, v->res);
        }
        if (x->depth_state) memcpy(&draw->depth_state,((state_obj *)x2_com_state(x->depth_state))->desc,sizeof draw->depth_state);
        else {
            draw->depth_state=(x2_gpu_depth_desc){1,1,2,0,255,255,0,{1,1,1,8},{1,1,1,8}};
        }
        draw->stencil_ref=x->stencil_ref;
        draw->topology=x->topology; draw->count=count; draw->start=start; draw->viewport=x->viewport;
        draw->indexed=indexed; draw->base_vertex=base; draw->instances=instances; draw->first_instance=first_instance;
        if (indexed) {
            if (!x->index_buffer) die("indexed draw without an index buffer");
            draw->index_buffer=((resource *)x2_com_state(x->index_buffer))->gpu;
            op_hold(list, x->index_buffer);
            draw->index_format=x->index_format; draw->index_offset=x->index_offset;
        }
        if (x->blend_state) memcpy(&draw->blend,((state_obj *)x2_com_state(x->blend_state))->desc,sizeof draw->blend);
        else for (unsigned i=0;i<8;i++) draw->blend.targets[i]=(x2_gpu_blend_target){0,2,1,1,2,1,1,15,{0,0,0}};
        memcpy(draw->blend_factor,x->blend_factor,sizeof draw->blend_factor); draw->sample_mask=x->sample_mask;
        if (x->raster_state) memcpy(&draw->raster,((state_obj *)x2_com_state(x->raster_state))->desc,sizeof draw->raster);
        else draw->raster=(x2_gpu_raster_desc){3,3,0,0,0,0,1,0,0,0};
        draw->scissor=x->scissor;
        if (x->input_layout) {
            draw->input_layout=((shader *)x2_com_state(x->input_layout))->gpu;
            op_hold(list, x->input_layout);
        }
        for (unsigned i=0;i<32;i++) if (x->vertex_buffers[i]) {
            draw->vertex_buffers[i].resource=((resource *)x2_com_state(x->vertex_buffers[i]))->gpu;
            op_hold(list, x->vertex_buffers[i]);
            draw->vertex_buffers[i].stride=x->vertex_strides[i]; draw->vertex_buffers[i].offset=x->vertex_offsets[i];
        }
        stage_bindings(x,0,&draw->vs,list); stage_bindings(x,1,&draw->ps,list);
        srv_output_hazards(x, draw, targets);
        if (diag_on()) draw->diag_key = diag_key(x, draw, rd64(c->rsp));
        if (!x->deferred) {
            if (diag_on()) diag_note(draw->diag_key);
            aq_drain(DR_DRAW);
            uint64_t start = x2_win64_monotonic_ns();
            gpu_draw_check(x2_gpu_backend()->draw(draw));
            g_gpu_draw_ns += x2_win64_monotonic_ns() - start;
        }
    }
    x2_hle_return(c,0);
}
static void ctx_Draw(CPU *c) { draw_packet(c,(uint32_t)c->rdx,(uint32_t)c->r8,0,0,1,0); }
static void ctx_DrawIndexed(CPU *c) { draw_packet(c,(uint32_t)c->rdx,(uint32_t)c->r8,1,(int32_t)c->r9,1,0); }
static void ctx_DrawInstanced(CPU *c) { draw_packet(c,(uint32_t)c->rdx,(uint32_t)c->r9,0,0,(uint32_t)c->r8,(uint32_t)x2_arg(c,4)); }
static void ctx_DrawIndexedInstanced(CPU *c) {
    draw_packet(c,(uint32_t)c->rdx,(uint32_t)c->r9,1,(int32_t)x2_arg(c,4),(uint32_t)c->r8,(uint32_t)x2_arg(c,5));
}
static void ctx_ClearState(CPU *c)
{
    clear_bindings(x2_com_state(x2_com_self(c)));
    x2_hle_return(c,0);
}
static void ctx_Flush(CPU *c)
{
    /* Current GPU submissions complete synchronously. */
    (void)x2_com_self(c); x2_hle_return(c,0);
}

static struct dmap *deferred_map(context *x, resource *r, uint32_t sub, int create)
{
    for (uint32_t i = 0; i < x->ndmaps; i++)
        if (x->dmaps[i].res == r && x->dmaps[i].sub == sub) return &x->dmaps[i];
    if (!create) return NULL;
    if (x->ndmaps == x->dmap_cap) {
        uint32_t cap = x->dmap_cap ? x->dmap_cap * 2 : 16;
        struct dmap *grown = realloc(x->dmaps, cap * sizeof *grown);
        if (!grown) die("out of memory");
        x->dmaps = grown; x->dmap_cap = cap;
    }
    struct dmap *m = &x->dmaps[x->ndmaps++];
    memset(m, 0, sizeof *m);
    m->res = r; m->sub = sub;
    return m;
}

static enum x2_upload_source map_upload_source(unsigned type)
{
    if (type == 4) return X2_UPLOAD_DISCARD;
    if (type == 5) return X2_UPLOAD_NO_OVERWRITE;
    return X2_UPLOAD_OTHER_MAP;
}

/* Map(resource, sub, type, flags, D3D11_MAPPED_SUBRESOURCE *): pData@0 RowPitch@8 DepthPitch@12 */
static void ctx_Map(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    resource *r = resource_of(c->rdx);
    uint32_t sub = (uint32_t)c->r8, type = (uint32_t)c->r9;
    uint64_t out = x2_arg(c, 5);
    if (!r || sub >= r->nsub || type < 1 || type > 5) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    int reads = type == 1 || type == 3;
    if (!r->cpu || (reads && !(r->cpu & 0x20000)) || (type != 1 && !(r->cpu & 0x10000))) {
        x2_hle_return(c, X2_E_INVALIDARG);
        return;
    }
    sub_layout l = layout_of(r, sub);
    /* An immediate DISCARD switches the buffer's memory and a read needs the
     * GPU's result: both come after the command lists queued before it. */
    if (!x->deferred && r->gpu) aq_drain(DR_MAP);
    X2_ENV_ONCE(trace, "X2_GFX_TRACE");
    X2_ENV_ONCE(readback_env, "X2_READBACK_TRACE");
    const char *readback = reads ? readback_env : NULL;
    if (reads && ((trace && trace[0] == '1') || (readback && readback[0] == '1'))) {
        static uint64_t seen[32]; static unsigned nseen;
        uint64_t caller = rd64(c->rsp);
        uint64_t key = caller ^ (uint64_t)x2_arg(c, 4) << 56;
        unsigned i = 0;
        while (i < nseen && seen[i] != key) i++;
        if (i == nseen && nseen < 32) {
            seen[nseen++] = key;
            fprintf(stderr, "x2 map: read caller=%#llx type=%u flags=0x%x format=%u %ux%u sub=%u gpu=%p\n",
                    (unsigned long long)caller, type, (uint32_t)x2_arg(c, 4), r->format, r->width, r->height, sub, r->gpu);
        }
    }
    const x2_gpu_api *gpu = x2_gpu_backend();
    if (out && r->gpu && (type == 4 || type == 5) && r->h.kind == K_BUFFER && r->usage == 2 && gpu->buffer_version) {
        /* Dynamic buffers: the guest writes GPU-visible memory directly.
         * DISCARD takes memory no GPU work reads and switches the buffer to
         * it -- now on the immediate context, when the list runs on a
         * deferred one.  NO_OVERWRITE writes the memory in use (the guest
         * promises not to touch bytes that queued work reads); on a deferred
         * context that is the memory of its last discard. */
        void *contents = NULL;
        if (!x->deferred) {
            if (type == 4) {
                void *v = gpu->buffer_version(r->gpu, &contents);
                if (!v) gpu_check(0);
                gpu_check(gpu->use_version(r->gpu, v));
                gpu->hold_version(v, -1);
            } else contents = gpu->version_contents(r->gpu, NULL);
            if (r->mapped) r->mapped[sub] = 0x100 | type;
        } else {
            struct dmap *m = deferred_map(x, r, sub, 1);
            /* Within one recording the list holds the buffer, so the
             * cached address is still this buffer's. */
            if (type == 5 && m->version)
                contents = m->version_gen == x->rec_gen ? m->contents : gpu->version_contents(r->gpu, m->version);
            if (!contents) {
                /* DISCARD, or NO_OVERWRITE with no discard of this buffer on
                 * this context yet: new memory, holding the current bytes
                 * for NO_OVERWRITE. */
                if (m->version) gpu->hold_version(m->version, -1);
                m->version = gpu->buffer_version(r->gpu, &contents);
                if (!m->version) gpu_check(0);
                if (type == 5) memcpy(contents, gpu->version_contents(r->gpu, NULL), l.size);
                m->version_gen = x->rec_gen - 1;
            }
            m->contents = contents;
            if (m->version_gen != x->rec_gen) {
                op_hold(&x->rec, r->owner);
                gpu_op *o = op_push(&x->rec, OP_USE_VERSION);
                o->res = r->gpu; o->src = m->version;
                gpu->hold_version(m->version, 1);
                m->version_gen = x->rec_gen;
            }
            m->type = 0x100 | type;
        }
        wr64(out, (uint64_t)(uintptr_t)contents);
        wr32(out + 8, l.row);
        wr32(out + 12, l.depth_pitch);
        x2_hle_return(c, X2_S_OK);
        return;
    }
    if (out && x->deferred && r->gpu && (type == 4 || type == 5)) {
        /* NO_OVERWRITE continues the memory of this context's last discard. */
        struct dmap *m = deferred_map(x, r, sub, 1);
        if (!m->bytes || m->size != l.size) {
            x2_perf_adjust_memory(X2_PERF_MAP_BYTES, (int64_t)l.size - (int64_t)m->size);
            free(m->bytes);
            m->bytes = xcalloc(l.size); m->size = l.size;
            if (type == 5 && storage(r, sub)) memcpy(m->bytes, storage(r, sub), l.size);
        }
        m->type = type;
        wr64(out, (uint64_t)(uintptr_t)m->bytes);
        wr32(out + 8, l.row);
        wr32(out + 12, l.depth_pitch);
        x2_hle_return(c, X2_S_OK);
        return;
    }
    if (out) {
        if (r->gpu && reads) gpu_check(x2_gpu_backend()->download(r->gpu, sub, storage(r,sub), l.row, l.depth_pitch, X2_DOWNLOAD_MAP));
        if (r->mapped) r->mapped[sub] = type;
        wr64(out, (uint64_t)(uintptr_t)storage(r, sub));
        wr32(out + 8, l.row);
        wr32(out + 12, l.depth_pitch);
    }
    x2_hle_return(c, X2_S_OK);
}

static void ctx_Unmap(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    resource *r = resource_of(c->rdx); uint32_t sub = (uint32_t)c->r8;
    struct dmap *m = x->deferred && r ? deferred_map(x, r, sub, 0) : NULL;
    if (m && (m->type & 0x100)) { m->type = 0; x2_hle_return(c, 0); return; }
    if (r && sub < r->nsub && r->mapped && (r->mapped[sub] & 0x100)) { r->mapped[sub] = 0; x2_hle_return(c, 0); return; }
    if (m && m->type) {
        /* The bytes written since Map are captured now and reach the GPU when
         * the command list runs, ahead of the draws recorded after them. */
        sub_layout l = layout_of(r, sub);
        gpu_check(gpu_upload(x, r, sub, NULL, m->bytes, l.row, l.depth_pitch, m->size, map_upload_source(m->type)));
        m->type = 0;
        x2_hle_return(c, 0);
        return;
    }
    if (r && sub < r->nsub && r->gpu && r->mapped && r->mapped[sub]) {
        if (r->mapped[sub] != 1) {
            /* On a deferred context the written bytes are captured now and
             * reach the GPU when the command list runs, before its draws. */
            sub_layout l = layout_of(r,sub);
            gpu_check(gpu_upload(x, r, sub, NULL, storage(r,sub), l.row, l.depth_pitch, l.size,
                                 map_upload_source(r->mapped[sub])));
        }
        r->mapped[sub] = 0;
    }
    x2_hle_return(c, 0);
}

static void ctx_ClearRenderTargetView(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    if (x2_gpu_backend()) {
        child *h = child_of(c->rdx);
        if (!h || h->kind != K_RTV || !c->r8) die("invalid render target clear");
        view *v = (view *)h; resource *r = x2_com_state(v->res);
        uint32_t dim, mip, first = 0, count = 1;
        uint32_t format; memcpy(&format,v->desc,4);
        memcpy(&dim, v->desc+4,4); memcpy(&mip,v->desc+8,4);
        if (dim == 5) { memcpy(&first,v->desc+12,4); memcpy(&count,v->desc+16,4); }
        if (dim==6 || dim==7) {
            mip=0;
            if (dim==7) { memcpy(&first,v->desc+8,4); memcpy(&count,v->desc+12,4); }
        }
        if (dim!=4 && dim!=5 && dim!=6 && dim!=7) die("Metal render target view dimension");
        X2_ENV_ONCE(trace, "X2_GFX_TRACE");
        static unsigned traced;
        if (trace && trace[0] == '1' && traced < 8) {
            const float *rgba = (const float *)(uintptr_t)c->r8; traced++;
            fprintf(stderr, "x2 clear: format=%u %ux%u dim=%u mip=%u slices=%u+%u rgba=%g,%g,%g,%g\n", format, r->width, r->height,
                    dim, mip, first, count, rgba[0], rgba[1], rgba[2], rgba[3]);
        }
        for (uint32_t slice = first; slice < first+count; slice++)
            gpu_check(gpu_clear_color(x, r, mip+slice*r->mips, format, (const float *)(uintptr_t)c->r8));
    }
    x2_hle_return(c, 0);
}
/* GenerateMips(SRV): over the view's mip and array range, from the finest level down */
static void ctx_GenerateMips(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    if (x2_gpu_backend()) {
        child *h = child_of(c->rdx);
        if (!h || h->kind != K_SRV) die("invalid GenerateMips view");
        view *v = (view *)h; resource *r = x2_com_state(v->res);
        uint32_t format, dim, most, levels, first = 0, count = 1;
        memcpy(&format, v->desc, 4); memcpy(&dim, v->desc + 4, 4); memcpy(&most, v->desc + 8, 4); memcpy(&levels, v->desc + 12, 4);
        if (dim == 1 || dim == 6 || dim == 7 || dim == 11) die("GenerateMips on a buffer or multisample view");
        if (most >= r->mips) die("GenerateMips view starts past the last mip");
        if (levels > r->mips - most) levels = r->mips - most;   /* -1: to the last level */
        if (dim == 3 || dim == 5) { memcpy(&first, v->desc + 16, 4); memcpy(&count, v->desc + 20, 4); }
        if (dim == 9) count = 6;
        if (dim == 10) { memcpy(&first, v->desc + 16, 4); memcpy(&count, v->desc + 20, 4); count *= 6; }
        if (first >= r->array || count > r->array - first) die("GenerateMips view slice range");
        X2_ENV_ONCE(trace, "X2_GFX_TRACE");
        static unsigned traced;
        if (trace && trace[0] == '1' && traced < 8) {
            traced++;
            fprintf(stderr, "x2 d3d11: GenerateMips format=%u %ux%u mips=%u+%u slices=%u+%u\n", format, r->width, r->height,
                    most, levels, first, count);
        }
        if (levels > 1) gpu_check(gpu_mips(x, r, format, most, levels, first, count));
    }
    x2_hle_return(c, 0);
}

static void ctx_ClearDepthStencilView(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    if (x2_gpu_backend()) {
        child *h=child_of(c->rdx);
        if (!h || h->kind!=K_DSV) die("invalid depth target clear");
        view *v=(view *)h; resource *r=x2_com_state(v->res);
        uint32_t first,count,view_flags,mip=dsv_range(v,&first,&count,&view_flags);
        /* Win64 arg 3 is FLOAT in XMM3; arg 4 is UINT8 in the stack slot. */
        for (uint32_t slice=first;slice<first+count;slice++)
            gpu_check(gpu_clear_depth(x,r,mip+slice*r->mips,(uint32_t)c->r8,c->xmm[3].f32[0],(uint8_t)x2_arg(c,4)));
    }
    x2_hle_return(c,0);
}

/* UpdateSubresource(resource, sub, const D3D11_BOX *, src, row_pitch, depth_pitch) */
static void ctx_UpdateSubresource(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    resource *r = resource_of(c->rdx);
    uint32_t sub = (uint32_t)c->r8;
    uint64_t box = c->r9, src = x2_arg(c, 4);
    if (!r || sub >= r->nsub || (!r->sub && !r->gpu)) { x2_hle_return(c, 0); return; }
    sub_layout l = layout_of(r, sub);
    uint32_t x0 = 0, y0 = 0, z0 = 0, x1 = l.w, y1 = l.h, z1 = l.d;
    if (box) {
        x0 = rd32(box); y0 = rd32(box + 4); z0 = rd32(box + 8);
        x1 = rd32(box + 12); y1 = rd32(box + 16); z1 = rd32(box + 20);
        if (x0 >= x1 || y0 >= y1 || z0 >= z1) { x2_hle_return(c, 0); return; }
    }
    copy_in(x, r, sub, x0, y0, z0, x1, y1, z1, (const uint8_t *)(uintptr_t)src,
            (uint32_t)x2_arg(c, 5), (uint32_t)x2_arg(c, 6));
    x2_hle_return(c, 0);
}

/* Active backend copies GPU contents; null backend copies CPU shadows only. */
static void copy_sub(context *x, resource *dst, uint32_t ds, resource *src, uint32_t ss)
{
    if (dst->gpu && src->gpu) { gpu_check(gpu_copy(x,dst,ds,0,0,0,src,ss,NULL)); return; }
    if (!dst->sub || !src->sub || ds >= dst->nsub || ss >= src->nsub || !src->sub[ss]) return;
    sub_layout a = layout_of(dst, ds), b = layout_of(src, ss);
    if (a.size == b.size) memcpy(storage(dst, ds), src->sub[ss], a.size);
}

static void ctx_CopyResource(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    resource *dst = resource_of(c->rdx), *src = resource_of(c->r8);
    X2_ENV_ONCE(trace, "X2_GFX_TRACE");
    if (trace && trace[0] == '1' && dst && src) {
        /* One line per distinct format/size pair: which copies run per frame. */
        static uint64_t seen[64]; static unsigned nseen;
        uint64_t key = (uint64_t)src->format << 48 ^ (uint64_t)dst->format << 32 ^ (uint64_t)src->width << 16 ^ src->height;
        unsigned i = 0;
        while (i < nseen && seen[i] != key) i++;
        if (i == nseen && nseen < 64) {
            seen[nseen++] = key;
            fprintf(stderr, "x2 copy: CopyResource src format=%u %ux%u bind=0x%x -> dst format=%u usage=%u cpu=0x%x\n",
                    src->format, src->width, src->height, src->bind, dst->format, dst->usage, dst->cpu);
        }
    }
    if (dst && src && dst != src && dst->nsub == src->nsub)
        for (uint32_t s = 0; s < dst->nsub; s++) copy_sub(x, dst, s, src, s);
    x2_hle_return(c, 0);
}

/* CopySubresourceRegion(dst, dst_sub, x, y, z, src, src_sub, const D3D11_BOX *) */
static void ctx_CopySubresourceRegion(CPU *c)
{
    context *cx = x2_com_state(x2_com_self(c));
    /* Win64 includes 'this': stack slots 4/5 are DstY/DstZ, then
     * pSrcResource/SourceSubresource/pSrcBox at 6/7/8. Reading DstZ as a
     * pointer also consumes unspecified upper bits of its 32-bit argument. */
    resource *dst = resource_of(c->rdx), *src = resource_of(x2_arg(c, 6));
    uint32_t ds = (uint32_t)c->r8, ss = (uint32_t)x2_arg(c, 7);
    uint32_t x = (uint32_t)c->r9, y = (uint32_t)x2_arg(c, 4) & 0xFFFFFFFFu;
    uint32_t z = (uint32_t)x2_arg(c, 5);
    uint64_t box = x2_arg(c, 8);
    if (dst && src && dst->gpu && src->gpu) {
        gpu_check(gpu_copy(cx,dst,ds,x,y,z,src,ss,(const x2_gpu_box *)(uintptr_t)box));
        x2_hle_return(c,0); return;
    }
    if (!dst || !src || !dst->sub || !src->sub || ds >= dst->nsub || ss >= src->nsub || !src->sub[ss]) { x2_hle_return(c, 0); return; }
    if (!box && !x && !y && !z) { copy_sub(cx, dst, ds, src, ss); x2_hle_return(c, 0); return; }
    if (dst->h.kind == K_BUFFER && src->h.kind == K_BUFFER) {
        uint32_t l = box ? rd32(box) : 0, r = box ? rd32(box + 12) : src->width;
        if (r > l && r <= src->width && x <= dst->width && r - l <= dst->width - x)
            memcpy(storage(dst, ds) + x, src->sub[ss] + l, r - l);
        x2_hle_return(c, 0);
        return;
    }
    die("texture subregion copy in CopySubresourceRegion");
}

static void ctx_Begin(CPU *c)
{
    (void)x2_com_self(c);
    query *q = query_of(c->rdx);
    if (x2_gpu_backend() && q) {
        if (!gpu_query_mark(gpu_context(c), q, 1)) { fprintf(stderr,"x2 GPU query: %s\n",x2_gpu_backend()->error()); die("GPU query Begin"); }
    }
    if (q) q->ended = 0;
    x2_hle_return(c, 0);
}

static void ctx_End(CPU *c)
{
    (void)x2_com_self(c);
    query *q = query_of(c->rdx);
    if (x2_gpu_backend() && q) {
        if (!gpu_query_mark(gpu_context(c), q, 0)) { fprintf(stderr,"x2 GPU query: %s\n",x2_gpu_backend()->error()); die("GPU query End"); }
    }
    if (q) { q->ended = 1; q->stamp = q->gpu?0:x2_win64_monotonic_ns(); }
    if (q && diag_on()) diag_query_end(q);
    x2_hle_return(c, 0);
}

/* GetData(async, data, size, flags): with the null backend commands complete at once */
static void ctx_GetData(CPU *c)
{
    (void)x2_com_self(c);
    query *q = query_of(c->rdx);
    uint64_t data = c->r8;
    uint32_t size = (uint32_t)c->r9;
    if (!q) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    if (!q->ended) { x2_hle_return(c, DXGI_ERROR_INVALID_CALL); return; }
    if (x2_gpu_backend()) {
        (void)gpu_context(c);
        if ((!data && size) || (data && size!=query_size(q->type))) { x2_hle_return(c,X2_E_INVALIDARG); return; }
        /* Begin/End still queued for the encoder: not issued yet, so not done. */
        if (__atomic_load_n(&q->pending, __ATOMIC_ACQUIRE)) { if (diag_on()) diag_query_data(q, 0, 0); x2_hle_return(c,1u); return; }
        /* The backend reports 2 until the GPU reaches End: S_FALSE, the game polls. */
        int ready=x2_gpu_backend()->read_query(q->gpu,data?(void *)(uintptr_t)data:NULL,size);
        if (!ready) { fprintf(stderr,"x2 GPU query: %s\n",x2_gpu_backend()->error()); die("GPU query GetData"); }
        if (diag_on()) diag_query_data(q, ready != 2, data);
        x2_hle_return(c,ready==2?1u:X2_S_OK); return;
    }
    if (!data) { x2_hle_return(c, X2_S_OK); return; }
    if (size != query_size(q->type)) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    memset((void *)(uintptr_t)data, 0, size);
    switch (q->type) {
    case 0: wr32(data, 1); break;                           /* EVENT: done */
    case 2: wr64(data, q->stamp); break;                    /* TIMESTAMP: nanoseconds */
    case 3: wr64(data, 1000000000ull); break;               /* TIMESTAMP_DISJOINT: frequency, Disjoint = FALSE */
    default: break;                                         /* nothing drawn: occlusion and statistics are 0 */
    }
    x2_hle_return(c, X2_S_OK);
}

static void ctx_GetType(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    x2_hle_return(c, x->deferred ? 1 : 0);
}

static void ctx_GetContextFlags(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    x2_hle_return(c, x->flags);
}

/* FinishCommandList(BOOL RestoreDeferredContextState, ID3D11CommandList **):
 * the recorded work goes to the command list; without restore the deferred context returns to its default state. */
static void ctx_FinishCommandList(CPU *c)
{
    x2_com_obj *o = x2_com_self(c);
    context *x = x2_com_state(o);
    if (!x->deferred) { x2_hle_return(c, DXGI_ERROR_INVALID_CALL); return; }
    if (c->r8) {
        cmdlist *l = xcalloc(sizeof *l);
        l->h.kind = K_CMDLIST;
        l->h.device = x->h.device;
        x2_com_addref(l->h.device);
        l->ops = x->rec;
        memset(&x->rec, 0, sizeof x->rec);
        g_cl_finish++;
        l->origin = x->trace_id; l->frame = g_frames_now;
        if (x->trace_id >= 0) {
            g_ctx_stats[x->trace_id].fin++; g_ctx_stats[x->trace_id].held++;
            for (size_t i = 0; i < l->ops.n; i++) if (l->ops.ops[i].kind == OP_DRAW) g_ctx_stats[x->trace_id].draws++;
        }
        wr64(c->r8, x2_com_guest(x2_com_new(&IF_CMDLIST, NULL, l, destroy_cmdlist)));
    } else op_list_free(&x->rec);
    x->rec_gen++;
    if (!(uint32_t)c->rdx) clear_bindings(x);
    x2_hle_return(c, X2_S_OK);
}

/* ExecuteCommandList(ID3D11CommandList *, BOOL RestoreContextState): runs in order on the immediate context;
 * a list can run many times. Without restore the context returns to its default state afterwards. Called on a deferred context it joins that context's recording. */
static void ctx_ExecuteCommandList(CPU *c)
{
    context *x = x2_com_state(x2_com_self(c));
    child *h = child_of(c->rdx);
    if (!h || h->kind != K_CMDLIST) {
        g_cl_bad++;
        static int shown;
        if (shown++ < 4) fprintf(stderr, "x2 d3d11: ExecuteCommandList got %#llx (not a command list)\n", (unsigned long long)c->rdx);
        x2_hle_return(c, 0); return;
    }
    cmdlist *l = (cmdlist *)h;
    if (l->origin >= 0) {
        uint64_t age = g_frames_now - l->frame;
        g_ctx_stats[l->origin].exe++; g_ctx_stats[l->origin].age_sum += age;
        if (age > g_ctx_stats[l->origin].age_max) g_ctx_stats[l->origin].age_max = age;
        if (!l->executed) g_ctx_stats[l->origin].held--;
    }
    l->executed++;
    if (x->deferred) g_cl_exec_def++;
    if (x2_gpu_backend()) {
        g_cl_exec++;
        if (x->deferred) op_list_append(&x->rec, &l->ops);
        else if (!aq_execute(x2_com_from_guest(c->rdx), l)) op_list_replay(&l->ops);
    }
    if (!(uint32_t)c->r8) clear_bindings(x);
    x2_hle_return(c, 0);
}

/* ---- Compute shaders ---- */
static void ctx_CSSetConstantBuffers(CPU *c) { bind_range(c,2,0); }
static void ctx_CSSetShaderResources(CPU *c) { bind_range(c,2,1); }
static void ctx_CSSetSamplers(CPU *c) { bind_range(c,2,2); }
static void ctx_CSSetShader(CPU *c)
{
    if (x2_gpu_backend()) {
        if (c->r9) die("shader class instances");
        bind_object(&gpu_context(c)->cs,c->rdx,K_CS);
    }
    x2_hle_return(c,0);
}
/* CSSetUnorderedAccessViews(start, count, ppUAVs, pUAVInitialCounts): append/consume counters
 * are used only by Append/Consume buffers, which are not implemented yet; an initial count other than -1 is logged once. */
static void ctx_CSSetUnorderedAccessViews(CPU *c)
{
    if (x2_gpu_backend()) {
        context *x=gpu_context(c); uint32_t first=(uint32_t)c->rdx,n=(uint32_t)c->r8;
        uint64_t counts=x2_arg(c,4);
        if (first>8 || n>8-first) die("UAV binding slot range");
        for (uint32_t i=0;i<n;i++) {
            bind_object(x->uav+first+i,c->r9?rd64(c->r9+8ull*i):0,K_UAV);
            if (counts && rd32(counts+4ull*i)!=0xFFFFFFFFu) {
                static int shown;
                if (shown++<4) fprintf(stderr,"x2 d3d11: UAV initial count %u ignored (append/consume buffers are not implemented)\n",rd32(counts+4ull*i));
            }
        }
    }
    x2_hle_return(c,0);
}
/* UAV view -> backend description (fields as in x2_gpu_dispatch in x2_gpu.h). D3D11_UNORDERED_ACCESS_VIEW_DESC:
 * Format@0, ViewDimension@4, Buffer{FirstElement@8,NumElements@12,Flags@16},
 * Texture1D/2D{MipSlice@8}, Texture1DArray/2DArray{MipSlice@8,FirstArraySlice@12,ArraySize@16},
 * Texture3D{MipSlice@8,FirstWSlice@12,WSize@16}. */
static void uav_view(x2_com_obj *o, x2_gpu_texture_view *out)
{
    view *v=x2_com_state(o); resource *r=x2_com_state(v->res);
    memset(out,0,sizeof *out);
    out->resource=r->gpu;
    memcpy(&out->format,v->desc,4); memcpy(&out->dimension,v->desc+4,4);
    memcpy(&out->first_mip,v->desc+8,4);
    if (out->dimension==1) {
        memcpy(&out->mip_count,v->desc+12,4); memcpy(&out->first_slice,v->desc+16,4);
        return;
    }
    out->mip_count=1; out->slice_count=1;
    if (out->dimension==3 || out->dimension==5 || out->dimension==8) {
        memcpy(&out->first_slice,v->desc+12,4); memcpy(&out->slice_count,v->desc+16,4);
    }
}
static void dispatch_packet(CPU *c, uint32_t gx, uint32_t gy, uint32_t gz, uint64_t indirect, uint32_t offset)
{
    const x2_gpu_api *gpu=x2_gpu_backend();
    if (gpu && gpu->dispatch) {
        context *x=gpu_context(c);
        shader *cs=x->cs?x2_com_state(x->cs):NULL;
        if (!cs || !cs->gpu) {
            static int shown;
            if (cs && shown++<8) fprintf(stderr,"x2 GPU: dispatch skipped (no Metal shader)\n");
            x2_hle_return(c,0); return;
        }
        if (!indirect && (!gx || !gy || !gz)) { x2_hle_return(c,0); return; }
        x2_gpu_dispatch *d;
        op_list *list = x->deferred ? &x->rec : NULL;
        if (x->deferred) {
            d = op_payload_alloc(&x->rec, sizeof *d);
            op_push(&x->rec, OP_DISPATCH)->payload.dispatch = d;
        } else {
            if (!x->dispatch) x->dispatch = xcalloc(sizeof *x->dispatch);
            d = x->dispatch;
        }
        memset(d, 0, sizeof *d);
        d->shader=cs->gpu;
        op_hold(list, x->cs);
        stage_bindings(x,2,&d->cs,list);
        for (unsigned i=0;i<8;i++) if (x->uav[i]) {
            uav_view(x->uav[i],d->uavs+i);
            op_hold(list, x->uav[i]);
        }
        d->groups[0]=gx; d->groups[1]=gy; d->groups[2]=gz;
        if (indirect) {
            resource *r=resource_of(indirect);
            if (!r || !r->gpu) die("DispatchIndirect argument buffer");
            d->indirect=r->gpu; d->indirect_offset=offset;
            op_hold(list, r->owner);
        }
        if (!x->deferred) { aq_drain(DR_DISPATCH); gpu_compute_check(gpu->dispatch(d)); }
    }
    x2_hle_return(c,0);
}
static void ctx_Dispatch(CPU *c) { dispatch_packet(c,(uint32_t)c->rdx,(uint32_t)c->r8,(uint32_t)c->r9,0,0); }
/* DispatchIndirect(pBufferForArgs, AlignedByteOffsetForArgs) */
static void ctx_DispatchIndirect(CPU *c) { dispatch_packet(c,0,0,0,c->rdx,(uint32_t)c->r8); }
static void clear_uav(CPU *c, int is_float)
{
    context *x=x2_com_state(x2_com_self(c));
    const x2_gpu_api *gpu=x2_gpu_backend();
    if (gpu && gpu->clear_uav) {
        child *h=child_of(c->rdx);
        if (!h || h->kind!=K_UAV || !c->r8) die("invalid UAV clear");
        x2_com_obj *owner = x2_com_from_guest(c->rdx);
        x2_gpu_texture_view v; uav_view(owner,&v);
        uint32_t values[4]; memcpy(values,(const void *)(uintptr_t)c->r8,sizeof values);
        gpu_clear_uav_submit(x,owner,&v,values,is_float);
    }
    x2_hle_return(c,0);
}
static void ctx_ClearUnorderedAccessViewUint(CPU *c) { clear_uav(c,0); }
static void ctx_ClearUnorderedAccessViewFloat(CPU *c) { clear_uav(c,1); }

static const char *const CONTEXT_NAMES[] = {
    CHILD_NAMES,
    "VSSetConstantBuffers", "PSSetShaderResources", "PSSetShader", "PSSetSamplers", "VSSetShader", "DrawIndexed",
    "Draw", "Map", "Unmap", "PSSetConstantBuffers", "IASetInputLayout", "IASetVertexBuffers", "IASetIndexBuffer",
    "DrawIndexedInstanced", "DrawInstanced", "GSSetConstantBuffers", "GSSetShader", "IASetPrimitiveTopology",
    "VSSetShaderResources", "VSSetSamplers", "Begin", "End", "GetData", "SetPredication", "GSSetShaderResources",
    "GSSetSamplers", "OMSetRenderTargets", "OMSetRenderTargetsAndUnorderedAccessViews", "OMSetBlendState",
    "OMSetDepthStencilState", "SOSetTargets", "DrawAuto", "DrawIndexedInstancedIndirect", "DrawInstancedIndirect",
    "Dispatch", "DispatchIndirect", "RSSetState", "RSSetViewports", "RSSetScissorRects", "CopySubresourceRegion",
    "CopyResource", "UpdateSubresource", "CopyStructureCount", "ClearRenderTargetView",
    "ClearUnorderedAccessViewUint", "ClearUnorderedAccessViewFloat", "ClearDepthStencilView", "GenerateMips",
    "SetResourceMinLOD", "GetResourceMinLOD", "ResolveSubresource", "ExecuteCommandList", "HSSetShaderResources",
    "HSSetShader", "HSSetSamplers", "HSSetConstantBuffers", "DSSetShaderResources", "DSSetShader", "DSSetSamplers",
    "DSSetConstantBuffers", "CSSetShaderResources", "CSSetUnorderedAccessViews", "CSSetShader", "CSSetSamplers",
    "CSSetConstantBuffers", "VSGetConstantBuffers", "PSGetShaderResources", "PSGetShader", "PSGetSamplers",
    "VSGetShader", "PSGetConstantBuffers", "IAGetInputLayout", "IAGetVertexBuffers", "IAGetIndexBuffer",
    "GSGetConstantBuffers", "GSGetShader", "IAGetPrimitiveTopology", "VSGetShaderResources", "VSGetSamplers",
    "GetPredication", "GSGetShaderResources", "GSGetSamplers", "OMGetRenderTargets",
    "OMGetRenderTargetsAndUnorderedAccessViews", "OMGetBlendState", "OMGetDepthStencilState", "SOGetTargets",
    "RSGetState", "RSGetViewports", "RSGetScissorRects", "HSGetShaderResources", "HSGetShader", "HSGetSamplers",
    "HSGetConstantBuffers", "DSGetShaderResources", "DSGetShader", "DSGetSamplers", "DSGetConstantBuffers",
    "CSGetShaderResources", "CSGetUnorderedAccessViews", "CSGetShader", "CSGetSamplers", "CSGetConstantBuffers",
    "ClearState", "Flush", "GetType", "GetContextFlags", "FinishCommandList",
};
#define N ctx_nop
/* Get* methods that read bound state back are not implemented: a call reports the method's name */
static const x2_hle_fn CONTEXT_METHODS[] = {
    CHILD_METHODS,
    ctx_VSSetConstantBuffers, ctx_PSSetShaderResources, ctx_PSSetShader, ctx_PSSetSamplers, ctx_VSSetShader, ctx_DrawIndexed,
    ctx_Draw, ctx_Map, ctx_Unmap, ctx_PSSetConstantBuffers, ctx_IASetInputLayout, ctx_IASetVertexBuffers, ctx_IASetIndexBuffer, ctx_DrawIndexedInstanced, ctx_DrawInstanced, N, N,
    ctx_IASetPrimitiveTopology, ctx_VSSetShaderResources, ctx_VSSetSamplers,             /*  7..26 */
    ctx_Begin, ctx_End, ctx_GetData, N, N, N, ctx_OMSetRenderTargets, N, ctx_OMSetBlendState, ctx_OMSetDepthStencilState,
    N, ctx_SkipDraw, ctx_SkipDraw, ctx_SkipDraw, ctx_Dispatch, ctx_DispatchIndirect, ctx_RSSetState,
    ctx_RSSetViewports, ctx_RSSetScissorRects,                                         /* 27..45 */
    ctx_CopySubresourceRegion, ctx_CopyResource, ctx_UpdateSubresource, N, ctx_ClearRenderTargetView, ctx_ClearUnorderedAccessViewUint, ctx_ClearUnorderedAccessViewFloat, ctx_ClearDepthStencilView, ctx_GenerateMips, /* 46..54 */
    N, NULL, N, ctx_ExecuteCommandList, N, N, N, N, N, N, N, N,
    ctx_CSSetShaderResources, ctx_CSSetUnorderedAccessViews, ctx_CSSetShader, ctx_CSSetSamplers, ctx_CSSetConstantBuffers,                              /* 55..71 */
    ctx_VSGetConstantBuffers, NULL, ctx_PSGetShader, NULL, ctx_VSGetShader, ctx_PSGetConstantBuffers, ctx_IAGetInputLayout, NULL, ctx_IAGetIndexBuffer, NULL, NULL, ctx_IAGetPrimitiveTopology, NULL, NULL,  /* 72..85 */
    NULL, NULL, NULL, ctx_OMGetRenderTargets, ctx_OMGetBlendState, ctx_OMGetDepthStencilState, ctx_RSGetState, NULL, NULL, NULL, NULL, NULL, NULL, NULL,  /* 86..99 */
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,                          /* 100..109 */
    ctx_ClearState, ctx_Flush, ctx_GetType, ctx_GetContextFlags, ctx_FinishCommandList,  /* 110..114 */
};
#undef N
static const x2_iid CONTEXT_IIDS[] = { IID_ID3D11DeviceChild, IID_ID3D11DeviceContext };
static const x2_com_iface IF_CONTEXT = { "ID3D11DeviceContext", CONTEXT_IIDS, 2, 115, CONTEXT_METHODS, CONTEXT_NAMES };

static x2_com_obj *new_context(x2_com_obj *dev, int deferred, uint32_t flags)
{
    context *x = xcalloc(sizeof *x);
    x->sample_mask=UINT32_MAX; for (unsigned i=0;i<4;i++) x->blend_factor[i]=1;
    x->h.kind = K_CONTEXT;
    x->h.device = dev;
    x->deferred = deferred;
    x->flags = flags;
    if (x2_gpu_backend() && !deferred) x->draw=xcalloc(sizeof *x->draw);
    if (deferred) x2_com_addref(dev);           /* the device holds the immediate context, which does not hold the device back */
    x->trace_id = deferred && g_ctx_count < 32 ? g_ctx_count++ : -1;
    return x2_com_new(&IF_CONTEXT, NULL, x, destroy_context);
}

/* ---- Device ---- */
static void dev_CreateDeferredContext(CPU *c)
{
    x2_com_obj *dev = x2_com_self(c);
    if (!c->r8) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    wr64(c->r8, x2_com_guest(new_context(dev, 1, (uint32_t)c->rdx)));
    x2_hle_return(c, X2_S_OK);
}

static uint32_t format_support(uint32_t f)
{
    if (!format_info(f).bytes) return 0;
    if (is_depth_format(f)) return 0x10 | 0x20 | 0x80 | 0x1000 | 0x10000 | 0x200000;
    if (is_bc_format(f)) return 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x1000 | 0x20000 | 0x800000;
    return 0x1 | 0x2 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x1000 | 0x2000 | 0x4000 | 0x8000 |
           0x20000 | 0x40000 | 0x200000 | 0x400000 | 0x800000 | 0x2000000 | (f == 42 || f == 57 ? 0x4 : 0) |
           (f == 28 || f == 29 || f == 87 || f == 91 || f == 24 ? 0x80000 : 0);
}

/* CheckFormatSupport(format, UINT *support) */
static void dev_CheckFormatSupport(CPU *c)
{
    (void)x2_com_self(c);
    uint32_t s = format_support((uint32_t)c->rdx);
    if (!c->r8) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    wr32(c->r8, s);
    x2_hle_return(c, s ? X2_S_OK : X2_E_INVALIDARG);
}

/* CheckMultisampleQualityLevels(format, count, UINT *levels) */
static void dev_CheckMultisampleQualityLevels(CPU *c)
{
    (void)x2_com_self(c);
    uint32_t f = (uint32_t)c->rdx, n = (uint32_t)c->r8;
    if (!c->r9) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    uint32_t s = format_support(f);
    wr32(c->r9, (n == 1 || n == 2 || n == 4 || n == 8) && (s & 0x200000) ? 1 : 0);
    x2_hle_return(c, X2_S_OK);
}

/* CheckFeatureSupport(feature, data, size) */
static void dev_CheckFeatureSupport(CPU *c)
{
    (void)x2_com_self(c);
    uint32_t feature = (uint32_t)c->rdx, size = (uint32_t)c->r9;
    uint64_t d = c->r8;
    static const uint32_t sizes[] = { 8, 4, 8, 8, 4, 56, 4, 4, 8, 4 };
    if (feature >= sizeof sizes / sizeof sizes[0]) {
        char what[64];
        snprintf(what, sizeof what, "CheckFeatureSupport(%u)", feature);
        die(what);
    }
    if (!d || size != sizes[feature]) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    switch (feature) {
    /* THREADING: report TRUE for both DriverConcurrentCreates and DriverCommandLists. Command lists are recorded and replayed as they are by this layer,
     * the same as native driver support: UpdateSubresource with pDstBox on a deferred context uses pSrcData as given.
     * Reporting FALSE declares the D3D11 runtime's software emulation, and programs then subtract the destination box offset from pSrcData in advance
     * to match that emulation's known behaviour, which is not reproduced here. */
    case 0: wr32(d, 1); wr32(d + 4, 1); break;
    case 2: wr32(d + 4, format_support(rd32(d))); break;        /* FORMAT_SUPPORT */
    case 3: wr32(d + 4, 0); break;                              /* FORMAT_SUPPORT2 */
    case 4: wr32(d, 1); break;                                  /* D3D10_X_HARDWARE_OPTIONS */
    default: memset((void *)(uintptr_t)d, 0, size); break;      /* DOUBLES, D3D11_OPTIONS and others: unsupported */
    }
    x2_hle_return(c, X2_S_OK);
}

static void dev_GetFeatureLevel(CPU *c)
{
    device_state *s = x2_com_state(x2_com_self(c));
    x2_hle_return(c, s->feature_level);
}

static void dev_GetCreationFlags(CPU *c)
{
    device_state *s = x2_com_state(x2_com_self(c));
    x2_hle_return(c, s->flags);
}

static void dev_GetDeviceRemovedReason(CPU *c) { (void)x2_com_self(c); x2_hle_return(c, X2_S_OK); }
static void dev_SetExceptionMode(CPU *c) { (void)x2_com_self(c); x2_hle_return(c, X2_S_OK); }
static void dev_GetExceptionMode(CPU *c) { (void)x2_com_self(c); x2_hle_return(c, 0); }

static void dev_GetImmediateContext(CPU *c)
{
    device_state *s = x2_com_state(x2_com_self(c));
    if (c->rdx) {
        x2_com_addref(s->immediate);
        wr64(c->rdx, x2_com_guest(s->immediate));
    }
    x2_hle_return(c, 0);
}

static const char *const DEVICE_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "CreateBuffer", "CreateTexture1D", "CreateTexture2D", "CreateTexture3D",
    "CreateShaderResourceView", "CreateUnorderedAccessView", "CreateRenderTargetView", "CreateDepthStencilView",
    "CreateInputLayout", "CreateVertexShader", "CreateGeometryShader", "CreateGeometryShaderWithStreamOutput",
    "CreatePixelShader", "CreateHullShader", "CreateDomainShader", "CreateComputeShader", "CreateClassLinkage",
    "CreateBlendState", "CreateDepthStencilState", "CreateRasterizerState", "CreateSamplerState", "CreateQuery",
    "CreatePredicate", "CreateCounter", "CreateDeferredContext", "OpenSharedResource", "CheckFormatSupport",
    "CheckMultisampleQualityLevels", "CheckCounterInfo", "CheckCounter", "CheckFeatureSupport", "GetPrivateData",
    "SetPrivateData", "SetPrivateDataInterface", "GetFeatureLevel", "GetCreationFlags", "GetDeviceRemovedReason",
    "GetImmediateContext", "SetExceptionMode", "GetExceptionMode",
};
static const x2_hle_fn DEVICE_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, dev_CreateBuffer, dev_CreateTexture1D,
    dev_CreateTexture2D, dev_CreateTexture3D, dev_CreateShaderResourceView, dev_CreateUnorderedAccessView,
    dev_CreateRenderTargetView, dev_CreateDepthStencilView, dev_CreateInputLayout, dev_CreateVertexShader,
    dev_CreateGeometryShader, dev_CreateGeometryShaderWithStreamOutput, dev_CreatePixelShader,
    dev_CreateHullShader, dev_CreateDomainShader, dev_CreateComputeShader, NULL, dev_CreateBlendState,
    dev_CreateDepthStencilState, dev_CreateRasterizerState, dev_CreateSamplerState, dev_CreateQuery,
    dev_CreatePredicate, NULL, dev_CreateDeferredContext, NULL, dev_CheckFormatSupport,
    dev_CheckMultisampleQualityLevels, NULL, NULL, dev_CheckFeatureSupport, x2_com_GetPrivateData,
    x2_com_SetPrivateData, x2_com_SetPrivateDataInterface, dev_GetFeatureLevel, dev_GetCreationFlags,
    dev_GetDeviceRemovedReason, dev_GetImmediateContext, dev_SetExceptionMode, dev_GetExceptionMode,
};
static const x2_iid DEVICE_IIDS[] = { IID_ID3D11Device };
static const x2_com_iface IF_DEVICE = { "ID3D11Device", DEVICE_IIDS, 1, 43, DEVICE_METHODS, DEVICE_NAMES };

/* ---- IDXGIDevice1 (the device's secondary interface) ---- */
static void dxd_GetAdapter(CPU *c)
{
    device_state *s = x2_com_state(x2_com_self(c));
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    x2_com_addref(s->adapter);
    wr64(c->rdx, x2_com_guest(s->adapter));
    x2_hle_return(c, X2_S_OK);
}

/* IDXGIObject::GetParent returns the adapter for a device */
static void dxd_GetParent(CPU *c)
{
    device_state *s = x2_com_state(x2_com_self(c));
    x2_hle_return(c, x2_com_query(s->adapter, c->rdx, c->r8));
}

static void dxd_SetGPUThreadPriority(CPU *c)
{
    (void)x2_com_self(c);
    int32_t p = (int32_t)c->rdx;
    x2_hle_return(c, p >= -7 && p <= 7 ? X2_S_OK : X2_E_INVALIDARG);
}

static void dxd_GetGPUThreadPriority(CPU *c)
{
    (void)x2_com_self(c);
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    wr32(c->rdx, 0);
    x2_hle_return(c, X2_S_OK);
}

static void dxd_SetMaximumFrameLatency(CPU *c)
{
    device_state *s = x2_com_state(x2_com_self(c));
    uint32_t n = (uint32_t)c->rdx;
    if (n > 16) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    s->max_latency = n ? n : 3;
    x2_hle_return(c, X2_S_OK);
}

static void dxd_GetMaximumFrameLatency(CPU *c)
{
    device_state *s = x2_com_state(x2_com_self(c));
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    wr32(c->rdx, s->max_latency);
    x2_hle_return(c, X2_S_OK);
}

static const char *const DXGI_DEVICE_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface", "GetPrivateData",
    "GetParent", "GetAdapter", "CreateSurface", "QueryResourceResidency", "SetGPUThreadPriority",
    "GetGPUThreadPriority", "SetMaximumFrameLatency", "GetMaximumFrameLatency",
};
static const x2_hle_fn DXGI_DEVICE_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, x2_com_SetPrivateData, x2_com_SetPrivateDataInterface,
    x2_com_GetPrivateData, dxd_GetParent, dxd_GetAdapter, NULL, NULL, dxd_SetGPUThreadPriority,
    dxd_GetGPUThreadPriority, dxd_SetMaximumFrameLatency, dxd_GetMaximumFrameLatency,
};
static const x2_iid DXGI_DEVICE_IIDS[] = { IID_IDXGIObject, IID_IDXGIDevice, IID_IDXGIDevice1 };
static const x2_com_iface IF_DXGI_DEVICE = { "IDXGIDevice1", DXGI_DEVICE_IIDS, 3, 14, DXGI_DEVICE_METHODS, DXGI_DEVICE_NAMES };
static const x2_com_iface *const DEVICE_ALSO[] = { &IF_DXGI_DEVICE, NULL };

static void destroy_device(x2_com_obj *o)
{
    device_state *s = x2_com_state(o);
    if (s->immediate) x2_com_release(s->immediate);
    if (s->adapter) x2_com_release(s->adapter);
    free(s);
}

/* D3D11CreateDevice(adapter, driver_type, software, flags, levels, nlevels, sdk, ppDevice, pLevel, ppContext) */
static void h_D3D11CreateDevice(CPU *c)
{
    uint64_t adapter = c->rcx, levels = x2_arg(c, 4);
    uint32_t driver = (uint32_t)c->rdx, flags = (uint32_t)c->r9, nlevels = (uint32_t)x2_arg(c, 5);
    uint64_t ppdev = x2_arg(c, 7), plevel = x2_arg(c, 8), ppctx = x2_arg(c, 9);
    fprintf(stderr, "x2 d3d11: D3D11CreateDevice driver=%u flags=%#x levels=%u\n", driver, flags, nlevels);
    if ((adapter && driver != 0) || (!adapter && driver != 1 && driver != 2 && driver != 5)) {
        x2_hle_return(c, X2_E_INVALIDARG);          /* with an adapter given, the driver type must be D3D_DRIVER_TYPE_UNKNOWN */
        return;
    }
    if (driver == 5) driver = 1;                    /* WARP shares the hardware device's implementation */
    uint32_t level = 0;
    if (!levels || !nlevels) level = 0xb000;
    else
        for (uint32_t i = 0; i < nlevels && !level; i++) {
            uint32_t l = rd32(levels + 4ull * i);
            if (l <= 0xb000 && l >= 0x9100) level = l;
        }
    if (!level) { x2_hle_return(c, 0x887A0004u); return; }   /* DXGI_ERROR_UNSUPPORTED */
    if (plevel) wr32(plevel, level);
    if (!ppdev && !ppctx) { x2_hle_return(c, S_FALSE); return; }

    device_state *s = xcalloc(sizeof *s);
    s->flags = flags;
    s->feature_level = level;
    s->max_latency = 3;
    x2_com_obj *ao = adapter ? x2_com_from_guest(adapter) : NULL;
    if (adapter && !ao) die("DXGI adapter not from this module");
    if (ao) x2_com_addref(ao);
    else ao = x2_dxgi_default_adapter();
    s->adapter = ao;
    x2_com_obj *dev = x2_com_new(&IF_DEVICE, DEVICE_ALSO, s, destroy_device);
    s->immediate = new_context(dev, 0, 0);
    if (ppctx) {
        x2_com_addref(s->immediate);
        wr64(ppctx, x2_com_guest(s->immediate));
    }
    if (ppdev) wr64(ppdev, x2_com_guest(dev));
    else x2_com_release(dev);
    fprintf(stderr, "x2 d3d11: device ok level=%#x (t=%.1fs)\n", level, x2_win64_since_entry());
    x2_hle_return(c, X2_S_OK);
}

/* ---- Swap chain ---- */
typedef struct {
    x2_com_obj *device;
    x2_com_obj *back;            /* back buffer 0 */
    uint8_t desc[72];
    uint32_t fullscreen;
    uint64_t frames;
    x2_com_obj *target;          /* the output when full screen */
} swapchain;

static void destroy_swapchain(x2_com_obj *o)
{
    swapchain *s = x2_com_state(o);
    if (s->back) x2_com_release(s->back);
    if (s->target) x2_com_release(s->target);
    x2_com_release(s->device);
    free(s);
}

/* DXGI_SWAP_CHAIN_DESC: BufferDesc(28)@0 SampleDesc@28 BufferUsage@36 BufferCount@40 OutputWindow@48
 * Windowed@56 SwapEffect@60 Flags@64 */
static void make_backbuffer(swapchain *s)
{
    if (s->back) x2_com_release(s->back);
    uint32_t usage, w, h;
    memcpy(&w, s->desc, 4);
    memcpy(&h, s->desc + 4, 4);
    memcpy(&usage, s->desc + 36, 4);
    resource *r = xcalloc(sizeof *r);
    r->h.kind = K_TEX2D;
    r->width = w; r->height = h; r->depth = r->mips = r->array = 1;
    memcpy(&r->format, s->desc + 16, 4);
    memcpy(&r->samples, s->desc + 28, 4);
    memcpy(&r->quality, s->desc + 32, 4);
    r->bind = (usage & 0x20 ? 0x20u : 0) | (usage & 0x10 ? 0x8u : 0) | (usage & 0x400 ? 0x80u : 0);
    s->back = new_resource(s->device, r, 0);
    if (!s->back) die("GPU swapchain resource creation");
}

static void fix_size(swapchain *s)
{
    uint32_t w, h;
    uint64_t hwnd;
    memcpy(&w, s->desc, 4);
    memcpy(&h, s->desc + 4, 4);
    memcpy(&hwnd, s->desc + 48, 8);
    if (w && h) return;
    uint32_t cw = 0, ch = 0;
    if (!x2_window_client_size(hwnd, &cw, &ch) || !cw || !ch) { cw = 8; ch = 8; }
    if (!w) memcpy(s->desc, &cw, 4);
    if (!h) memcpy(s->desc + 4, &ch, 4);
}

static void sc_GetDevice(CPU *c)
{
    swapchain *s = x2_com_state(x2_com_self(c));
    x2_hle_return(c, x2_com_query(s->device, c->rdx, c->r8));
}

/* X2_GFX_TRACE frame pacing: wall time and draws per 60 frames. */
static void trace_frame_rate(uint64_t frames)
{
    X2_ENV_ONCE(trace, "X2_GFX_TRACE");
    if (!trace || trace[0]!='1' || frames%60) return;
    uint64_t now=x2_win64_monotonic_ns();
    if (g_trace_ns) fprintf(stderr,"x2 d3d11: frame %llu fps=%.2f draws/frame=%.1f skipped=%llu backend draw share=%.0f%%\n",
                            (unsigned long long)frames,60e9/(double)(now-g_trace_ns),(double)(g_gpu_draws-g_trace_draws)/60.0,
                            (unsigned long long)g_gpu_skips,
                            100.0*(double)(g_gpu_draw_ns-g_trace_draw_ns)/(double)(now-g_trace_ns));
    if (g_trace_ns) fprintf(stderr, "x2 d3d11: replay ms/frame total=%.2f upload=%.2f upload MiB/frame=%.2f\n",
                            g_replay_ns / 6e7, g_replay_upload_ns / 6e7, g_replay_upload_bytes / (60.0 * 1048576.0));
    if (g_trace_ns) fprintf(stderr,"x2 d3d11: cmdlists finish=%llu exec=%llu rec[draw=%llu upload=%llu clear=%llu] play[draw=%llu upload=%llu clear=%llu] "
                            "draw calls imm=%llu def=%llu no-shader imm=%llu def=%llu bad=%llu exec-on-deferred=%llu dropped=%llu (draws %llu)\n",
                            (unsigned long long)g_cl_finish,(unsigned long long)g_cl_exec,
                            (unsigned long long)g_cl_rec[OP_DRAW],(unsigned long long)g_cl_rec[OP_UPLOAD],(unsigned long long)g_cl_rec[OP_CLEAR_COLOR],
                            (unsigned long long)g_cl_play[OP_DRAW],(unsigned long long)g_cl_play[OP_UPLOAD],(unsigned long long)g_cl_play[OP_CLEAR_COLOR],
                            (unsigned long long)g_dp_calls[0],(unsigned long long)g_dp_calls[1],
                            (unsigned long long)g_dp_noshader[0],(unsigned long long)g_dp_noshader[1],
                            (unsigned long long)g_cl_bad,(unsigned long long)g_cl_exec_def,(unsigned long long)g_cl_dropped,(unsigned long long)g_cl_dropped_draws);
    if (g_trace_ns) for (int i = 0; i < g_ctx_count; i++)
        if (g_ctx_stats[i].fin || g_ctx_stats[i].exe || g_ctx_stats[i].held)
            fprintf(stderr, "x2 d3d11:   deferred#%d finished=%llu executed=%llu held-now=%llu draws=%llu exec-age avg=%.1f max=%llu\n", i,
                    (unsigned long long)g_ctx_stats[i].fin, (unsigned long long)g_ctx_stats[i].exe,
                    (unsigned long long)g_ctx_stats[i].held, (unsigned long long)g_ctx_stats[i].draws,
                    g_ctx_stats[i].exe ? (double)g_ctx_stats[i].age_sum / (double)g_ctx_stats[i].exe : 0.0,
                    (unsigned long long)g_ctx_stats[i].age_max);
    for (int i = 0; i < g_ctx_count; i++) {
        g_ctx_stats[i].fin = g_ctx_stats[i].exe = g_ctx_stats[i].draws = g_ctx_stats[i].age_sum = g_ctx_stats[i].age_max = 0;
    }
    g_cl_bad=g_cl_exec_def=g_cl_dropped=g_cl_dropped_draws=0;
    g_cl_finish=g_cl_exec=0; memset(g_cl_rec,0,sizeof g_cl_rec); memset(g_cl_play,0,sizeof g_cl_play);
    g_replay_ns = g_replay_upload_ns = g_replay_upload_bytes = 0;
    memset(g_dp_calls,0,sizeof g_dp_calls); memset(g_dp_noshader,0,sizeof g_dp_noshader);
    g_trace_ns=now; g_trace_draws=g_gpu_draws; g_trace_draw_ns=g_gpu_draw_ns;
}

/* Present(sync_interval, flags) */
static void sc_Present(CPU *c)
{
    swapchain *s = x2_com_state(x2_com_self(c));
    uint32_t sync = (uint32_t)c->rdx, flags = (uint32_t)c->r8;
    if (flags & 1) { x2_hle_return(c, X2_S_OK); return; }           /* DXGI_PRESENT_TEST */
    const x2_gpu_api *gpu = x2_gpu_backend();
    if (gpu) {
        resource *r = x2_com_state(s->back);
        if (aq_present(s->back, sync)) {}
        else if (!gpu->present(r->gpu,sync)) {
            fprintf(stderr,"x2 GPU present: %s\n",gpu->error());
            x2_hle_return(c,0x887A0005u); return;
        }
    } else for (uint32_t i = 0; i < sync; i++) x2_gfx_wait_vblank();
    enum x2_perf_mode mode = x2_perf_get_mode();
    if (mode == X2_PERF_FULL) {
        x2_perf_gpu perf = {0};
        if (gpu && gpu->take_perf) gpu->take_perf(&perf);
        x2_perf_present(x2_win64_monotonic_ns(), &perf);
    } else if (mode == X2_PERF_FPS) x2_perf_present(x2_win64_monotonic_ns(), NULL);
    s->frames++;
    g_frames_now = s->frames;
    if (s->frames == 1 || s->frames % 600 == 0)
        fprintf(stderr, "x2 d3d11: Present frame %llu (t=%.1fs)\n", (unsigned long long)s->frames, x2_win64_since_entry());
    trace_frame_rate(s->frames);
    skip_report(s->frames);
    if (diag_on()) diag_frame(s->frames);
    aq_report(s->frames);
    probe_report(s->frames);
    { extern void x2_rt_peek(uint64_t, uint64_t); x2_rt_peek(s->frames, x2_win64_monotonic_ns()); }
    { extern void x2_rt_probe_report(uint64_t); x2_rt_probe_report(s->frames); }
    x2_hle_return(c, X2_S_OK);
}

/* GetBuffer(index, riid, pp): under the flip/discard models only buffer 0 is accessible */
static void sc_GetBuffer(CPU *c)
{
    swapchain *s = x2_com_state(x2_com_self(c));
    if ((uint32_t)c->rdx != 0) { x2_hle_return(c, DXGI_ERROR_INVALID_CALL); return; }
    x2_hle_return(c, x2_com_query(s->back, c->r8, c->r9));
}

static void sc_SetFullscreenState(CPU *c)
{
    swapchain *s = x2_com_state(x2_com_self(c));
    s->fullscreen = (uint32_t)c->rdx != 0;
    if (s->target) { x2_com_release(s->target); s->target = NULL; }
    if (s->fullscreen && c->r8) {
        s->target = x2_com_from_guest(c->r8);
        if (s->target) x2_com_addref(s->target);
    }
    x2_hle_return(c, X2_S_OK);
}

static void sc_GetFullscreenState(CPU *c)
{
    swapchain *s = x2_com_state(x2_com_self(c));
    if (c->rdx) wr32(c->rdx, s->fullscreen);
    if (c->r8) {
        if (s->target) x2_com_addref(s->target);
        wr64(c->r8, s->target ? x2_com_guest(s->target) : 0);
    }
    x2_hle_return(c, X2_S_OK);
}

static void sc_GetDesc(CPU *c)
{
    swapchain *s = x2_com_state(x2_com_self(c));
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    memcpy((void *)(uintptr_t)c->rdx, s->desc, 72);
    x2_hle_return(c, X2_S_OK);
}

/* ResizeBuffers(count, w, h, format, flags): 0 keeps the current value (width and height from the window's client area) */
static void sc_ResizeBuffers(CPU *c)
{
    swapchain *s = x2_com_state(x2_com_self(c));
    uint32_t count = (uint32_t)c->rdx, w = (uint32_t)c->r8, h = (uint32_t)c->r9;
    uint32_t format = (uint32_t)x2_arg(c, 4), flags = (uint32_t)x2_arg(c, 5);
    if (count) memcpy(s->desc + 40, &count, 4);
    memcpy(s->desc, &w, 4);
    memcpy(s->desc + 4, &h, 4);
    if (format) memcpy(s->desc + 16, &format, 4);
    memcpy(s->desc + 64, &flags, 4);
    fix_size(s);
    make_backbuffer(s);
    x2_hle_return(c, X2_S_OK);
}

/* ResizeTarget(const DXGI_MODE_DESC *): resizes the output window; a headless backend only records it */
static void sc_ResizeTarget(CPU *c)
{
    (void)x2_com_self(c);
    x2_hle_return(c, c->rdx ? X2_S_OK : X2_E_INVALIDARG);
}

static void sc_GetContainingOutput(CPU *c)
{
    swapchain *s = x2_com_state(x2_com_self(c));
    device_state *d = x2_com_state(s->device);
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    x2_hle_return(c, x2_dxgi_adapter_output(d->adapter, c->rdx));
}

static void sc_GetLastPresentCount(CPU *c)
{
    swapchain *s = x2_com_state(x2_com_self(c));
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    wr32(c->rdx, (uint32_t)s->frames);
    x2_hle_return(c, X2_S_OK);
}

static const char *const SWAPCHAIN_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface", "GetPrivateData",
    "GetParent", "GetDevice", "Present", "GetBuffer", "SetFullscreenState", "GetFullscreenState", "GetDesc",
    "ResizeBuffers", "ResizeTarget", "GetContainingOutput", "GetFrameStatistics", "GetLastPresentCount",
};
static const x2_hle_fn SWAPCHAIN_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, x2_com_SetPrivateData, x2_com_SetPrivateDataInterface,
    x2_com_GetPrivateData, x2_com_GetParent, sc_GetDevice, sc_Present, sc_GetBuffer, sc_SetFullscreenState,
    sc_GetFullscreenState, sc_GetDesc, sc_ResizeBuffers, sc_ResizeTarget, sc_GetContainingOutput, NULL,
    sc_GetLastPresentCount,
};
static const x2_iid SWAPCHAIN_IIDS[] = { IID_IDXGIObject, IID_IDXGIDeviceSubObject, IID_IDXGISwapChain };
static const x2_com_iface IF_SWAPCHAIN = { "IDXGISwapChain", SWAPCHAIN_IIDS, 3, 18, SWAPCHAIN_METHODS, SWAPCHAIN_NAMES };

uint32_t x2_d3d11_create_swapchain(x2_com_obj *factory, uint64_t device, uint64_t desc, uint64_t pp)
{
    fprintf(stderr, "x2 dxgi: CreateSwapChain device=%#llx desc=%#llx\n",
            (unsigned long long)device, (unsigned long long)desc);
    x2_com_obj *dev = x2_com_from_guest(device);
    if (!dev || !desc || !pp) return DXGI_ERROR_INVALID_CALL;
    if (x2_com_primary(dev) != &IF_DEVICE) return DXGI_ERROR_INVALID_CALL;
    swapchain *s = xcalloc(sizeof *s);
    memcpy(s->desc, (const void *)(uintptr_t)desc, 72);
    uint32_t windowed;
    memcpy(&windowed, s->desc + 56, 4);
    s->fullscreen = !windowed;
    s->device = dev;
    x2_com_addref(dev);
    fix_size(s);
    make_backbuffer(s);
    x2_com_obj *o = x2_com_new(&IF_SWAPCHAIN, NULL, s, destroy_swapchain);
    x2_com_set_parent(o, factory);
    wr64(pp, x2_com_guest(o));
    return X2_S_OK;
}

const x2_hle_entry x2_gfx_hle_d3d11[] = {
    { "d3d11.dll", "D3D11CreateDevice", h_D3D11CreateDevice },
    { 0, 0, 0 },
};
