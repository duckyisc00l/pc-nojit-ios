/* Host-side sampling profiler (X2_HOST_PROFILE=1).
 *
 * X2_PROFILE samples the guest rip; it cannot see time spent in host code
 * (the D3D11 layer, the Metal backend, HLE functions, the system's Metal
 * driver).  This thread stops every other thread of the process once per
 * millisecond, reads its pc and lr and walks a few frame-pointer records
 * (read with vm_read_overwrite, so a bad frame pointer cannot fault), and
 * counts each short stack per thread.  Every 5 seconds it writes
 * Documents/x2_host_profile.txt.  X2_HOST_PROFILE_DELAY=<seconds> starts
 * sampling that long after launch, so a run can skip loading and menus:
 *
 *   # thread <n> "<name>" samples=<n>
 *   <count> <image>+0x<offset> <symbol> [<- <image>+0x<offset> ...]
 *
 * The first location is the sampled pc, the following ones its callers.
 * Offsets in the app binary are file-relative; tools/host_profile_report.py
 * symbolizes them against the unstripped binary (address = 0x100000000 +
 * offset).  Static functions have no dynamic symbol, hence the offsets. */
#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HP_THREADS 96
#define HP_SLOTS 4096           /* stacks per thread, open addressing */
#define HP_DEPTH 14             /* pc, lr, then frame-pointer return addresses */

typedef struct { uint64_t pc[HP_DEPTH], count; } hp_slot;
typedef struct {
    thread_t port;
    char name[48];
    uint64_t samples, dropped;
    hp_slot *slots;             /* allocated when the thread is first sampled */
} hp_thread;

static hp_thread *g_threads;
static unsigned g_nthreads;
static char g_path[1024];
static unsigned g_delay;

static hp_thread *thread_slot(thread_t port)
{
    for (unsigned i = 0; i < g_nthreads; i++)
        if (g_threads[i].port == port) return &g_threads[i];
    if (g_nthreads == HP_THREADS) return NULL;
    hp_slot *slots = calloc(HP_SLOTS, sizeof *slots);
    if (!slots) return NULL;
    hp_thread *t = &g_threads[g_nthreads++];
    t->port = port; t->slots = slots;
    pthread_t p = pthread_from_mach_thread_np(port);
    if (!p || pthread_getname_np(p, t->name, sizeof t->name) || !t->name[0])
        snprintf(t->name, sizeof t->name, "mach-%u", (unsigned)port);
    return t;
}

static void count_stack(hp_thread *t, const uint64_t *pc)
{
    uint64_t h = 0;
    for (int i = 0; i < HP_DEPTH; i++) h = (h ^ (pc[i] >> 2)) * 0x9E3779B97F4A7C15ull;
    for (unsigned n = 0; n < HP_SLOTS; n++) {
        hp_slot *s = &t->slots[(h + n) & (HP_SLOTS - 1)];
        if (!memcmp(s->pc, pc, sizeof s->pc)) { s->count++; return; }
        if (!s->count) { memcpy(s->pc, pc, sizeof s->pc); s->count = 1; return; }
    }
    t->dropped++;
}

static int by_count(const void *a, const void *b)
{
    const hp_slot *x = a, *y = b;
    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

static void location(FILE *f, uint64_t pc)
{
    Dl_info info;
    if (pc && dladdr((void *)(uintptr_t)pc, &info) && info.dli_fname) {
        const char *slash = strrchr(info.dli_fname, '/');
        fprintf(f, "%s+0x%llx %s", slash ? slash + 1 : info.dli_fname,
                (unsigned long long)(pc - (uint64_t)(uintptr_t)info.dli_fbase),
                info.dli_sname ? info.dli_sname : "-");
    } else fprintf(f, "?+0x%llx -", (unsigned long long)pc);
}

static void dump(void)
{
    /* Written beside the target and renamed, so a reader (the bench pulls the
     * file while the app runs) never sees a half-written profile. */
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    static hp_slot sorted[HP_SLOTS];
    for (unsigned i = 0; i < g_nthreads; i++) {
        hp_thread *t = &g_threads[i];
        if (t->samples < 200) continue;
        fprintf(f, "# thread %u \"%s\" samples=%llu dropped=%llu\n", i, t->name,
                (unsigned long long)t->samples, (unsigned long long)t->dropped);
        memcpy(sorted, t->slots, HP_SLOTS * sizeof *sorted);
        qsort(sorted, HP_SLOTS, sizeof *sorted, by_count);
        for (unsigned k = 0; k < HP_SLOTS && sorted[k].count; k++) {
            fprintf(f, "%llu ", (unsigned long long)sorted[k].count);
            for (int d = 0; d < HP_DEPTH && sorted[k].pc[d]; d++) {
                if (d) fputs(" <- ", f);
                location(f, sorted[k].pc[d]);
            }
            fputc('\n', f);
        }
    }
    fclose(f);
    rename(tmp, g_path);
}

/* Return addresses of the frame records above fp, without faulting. */
static void walk(uint64_t fp, uint64_t *out, int n)
{
    for (int i = 0; i < n && fp && !(fp & 7); i++) {
        uint64_t rec[2];
        vm_size_t got = 0;
        if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof rec, (vm_address_t)(uintptr_t)rec, &got)
            != KERN_SUCCESS || got != sizeof rec) return;
        out[i] = rec[1] & 0x0000007FFFFFFFFFull;     /* strip pointer authentication */
        if (rec[0] <= fp) return;                    /* frames grow toward higher addresses */
        fp = rec[0];
    }
}

static void *profile_main(void *unused)
{
    (void)unused;
    pthread_setname_np("x2-host-profile");
    thread_t self = mach_thread_self();
    if (g_delay) sleep(g_delay);
    time_t last_dump = time(NULL);
    for (;;) {
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
        thread_act_array_t list;
        mach_msg_type_number_t n;
        if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS) continue;
        for (mach_msg_type_number_t i = 0; i < n; i++) {
            thread_t th = list[i];
            if (th != self && thread_suspend(th) == KERN_SUCCESS) {
                uint64_t stack[HP_DEPTH] = {0};
#if defined(__arm64__)
                arm_thread_state64_t st;
                mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
                kern_return_t kr = thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt);
                if (kr == KERN_SUCCESS) {
                    stack[0] = (uint64_t)arm_thread_state64_get_pc(st) & 0x0000007FFFFFFFFFull;
                    stack[1] = (uint64_t)arm_thread_state64_get_lr(st) & 0x0000007FFFFFFFFFull;
                    walk((uint64_t)arm_thread_state64_get_fp(st), stack + 2, HP_DEPTH - 2);
                }
#else
                kern_return_t kr = KERN_FAILURE;   /* pc-nojit-ios: x86_64 Simulator, no sampling */
#endif
                thread_resume(th);
                if (kr == KERN_SUCCESS) {
                    hp_thread *t = thread_slot(th);
                    if (t) { t->samples++; count_stack(t, stack); }
                }
            }
            mach_port_deallocate(mach_task_self(), th);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof *list);
        /* By wall clock: walking every thread's stack makes a tick much
         * longer than the 1 ms sleep. */
        if (time(NULL) - last_dump >= 5) { dump(); last_dump = time(NULL); }
    }
    return NULL;
}

/* Instrumented builds (tools/x2build.py, pgo="generate"): the app is killed,
 * never exits, so LLVM's profile runtime never writes on its own.
 * X2_PGO_DUMP=<seconds> writes Documents/x2.profraw that long after launch;
 * X2_PGO_RESET=<seconds> (optional, earlier) zeroes the counters first, so the
 * profile can cover gameplay without loading.  In a normal build (no
 * X2_PGO_GENERATE) there is no runtime and this only reports that. */
static char g_pgo_path[1024];
static unsigned g_pgo_dump, g_pgo_reset;
#ifdef X2_PGO_GENERATE      /* tools/x2build.py adds it to host sources of instrumented builds */
void __llvm_profile_reset_counters(void);
void __llvm_profile_set_filename(const char *);
int __llvm_profile_write_file(void);
#endif
static void *pgo_main(void *arg)
{
    (void)arg;
#ifdef X2_PGO_GENERATE
    void (*reset)(void) = __llvm_profile_reset_counters;
    void (*name)(const char *) = __llvm_profile_set_filename;
    int (*write)(void) = __llvm_profile_write_file;
#else
    void (*reset)(void) = NULL, (*name)(const char *) = NULL;
    int (*write)(void) = NULL;
#endif
    if (!name || !write) { fprintf(stderr, "x2 pgo: not an instrumented build\n"); return NULL; }
    unsigned slept = 0;
    if (g_pgo_reset && g_pgo_reset < g_pgo_dump && reset) {
        sleep(g_pgo_reset); slept = g_pgo_reset;
        reset();
        fprintf(stderr, "x2 pgo: counters reset at %us\n", slept);
    }
    sleep(g_pgo_dump - slept);
    name(g_pgo_path);
    int rc = write();
    fprintf(stderr, "x2 pgo: wrote %s at %us (rc %d)\n", g_pgo_path, g_pgo_dump, rc);
    return NULL;
}

static void pgo_start(const char *documents)
{
    const char *d = getenv("X2_PGO_DUMP"), *r = getenv("X2_PGO_RESET");
    if (!d || !(g_pgo_dump = (unsigned)strtoul(d, NULL, 10))) return;
    g_pgo_reset = r ? (unsigned)strtoul(r, NULL, 10) : 0;
    snprintf(g_pgo_path, sizeof g_pgo_path, "%s/x2.profraw", documents);
    pthread_t t;
    if (!pthread_create(&t, NULL, pgo_main, NULL)) pthread_detach(t);
}

void x2_host_profile_start(const char *documents)
{
    pgo_start(documents);
    const char *e = getenv("X2_HOST_PROFILE");
    if (!e || e[0] != '1' || g_threads) return;
    g_threads = calloc(HP_THREADS, sizeof *g_threads);
    if (!g_threads) return;
    snprintf(g_path, sizeof g_path, "%s/x2_host_profile.txt", documents);
    const char *d = getenv("X2_HOST_PROFILE_DELAY");
    g_delay = d ? (unsigned)strtoul(d, NULL, 10) : 0;
    pthread_t t;
    if (!pthread_create(&t, NULL, profile_main, NULL)) pthread_detach(t);
}
