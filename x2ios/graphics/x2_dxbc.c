/* DXBC container and ISGN (input signature) reader. */
#include "x2_dxbc.h"

#include <string.h>

static uint32_t u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

#define DXBC_FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

const char *x2_dxbc_inputs(const void *blob, size_t length,
                           x2_dxbc_input *out, uint32_t cap, uint32_t *count)
{
    const uint8_t *data = blob;
    if (!data || !out || !count || length < 32) return "DXBC is truncated";
    if (u32(data) != DXBC_FOURCC('D', 'X', 'B', 'C')) return "not a DXBC container";
    uint32_t total = u32(data + 24), chunks = u32(data + 28);
    if (total > length || total < 32 || chunks == 0 || chunks > 64) return "invalid DXBC header";
    if (32ull + (uint64_t)chunks * 4 > total) return "DXBC chunk table is truncated";
    for (uint32_t i = 0; i < chunks; i++) {
        uint32_t off = u32(data + 32 + i * 4);
        if (off > total || 8ull + off > total) return "DXBC chunk offset is out of range";
        uint32_t fourcc = u32(data + off), size = u32(data + off + 4);
        if ((uint64_t)off + 8 + size > total) return "DXBC chunk is truncated";
        if (fourcc != DXBC_FOURCC('I', 'S', 'G', 'N')) continue;
        const uint8_t *sig = data + off + 8;
        if (size < 8) return "ISGN chunk is truncated";
        uint32_t n = u32(sig);
        if (n > cap) return "ISGN has too many elements";
        if (8ull + (uint64_t)n * 24 > size) return "ISGN element table is truncated";
        uint32_t used = 0;
        for (uint32_t k = 0; k < n; k++) {
            const uint8_t *e = sig + 8 + k * 24;
            uint32_t name_off = u32(e), semantic_index = u32(e + 4),
                     system_value = u32(e + 8), reg = u32(e + 16);
            if (system_value) continue;          /* SV_* inputs are not attributes */
            if (name_off >= size) return "ISGN semantic name is out of range";
            const char *name = (const char *)sig + name_off;
            size_t room = size - name_off;
            if (!memchr(name, 0, room)) return "ISGN semantic name is not terminated";
            out[used].semantic = name;
            out[used].index = semantic_index;
            out[used].attribute = reg;
            used++;
        }
        *count = used;
        return NULL;
    }
    return "DXBC has no input signature";
}
