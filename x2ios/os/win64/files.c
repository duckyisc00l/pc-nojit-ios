/* Files and standard handles. Guest relative paths (and paths under C:\x2\work\) map to the host working directory;
 * standard handles always report as pipes (FILE_TYPE_PIPE), and output goes to the host's std_write. */
#include "win64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#define unlink_file(p) _unlink(p)
#define make_dir(p) _mkdir(p)
#define fseek64 _fseeki64
#define ftell64 _ftelli64
#else
#include <dirent.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <unistd.h>
#define unlink_file(p) unlink(p)
#define make_dir(p) mkdir((p), 0755)
#define fseek64 fseeko
#define ftell64 ftello
#endif

#define H_STDIN 0x10u
#define H_STDOUT 0x14u
#define H_STDERR 0x18u
#define H_FILE_BASE 0x2000u
#define MAX_FILES 256
#define INVALID_HANDLE ((uint64_t)-1)

#define ERROR_FILE_NOT_FOUND 2u
#define ERROR_PATH_NOT_FOUND 3u
#define ERROR_ACCESS_DENIED 5u
#define ERROR_INVALID_HANDLE 6u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_FILE_EXISTS 80u
#define ERROR_ALREADY_EXISTS 183u

#define WORK_PREFIX "C:\\x2\\work"

static FILE *g_files[MAX_FILES];
static uint32_t g_file_access[MAX_FILES];
static uint8_t g_file_dir[MAX_FILES];  /* directory handles: g_files is NULL, but the slot is taken */
static char *g_file_path[MAX_FILES];   /* the guest canonical path at open (UTF-8), for GetFinalPathNameByHandle */
static uint8_t g_file_claimed[MAX_FILES];  /* given to a CreateFile in progress, not yet filled */

/* The handle table's lock: guest threads open and close files at the same time (there are many loader threads). Held only while the table changes;
 * fopen/fclose run outside it. Without the lock two CreateFile calls pick the same free slot,
 * and then free a path twice and fclose twice (abort). */
#ifdef _WIN32
static SRWLOCK g_files_lock = SRWLOCK_INIT;
static void files_lock(void) { AcquireSRWLockExclusive(&g_files_lock); }
static void files_unlock(void) { ReleaseSRWLockExclusive(&g_files_lock); }
#else
#include <pthread.h>
static pthread_mutex_t g_files_lock = PTHREAD_MUTEX_INITIALIZER;
static void files_lock(void) { pthread_mutex_lock(&g_files_lock); }
static void files_unlock(void) { pthread_mutex_unlock(&g_files_lock); }
#endif

/* Reserve a free slot for an open in progress; -1 when the table is full. */
static int claim_slot(void)
{
    files_lock();
    int slot = -1;
    for (int i = 0; i < MAX_FILES; i++)
        if (!g_files[i] && !g_file_dir[i] && !g_file_claimed[i]) { slot = i; g_file_claimed[i] = 1; break; }
    files_unlock();
    return slot;
}

/* Fill a claimed slot (f, or a directory handle when f is NULL). */
static void publish_slot(int slot, FILE *f, uint32_t access, const char *full)
{
    char *path = strdup(full);
    files_lock();
    char *old = g_file_path[slot];
    g_files[slot] = f;
    g_file_dir[slot] = f == NULL;
    g_file_access[slot] = access;
    g_file_path[slot] = path;
    g_file_claimed[slot] = 0;
    files_unlock();
    free(old);
}

static void release_claim(int slot)
{
    files_lock();
    g_file_claimed[slot] = 0;
    files_unlock();
}

/* File mapping objects. Read-only file-backed mappings use the host's file mapping directly (mmap / MapViewOfFile): the guest's
 * view pointer is the host pointer, so a large file only takes address space; a pagefile-backed mapping is a block of shared zero-initialized memory. */
#define H_MAP_BASE 0x3000u
#define MAX_MAPS 64
#define MAX_VIEWS 256
typedef struct {
    int used, file_slot;          /* file_slot < 0: pagefile-backed */
    uint64_t size;
    uint8_t *anon;                /* storage of a pagefile-backed mapping */
} map_obj;
typedef struct {
    uint8_t *base;                /* guest-facing view pointer */
    uint64_t len;
    int host_mapped;
    uint8_t *host_base;           /* actual mapping start (POSIX rounds the offset down) */
    size_t host_len;
} map_view;
static map_obj g_maps[MAX_MAPS];
static map_view g_views[MAX_VIEWS];

static void free_finds(void);

void x2_win64_files_reset(void)
{
    free_finds();
    for (int i = 0; i < MAX_FILES; i++) {
        if (g_files[i]) fclose(g_files[i]);
        g_files[i] = NULL;
        g_file_dir[i] = 0;
        free(g_file_path[i]);
        g_file_path[i] = NULL;
    }
    for (int i = 0; i < MAX_MAPS; i++) {
        free(g_maps[i].anon);
        memset(&g_maps[i], 0, sizeof g_maps[i]);
    }
    memset(g_views, 0, sizeof g_views);   /* host mappings go away with the process */
}

static void die(const char *what)
{
    fprintf(stderr, "x2 files: unsupported %s\n", what);
    abort();
}

static FILE *file_of(uint64_t h)
{
    uint64_t i = (h - H_FILE_BASE) / 4;
    if (h < H_FILE_BASE || (h - H_FILE_BASE) % 4 || i >= MAX_FILES) return NULL;
    return g_files[i];
}

static int std_fd(uint64_t h) { return h == H_STDOUT ? 1 : h == H_STDERR ? 2 : h == H_STDIN ? 0 : -1; }

static int dir_of(uint64_t h)
{
    uint64_t i = (h - H_FILE_BASE) / 4;
    return h >= H_FILE_BASE && (h - H_FILE_BASE) % 4 == 0 && i < MAX_FILES && g_file_dir[i];
}

static void fail(CPU *c, uint32_t err, uint64_t ret)
{
    x2_win64_set_last_error(err);
    x2_hle_return(c, ret);
}

/* Guest path -> host path; only relative paths inside the working directory are accepted */
static int map_path_root(uint64_t wpath, const char *root, char *out, size_t cap)
{
    if (!root || !*root) return -1;
    char p[1024];
    if (x2_utf16_to_utf8(wpath, -1, p, sizeof p) > sizeof p) return -1;
    p[sizeof p - 1] = 0;
    const char *rel = p;
    size_t pre = strlen(WORK_PREFIX);
    if (!strncmp(p, WORK_PREFIX, pre) && (p[pre] == '\\' || p[pre] == 0)) {
        rel = p + pre + (p[pre] != 0);
    } else if (p[0] && p[1] == ':') {
        /* Only C: exists in this personality.  Its root and C:\x2 are virtual
         * directory probes; they land on the work directory. */
        if ((p[0] | 0x20) != 'c') return -1;
        if (p[2] == '\\' && p[3] == 0) rel = "";
        else if (!strncmp(p + 2, "\\x2", 3) && (p[5] == '\\' || p[5] == 0)) rel = "";
        else return -1;
    }
    if (p[0] == '\\' && p[1] == '\\') return -1;          /* no UNC paths */
    if (strstr(rel, "..")) return -1;
    while (rel[0] == '\\' || rel[0] == '/') rel++;       /* Windows ignores repeats */
    if (rel[0] == '.' && (rel[1] == '\\' || rel[1] == '/')) rel += 2;
    int n = snprintf(out, cap, "%s/%s", root, rel);
    if (n <= 0 || (size_t)n >= cap) return -1;
    /* Collapse repeated separators and use the host's slash. */
    char *q = out;
    for (const char *r = out; *r; r++) {
        if (*r == '\\' || *r == '/') {
            if (q > out && q[-1] == '/') continue;
            *q++ = '/';
        } else {
            *q++ = *r;
        }
    }
    *q = 0;
    return 0;
}
static int map_path(uint64_t wpath, char *out, size_t cap)
{
    return map_path_root(wpath, x2_win64_proc()->workdir, out, cap);
}

/* Guest path -> guest-side canonical full path (Windows form, backslashes). Same rules as GetFullPathNameW. */
static void canonical_path(uint64_t wpath, char *out, size_t cap)
{
    char p[1024];
    x2_utf16_to_utf8(wpath, -1, p, sizeof p);
    p[sizeof p - 1] = 0;
    if (p[0] && p[1] == ':') snprintf(out, cap, "%s", p);
    else snprintf(out, cap, WORK_PREFIX "\\%s", p[0] == '.' && (p[1] == '\\' || p[1] == '/') ? p + 2 : p);
    for (char *q = out; *q; q++)
        if (*q == '/') *q = '\\';
}

static void h_GetStdHandle(CPU *c)
{
    int32_t which = (int32_t)c->rcx;
    x2_hle_return(c, which == -10 ? H_STDIN : which == -11 ? H_STDOUT : which == -12 ? H_STDERR : INVALID_HANDLE);
}

/* The process starts with the ANSI file API mode; the personality layer defines both ACP and OEMCP as UTF-8. */
static void h_AreFileApisANSI(CPU *c) { x2_hle_return(c, 1); }

static void h_CreateDirectoryW(CPU *c)
{
    char path[1200];
    if (map_path(c->rcx, path, sizeof path)) {
        fail(c, ERROR_PATH_NOT_FOUND, 0);
        return;
    }
    if (make_dir(path) == 0) x2_hle_return(c, 1);
    else fail(c, errno == EEXIST ? ERROR_ALREADY_EXISTS : errno == ENOENT ? ERROR_PATH_NOT_FOUND :
              ERROR_ACCESS_DENIED, 0);
}

static void ansi_path_call(CPU *c, x2_hle_fn wide)
{
    uint64_t original = c->rcx;
    const char *path = (const char *)(uintptr_t)original;
    size_t units = x2_utf8_to_utf16(path, -1, 0, 0);
    uint16_t *w = malloc(units * sizeof *w);
    if (!w) { fail(c, 8, 0); return; }
    c->rcx = (uint64_t)(uintptr_t)w;
    x2_utf8_to_utf16(path, -1, c->rcx, units);
    wide(c);
    c->rcx = original;
    free(w);
}

static void h_DeleteFileW(CPU *c)
{
    char path[1200];
    if (map_path(c->rcx, path, sizeof path)) { fail(c, ERROR_PATH_NOT_FOUND, 0); return; }
    if (unlink_file(path) == 0) { x2_hle_return(c, 1); return; }
    uint32_t error = ERROR_ACCESS_DENIED;
    if (errno == ENOENT) {
        char *slash = strrchr(path, '/');
        if (slash) *slash = 0;
        struct stat st;
        error = stat(path, &st) == 0 && (st.st_mode & S_IFDIR) ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND;
    }
    fail(c, error, 0);
}

static void h_DeleteFileA(CPU *c) { ansi_path_call(c, h_DeleteFileW); }

/* Free space of the host volume that holds a guest directory.  Every guest
 * path lives under the work directory, so that volume answers for C:.  A NULL
 * path means the current directory; otherwise it must name an existing
 * directory, as on Windows. */
static int disk_space(CPU *c, uint64_t wpath, uint64_t *avail, uint64_t *total, uint64_t *free_bytes)
{
    char path[1200];
    if (!wpath) snprintf(path, sizeof path, "%s", x2_win64_proc()->workdir);
    else if (map_path(wpath, path, sizeof path)) { fail(c, ERROR_PATH_NOT_FOUND, 0); return -1; }
    struct stat st;
    if (stat(path, &st) != 0) { fail(c, ERROR_PATH_NOT_FOUND, 0); return -1; }
    if (!(st.st_mode & S_IFDIR)) { fail(c, 267, 0); return -1; }     /* ERROR_DIRECTORY */
#ifdef _WIN32
    ULARGE_INTEGER a, t, f;
    if (!GetDiskFreeSpaceExA(path, &a, &t, &f)) { fail(c, ERROR_ACCESS_DENIED, 0); return -1; }
    *avail = a.QuadPart; *total = t.QuadPart; *free_bytes = f.QuadPart;
#else
    struct statvfs v;
    if (statvfs(path, &v) != 0) { fail(c, ERROR_ACCESS_DENIED, 0); return -1; }
    uint64_t unit = v.f_frsize ? v.f_frsize : v.f_bsize;
    *avail = (uint64_t)v.f_bavail * unit; *total = (uint64_t)v.f_blocks * unit; *free_bytes = (uint64_t)v.f_bfree * unit;
#endif
    return 0;
}

/* GetDiskFreeSpaceExW(dir, PULARGE_INTEGER avail_to_caller, total, total_free): every output pointer may be NULL */
static void h_GetDiskFreeSpaceExW(CPU *c)
{
    uint64_t avail, total, free_bytes;
    if (disk_space(c, c->rcx, &avail, &total, &free_bytes)) return;
    if (c->rdx) wr64(c->rdx, avail);
    if (c->r8) wr64(c->r8, total);
    if (c->r9) wr64(c->r9, free_bytes);
    x2_hle_return(c, 1);
}
static void h_GetDiskFreeSpaceExA(CPU *c)
{
    if (!c->rcx) { h_GetDiskFreeSpaceExW(c); return; }
    ansi_path_call(c, h_GetDiskFreeSpaceExW);
}

/* GetDiskFreeSpaceW(root, sectors_per_cluster, bytes_per_sector, free_clusters, total_clusters):
 * reported in 4096-byte clusters; a cluster count beyond 32 bits is clamped to 0xFFFFFFFF as on Windows. */
static void h_GetDiskFreeSpaceW(CPU *c)
{
    uint64_t avail, total, free_bytes;
    if (disk_space(c, c->rcx, &avail, &total, &free_bytes)) return;
    uint64_t fc = avail / 4096, tc = total / 4096;
    if (c->rdx) wr32(c->rdx, 8);
    if (c->r8) wr32(c->r8, 512);
    if (c->r9) wr32(c->r9, fc > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)fc);
    uint64_t out_total = x2_arg(c, 4);
    if (out_total) wr32(out_total, tc > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)tc);
    x2_hle_return(c, 1);
}
static void h_GetDiskFreeSpaceA(CPU *c)
{
    if (!c->rcx) { h_GetDiskFreeSpaceW(c); return; }
    ansi_path_call(c, h_GetDiskFreeSpaceW);
}

static int map_ansi_path(uint64_t name, char *out, size_t cap)
{
    const char *s = (const char *)(uintptr_t)name;
    size_t n = x2_utf8_to_utf16(s, -1, 0, 0);
    uint16_t *w = malloc(n * sizeof *w);
    if (!w) return -1;
    x2_utf8_to_utf16(s, -1, (uint64_t)(uintptr_t)w, n);
    int result = map_path((uint64_t)(uintptr_t)w, out, cap);
    free(w);
    return result;
}

static void h_CreateHardLinkA(CPU *c)
{
    char name[1200], existing[1200];
    if (c->r8) { fail(c, 87, 0); return; }       /* reserved must be NULL */
    if (map_ansi_path(c->rcx, name, sizeof name) ||
        map_ansi_path(c->rdx, existing, sizeof existing)) {
        fail(c, ERROR_PATH_NOT_FOUND, 0);
        return;
    }
#ifdef _WIN32
    uint16_t wn[1200], we[1200];
    x2_utf8_to_utf16(name, -1, (uint64_t)(uintptr_t)wn, 1200);
    x2_utf8_to_utf16(existing, -1, (uint64_t)(uintptr_t)we, 1200);
    if (CreateHardLinkW((LPCWSTR)wn, (LPCWSTR)we, NULL)) x2_hle_return(c, 1);
    else fail(c, GetLastError(), 0);
#else
    if (link(existing, name) == 0) x2_hle_return(c, 1);
    else fail(c, errno == EEXIST ? ERROR_ALREADY_EXISTS : errno == ENOENT ? ERROR_FILE_NOT_FOUND :
              ERROR_ACCESS_DENIED, 0);
#endif
}

static void h_SetStdHandle(CPU *c) { x2_hle_return(c, 1); }

static void h_GetFileType(CPU *c)
{
    if (std_fd(c->rcx) >= 0) x2_hle_return(c, 3);          /* FILE_TYPE_PIPE */
    else if (file_of(c->rcx) || dir_of(c->rcx)) x2_hle_return(c, 1);   /* FILE_TYPE_DISK */
    else fail(c, ERROR_INVALID_HANDLE, 0);
}

static void h_GetConsoleMode(CPU *c) { fail(c, ERROR_INVALID_HANDLE, 0); }

/* WriteConsoleW(h, wbuf, n, *written, reserved): not a console, but should it be called, the output goes out as UTF-8 */
static void h_WriteConsoleW(CPU *c)
{
    int fd = std_fd(c->rcx);
    uint32_t n = (uint32_t)c->r8;
    if (fd < 1) {
        fail(c, ERROR_INVALID_HANDLE, 0);
        return;
    }
    size_t need = x2_utf16_to_utf8(c->rdx, n, NULL, 0);
    char *buf = malloc(need + 1);
    x2_utf16_to_utf8(c->rdx, n, buf, need);
    x2_win64_proc()->std_write(fd, buf, need);
    free(buf);
    if (c->r9) wr32(c->r9, n);
    x2_hle_return(c, 1);
}

static void h_ReadConsoleW(CPU *c)
{
    (void)c;
    die("ReadConsoleW");
}

/* X2_TRACE_IO=1: per second, sum the bytes and reads of every open file; timestamps share the time base of x2_perf.csv's
 * present_ns (CLOCK_UPTIME_RAW on Apple), to line disk reads up with changes on screen. Statistics only. */
static uint64_t g_io_bytes[MAX_FILES], g_io_calls[MAX_FILES];
static uint64_t g_io_opens, g_io_last_sec;

static uint64_t io_now_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (uint64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
#elif defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static int io_trace(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("X2_TRACE_IO");
        on = e && *e && *e != '0';
    }
    return on;
}

static void io_flush(uint64_t now)
{
    uint64_t sec = now / 1000000000ull, last = __atomic_load_n(&g_io_last_sec, __ATOMIC_RELAXED);
    if (sec == last || !__atomic_compare_exchange_n(&g_io_last_sec, &last, sec, 0,
                                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    uint64_t opens = __atomic_exchange_n(&g_io_opens, 0, __ATOMIC_RELAXED);
    for (int i = 0; i < MAX_FILES; i++) {
        uint64_t n = __atomic_exchange_n(&g_io_calls[i], 0, __ATOMIC_RELAXED);
        uint64_t b = __atomic_exchange_n(&g_io_bytes[i], 0, __ATOMIC_RELAXED);
        if (!n) continue;
        files_lock();
        fprintf(stderr, "x2 io: t=%llu slot=%d reads=%llu bytes=%llu %s\n",
                (unsigned long long)now, i, (unsigned long long)n, (unsigned long long)b,
                g_file_path[i] ? g_file_path[i] : "?");
        files_unlock();
    }
    if (opens) fprintf(stderr, "x2 io: t=%llu opens=%llu\n", (unsigned long long)now, (unsigned long long)opens);
}

static void io_count(uint64_t h, uint64_t bytes)
{
    uint64_t i = (h - H_FILE_BASE) / 4;
    if (h < H_FILE_BASE || i >= MAX_FILES) return;
    __atomic_add_fetch(&g_io_calls[i], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_io_bytes[i], bytes, __ATOMIC_RELAXED);
    io_flush(io_now_ns());
}

static int file_trace(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("X2_TRACE_FILES");
        on = e && *e && *e != '0';
    }
    return on;
}

/* CreateFileW(name, access, share, sa, disposition, flags, template) */
static void h_CreateFileW(CPU *c)
{
    char path[1200];
    uint32_t access = (uint32_t)c->rdx, disp = (uint32_t)x2_arg(c, 4);
    if (map_path(c->rcx, path, sizeof path)) {
        if (file_trace()) {
            static int nbad;
            if (nbad++ < 12) {
                char dbg[1024];
                size_t dn = x2_utf16_to_utf8(c->rcx, -1, dbg, sizeof dbg);
                if (dn >= sizeof dbg) dn = sizeof dbg - 1;
                dbg[dn] = 0;
                fprintf(stderr, "x2 file: bad path ptr=%#llx name='%s' (access %#x disp %u flags %#llx caller %#llx)\n",
                        (unsigned long long)c->rcx, dbg, access, disp,
                        (unsigned long long)x2_arg(c, 5), (unsigned long long)rd64(c->rsp));
            }
        }
        fail(c, ERROR_PATH_NOT_FOUND, INVALID_HANDLE);
        return;
    }
    if (file_trace()) fprintf(stderr, "x2 file: open %s access=%#x disp=%u\n", path, access, disp);
    struct stat dst;
    if (stat(path, &dst) == 0 && (dst.st_mode & S_IFDIR)) {
        /* Directory handles exist only for attribute/identity queries: no data
         * access, opened with OPEN_EXISTING.  This is what drive probing and
         * the engine's directory transactions ask for. */
        if (access != 0 || (disp != 3 && disp != 4)) {
            if (file_trace()) fprintf(stderr, "x2 file: dir access denied %s\n", path);
            fail(c, ERROR_ACCESS_DENIED, INVALID_HANDLE);
            return;
        }
        int slot = claim_slot();
        if (slot < 0) die("more than 256 open files");
        char full[1100];
        canonical_path(c->rcx, full, sizeof full);
        publish_slot(slot, NULL, access, full);
        x2_hle_return(c, H_FILE_BASE + 4u * (uint32_t)slot);
        return;
    }
    int want_write = (access & (0x40000000u | 0x10000000u | 2u | 4u)) != 0;
    int mutates = (access & (0x40000000u | 0x10000000u | 2u | 4u | 0x10u | 0x100u |
                             0x10000u | 0x40000u | 0x80000u)) != 0;
    FILE *probe = fopen(path, "rb");
    int exists = probe != NULL;
    if (probe) fclose(probe);
    if (!exists && disp == 3 && x2_win64_proc()->asset_root) {
        /* Input files are opened with rb only. Never use the asset path for a
         * write, truncation, delete, link destination, or directory creation. */
        char asset[1200];
        if (!map_path_root(c->rcx, x2_win64_proc()->asset_root, asset, sizeof asset)) {
            probe = fopen(asset, "rb");
            if (probe) {
                fclose(probe);
                if (mutates) {
                    if (file_trace()) fprintf(stderr, "x2 file: asset hit but mutating %s\n", asset);
                    fail(c, ERROR_ACCESS_DENIED, INVALID_HANDLE);
                    return;
                }
                memcpy(path, asset, strlen(asset) + 1); exists = 1;
                if (file_trace()) fprintf(stderr, "x2 file: asset hit %s\n", path);
            }
        }
    }
    const char *mode = NULL;
    switch (disp) {
    case 1: /* CREATE_NEW */
        if (exists) {
            if (file_trace()) fprintf(stderr, "x2 file: exists %s\n", path);
            fail(c, ERROR_FILE_EXISTS, INVALID_HANDLE);
            return;
        }
        mode = "w+b";
        break;
    case 2: mode = "w+b"; break;                                   /* CREATE_ALWAYS */
    case 3:                                                        /* OPEN_EXISTING */
        if (!exists) {
            if (file_trace()) fprintf(stderr, "x2 file: not found %s\n", path);
            fail(c, ERROR_FILE_NOT_FOUND, INVALID_HANDLE);
            return;
        }
        mode = want_write ? "r+b" : "rb";
        break;
    case 4: mode = exists ? (want_write ? "r+b" : "rb") : "w+b"; break;   /* OPEN_ALWAYS */
    case 5:                                                        /* TRUNCATE_EXISTING */
        if (!exists) {
            if (file_trace()) fprintf(stderr, "x2 file: not found %s\n", path);
            fail(c, ERROR_FILE_NOT_FOUND, INVALID_HANDLE);
            return;
        }
        mode = "w+b";
        break;
    default: die("dwCreationDisposition of CreateFileW");
    }
    int slot = claim_slot();
    if (slot < 0) die("more than 256 open files");
    FILE *f = fopen(path, mode);
    if (!f) {
        release_claim(slot);
        if (file_trace()) fprintf(stderr, "x2 file: fopen failed %s mode %s\n", path, mode);
        fail(c, ERROR_ACCESS_DENIED, INVALID_HANDLE);
        return;
    }
    if (io_trace()) { __atomic_add_fetch(&g_io_opens, 1, __ATOMIC_RELAXED); io_flush(io_now_ns()); }
    if (file_trace()) fprintf(stderr, "x2 file: opened %s mode %s\n", path, mode);
    /* Win32 ReadFile/WriteFile are visible to other handles when they return;
     * a second private CRT buffer would hide successful writes until fclose. */
    if (setvbuf(f, NULL, _IONBF, 0)) {
        fclose(f); release_claim(slot); fail(c, ERROR_ACCESS_DENIED, INVALID_HANDLE); return;
    }
    char full[1100];
    canonical_path(c->rcx, full, sizeof full);
    publish_slot(slot, f, access, full);
    x2_win64_set_last_error(disp == 2 && exists ? 183u : 0u);    /* ERROR_ALREADY_EXISTS */
    x2_hle_return(c, H_FILE_BASE + 4u * (uint32_t)slot);
}

static void h_CreateFileA(CPU *c) { ansi_path_call(c, h_CreateFileW); }

/* ReadFile(h, buf, n, *read, overlapped) */
static void h_ReadFile(CPU *c)
{
    if (x2_arg(c, 4)) die("OVERLAPPED in ReadFile");
    if (file_trace()) {
        uint64_t i = (c->rcx - H_FILE_BASE) / 4;
        const char *p = c->rcx >= H_FILE_BASE && i < MAX_FILES && g_file_path[i] ? g_file_path[i] : "?";
        fprintf(stderr, "x2 file: ReadFile h=%#llx buf=%#llx n=%u %s\n",
                (unsigned long long)c->rcx, (unsigned long long)c->rdx, (unsigned)c->r8, p);
    }
    if (!c->rdx && c->r8) {
        fail(c, 87, 0);                     /* ERROR_INVALID_PARAMETER */
        return;
    }
    uint64_t got = 0;
    if (std_fd(c->rcx) == 0) {
        got = 0;                                                    /* stdin is always empty */
    } else {
        FILE *f = file_of(c->rcx);
        if (!f) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
        if (!(g_file_access[(c->rcx - H_FILE_BASE) / 4] & (0x80000000u | 0x10000000u | 1u))) {
            if (c->r9) wr32(c->r9, 0);
            fail(c, ERROR_ACCESS_DENIED, 0); return;
        }
        got = fread((void *)(uintptr_t)c->rdx, 1, (uint32_t)c->r8, f);
    }
    if (io_trace()) io_count(c->rcx, got);
    if (c->r9) wr32(c->r9, (uint32_t)got);
    x2_hle_return(c, 1);
}

/* WriteFile(h, buf, n, *written, overlapped) */
static void h_WriteFile(CPU *c)
{
    if (x2_arg(c, 4)) die("OVERLAPPED in WriteFile");
    if (file_trace())
        fprintf(stderr, "x2 file: WriteFile h=%#llx buf=%#llx n=%u\n",
                (unsigned long long)c->rcx, (unsigned long long)c->rdx, (unsigned)c->r8);
    if (!c->rdx && c->r8) {
        fail(c, 87, 0);
        return;
    }
    uint32_t n = (uint32_t)c->r8;
    int fd = std_fd(c->rcx);
    if (fd >= 1) {
        x2_win64_proc()->std_write(fd, (const char *)(uintptr_t)c->rdx, n);
    } else {
        FILE *f = file_of(c->rcx);
        if (!f) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
        uint32_t access = g_file_access[(c->rcx - H_FILE_BASE) / 4];
        if (!(access & (0x40000000u | 0x10000000u | 2u | 4u))) {
            if (c->r9) wr32(c->r9, 0);
            fail(c, ERROR_ACCESS_DENIED, 0); return;
        }
        if ((access & 4u) && !(access & (0x40000000u | 0x10000000u | 2u))) fseek64(f, 0, SEEK_END);
        n = (uint32_t)fwrite((const void *)(uintptr_t)c->rdx, 1, n, f);
    }
    if (c->r9) wr32(c->r9, n);
    x2_hle_return(c, 1);
}

static void h_CloseHandle(CPU *c)
{
    uint64_t i = (c->rcx - H_FILE_BASE) / 4;
    int in_table = c->rcx >= H_FILE_BASE && (c->rcx - H_FILE_BASE) % 4 == 0 && i < MAX_FILES;
    FILE *f = NULL;
    char *path = NULL;
    int dir = 0;
    if (in_table) {
        /* Take the entry out under the lock; close it outside. */
        files_lock();
        f = g_files[i];
        dir = g_file_dir[i];
        if (f || dir) {
            g_files[i] = NULL;
            g_file_dir[i] = 0;
            path = g_file_path[i];
            g_file_path[i] = NULL;
        }
        files_unlock();
    }
    if (f) fclose(f);
    free(path);
    if (dir) {
        x2_hle_return(c, 1);
        return;
    }
    if (f || std_fd(c->rcx) >= 0) x2_hle_return(c, 1);
    else if (c->rcx >= H_MAP_BASE && c->rcx < H_MAP_BASE + 4u * MAX_MAPS && (c->rcx - H_MAP_BASE) % 4 == 0) {
        map_obj *m = &g_maps[(c->rcx - H_MAP_BASE) / 4];
        if (!m->used) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
        /* A pagefile-backed mapping's storage can be freed only once every view is unmapped; only the object is reclaimed here, the storage stays until the process ends */
        m->used = 0;
        x2_hle_return(c, 1);
    }
    else x2_hle_return(c, x2_win64_close_sync_handle(c->rcx));
}

static void h_FlushFileBuffers(CPU *c)
{
    FILE *f = file_of(c->rcx);
    if (f) fflush(f);
    x2_hle_return(c, 1);
}

/* SetFilePointerEx(h, distance, *newpos, method) */
static void h_SetFilePointerEx(CPU *c)
{
    FILE *f = file_of(c->rcx);
    if (!f) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
    int whence = (uint32_t)c->r9 == 0 ? SEEK_SET : (uint32_t)c->r9 == 1 ? SEEK_CUR : SEEK_END;
    if (fseek64(f, (int64_t)c->rdx, whence)) { fail(c, 131u, 0); return; }   /* ERROR_NEGATIVE_SEEK */
    if (c->r8) wr64(c->r8, (uint64_t)ftell64(f));
    x2_hle_return(c, 1);
}

/* SetFilePointer(h, low, *high, method): 32-bit pair; high may be NULL. */
static void h_SetFilePointer(CPU *c)
{
    FILE *f = file_of(c->rcx);
    if (!f) { fail(c, ERROR_INVALID_HANDLE, 0xffffffffu); return; }
    int64_t dist = (int64_t)(int32_t)(uint32_t)c->rdx;
    if (c->r8)
        dist = (int64_t)(((uint64_t)rd32(c->r8) << 32) | (uint32_t)c->rdx);
    int whence = (uint32_t)c->r9 == 0 ? SEEK_SET : (uint32_t)c->r9 == 1 ? SEEK_CUR : SEEK_END;
    if (fseek64(f, dist, whence)) { fail(c, 131u, 0xffffffffu); return; }
    int64_t pos = ftell64(f);
    if (c->r8) wr32(c->r8, (uint32_t)((uint64_t)pos >> 32));
    x2_win64_set_last_error(0);
    x2_hle_return(c, (uint32_t)pos);
}

/* SetEndOfFile(h): sets the file length to the current file pointer (truncating or extending with zeros); needs write access. */
static void h_SetEndOfFile(CPU *c)
{
    FILE *f = file_of(c->rcx);
    if (!f) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
    uint32_t access = g_file_access[(c->rcx - H_FILE_BASE) / 4];
    if (!(access & (0x40000000u | 0x10000000u | 2u))) { fail(c, ERROR_ACCESS_DENIED, 0); return; }
    int64_t pos = ftell64(f);
    if (pos < 0 || fflush(f)) { fail(c, ERROR_ACCESS_DENIED, 0); return; }
#ifdef _WIN32
    if (_chsize_s(_fileno(f), pos)) { fail(c, ERROR_ACCESS_DENIED, 0); return; }
#else
    if (ftruncate(fileno(f), (off_t)pos)) { fail(c, ERROR_ACCESS_DENIED, 0); return; }
#endif
    x2_hle_return(c, 1);
}

/* CopyFileW(existing, new, fail_if_exists): the source is looked up in the working directory, then the read-only input directory; the target is written to the working directory only.
 * Contents only (timestamps and attributes are not kept). */
static void h_CopyFileW(CPU *c)
{
    char src[1200], dst[1200];
    if (map_path(c->rcx, src, sizeof src) || map_path(c->rdx, dst, sizeof dst)) { fail(c, ERROR_PATH_NOT_FOUND, 0); return; }
    FILE *in = fopen(src, "rb");
    if (!in && x2_win64_proc()->asset_root &&
        !map_path_root(c->rcx, x2_win64_proc()->asset_root, src, sizeof src)) in = fopen(src, "rb");
    if (!in) { fail(c, ERROR_FILE_NOT_FOUND, 0); return; }
    struct stat st;
    if (fstat(fileno(in), &st) == 0 && (st.st_mode & S_IFDIR)) { fclose(in); fail(c, ERROR_ACCESS_DENIED, 0); return; }
    if ((uint32_t)c->r8 && stat(dst, &st) == 0) { fclose(in); fail(c, ERROR_FILE_EXISTS, 0); return; }
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        char *slash = strrchr(dst, '/');
        if (slash) *slash = 0;
        fail(c, slash && stat(dst, &st) != 0 ? ERROR_PATH_NOT_FOUND : ERROR_ACCESS_DENIED, 0);
        return;
    }
    char buf[65536];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    if (ferror(in)) ok = 0;
    fclose(in);
    if (fclose(out)) ok = 0;
    if (!ok) { unlink_file(dst); fail(c, ERROR_ACCESS_DENIED, 0); return; }
    x2_hle_return(c, 1);
}

static void h_CopyFileA(CPU *c)
{
    /* Both names are ANSI (UTF-8 here): convert the second here, the first in ansi_path_call. */
    uint64_t second = c->rdx;
    const char *path = (const char *)(uintptr_t)second;
    size_t units = x2_utf8_to_utf16(path, -1, 0, 0);
    uint16_t *w = malloc(units * sizeof *w);
    if (!w) { fail(c, 8, 0); return; }
    x2_utf8_to_utf16(path, -1, (uint64_t)(uintptr_t)w, units);
    c->rdx = (uint64_t)(uintptr_t)w;
    ansi_path_call(c, h_CopyFileW);
    c->rdx = second;
    free(w);
}

static int64_t file_size(FILE *f)
{
    int64_t cur = ftell64(f), end;
    fseek64(f, 0, SEEK_END);
    end = ftell64(f);
    fseek64(f, cur, SEEK_SET);
    return end;
}

static void h_GetFileSizeEx(CPU *c)
{
    FILE *f = file_of(c->rcx);
    if (!f) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
    wr64(c->rdx, (uint64_t)file_size(f));
    x2_hle_return(c, 1);
}

/* GetFileSize(h, *high): the low 32 bits are the return value, the high 32 bits go to high (may be NULL);
 * failure returns INVALID_FILE_SIZE and sets the error code. */
static void h_GetFileSize(CPU *c)
{
    FILE *f = file_of(c->rcx);
    if (!f) { fail(c, ERROR_INVALID_HANDLE, 0xffffffffu); return; }
    uint64_t size = (uint64_t)file_size(f);
    if (c->rdx) wr32(c->rdx, (uint32_t)(size >> 32));
    x2_win64_set_last_error(0);
    x2_hle_return(c, (uint32_t)size);
}

/* GetFinalPathNameByHandle{A,W}(h, buf, cch, flags). The low 2 bits of flags: VOLUME_NAME_DOS(0) returns
 * "\\?\C:\..."; bit 2, VOLUME_NAME_NONE(4), returns the path without a drive. GUID/NT volume names are unsupported.
 * Success returns the length without the terminating 0; a short buffer returns the length needed (with the terminating 0). */
static void final_path(CPU *c, int wide)
{
    uint64_t i = (c->rcx - H_FILE_BASE) / 4;
    FILE *f = file_of(c->rcx);
    uint32_t cap = (uint32_t)c->r8, flags = (uint32_t)c->r9;
    if ((!f && !dir_of(c->rcx)) || i >= MAX_FILES || !g_file_path[i]) {
        fail(c, ERROR_INVALID_HANDLE, 0);
        return;
    }
    if (flags & 3u) die("VOLUME_NAME_GUID/NT in GetFinalPathNameByHandle");
    char out[1200];
    const char *p = g_file_path[i];
    if (flags & 4u) snprintf(out, sizeof out, "%s", p[0] && p[1] == ':' ? p + 2 : p);
    else snprintf(out, sizeof out, "\\\\?\\%s", p);
    if (wide) {
        size_t need = x2_utf8_to_utf16(out, -1, 0, 0);          /* with the terminating 0 */
        if (cap < need) { x2_win64_set_last_error(0); x2_hle_return(c, need); return; }
        x2_utf8_to_utf16(out, -1, c->rdx, cap);
        x2_win64_set_last_error(0);
        x2_hle_return(c, need - 1);
    } else {
        size_t need = strlen(out) + 1;
        if (cap < need) { x2_win64_set_last_error(0); x2_hle_return(c, need); return; }
        memcpy((void *)(uintptr_t)c->rdx, out, need);
        x2_win64_set_last_error(0);
        x2_hle_return(c, need - 1);
    }
}

static void h_GetFinalPathNameByHandleA(CPU *c) { final_path(c, 0); }
static void h_GetFinalPathNameByHandleW(CPU *c) { final_path(c, 1); }

/* CreateFileMapping{A,W}(hFile, sa, protect, maxHigh, maxLow, name). Supported: read-only file-backed mappings
 * (PAGE_READONLY/PAGE_WRITECOPY used read-only) and anonymous pagefile-backed mappings. Named mappings are unsupported. */
static void create_mapping(CPU *c)
{
    uint64_t hfile = c->rcx;
    uint32_t protect = (uint32_t)c->r8 & 0xff;
    uint64_t max = ((uint64_t)(uint32_t)c->r9 << 32) | (uint32_t)x2_arg(c, 4);
    if (x2_arg(c, 5)) die("named file mapping");
    int slot = -1;
    for (int i = 0; i < MAX_MAPS; i++)
        if (!g_maps[i].used) { slot = i; break; }
    if (slot < 0) die("more than 64 file mapping objects");
    map_obj *m = &g_maps[slot];
    if (hfile == INVALID_HANDLE) {                                  /* pagefile-backed */
        if (!max) { fail(c, ERROR_INVALID_PARAMETER, 0); return; }
        free(m->anon);
        m->anon = calloc(1, (size_t)max);
        if (!m->anon) { fail(c, 8u, 0); return; }                   /* ERROR_NOT_ENOUGH_MEMORY */
        m->file_slot = -1;
    } else {
        FILE *f = file_of(hfile);
        if (!f) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
        if (protect != 0x02 && protect != 0x08) die("writable file-backed mapping");   /* PAGE_READONLY / PAGE_WRITECOPY */
        uint64_t size = (uint64_t)file_size(f);
        if (!max) max = size;
        if (max > size) die("read-only mapping larger than the file");
        if (!size) { fail(c, 1006u, 0); return; }                    /* ERROR_FILE_INVALID: an empty file cannot be mapped */
        m->file_slot = (int)((hfile - H_FILE_BASE) / 4);
    }
    m->used = 1;
    m->size = max;
    x2_win64_set_last_error(0);
    x2_hle_return(c, H_MAP_BASE + 4u * (uint32_t)slot);
}

static void h_CreateFileMappingA(CPU *c) { create_mapping(c); }
static void h_CreateFileMappingW(CPU *c) { create_mapping(c); }

/* MapViewOfFile(hMap, access, offHigh, offLow, bytes) */
static void h_MapViewOfFile(CPU *c)
{
    uint64_t hm = c->rcx;
    if (hm < H_MAP_BASE || hm >= H_MAP_BASE + 4u * MAX_MAPS || (hm - H_MAP_BASE) % 4) {
        fail(c, ERROR_INVALID_HANDLE, 0); return;
    }
    map_obj *m = &g_maps[(hm - H_MAP_BASE) / 4];
    uint32_t access = (uint32_t)c->rdx;
    uint64_t off = ((uint64_t)(uint32_t)c->r8 << 32) | (uint32_t)c->r9, len = x2_arg(c, 4);
    if (!m->used) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
    if (off > m->size || (len && len > m->size - off)) { fail(c, 8u, 0); return; }
    if (!len) len = m->size - off;
    int view = -1;
    for (int i = 0; i < MAX_VIEWS; i++)
        if (!g_views[i].base) { view = i; break; }
    if (view < 0) die("more than 256 mapped views");
    uint8_t *p;
    if (m->file_slot < 0) {
        p = m->anon + off;
        g_views[view].host_mapped = 0;
    } else {
        if (access & 0x2) die("write view of a file-backed mapping");               /* FILE_MAP_WRITE */
        FILE *f = g_files[m->file_slot];
        if (!f) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
#ifdef _WIN32
        HANDLE fh = (HANDLE)_get_osfhandle(_fileno(f));
        HANDLE hmap = CreateFileMappingW(fh, NULL, PAGE_READONLY, 0, 0, NULL);
        if (!hmap) { fail(c, GetLastError(), 0); return; }
        p = MapViewOfFile(hmap, FILE_MAP_READ, (DWORD)(off >> 32), (DWORD)off, (SIZE_T)len);
        DWORD err = GetLastError();
        CloseHandle(hmap);                                          /* the view holds the mapping; the handle can close at once */
        if (!p) { fail(c, err, 0); return; }
        g_views[view].host_base = p;
        g_views[view].host_len = (size_t)len;
#else
        /* mmap requires a page-aligned file offset; MapViewOfFile does not.
         * Round down and hand the guest the exact byte offset. */
        long ps = sysconf(_SC_PAGESIZE);
        if (ps <= 0) ps = 4096;
        uint64_t aligned = off & ~((uint64_t)ps - 1);
        size_t delta = (size_t)(off - aligned);
        void *q = mmap(NULL, (size_t)len + delta, PROT_READ, MAP_PRIVATE, fileno(f), (off_t)aligned);
        if (q == MAP_FAILED) { fail(c, 8u, 0); return; }
        p = (uint8_t *)q + delta;
        g_views[view].host_base = q;
        g_views[view].host_len = (size_t)len + delta;
#endif
        g_views[view].host_mapped = 1;
    }
    g_views[view].base = p;
    g_views[view].len = len;
    x2_win64_set_last_error(0);
    x2_hle_return(c, (uint64_t)(uintptr_t)p);
}

static void h_UnmapViewOfFile(CPU *c)
{
    uint8_t *p = (uint8_t *)(uintptr_t)c->rcx;
    for (int i = 0; i < MAX_VIEWS; i++) {
        if (g_views[i].base != p) continue;
        if (g_views[i].host_mapped) {
#ifdef _WIN32
            UnmapViewOfFile(g_views[i].host_base ? g_views[i].host_base : p);
#else
            munmap(g_views[i].host_base ? g_views[i].host_base : p,
                   g_views[i].host_len ? g_views[i].host_len : (size_t)g_views[i].len);
#endif
        }
        memset(&g_views[i], 0, sizeof g_views[i]);
        x2_hle_return(c, 1);
        return;
    }
    fail(c, 487u, 0);                                               /* ERROR_INVALID_ADDRESS */
}

static void h_FlushViewOfFile(CPU *c) { x2_hle_return(c, 1); }     /* read-only or anonymous views: nothing to write back */

/* BY_HANDLE_FILE_INFORMATION (52 bytes) */
static void h_GetFileInformationByHandle(CPU *c)
{
    FILE *f = file_of(c->rcx);
    int isdir = dir_of(c->rcx);
    uint8_t info[52] = { 0 };
    if (!f && !isdir) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
    uint64_t size = f ? (uint64_t)file_size(f) : 0, ft = 132000000000000000ull;
    uint32_t attr = isdir ? 0x10 : 0x20, hi = (uint32_t)(size >> 32), lo = (uint32_t)size, links = 1;
    memcpy(info, &attr, 4);
    memcpy(info + 4, &ft, 8);
    memcpy(info + 12, &ft, 8);
    memcpy(info + 20, &ft, 8);
    memcpy(info + 32, &hi, 4);
    memcpy(info + 36, &lo, 4);
    memcpy(info + 40, &links, 4);
    memcpy((void *)(uintptr_t)c->rdx, info, sizeof info);
    x2_hle_return(c, 1);
}

static void h_PeekNamedPipe(CPU *c)
{
    for (int i = 3; i <= 5; i++)
        if (x2_arg(c, i)) wr32(x2_arg(c, i), 0);
    x2_hle_return(c, 1);
}

static void put_w(CPU *c, const char *s, uint64_t buf, uint32_t cap)
{
    size_t need = x2_utf8_to_utf16(s, -1, 0, 0);
    if (cap < need) {
        x2_hle_return(c, need);
        return;
    }
    x2_utf8_to_utf16(s, -1, buf, cap);
    x2_hle_return(c, need - 1);
}

/* GetCurrentDirectoryW(size, buf) */
static void h_GetCurrentDirectoryW(CPU *c) { put_w(c, WORK_PREFIX, c->rdx, (uint32_t)c->rcx); }

/* GetCurrentDirectoryA(size, buf): capacity and return value in bytes, otherwise as the wide version */
static void h_GetCurrentDirectoryA(CPU *c)
{
    uint32_t cap = (uint32_t)c->rcx, need = (uint32_t)sizeof WORK_PREFIX;
    if (cap < need || !c->rdx) { x2_hle_return(c, need); return; }
    memcpy((void *)(uintptr_t)c->rdx, WORK_PREFIX, need);
    x2_hle_return(c, need - 1);
}

/* GetFileAttributesW(name): the working directory first, then the read-only input directory (whose files report READONLY) */
static void h_GetFileAttributesW(CPU *c)
{
    const char *roots[2] = { x2_win64_proc()->workdir, x2_win64_proc()->asset_root };
    int dir_missing = 1;
    for (int r = 0; r < 2; r++) {
        char host[1200];
        struct stat st;
        if (map_path_root(c->rcx, roots[r], host, sizeof host)) continue;
        if (stat(host, &st) == 0) {
            uint32_t attr = (st.st_mode & S_IFDIR) ? 0x10u : 0x20u;
            if (r == 1 && !(st.st_mode & S_IFDIR)) attr |= 0x1u;
            x2_hle_return(c, attr);
            return;
        }
        char *slash = strrchr(host, '/');
        if (slash) {
            *slash = 0;
            if (stat(host, &st) == 0) dir_missing = 0;
        }
    }
    fail(c, dir_missing ? ERROR_PATH_NOT_FOUND : ERROR_FILE_NOT_FOUND, 0xFFFFFFFFu);
}

static void h_GetFileAttributesA(CPU *c) { ansi_path_call(c, h_GetFileAttributesW); }

/* GetFileAttributesExW(path, GetFileExInfoStandard, WIN32_FILE_ATTRIBUTE_DATA *):
 * dwFileAttributes@0, ftCreationTime@4, ftLastAccessTime@12, ftLastWriteTime@20, nFileSizeHigh@28, nFileSizeLow@32.
 * Looks in the working directory, then the read-only input directory, as GetFileAttributesW does; all three times are the modification time. */
static void h_GetFileAttributesExW(CPU *c)
{
    if ((uint32_t)c->rdx != 0 || !c->r8) { fail(c, ERROR_INVALID_PARAMETER, 0); return; }
    const char *roots[2] = { x2_win64_proc()->workdir, x2_win64_proc()->asset_root };
    int dir_missing = 1;
    for (int r = 0; r < 2; r++) {
        char host[1200];
        struct stat st;
        if (map_path_root(c->rcx, roots[r], host, sizeof host)) continue;
        if (stat(host, &st) == 0) {
            int dir = (st.st_mode & S_IFDIR) != 0;
            uint32_t attr = dir ? 0x10u : 0x20u;
            if (r == 1 && !dir) attr |= 0x1u;
            uint64_t ft = (uint64_t)((int64_t)st.st_mtime + 11644473600ll) * 10000000ull;
            uint64_t size = dir ? 0 : (uint64_t)st.st_size;
            uint64_t d = c->r8;
            wr32(d, attr);
            wr32(d + 4, (uint32_t)ft); wr32(d + 8, (uint32_t)(ft >> 32));
            wr32(d + 12, (uint32_t)ft); wr32(d + 16, (uint32_t)(ft >> 32));
            wr32(d + 20, (uint32_t)ft); wr32(d + 24, (uint32_t)(ft >> 32));
            wr32(d + 28, (uint32_t)(size >> 32)); wr32(d + 32, (uint32_t)size);
            x2_hle_return(c, 1);
            return;
        }
        char *slash = strrchr(host, '/');
        if (slash) { *slash = 0; if (stat(host, &st) == 0) dir_missing = 0; }
    }
    fail(c, dir_missing ? ERROR_PATH_NOT_FOUND : ERROR_FILE_NOT_FOUND, 0);
}
static void h_GetFileAttributesExA(CPU *c) { ansi_path_call(c, h_GetFileAttributesExW); }

/* MoveFileExW(existing, new, flags): moves within the working directory only. MOVEFILE_REPLACE_EXISTING(1) overwrites an existing file
 * (rename itself replaces atomically), otherwise an existing target reports ERROR_ALREADY_EXISTS; WRITE_THROUGH(8) is met once rename returns;
 * COPY_ALLOWED(2) only matters across volumes, and everything here is one volume; DELAY_UNTIL_REBOOT(4) is unsupported. */
static void h_MoveFileExW(CPU *c)
{
    uint32_t flags = (uint32_t)c->r8;
    if (flags & 4u) { fail(c, ERROR_INVALID_PARAMETER, 0); return; }
    char src[1200], dst[1200];
    if (map_path(c->rcx, src, sizeof src) || !c->rdx || map_path(c->rdx, dst, sizeof dst)) { fail(c, ERROR_PATH_NOT_FOUND, 0); return; }
    struct stat st;
    if (stat(src, &st) != 0) { fail(c, ERROR_FILE_NOT_FOUND, 0); return; }
    int src_dir = (st.st_mode & S_IFDIR) != 0;
    if (stat(dst, &st) == 0) {
        if (!(flags & 1u) || src_dir || (st.st_mode & S_IFDIR)) { fail(c, 183u, 0); return; }   /* ERROR_ALREADY_EXISTS */
#ifdef _WIN32
        if (unlink_file(dst)) { fail(c, ERROR_ACCESS_DENIED, 0); return; }
#endif
    }
    if (rename(src, dst)) {
        char *slash = strrchr(dst, '/');
        if (slash) *slash = 0;
        fail(c, slash && stat(dst, &st) != 0 ? ERROR_PATH_NOT_FOUND : ERROR_ACCESS_DENIED, 0);
        return;
    }
    x2_hle_return(c, 1);
}
static void h_MoveFileW(CPU *c) { c->r8 = 2; h_MoveFileExW(c); }   /* MoveFile = MoveFileEx(COPY_ALLOWED) */

/* RemoveDirectoryW(path): removes empty directories inside the working directory only */
static void h_RemoveDirectoryW(CPU *c)
{
    char path[1200];
    if (map_path(c->rcx, path, sizeof path)) { fail(c, ERROR_PATH_NOT_FOUND, 0); return; }
#ifdef _WIN32
    int rc = _rmdir(path);
#else
    int rc = rmdir(path);
#endif
    if (rc == 0) { x2_hle_return(c, 1); return; }
    fail(c, errno == ENOENT ? ERROR_PATH_NOT_FOUND : errno == ENOTEMPTY || errno == EEXIST ? 145u : ERROR_ACCESS_DENIED, 0);
}

/* SetFileAttributesW(path, attrs): the host keeps no Windows attribute bits; succeeds if the file exists (read-only and other bits have no effect). */
static void h_SetFileAttributesW(CPU *c)
{
    char path[1200];
    struct stat st;
    if (map_path(c->rcx, path, sizeof path)) { fail(c, ERROR_PATH_NOT_FOUND, 0); return; }
    if (stat(path, &st) != 0) { fail(c, ERROR_FILE_NOT_FOUND, 0); return; }
    x2_hle_return(c, 1);
}

/* GetTempFileNameW(dir, prefix, unique, out[MAX_PATH]): with unique 0, builds <first three characters of prefix><hex>.TMP and creates an empty file;
 * with unique non-zero only the name is built, nothing is created; returns the number used. */
static void h_GetTempFileNameW(CPU *c)
{
    char dir[1024], prefix[16] = "", name[1200];
    if (!c->rcx || !c->r9) { fail(c, ERROR_INVALID_PARAMETER, 0); return; }
    size_t n = x2_utf16_to_utf8(c->rcx, -1, dir, sizeof dir);
    if (n >= sizeof dir) { fail(c, ERROR_INVALID_PARAMETER, 0); return; }
    if (c->rdx) { x2_utf16_to_utf8(c->rdx, -1, prefix, sizeof prefix); prefix[3] = 0; }
    size_t len = strlen(dir);
    const char *sep = len && (dir[len - 1] == '\\' || dir[len - 1] == '/') ? "" : "\\";
    uint32_t unique = (uint32_t)c->r8 & 0xFFFFu;
    static uint32_t next = 1;
    for (uint32_t tries = 0; tries < 0x10000u; tries++) {
        uint32_t u = unique ? unique : (next++ & 0xFFFFu);
        if (!u) continue;
        snprintf(name, sizeof name, "%s%s%s%X.TMP", dir, sep, prefix, u);
        if (!unique) {
            size_t units = x2_utf8_to_utf16(name, -1, 0, 0);
            uint16_t *w = malloc(units * sizeof *w);
            if (!w) { fail(c, 8, 0); return; }
            x2_utf8_to_utf16(name, -1, (uint64_t)(uintptr_t)w, units);
            char host[1200];
            int bad = map_path((uint64_t)(uintptr_t)w, host, sizeof host);
            free(w);
            if (bad) { fail(c, ERROR_PATH_NOT_FOUND, 0); return; }
            struct stat st;
            if (stat(host, &st) == 0) continue;
            FILE *f = fopen(host, "wb");
            if (!f) { fail(c, ERROR_PATH_NOT_FOUND, 0); return; }
            fclose(f);
        }
        if (x2_utf8_to_utf16(name, -1, 0, 0) > 260) { fail(c, 206u, 0); return; }   /* ERROR_FILENAME_EXCED_RANGE */
        x2_utf8_to_utf16(name, -1, c->r9, 260);
        x2_hle_return(c, u);
        return;
    }
    fail(c, 80u, 0);                                                         /* ERROR_FILE_EXISTS */
}
static void h_CreateDirectoryA(CPU *c) { ansi_path_call(c, h_CreateDirectoryW); }

/* GetTempPathW(size, buf) */
static void h_GetTempPathW(CPU *c) { put_w(c, WORK_PREFIX "\\", c->rdx, (uint32_t)c->rcx); }

/* GetSystemDirectoryW(buf, size): the engine builds the ntdll path from it. */
static void h_GetSystemDirectoryW(CPU *c)
{
    put_w(c, "C:\\Windows\\System32", c->rcx, (uint32_t)c->rdx);
}

/* GetSystemDirectoryA / GetWindowsDirectoryA(buf, size): length without the
 * terminator on success, required size including it when the buffer is short. */
static void put_dir_a(CPU *c, const char *text)
{
    size_t n = strlen(text);
    if (!c->rcx || (uint32_t)c->rdx <= n) { x2_hle_return(c, n + 1); return; }
    memcpy((void *)(uintptr_t)c->rcx, text, n + 1);
    x2_hle_return(c, n);
}
static void h_GetSystemDirectoryA(CPU *c) { put_dir_a(c, "C:\\Windows\\System32"); }
static void h_GetWindowsDirectoryA(CPU *c) { put_dir_a(c, "C:\\Windows"); }

/* Relative paths go under the working directory prefix, drive paths stay as they are; everything becomes backslashes. Returns the offset of the last component in full,
 * or -1 when the path ends with a backslash (lpFilePart is then NULL). */
static long full_path_utf8(const char *p, char *full, size_t cap)
{
    if (p[0] && p[1] == ':') snprintf(full, cap, "%s", p);
    else snprintf(full, cap, WORK_PREFIX "\\%s", p[0] == '.' && (p[1] == '\\' || p[1] == '/') ? p + 2 : p);
    for (char *q = full; *q; q++)
        if (*q == '/') *q = '\\';
    char *last = strrchr(full, '\\');
    return last && last[1] ? (long)(last + 1 - full) : -1;
}

/* GetFullPathNameW(name, size, buf, *filepart) */
static void h_GetFullPathNameW(CPU *c)
{
    char p[1024], full[1100];
    x2_utf16_to_utf8(c->rcx, -1, p, sizeof p);
    p[sizeof p - 1] = 0;
    long part = full_path_utf8(p, full, sizeof full);
    size_t need = x2_utf8_to_utf16(full, -1, 0, 0);
    if (c->r9) {
        uint64_t at = 0;
        if (part >= 0 && (uint32_t)c->rdx >= need) {
            char head[1100];
            memcpy(head, full, (size_t)part);
            head[part] = 0;
            at = c->r8 + 2 * (x2_utf8_to_utf16(head, -1, 0, 0) - 1);
        }
        wr64(c->r9, at);
    }
    put_w(c, full, c->r8, (uint32_t)c->rdx);
}

/* GetFullPathNameA(name, size, buf, *filepart): the ACP is UTF-8 */
static void h_GetFullPathNameA(CPU *c)
{
    char full[1100];
    const char *p = (const char *)(uintptr_t)c->rcx;
    long part = full_path_utf8(p, full, sizeof full);
    size_t need = strlen(full) + 1;
    uint32_t cap = (uint32_t)c->rdx;
    if (cap < need) {
        if (c->r9) wr64(c->r9, 0);
        x2_hle_return(c, need);
        return;
    }
    memcpy((void *)(uintptr_t)c->r8, full, need);
    if (c->r9) wr64(c->r9, part >= 0 ? c->r8 + (uint64_t)part : 0);
    x2_hle_return(c, need - 1);
}

static void h_GetDriveTypeW(CPU *c) { x2_hle_return(c, 3); }                 /* DRIVE_FIXED */

/* ---- Directory search: the working directory and the read-only input directory merged (the working directory wins on equal names), matched by Windows wildcard rules ---- */
#define H_FIND_BASE 0x4000u
#define MAX_FINDS 64

typedef struct {
    char *name;
    int dir;
    uint64_t size, mtime;            /* mtime: 100 ns units since 1601 */
} find_entry;

typedef struct {
    int used;
    find_entry *items;
    uint32_t count, next;
} find_state;

static find_state g_finds[MAX_FINDS];

static int lower_ascii(int ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }

/* '*' any string, '?' any one character; case-insensitive. "*.*" is the same as "*" (Windows matches names without an extension too) */
static int wild_match(const char *m, const char *n)
{
    if (!strcmp(m, "*.*")) m = "*";
    for (; *m; m++, n++) {
        if (*m == '*') {
            while (m[1] == '*') m++;
            if (!m[1]) return 1;
            for (; *n; n++)
                if (wild_match(m + 1, n)) return 1;
            return 0;
        }
        if (!*n || (*m != '?' && lower_ascii((unsigned char)*m) != lower_ascii((unsigned char)*n))) return 0;
    }
    return !*n;
}

static void add_entry(find_state *f, const char *name, int dir, uint64_t size, int64_t unix_time)
{
    for (uint32_t i = 0; i < f->count; i++) {
        const char *a = f->items[i].name, *b = name;
        while (*a && lower_ascii((unsigned char)*a) == lower_ascii((unsigned char)*b)) a++, b++;
        if (!*a && !*b) return;                      /* present in both roots: keep the one added first (the working directory) */
    }
    find_entry *items = realloc(f->items, (f->count + 1) * sizeof *items);
    if (!items) return;
    f->items = items;
    size_t n = strlen(name) + 1;
    find_entry *e = &items[f->count];
    e->name = malloc(n);
    if (!e->name) return;
    memcpy(e->name, name, n);
    e->dir = dir;
    e->size = size;
    e->mtime = (uint64_t)(unix_time + 11644473600ll) * 10000000ull;
    f->count++;
}

/* List the entries of host directory dir that match mask. -1 if the directory does not exist */
static int list_dir(find_state *f, const char *dir, const char *mask)
{
#ifdef _WIN32
    wchar_t wpattern[1200];
    char pattern[1200];
    snprintf(pattern, sizeof pattern, "%s/*", dir);
    if (!MultiByteToWideChar(CP_UTF8, 0, pattern, -1, wpattern, 1200)) return -1;
    struct _wfinddata64_t d;
    intptr_t h = _wfindfirst64(wpattern, &d);
    if (h == -1) return errno == ENOENT ? 0 : -1;
    do {
        char name[800];
        if (!WideCharToMultiByte(CP_UTF8, 0, d.name, -1, name, sizeof name, NULL, NULL)) continue;
        if (wild_match(mask, name)) add_entry(f, name, (d.attrib & _A_SUBDIR) != 0, (uint64_t)d.size, d.time_write);
    } while (_wfindnext64(h, &d) == 0);
    _findclose(h);
    return 0;
#else
    DIR *dp = opendir(dir);
    if (!dp) return -1;
    struct dirent *de;
    while ((de = readdir(dp))) {
        if (!wild_match(mask, de->d_name)) continue;
        char full[1600];
        struct stat st;
        snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
        if (stat(full, &st)) continue;
        add_entry(f, de->d_name, S_ISDIR(st.st_mode), (uint64_t)st.st_size, (int64_t)st.st_mtime);
    }
    closedir(dp);
    return 0;
#endif
}

static void free_find(find_state *f)
{
    for (uint32_t i = 0; i < f->count; i++) free(f->items[i].name);
    free(f->items);
    memset(f, 0, sizeof *f);
}

/* WIN32_FIND_DATA: attributes@0 created@4 accessed@12 written@20 size high@28 low@32 reserved@36, @40 cFileName@44;
 * 592 bytes for the wide version, 320 for ANSI */
static void write_find_data(uint64_t d, const find_entry *e, int wide)
{
    memset((void *)(uintptr_t)d, 0, wide ? 592 : 320);
    wr32(d, e->dir ? 0x10u : 0x20u);
    wr64(d + 4, e->mtime);
    wr64(d + 12, e->mtime);
    wr64(d + 20, e->mtime);
    wr32(d + 28, (uint32_t)(e->size >> 32));
    wr32(d + 32, (uint32_t)e->size);
    if (wide) {
        x2_utf8_to_utf16(e->name, -1, d + 44, 259);
        wr16(d + 44 + 2 * 259, 0);
    } else snprintf((char *)(uintptr_t)(d + 44), 260, "%s", e->name);
}

/* pattern (guest UTF-16) -> a new search handle; data receives the first entry */
static void find_first(CPU *c, uint64_t wpattern, uint64_t data, int wide)
{
    char pattern[1024];
    x2_utf16_to_utf8(wpattern, -1, pattern, sizeof pattern);
    pattern[sizeof pattern - 1] = 0;
    char *sep = NULL;
    for (char *q = pattern; *q; q++)
        if (*q == '\\' || *q == '/') sep = q;
    const char *mask = sep ? sep + 1 : pattern;
    if (!*mask) { fail(c, ERROR_FILE_NOT_FOUND, INVALID_HANDLE); return; }
    char dir[1024];
    snprintf(dir, sizeof dir, "%.*s", sep ? (int)(sep - pattern) : 1, sep ? pattern : ".");
    int slot = -1;
    for (int i = 0; i < MAX_FINDS; i++)
        if (!g_finds[i].used) { slot = i; break; }
    if (slot < 0) { fail(c, 4u, INVALID_HANDLE); return; }        /* ERROR_TOO_MANY_OPEN_FILES */
    find_state *f = &g_finds[slot];
    f->used = 1;
    size_t units = x2_utf8_to_utf16(dir, -1, 0, 0);
    uint16_t *wdir = malloc(units * 2);
    if (!wdir) { f->used = 0; fail(c, 8u, INVALID_HANDLE); return; }
    x2_utf8_to_utf16(dir, -1, (uint64_t)(uintptr_t)wdir, units);
    int found_dir = 0;
    const char *roots[2] = { x2_win64_proc()->workdir, x2_win64_proc()->asset_root };
    for (int r = 0; r < 2; r++) {
        char host[1200];
        if (map_path_root((uint64_t)(uintptr_t)wdir, roots[r], host, sizeof host)) continue;
        if (list_dir(f, host, mask) == 0) found_dir = 1;
    }
    free(wdir);
    if (!f->count) {
        free_find(f);
        fail(c, found_dir ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND, INVALID_HANDLE);
        return;
    }
    write_find_data(data, &f->items[0], wide);
    f->next = 1;
    x2_hle_return(c, H_FIND_BASE + 4ull * (uint64_t)slot);
}

static find_state *find_of(uint64_t h)
{
    if (h < H_FIND_BASE || (h - H_FIND_BASE) % 4 || (h - H_FIND_BASE) / 4 >= MAX_FINDS) return NULL;
    find_state *f = &g_finds[(h - H_FIND_BASE) / 4];
    return f->used ? f : NULL;
}

static void find_next(CPU *c, int wide)
{
    find_state *f = find_of(c->rcx);
    if (!f) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
    if (f->next >= f->count) { fail(c, 18u, 0); return; }        /* ERROR_NO_MORE_FILES */
    write_find_data(c->rdx, &f->items[f->next++], wide);
    x2_hle_return(c, 1);
}

/* FindFirstFileExW(name, level, data, search_op, filter, flags): both information levels have the same layout */
static void h_FindFirstFileExW(CPU *c)
{
    if ((uint32_t)c->rdx > 1 || (uint32_t)c->r9 > 1 || x2_arg(c, 4)) { fail(c, ERROR_INVALID_PARAMETER, INVALID_HANDLE); return; }
    find_first(c, c->rcx, c->r8, 1);
}
static void h_FindFirstFileW(CPU *c) { find_first(c, c->rcx, c->rdx, 1); }

static void h_FindFirstFileA(CPU *c)
{
    const char *name = (const char *)(uintptr_t)c->rcx;
    size_t units = x2_utf8_to_utf16(name, -1, 0, 0);
    uint16_t *w = malloc(units * 2);
    if (!w) { fail(c, 8u, INVALID_HANDLE); return; }
    x2_utf8_to_utf16(name, -1, (uint64_t)(uintptr_t)w, units);
    find_first(c, (uint64_t)(uintptr_t)w, c->rdx, 0);
    free(w);
}

static void h_FindNextFileW(CPU *c) { find_next(c, 1); }
static void h_FindNextFileA(CPU *c) { find_next(c, 0); }

static void free_finds(void)
{
    for (int i = 0; i < MAX_FINDS; i++)
        if (g_finds[i].used) free_find(&g_finds[i]);
}

static void h_FindClose(CPU *c)
{
    find_state *f = find_of(c->rcx);
    if (!f) { fail(c, ERROR_INVALID_HANDLE, 0); return; }
    free_find(f);
    x2_hle_return(c, 1);
}

const x2_hle_entry x2_win64_hle_files[] = {
    { "kernel32.dll", "AreFileApisANSI", h_AreFileApisANSI },
    { "kernel32.dll", "CreateDirectoryW", h_CreateDirectoryW },
    { "kernel32.dll", "GetDiskFreeSpaceExW", h_GetDiskFreeSpaceExW },
    { "kernel32.dll", "GetDiskFreeSpaceExA", h_GetDiskFreeSpaceExA },
    { "kernel32.dll", "GetDiskFreeSpaceW", h_GetDiskFreeSpaceW },
    { "kernel32.dll", "GetDiskFreeSpaceA", h_GetDiskFreeSpaceA },
    { "kernel32.dll", "DeleteFileA", h_DeleteFileA },
    { "kernel32.dll", "DeleteFileW", h_DeleteFileW },
    { "kernel32.dll", "CreateHardLinkA", h_CreateHardLinkA },
    { "kernel32.dll", "GetStdHandle", h_GetStdHandle },
    { "kernel32.dll", "SetStdHandle", h_SetStdHandle },
    { "kernel32.dll", "GetFileType", h_GetFileType },
    { "kernel32.dll", "GetConsoleMode", h_GetConsoleMode },
    { "kernel32.dll", "WriteConsoleW", h_WriteConsoleW },
    { "kernel32.dll", "ReadConsoleW", h_ReadConsoleW },
    { "kernel32.dll", "CreateFileW", h_CreateFileW },
    { "kernel32.dll", "CreateFileA", h_CreateFileA },
    { "kernel32.dll", "ReadFile", h_ReadFile },
    { "kernel32.dll", "WriteFile", h_WriteFile },
    { "kernel32.dll", "CloseHandle", h_CloseHandle },
    { "kernel32.dll", "FlushFileBuffers", h_FlushFileBuffers },
    { "kernel32.dll", "SetFilePointerEx", h_SetFilePointerEx },
    { "kernel32.dll", "SetEndOfFile", h_SetEndOfFile },
    { "kernel32.dll", "GetFileAttributesExW", h_GetFileAttributesExW },
    { "kernel32.dll", "GetFileAttributesExA", h_GetFileAttributesExA },
    { "kernel32.dll", "MoveFileExW", h_MoveFileExW },
    { "kernel32.dll", "MoveFileW", h_MoveFileW },
    { "kernel32.dll", "RemoveDirectoryW", h_RemoveDirectoryW },
    { "kernel32.dll", "SetFileAttributesW", h_SetFileAttributesW },
    { "kernel32.dll", "GetTempFileNameW", h_GetTempFileNameW },
    { "kernel32.dll", "CopyFileW", h_CopyFileW },
    { "kernel32.dll", "CopyFileA", h_CopyFileA },
    { "kernel32.dll", "SetFilePointer", h_SetFilePointer },
    { "kernel32.dll", "GetFileSizeEx", h_GetFileSizeEx },
    { "kernel32.dll", "GetFileSize", h_GetFileSize },
    { "kernel32.dll", "CreateFileMappingA", h_CreateFileMappingA },
    { "kernel32.dll", "CreateFileMappingW", h_CreateFileMappingW },
    { "kernel32.dll", "MapViewOfFile", h_MapViewOfFile },
    { "kernel32.dll", "UnmapViewOfFile", h_UnmapViewOfFile },
    { "kernel32.dll", "FlushViewOfFile", h_FlushViewOfFile },
    { "kernel32.dll", "GetFinalPathNameByHandleA", h_GetFinalPathNameByHandleA },
    { "kernel32.dll", "GetFinalPathNameByHandleW", h_GetFinalPathNameByHandleW },
    { "kernel32.dll", "GetFileInformationByHandle", h_GetFileInformationByHandle },
    { "kernel32.dll", "PeekNamedPipe", h_PeekNamedPipe },
    { "kernel32.dll", "GetCurrentDirectoryW", h_GetCurrentDirectoryW },
    { "kernel32.dll", "GetCurrentDirectoryA", h_GetCurrentDirectoryA },
    { "kernel32.dll", "GetFileAttributesW", h_GetFileAttributesW },
    { "kernel32.dll", "GetFileAttributesA", h_GetFileAttributesA },
    { "kernel32.dll", "CreateDirectoryA", h_CreateDirectoryA },
    { "kernel32.dll", "GetTempPathW", h_GetTempPathW },
    { "kernel32.dll", "GetSystemDirectoryW", h_GetSystemDirectoryW },
    { "kernel32.dll", "GetSystemDirectoryA", h_GetSystemDirectoryA },
    { "kernel32.dll", "GetWindowsDirectoryA", h_GetWindowsDirectoryA },
    { "kernel32.dll", "GetFullPathNameW", h_GetFullPathNameW },
    { "kernel32.dll", "GetFullPathNameA", h_GetFullPathNameA },
    { "kernel32.dll", "GetDriveTypeW", h_GetDriveTypeW },
    { "kernel32.dll", "FindFirstFileExW", h_FindFirstFileExW },
    { "kernel32.dll", "FindNextFileW", h_FindNextFileW },
    { "kernel32.dll", "FindFirstFileW", h_FindFirstFileW },
    { "kernel32.dll", "FindFirstFileA", h_FindFirstFileA },
    { "kernel32.dll", "FindNextFileA", h_FindNextFileA },
    { "kernel32.dll", "FindClose", h_FindClose },
    { 0, 0, 0 },
};
