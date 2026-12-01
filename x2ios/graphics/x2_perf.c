#include "x2_perf.h"
#include "x2_com.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef volatile LONG64 counter;
static SRWLOCK g_lock = SRWLOCK_INIT;
#define lock() AcquireSRWLockExclusive(&g_lock)
#define unlock() ReleaseSRWLockExclusive(&g_lock)
static void counter_add(counter *p, int64_t value) { InterlockedExchangeAdd64(p, value); }
static uint64_t counter_get(counter *p) { return (uint64_t)InterlockedCompareExchange64(p, 0, 0); }
static uint64_t counter_take(counter *p) { return (uint64_t)InterlockedExchange64(p, 0); }
static void counter_set(counter *p, int64_t value) { InterlockedExchange64(p, value); }
#else
#include <pthread.h>
typedef int64_t counter;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define lock() pthread_mutex_lock(&g_lock)
#define unlock() pthread_mutex_unlock(&g_lock)
static void counter_add(counter *p, int64_t value) { __atomic_fetch_add(p, value, __ATOMIC_RELAXED); }
static uint64_t counter_get(counter *p) { return (uint64_t)__atomic_load_n(p, __ATOMIC_RELAXED); }
static uint64_t counter_take(counter *p) { return (uint64_t)__atomic_exchange_n(p, 0, __ATOMIC_RELAXED); }
static void counter_set(counter *p, int64_t value) { __atomic_store_n(p, value, __ATOMIC_RELAXED); }
#endif

typedef struct {
    uint64_t ns, draws, skipped, replay_ns, upload_ns;
    uint64_t uploads[X2_UPLOAD_SOURCE_COUNT][2];
    x2_perf_gpu gpu;
} frame;

typedef struct {
    frame sample;
    uint64_t now, list_bytes, map_bytes, footprint, available;
    double cpu_cores;
    size_t com_interfaces;
    int thermal;
} capture_row;

enum { CAPTURE_CAPACITY = 512, CAPTURE_BATCH = 32 };
static capture_row g_capture_rows[CAPTURE_CAPACITY];
static unsigned g_capture_head, g_capture_count, g_capture_dropped;
static counter g_memory[X2_PERF_MEMORY_COUNT];
static counter g_mode, g_draws, g_skipped, g_replay_ns, g_upload_ns;
static counter g_uploads[X2_UPLOAD_SOURCE_COUNT][2];
static frame g_frames[X2_PERF_WINDOW];
static unsigned g_head, g_count;
static uint64_t g_last_present, g_frame_sum;
static FILE *g_capture;
static uint64_t g_footprint, g_available;
static double g_cpu_cores;
static size_t g_com_interfaces;
static int g_thermal = -1;      /* host thermal state (iOS: 0 nominal .. 3 critical), -1 unknown */

enum x2_perf_mode x2_perf_get_mode(void) { return (enum x2_perf_mode)counter_get(&g_mode); }

void x2_perf_adjust_memory(enum x2_perf_memory kind, int64_t bytes)
{
    counter_add(&g_memory[kind], bytes);
}

uint64_t x2_perf_memory_bytes(enum x2_perf_memory kind)
{
    return counter_get(&g_memory[kind]);
}

void x2_perf_note_upload(enum x2_upload_source source, int texture, size_t bytes, uint64_t ns)
{
    counter_add(&g_uploads[source][!!texture], (int64_t)bytes);
    counter_add(&g_upload_ns, (int64_t)ns);
}

void x2_perf_note_replay(uint64_t ns) { counter_add(&g_replay_ns, (int64_t)ns); }
void x2_perf_note_draw(int encoded)
{
    if (x2_perf_get_mode() == X2_PERF_FULL) counter_add(encoded ? &g_draws : &g_skipped, 1);
}

int x2_perf_capture(const char *path)
{
    FILE *file = fopen(path, "wb");
    if (!file) return 0;
    fputs("present_ns,frame_ms,draws,skipped,replay_ms,upload_ms,list_bytes,map_bytes,metal_bytes,"
          "metal_staging_bytes,pending_buffers,init_buffer,init_texture,update_buffer,update_texture,"
          "discard_buffer,discard_texture,no_overwrite_buffer,no_overwrite_texture,other_buffer,other_texture,"
          "present_commits,query_end_commits,query_read_commits,upload_commits,readback_commits,"
          "present_wait_ms,query_end_wait_ms,query_read_wait_ms,upload_wait_ms,readback_wait_ms,"
          "drawable_wait_ms,frame_queue_wait_ms,gpu_ms,footprint_bytes,available_bytes,cpu_cores,com_interfaces,"
          "split_commits,thermal\n", file);
    lock();
    if (g_capture) {
        unlock();
        fclose(file);
        return 0;
    }
    g_capture = file;
    unlock();
    return 1;
}

static void write_frame(const capture_row *row)
{
    const frame *f = &row->sample;
    fprintf(g_capture, "%llu,%.4f,%llu,%llu,%.4f,%.4f,%llu,%llu,%llu,%llu,%llu",
            (unsigned long long)row->now, f->ns / 1e6, (unsigned long long)f->draws,
            (unsigned long long)f->skipped, f->replay_ns / 1e6, f->upload_ns / 1e6,
            (unsigned long long)row->list_bytes, (unsigned long long)row->map_bytes,
            (unsigned long long)f->gpu.allocated_bytes, (unsigned long long)f->gpu.staging_bytes,
            (unsigned long long)f->gpu.pending_buffers);
    for (unsigned i = 0; i < X2_UPLOAD_SOURCE_COUNT; ++i)
        fprintf(g_capture, ",%llu,%llu", (unsigned long long)f->uploads[i][0], (unsigned long long)f->uploads[i][1]);
    for (unsigned i = 0; i <= X2_SYNC_READBACK; ++i)
        fprintf(g_capture, ",%llu", (unsigned long long)f->gpu.submits[i]);
    for (unsigned i = 0; i < X2_SYNC_SPLIT; ++i)
        fprintf(g_capture, ",%.4f", f->gpu.wait_ns[i] / 1e6);
    fprintf(g_capture, ",%.4f,%llu,%llu,%.4f,%zu,%llu,%d\n", f->gpu.execution_ns / 1e6,
            (unsigned long long)row->footprint, (unsigned long long)row->available,
            row->cpu_cores, row->com_interfaces, (unsigned long long)f->gpu.submits[X2_SYNC_SPLIT], row->thermal);
}

/* Only the dedicated monitor consumer writes, outside the producer lock. */
void x2_perf_drain_capture(void)
{
    if (!g_capture) return;
    capture_row batch[CAPTURE_BATCH];
    unsigned n, total = 0, dropped = 0;
    do {
        lock();
        n = g_capture_count < CAPTURE_BATCH ? g_capture_count : CAPTURE_BATCH;
        for (unsigned i = 0; i < n; ++i)
            batch[i] = g_capture_rows[(g_capture_head + i) % CAPTURE_CAPACITY];
        g_capture_head = (g_capture_head + n) % CAPTURE_CAPACITY;
        g_capture_count -= n;
        dropped += g_capture_dropped;
        g_capture_dropped = 0;
        unlock();
        for (unsigned i = 0; i < n; ++i) write_frame(batch + i);
        total += n;
    } while (n == CAPTURE_BATCH && total < CAPTURE_CAPACITY);
    if (total) fflush(g_capture);
    if (dropped) fprintf(stderr, "x2 perf: %u frame samples dropped\n", dropped);
}

void x2_perf_present(uint64_t now, const x2_perf_gpu *gpu)
{
    lock();
    enum x2_perf_mode mode = x2_perf_get_mode();
    if (mode == X2_PERF_OFF) {
        unlock();
        return;
    }
    frame f = {0};
    if (mode == X2_PERF_FULL) {
        f.draws = counter_take(&g_draws);
        f.skipped = counter_take(&g_skipped);
        f.replay_ns = counter_take(&g_replay_ns);
        f.upload_ns = counter_take(&g_upload_ns);
        for (unsigned i = 0; i < X2_UPLOAD_SOURCE_COUNT; ++i)
            for (unsigned j = 0; j < 2; ++j) f.uploads[i][j] = counter_take(&g_uploads[i][j]);
        if (gpu) f.gpu = *gpu;
    }
    if (g_last_present && now > g_last_present) {
        f.ns = now - g_last_present;
        if (g_count == X2_PERF_WINDOW) g_frame_sum -= g_frames[g_head].ns;
        else ++g_count;
        g_frame_sum += f.ns;
        if (mode == X2_PERF_FPS) g_frames[g_head].ns = f.ns;
        else g_frames[g_head] = f;
        g_head = (g_head + 1) % X2_PERF_WINDOW;
        if (g_capture && mode == X2_PERF_FULL) {
            if (g_capture_count == CAPTURE_CAPACITY) ++g_capture_dropped;
            else {
                unsigned index = (g_capture_head + g_capture_count++) % CAPTURE_CAPACITY;
                g_capture_rows[index] = (capture_row){
                    f, now, x2_perf_memory_bytes(X2_PERF_LIST_BYTES), x2_perf_memory_bytes(X2_PERF_MAP_BYTES),
                    g_footprint, g_available, g_cpu_cores, g_com_interfaces, g_thermal
                };
            }
        }
    }
    g_last_present = now;
    unlock();
}

void x2_perf_set_mode(enum x2_perf_mode mode)
{
    lock();
    if (mode != x2_perf_get_mode()) {
        counter_set(&g_mode, mode);
        g_last_present = g_frame_sum = 0;
        g_count = g_head = 0;
        counter_set(&g_draws, 0);
        counter_set(&g_skipped, 0);
        counter_set(&g_replay_ns, 0);
        counter_set(&g_upload_ns, 0);
        for (unsigned i = 0; i < X2_UPLOAD_SOURCE_COUNT; ++i)
            for (unsigned j = 0; j < 2; ++j) counter_set(&g_uploads[i][j], 0);
    }
    unlock();
}

/* Throttled runs are slower for reasons that have nothing to do with the
 * build: benchmarks compare frames by this column too. */
void x2_perf_set_thermal(int state)
{
    lock();
    g_thermal = state;
    unlock();
}

void x2_perf_set_process(uint64_t footprint, uint64_t available, double cpu_cores)
{
    size_t interfaces = x2_com_live_interfaces();
    lock();
    g_footprint = footprint;
    g_available = available;
    g_cpu_cores = cpu_cores;
    g_com_interfaces = interfaces;
    unlock();
}

double x2_perf_read_fps(uint64_t *last_present_ns)
{
    lock();
    *last_present_ns = g_last_present;
    double fps = g_count ? 1e9 * g_count / g_frame_sum : 0;
    unlock();
    return fps;
}

static int compare_ms(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

void x2_perf_read(x2_perf_snapshot *result)
{
    memset(result, 0, sizeof *result);
    for (unsigned i = 0; i < X2_PERF_MEMORY_COUNT; ++i)
        result->memory[i] = x2_perf_memory_bytes((enum x2_perf_memory)i);
    frame frames[X2_PERF_WINDOW];
    lock();
    unsigned n = x2_perf_get_mode() == X2_PERF_FULL ? g_count : 0;
    result->count = n;
    uint64_t sum = g_frame_sum;
    result->last_present_ns = g_last_present;
    result->footprint_bytes = g_footprint;
    result->available_bytes = g_available;
    result->cpu_cores = g_cpu_cores;
    result->com_interfaces = g_com_interfaces;
    unsigned start = (g_head + X2_PERF_WINDOW - n) % X2_PERF_WINDOW;
    unsigned first = n < X2_PERF_WINDOW - start ? n : X2_PERF_WINDOW - start;
    memcpy(frames, g_frames + start, first * sizeof *frames);
    memcpy(frames + first, g_frames, (n - first) * sizeof *frames);
    unlock();
    for (unsigned i = 0; i < n; ++i) {
        const frame *f = &frames[i];
        result->frame_ms[i] = (float)(f->ns / 1e6);
        result->draws += f->draws;
        result->skipped += f->skipped;
        result->replay_ms += f->replay_ns;
        result->upload_ms += f->upload_ns;
        result->gpu_ms += f->gpu.execution_ns;
        for (unsigned j = 0; j < X2_UPLOAD_SOURCE_COUNT; ++j)
            for (unsigned k = 0; k < 2; ++k) result->uploads_mib[j][k] += f->uploads[j][k];
        for (unsigned j = 0; j < X2_SYNC_COUNT; ++j) {
            result->submits[j] += f->gpu.submits[j];
            result->wait_ms[j] += f->gpu.wait_ns[j];
        }
        result->metal_bytes = f->gpu.allocated_bytes;
        result->metal_staging_bytes = f->gpu.staging_bytes;
        result->pending_buffers = f->gpu.pending_buffers;
    }
    if (!n) return;
    result->draws /= n;
    result->skipped /= n;
    result->replay_ms /= 1e6 * n;
    result->upload_ms /= 1e6 * n;
    result->gpu_ms /= 1e6 * n;
    for (unsigned i = 0; i < X2_UPLOAD_SOURCE_COUNT; ++i)
        for (unsigned j = 0; j < 2; ++j) result->uploads_mib[i][j] /= 1048576.0 * n;
    for (unsigned i = 0; i < X2_SYNC_COUNT; ++i) {
        result->submits[i] /= n;
        result->wait_ms[i] /= 1e6 * n;
    }
    result->fps = 1e9 * n / sum;
    float sorted[X2_PERF_WINDOW];
    memcpy(sorted, result->frame_ms, n * sizeof *sorted);
    qsort(sorted, n, sizeof *sorted, compare_ms);
    result->p50_ms = (sorted[(n - 1) / 2] + sorted[n / 2]) / 2.0;
    result->p95_ms = sorted[(95 * n + 99) / 100 - 1];
}
