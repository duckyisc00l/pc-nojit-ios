#ifndef X2_PERF_H
#define X2_PERF_H

#include <stddef.h>
#include <stdint.h>

enum { X2_PERF_WINDOW = 120 };
enum x2_perf_mode { X2_PERF_OFF, X2_PERF_FPS, X2_PERF_FULL };
enum x2_upload_source {
    X2_UPLOAD_INIT, X2_UPLOAD_UPDATE, X2_UPLOAD_DISCARD, X2_UPLOAD_NO_OVERWRITE,
    X2_UPLOAD_OTHER_MAP, X2_UPLOAD_SOURCE_COUNT
};
enum x2_perf_memory { X2_PERF_LIST_BYTES, X2_PERF_MAP_BYTES, X2_PERF_COMMITTED_STAGING, X2_PERF_MEMORY_COUNT };
enum x2_gpu_sync {
    X2_SYNC_PRESENT, X2_SYNC_QUERY_END, X2_SYNC_QUERY_READ, X2_SYNC_UPLOAD,
    X2_SYNC_READBACK, X2_SYNC_DRAWABLE, X2_SYNC_FRAME_QUEUE,
    X2_SYNC_SPLIT,              /* command buffer committed mid-frame so the GPU starts early */
    X2_SYNC_COUNT
};

typedef struct x2_perf_gpu {
    uint64_t submits[X2_SYNC_COUNT], wait_ns[X2_SYNC_COUNT];
    uint64_t allocated_bytes, staging_bytes, pending_buffers, execution_ns;
} x2_perf_gpu;

typedef struct {
    unsigned count;
    float frame_ms[X2_PERF_WINDOW];
    double fps, p50_ms, p95_ms, replay_ms, upload_ms, gpu_ms, cpu_cores;
    double draws, skipped, uploads_mib[X2_UPLOAD_SOURCE_COUNT][2];
    double submits[X2_SYNC_COUNT], wait_ms[X2_SYNC_COUNT];
    uint64_t memory[X2_PERF_MEMORY_COUNT], metal_bytes, metal_staging_bytes, pending_buffers;
    uint64_t footprint_bytes, available_bytes;
    size_t com_interfaces;
    uint64_t last_present_ns;
} x2_perf_snapshot;

void x2_perf_adjust_memory(enum x2_perf_memory kind, int64_t bytes);
uint64_t x2_perf_memory_bytes(enum x2_perf_memory kind);
void x2_perf_note_upload(enum x2_upload_source source, int texture, size_t bytes, uint64_t ns);
void x2_perf_note_replay(uint64_t ns);
void x2_perf_note_draw(int encoded);
enum x2_perf_mode x2_perf_get_mode(void);
void x2_perf_set_mode(enum x2_perf_mode mode);
void x2_perf_present(uint64_t now, const x2_perf_gpu *gpu);
void x2_perf_set_process(uint64_t footprint, uint64_t available, double cpu_cores);
double x2_perf_read_fps(uint64_t *last_present_ns);
void x2_perf_read(x2_perf_snapshot *result);
int x2_perf_capture(const char *path);
void x2_perf_set_thermal(int state);   /* host thermal state, -1 unknown; written per frame to the capture */
void x2_perf_drain_capture(void);

#endif
