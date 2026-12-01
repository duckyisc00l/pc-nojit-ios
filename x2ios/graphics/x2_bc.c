/* BC block decoding, built on bcdec (single-header, MIT). */
#define BCDEC_IMPLEMENTATION
#include "x2_bc.h"

#include <string.h>

/* DXGI formats 70..99. Typeless members map to the unsigned/linear variant. */
uint32_t x2_bc_family(uint32_t f)
{
    if (f >= 70 && f <= 72) return 1;   /* BC1 */
    if (f >= 73 && f <= 75) return 2;   /* BC2 */
    if (f >= 76 && f <= 78) return 3;   /* BC3 */
    if (f >= 79 && f <= 81) return 4;   /* BC4 */
    if (f >= 82 && f <= 84) return 5;   /* BC5 */
    if (f >= 94 && f <= 96) return 6;   /* BC6H */
    if (f >= 97 && f <= 99) return 7;   /* BC7 */
    return 0;
}

int x2_bc_typeless(uint32_t f)
{
    switch (f) {
    case 70: case 73: case 76: case 79: case 82: case 94: case 97:
        return 1;
    default:
        return 0;
    }
}

uint32_t x2_bc_mode(uint32_t format)
{
    return format;
}

uint32_t x2_bc_block_bytes(uint32_t format)
{
    switch (x2_bc_family(format)) {
    case 1: case 4: return 8;
    case 2: case 3: case 5: case 6: case 7: return 16;
    default: return 0;
    }
}

uint32_t x2_bc_pixel_bytes(uint32_t mode)
{
    switch (x2_bc_family(mode)) {
    case 1: case 2: case 3: case 7: return 4;   /* RGBA8 */
    case 4: return 1;                            /* R8 */
    case 5: return 2;                            /* R8G8 */
    case 6: return 8;                            /* RGBA16F */
    default: return 0;
    }
}

uint32_t x2_bc_decoded_format(uint32_t mode)
{
    switch (x2_bc_family(mode)) {
    case 1: case 2: case 3: case 7:
        return (mode == 72 || mode == 75 || mode == 78 || mode == 99) ? 29 : 28;  /* RGBA8 / sRGB */
    case 4:
        return mode == 81 ? 63 : 61;          /* R8_SNORM / R8_UNORM */
    case 5:
        return mode == 84 ? 51 : 49;          /* R8G8_SNORM / R8G8_UNORM */
    case 6:
        return 10;                             /* RGBA16_FLOAT */
    default:
        return 0;
    }
}

static int decode_block(uint32_t mode, const void *source, void *out)
{
    switch (x2_bc_family(mode)) {
    case 1: bcdec_bc1(source, out, 16); return 1;
    case 2: bcdec_bc2(source, out, 16); return 1;
    case 3: bcdec_bc3(source, out, 16); return 1;
    case 4: bcdec_bc4(source, out, 4, mode == 81); return 1;
    case 5: bcdec_bc5(source, out, 8, mode == 84); return 1;
    case 7: bcdec_bc7(source, out, 16); return 1;
    case 6: return 2;   /* half RGB needs conversion to RGBA16F */
    default: return 0;
    }
}

int x2_bc_decode(uint32_t mode, uint32_t width, uint32_t height, uint32_t depth,
                 const void *source, size_t source_row, size_t source_image,
                 void *dest, size_t dest_pitch, size_t dest_image)
{
    uint32_t family = x2_bc_family(mode), block = x2_bc_block_bytes(mode);
    uint32_t pixel = x2_bc_pixel_bytes(mode);
    if (!family || !block || !pixel || !width || !height || !depth) return 0;
    uint32_t block_cols = (width + 3) / 4, block_rows = (height + 3) / 4;
    uint8_t rgba16f[4 * 4 * 8];
    for (uint32_t z = 0; z < depth; z++) {
        const uint8_t *image = (const uint8_t *)source + z * source_image;
        uint8_t *dst_image = (uint8_t *)dest + z * dest_image;
        for (uint32_t by = 0; by < block_rows; by++) {
            for (uint32_t bx = 0; bx < block_cols; bx++) {
                const uint8_t *src = image + by * source_row + bx * block;
                uint8_t rgba8[4 * 4 * 4];
                uint8_t r8[4 * 4];
                uint8_t rg8[4 * 4 * 2];
                const uint8_t *decoded;
                uint32_t decoded_pixel;
                if (family == 6) {
                    uint16_t rgb[4 * 4 * 3];
                    bcdec_bc6h_half(src, rgb, 12, mode == 96);
                    for (unsigned i = 0; i < 16; i++) {
                        uint16_t *p = (uint16_t *)(rgba16f + i * 8);
                        p[0] = rgb[i * 3 + 0];
                        p[1] = rgb[i * 3 + 1];
                        p[2] = rgb[i * 3 + 2];
                        p[3] = 0x3C00;        /* 1.0h */
                    }
                    decoded = rgba16f;
                    decoded_pixel = 8;
                } else {
                    void *tmp = family == 4 ? (void *)r8 : family == 5 ? (void *)rg8 : (void *)rgba8;
                    if (decode_block(mode, src, tmp) != 1) return 0;
                    decoded = (const uint8_t *)tmp;
                    decoded_pixel = family == 4 ? 1 : family == 5 ? 2 : 4;
                }
                uint32_t rows = height - by * 4 < 4 ? height - by * 4 : 4;
                uint32_t cols = width - bx * 4 < 4 ? width - bx * 4 : 4;
                for (uint32_t r = 0; r < rows; r++) {
                    uint8_t *out = dst_image + (size_t)(by * 4 + r) * dest_pitch +
                                   (size_t)(bx * 4) * pixel;
                    memcpy(out, decoded + r * 4 * decoded_pixel, (size_t)cols * pixel);
                }
            }
        }
    }
    return 1;
}
