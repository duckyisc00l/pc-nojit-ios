/* The HLE tables the graphics layer exposes to the host */
#ifndef X2_GFX_H
#define X2_GFX_H

#include "x2_pcrecomp.h"

extern const x2_hle_entry x2_gfx_hle_dxgi[];    /* dxgi.dll: factory, adapter, output */
extern const x2_hle_entry x2_gfx_hle_d3d11[];   /* d3d11.dll: null-backend device */

#endif
