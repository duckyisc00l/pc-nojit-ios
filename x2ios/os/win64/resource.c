/* PE resource directory lookup (the image is mapped by section, and the headers are in the image). */
#include "win64.h"

#include <string.h>

/* Compare a name or number with a directory entry: id < 0x10000 is an integer id, otherwise a guest UTF-16 string (case-insensitive) */
static int entry_matches(uint64_t rsrc, uint32_t name_field, uint64_t id)
{
    if (id < 0x10000) return !(name_field & 0x80000000u) && name_field == id;
    if (!(name_field & 0x80000000u)) return 0;
    uint64_t s = rsrc + (name_field & 0x7fffffffu);
    uint16_t len = rd16(s);
    for (uint16_t i = 0; i < len; i++) {
        uint16_t a = rd16(s + 2 + 2ull * i), b = rd16(id + 2ull * i);
        if (a >= 'a' && a <= 'z') a -= 32;
        if (b >= 'a' && b <= 'z') b -= 32;
        if (a != b || !b) return 0;
    }
    return rd16(id + 2ull * len) == 0;
}

/* Find id in directory dir; id = ~0 takes the first entry (the language level) */
static int find_entry(uint64_t rsrc, uint64_t dir, uint64_t id, uint32_t *target)
{
    uint32_t n = (uint32_t)rd16(dir + 12) + rd16(dir + 14);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t e = dir + 16 + 8ull * i;
        if (id == ~0ull || entry_matches(rsrc, rd32(e), id)) { *target = rd32(e + 4); return 1; }
    }
    return 0;
}

static uint64_t resource_root(uint64_t module)
{
    if (!module) module = x2_win64_proc()->image_base;
    if (!module || rd16(module) != 0x5A4D) return 0;
    uint64_t nt = module + rd32(module + 0x3c);
    if (rd32(nt) != 0x4550 || rd16(nt + 24) != 0x20b) return 0;
    uint32_t rva = rd32(nt + 24 + 112 + 2 * 8), len = rd32(nt + 24 + 112 + 2 * 8 + 4);
    return rva && len ? module + rva : 0;
}

uint32_t x2_win64_resource_count(uint64_t module, uint64_t type)
{
    uint64_t rsrc = resource_root(module);
    uint32_t t;
    if (!rsrc || !find_entry(rsrc, rsrc, type, &t) || !(t & 0x80000000u)) return 0;
    uint64_t dir = rsrc + (t & 0x7fffffffu);
    return (uint32_t)rd16(dir + 12) + rd16(dir + 14);
}

uint64_t x2_win64_find_resource(uint64_t module, uint64_t type, uint64_t name, uint32_t *size)
{
    if (!module) module = x2_win64_proc()->image_base;
    uint64_t rsrc = resource_root(module);
    uint32_t t;
    if (!rsrc || !find_entry(rsrc, rsrc, type, &t) || !(t & 0x80000000u)) return 0;
    if (!find_entry(rsrc, rsrc + (t & 0x7fffffffu), name, &t) || !(t & 0x80000000u)) return 0;
    if (!find_entry(rsrc, rsrc + (t & 0x7fffffffu), ~0ull, &t) || (t & 0x80000000u)) return 0;
    uint64_t data = rsrc + t;               /* IMAGE_RESOURCE_DATA_ENTRY: OffsetToData(RVA), Size */
    if (size) *size = rd32(data + 4);
    return module + rd32(data);
}
