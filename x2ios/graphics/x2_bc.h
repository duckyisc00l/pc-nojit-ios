/* BC1-BC7 block decoding for the Metal backend.
 *
 * The host GPU may not support BC textures (A15 has no BC); even when it does,
 * typeless BC4/5/6 resources need separate decoded interpretations per view.
 * Decoded textures use the canonical formats below, and x2_bc_mode is the
 * DXGI view format itself, so callers can use one value as the cache key and
 * as the decoder selector.
 */
#ifndef X2_BC_H
#define X2_BC_H

#include <stddef.h>
#include <stdint.h>

#define BCDEC_BC4BC5_PRECISE
#include "bcdec.h"

/* 0 for a non-BC format, otherwise a family id used for view compatibility. */
uint32_t x2_bc_family(uint32_t format);
int x2_bc_typeless(uint32_t format);
uint32_t x2_bc_mode(uint32_t format);
uint32_t x2_bc_block_bytes(uint32_t format);
uint32_t x2_bc_pixel_bytes(uint32_t mode);
uint32_t x2_bc_decoded_format(uint32_t mode);

/* Decode a rectangle of blocks into a linear image. The source starts at the
 * first block of the rectangle; stride arguments are in bytes. Edge blocks are
 * clipped to width/height. Returns 1 on success. */
int x2_bc_decode(uint32_t mode, uint32_t width, uint32_t height, uint32_t depth,
                 const void *source, size_t source_row, size_t source_image,
                 void *dest, size_t dest_pitch, size_t dest_image);

#endif /* X2_BC_H */
