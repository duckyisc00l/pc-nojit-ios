/* Host-only GPU backend boundary. Opaque handles never enter guest memory. */
#ifndef X2_GPU_H
#define X2_GPU_H

#include <stddef.h>
#include <stdint.h>
#include "x2_perf.h"

typedef struct {
    uint32_t kind, width, height, depth, mips, array, format, samples, usage, bind, cpu, misc;
    uint32_t initialized;   /* the application supplies initial data; otherwise contents start as zero */
    uint32_t stride;        /* buffers: D3D11 StructureByteStride; 0 for raw buffers */
} x2_gpu_desc;

typedef struct { uint32_t left, top, front, right, bottom, back; } x2_gpu_box;
typedef struct { float x, y, width, height, near_z, far_z; } x2_gpu_viewport;

typedef struct {
    const char *semantic;
    uint32_t index, format, slot, offset, input_class, step_rate;
} x2_gpu_input_element;

typedef struct {
    uint32_t filter, address_u, address_v, address_w;
    float mip_bias;
    uint32_t anisotropy, comparison;
    float border[4], min_lod, max_lod;
} x2_gpu_sampler_desc;

typedef struct {
    void *resource;
    uint32_t format, dimension, first_mip, mip_count, first_slice, slice_count;
} x2_gpu_texture_view;

typedef struct {
    void *constant_buffers[14];
    x2_gpu_texture_view textures[128];
    void *samplers[16];
} x2_gpu_stage;

typedef struct { void *resource; uint32_t stride, offset; } x2_gpu_vertex_buffer;

typedef struct { uint32_t fail, depth_fail, pass, comparison; } x2_gpu_stencil_face;

typedef struct {
    uint32_t enable, write_mask, comparison, stencil_enable;
    uint8_t stencil_read_mask, stencil_write_mask;
    uint16_t reserved;
    x2_gpu_stencil_face front, back;
} x2_gpu_depth_desc;

typedef struct {
    uint32_t enable, source, destination, operation, source_alpha, destination_alpha, operation_alpha;
    uint8_t write_mask, reserved[3];
} x2_gpu_blend_target;

typedef struct { uint32_t alpha_to_coverage, independent; x2_gpu_blend_target targets[8]; } x2_gpu_blend_desc;

typedef struct {
    uint32_t fill, cull, front_ccw;
    int32_t depth_bias;
    float bias_clamp, slope_bias;
    uint32_t depth_clip, scissor, multisample, antialiased_line;
} x2_gpu_raster_desc;

typedef struct { int32_t left, top, right, bottom; } x2_gpu_rect;

typedef struct {
    void *vertex_shader, *pixel_shader;
    /* Render target slots 0..target_count-1; an unbound slot is NULL. */
    void *targets[8];
    uint32_t target_subs[8], target_formats[8], target_count;
    uint32_t topology, count, start;
    void *index_buffer;
    uint32_t index_format, index_offset, indexed, instances, first_instance;
    int32_t base_vertex;
    x2_gpu_blend_desc blend;
    float blend_factor[4];
    uint32_t sample_mask;
    x2_gpu_raster_desc raster;
    x2_gpu_rect scissor;
    void *depth;
    uint32_t depth_sub, depth_flags, stencil_ref;
    x2_gpu_depth_desc depth_state;
    x2_gpu_viewport viewport;
    void *input_layout;
    x2_gpu_vertex_buffer vertex_buffers[32];
    x2_gpu_stage vs, ps;
    uint64_t diag_key;          /* X2_DRAW_DIFF only; backends ignore it */
} x2_gpu_draw;

struct x2_gpu_dispatch;

enum x2_download_reason { X2_DOWNLOAD_MAP, X2_DOWNLOAD_DEPTH_COPY, X2_DOWNLOAD_BC_COPY, X2_DOWNLOAD_PROBE, X2_DOWNLOAD_COUNT };

typedef struct {
    const char *name;
    void *(*create)(const x2_gpu_desc *desc);
    void (*destroy)(void *resource);
    int (*upload)(void *resource, uint32_t sub, const x2_gpu_box *box, const void *bytes, uint32_t row, uint32_t depth);
    int (*download)(void *resource, uint32_t sub, void *bytes, uint32_t row, uint32_t depth, enum x2_download_reason reason);
    int (*copy)(void *dst, uint32_t sub, uint32_t x, uint32_t y, uint32_t z,
                void *src, uint32_t src_sub, const x2_gpu_box *box);
    int (*clear_color)(void *resource, uint32_t sub, uint32_t format, const float color[4]);
    int (*present)(void *resource, uint32_t interval);
    void *(*shader)(const void *dxbc, size_t length, uint32_t stage);
    void (*destroy_shader)(void *shader);
    void *(*layout)(const void *dxbc, size_t length, const x2_gpu_input_element *elements, uint32_t count);
    void *(*sampler)(const x2_gpu_sampler_desc *desc);
    int (*draw)(const x2_gpu_draw *draw);
    const char *(*error)(void);
    int (*clear_depth)(void *resource, uint32_t sub, uint32_t flags, float depth, uint8_t stencil);
    void *(*query)(uint32_t type);
    void (*destroy_query)(void *query);
    int (*begin_query)(void *query);
    int (*end_query)(void *query);
    int (*read_query)(void *query, void *data, uint32_t size);
    /* Mips first_mip+1 .. first_mip+mips-1 of slices [first_slice, first_slice+slices) from first_mip,
     * filtered in the view's DXGI format. */
    int (*generate_mips)(void *resource, uint32_t format, uint32_t first_mip, uint32_t mips, uint32_t first_slice, uint32_t slices);
    /* Compute dispatch: groups[] thread groups, or the D3D11 indirect arguments
     * (three UINTs) at indirect+indirect_offset when indirect is set. */
    int (*dispatch)(const struct x2_gpu_dispatch *dispatch);
    /* ClearUnorderedAccessView{Uint,Float}: values are four UINTs or four floats. */
    int (*clear_uav)(const x2_gpu_texture_view *view, const uint32_t values[4], int is_float);
    void (*take_perf)(x2_perf_gpu *stats);
    /* Dynamic buffers (Map WRITE_DISCARD / WRITE_NO_OVERWRITE without copies).
     * A version is GPU-visible memory the size of the buffer that the guest
     * writes in place.  buffer_version returns one that no GPU work still
     * reads, with one hold, and its host address in *contents.  use_version
     * makes it the buffer's contents for later commands (D3D11 renaming).
     * version_contents is the host address of a version of this buffer (NULL
     * = the current memory), or NULL if the version belongs to another buffer.
     * A version stays reserved while it is held (hold_version +1 / -1). */
    void *(*buffer_version)(void *resource, void **contents);
    int (*use_version)(void *resource, void *version);
    void *(*version_contents)(void *resource, void *version);
    void (*hold_version)(void *version, int delta);
} x2_gpu_api;

/* A UAV as the backend sees it.  Texture UAVs use first_mip = MipSlice and
 * first_slice/slice_count for array slices (3D: FirstWSlice/WSize); buffer
 * UAVs (dimension 1) use first_mip = FirstElement, mip_count = NumElements and
 * first_slice = the D3D11_BUFFER_UAV flags. */
typedef struct x2_gpu_dispatch {
    void *shader;
    x2_gpu_stage cs;
    x2_gpu_texture_view uavs[8];
    uint32_t groups[3];
    void *indirect;
    uint32_t indirect_offset;
} x2_gpu_dispatch;

/* Install before starting guest threads. NULL selects the existing null backend. */
void x2_gpu_install(const x2_gpu_api *api);
const x2_gpu_api *x2_gpu_backend(void);

#endif /* X2_GPU_H */
