/* Minimal DXBC input-signature reader for CreateInputLayout.
 *
 * D3D11 links a vertex shader's input signature (the ISGN chunk) to the
 * input-element descriptions by semantic name/index.  The Metal backend keeps
 * that link rather than guessing from the DXBC bytecode.
 */
#ifndef X2_DXBC_H
#define X2_DXBC_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *semantic;   /* NUL-terminated inside the DXBC blob */
    uint32_t index;
    uint32_t attribute;     /* input register = attribute location */
} x2_dxbc_input;

/* On success returns NULL and stores up to cap entries in out.  On a malformed
 * blob returns a static error string. */
const char *x2_dxbc_inputs(const void *dxbc, size_t length,
                           x2_dxbc_input *out, uint32_t cap, uint32_t *count);

#endif /* X2_DXBC_H */
