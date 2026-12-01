/* PE32+ image loading: maps a guest image into host memory by section layout (as data only, not executable). */
#ifndef X2_PE64_H
#define X2_PE64_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *base;       /* the actual mapping address */
    uint64_t pref_base;  /* PE ImageBase */
    int64_t delta;       /* base - pref_base */
    uint32_t size;       /* SizeOfImage */
    uint32_t entry_rva;
} x2_image;

/* With require_pref non-zero only a mapping at ImageBase is accepted (pcrecomp's generated code needs delta = 0). Returns 0 on success. */
int x2_pe64_map(const uint8_t *file, size_t len, int require_pref, x2_image *out);
const char *x2_pe64_error(void);
void x2_pe64_unmap(x2_image *im);
/* Reserve a PE's preferred range [ImageBase, ImageBase+SizeOfImage) (inaccessible); later
 * x2_pe64_map maps at fixed addresses inside the reservation. The host should call it for every guest image at the very start of the process,
 * or other start-up allocations may take those addresses first. Returns 0 when reserved at the preferred address. */
int x2_pe64_reserve(const uint8_t *file, size_t len);

#endif
