/* COM objects implemented by the host (DXGI, D3D11, DirectSound...).
 *
 * An interface pointer the guest sees points at 16 bytes: [0] the vtable's guest address, [8] the object number. Each vtable entry is
 * an address from x2_rt_host_callable, so no host pointer appears in guest memory. Host-side state is looked up by number.
 * Besides its main interface an object can answer other interfaces with "tear-off" secondary objects (each with its own vtable, sharing one reference count);
 * QueryInterface(IUnknown) always returns the main interface pointer, as COM's identity rule requires. */
#ifndef X2_COM_H
#define X2_COM_H

#include "x2_pcrecomp.h"

#define X2_S_OK 0u
#define X2_E_NOINTERFACE 0x80004002u
#define X2_E_POINTER 0x80004003u
#define X2_E_INVALIDARG 0x80070057u
#define X2_E_OUTOFMEMORY 0x8007000Eu
#define X2_E_NOTIMPL 0x80004001u

typedef struct { uint8_t b[16]; } x2_iid;

/* IIDs written in memory layout: Data1 (little-endian u32), Data2, Data3 (little-endian u16), Data4 eight bytes */
#define X2_IID(d1, d2, d3, b0, b1, b2, b3, b4, b5, b6, b7) {{ \
    (uint8_t)(d1), (uint8_t)((d1) >> 8), (uint8_t)((d1) >> 16), (uint8_t)((d1) >> 24), \
    (uint8_t)(d2), (uint8_t)((d2) >> 8), (uint8_t)(d3), (uint8_t)((d3) >> 8), \
    b0, b1, b2, b3, b4, b5, b6, b7 }}

extern const x2_iid X2_IID_IUnknown;

/* An interface's static description. iids lists every IID it answers (all base interfaces included; IUnknown need not be).
 * methods / names are in vtable slot order; a NULL in methods means not implemented, and a call reports "interface::method" and stops. */
typedef struct {
    const char *name;
    const x2_iid *iids;
    uint32_t niids;
    uint32_t nslots;
    const x2_hle_fn *methods;
    const char *const *names;
} x2_com_iface;

typedef struct x2_com_obj x2_com_obj;

/* A new object has reference count 1. also: interfaces it answers besides the main one (NULL-terminated, may be NULL).
 * destroy is called on the last Release, to free state. */
x2_com_obj *x2_com_new(const x2_com_iface *primary, const x2_com_iface *const *also,
                       void *state, void (*destroy)(x2_com_obj *));
uint64_t x2_com_guest(x2_com_obj *o);                 /* main interface pointer, no reference added */
size_t x2_com_live_interfaces(void);
/* Time and count of waits for the object-table lock since the last call. */
void x2_com_contention(uint64_t *ns, uint64_t *waits);
void *x2_com_state(x2_com_obj *o);
const x2_com_iface *x2_com_primary(x2_com_obj *o);
x2_com_obj *x2_com_from_guest(uint64_t p);            /* any interface pointer -> object; NULL for objects not from this module */
x2_com_obj *x2_com_self(CPU *c);                      /* rcx = this; stops with an error when invalid */
const char *x2_com_method_name(void);                  /* name of the COM method running now; call only inside a method */
void x2_com_set_parent(x2_com_obj *o, x2_com_obj *parent);   /* holds one reference to parent */
long x2_com_addref(x2_com_obj *o);
long x2_com_release(x2_com_obj *o);
int x2_iid_eq(uint64_t guest_iid, const x2_iid *iid);
/* Write the interface pointer for riid to *ppv (adding a reference on success). Returns an HRESULT. */
uint32_t x2_com_query(x2_com_obj *o, uint64_t riid, uint64_t ppv);

/* Shared method implementations, ready to put in each interface's methods table */
void x2_com_QueryInterface(CPU *c);
void x2_com_AddRef(CPU *c);
void x2_com_Release(CPU *c);
void x2_com_SetPrivateData(CPU *c);          /* (this, REFGUID, UINT size, const void *data) */
void x2_com_SetPrivateDataInterface(CPU *c); /* (this, REFGUID, const IUnknown *) */
void x2_com_GetPrivateData(CPU *c);          /* (this, REFGUID, UINT *size, void *data) */
void x2_com_GetParent(CPU *c);               /* IDXGIObject::GetParent(this, REFIID, void **) */

#endif

