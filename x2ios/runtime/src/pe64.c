#include "x2/pe64.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#ifdef __APPLE__
#include <dlfcn.h>
#include <mach/mach.h>
#endif

static char g_err[512];

const char *x2_pe64_error(void) { return g_err; }

static int fail(const char *msg)
{
    snprintf(g_err, sizeof g_err, "%s", msg);
    return -1;
}

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)u16(p) | (uint32_t)u16(p + 2) << 16; }
static uint64_t u64(const uint8_t *p) { return (uint64_t)u32(p) | (uint64_t)u32(p + 4) << 32; }

/* Reservations: guest image ranges taken early in the process from the PE headers (PROT_NONE). */
static struct { uint64_t lo, hi; } g_reserved[16];
static int g_nreserved;

static int reserved(uint64_t a, size_t size)
{
    for (int i = 0; i < g_nreserved; i++)
        if (a >= g_reserved[i].lo && a + size <= g_reserved[i].hi) return 1;
    return 0;
}

static uint8_t *alloc_at(uint64_t want, size_t size)
{
#ifdef _WIN32
    uint8_t *p = VirtualAlloc((void *)(uintptr_t)want, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) p = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return p;
#else
    int fixed = reserved(want, size) ? MAP_FIXED : 0;
    void *p = mmap((void *)(uintptr_t)want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | fixed, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}

static void release(uint8_t *p, size_t size)
{
#ifdef _WIN32
    (void)size;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    if (reserved((uint64_t)(uintptr_t)p, size))   /* return it to the reservation; the addresses stay taken */
        mmap(p, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    else
        munmap(p, size);
#endif
}

int x2_pe64_reserve(const uint8_t *f, size_t len)
{
    if (len < 0x40 || u16(f) != 0x5a4d) return fail("not an MZ file");
    uint32_t pe = u32(f + 0x3c);
    if (pe + 24 + 64 > len || u32(f + pe) != 0x4550) return fail("missing PE signature");
    const uint8_t *opt = f + pe + 24;
    uint64_t base = u64(opt + 24);
    size_t size = u32(opt + 56);
    if (reserved(base, size)) return 0;
#ifdef _WIN32
    (void)size;
    return 0;   /* not needed on a Windows host: preferred ranges are not taken early in the process */
#else
    if (g_nreserved == (int)(sizeof g_reserved / sizeof g_reserved[0])) return fail("reservation table full");
    void *p = mmap((void *)(uintptr_t)base, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return fail("reservation failed");
    if ((uint64_t)(uintptr_t)p != base) { munmap(p, size); return fail("preferred range already taken; cannot reserve"); }
    g_reserved[g_nreserved].lo = base;
    g_reserved[g_nreserved].hi = base + size;
    g_nreserved++;
    return 0;
#endif
}

/* Only DIR64, the one kind x64 produces, is handled; ABSOLUTE is alignment padding */
static int relocate(x2_image *im, uint32_t rva, uint32_t size)
{
    uint8_t *p = im->base + rva, *end = p + size;
    while (p + 8 <= end) {
        uint32_t page = u32(p), block = u32(p + 4);
        if (block < 8) return fail("invalid relocation block length");
        for (uint32_t i = 8; i + 2 <= block; i += 2) {
            uint16_t e = u16(p + i);
            uint32_t off = page + (e & 0xfff);
            if (e >> 12 == 0) continue;
            if (e >> 12 != 10) return fail("unsupported relocation type");
            if (off + 8 > im->size) return fail("relocation out of range");
            uint64_t v = u64(im->base + off) + (uint64_t)im->delta;
            memcpy(im->base + off, &v, 8);
        }
        p += block;
    }
    return 0;
}

void x2_pe64_unmap(x2_image *im)
{
    if (im->base) release(im->base, im->size);
    im->base = NULL;
}

int x2_pe64_map(const uint8_t *f, size_t len, int require_pref, x2_image *im)
{
    if (len < 0x40 || u16(f) != 0x5a4d) return fail("not an MZ file");
    uint32_t pe = u32(f + 0x3c);
    if (pe + 24 > len || u32(f + pe) != 0x4550) return fail("missing PE signature");
    const uint8_t *fh = f + pe + 4, *opt = fh + 20;
    uint16_t nsec = u16(fh + 2), optsz = u16(fh + 16);
    if (u16(fh) != 0x8664 || u16(opt) != 0x20b) return fail("not an x86-64 PE32+");
    uint32_t hdrs = u32(opt + 60);
    im->pref_base = u64(opt + 24);
    im->size = u32(opt + 56);
    im->entry_rva = u32(opt + 16);
    if (hdrs > len || hdrs > im->size) return fail("invalid header length");

    im->base = alloc_at(im->pref_base, im->size);
    if (!im->base) return fail("cannot allocate image memory");
    im->delta = (int64_t)((uint64_t)(uintptr_t)im->base - im->pref_base);
    if (require_pref && im->delta != 0) {
        release(im->base, im->size);
#ifdef __APPLE__
        /* Report the region occupying the preferred range, to find which host image or allocation took it */
        vm_address_t a = (vm_address_t)im->pref_base;   /* the iOS SDK has no mach_vm.h */
        vm_size_t sz = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        if (vm_region_64(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &n, &obj) == KERN_SUCCESS) {
            Dl_info dl;
            const char *who = dladdr((void *)(uintptr_t)a, &dl) && dl.dli_fname ? dl.dli_fname : "anonymous";
            snprintf(g_err, sizeof g_err, "cannot map at preferred base %#llx: region [%#llx, %#llx) prot %d (%s)",
                     (unsigned long long)im->pref_base, (unsigned long long)a, (unsigned long long)(a + sz),
                     info.protection, who);
            return -1;
        }
#endif
        return fail("cannot map at the preferred base");
    }
    memcpy(im->base, f, hdrs);

    const uint8_t *sec = opt + optsz;
    for (uint16_t i = 0; i < nsec; i++, sec += 40) {
        uint32_t vsz = u32(sec + 8), va = u32(sec + 12), rsz = u32(sec + 16), raw = u32(sec + 20);
        uint32_t n = rsz < vsz || vsz == 0 ? rsz : vsz;
        if ((uint64_t)va + (vsz > rsz ? vsz : rsz) > im->size || (uint64_t)raw + n > len)
            return fail("section out of range");
        memcpy(im->base + va, f + raw, n);
    }
    if (im->delta != 0) {
        uint32_t rrva = u32(opt + 112 + 5 * 8), rsz = u32(opt + 112 + 5 * 8 + 4);
        if (rsz && relocate(im, rrva, rsz)) return -1;
    }
    return 0;
}
