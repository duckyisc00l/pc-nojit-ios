/* Internal interface between the DXGI and D3D11 implementations */
#ifndef X2_DXGI_H
#define X2_DXGI_H

#include "x2_com.h"

/* Create a factory and return its only adapter (the caller holds one reference); used when D3D11CreateDevice names no adapter */
x2_com_obj *x2_dxgi_default_adapter(void);
/* Write the adapter's only output to *pp (adding a reference). Returns an HRESULT */
uint32_t x2_dxgi_adapter_output(x2_com_obj *adapter, uint64_t pp);
/* IDXGIFactory::CreateSwapChain: device is a guest interface pointer, desc a DXGI_SWAP_CHAIN_DESC */
uint32_t x2_d3d11_create_swapchain(x2_com_obj *factory, uint64_t device, uint64_t desc, uint64_t pp);

#endif
