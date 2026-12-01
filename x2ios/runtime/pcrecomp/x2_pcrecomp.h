/* Runtime adaptation for pcrecomp's generated code: dispatch, HLE import binding, guest callbacks, guest stacks.
 * Compiled together with the generated code (needs recomp_dispatch.h from the generated directory). */
#ifndef X2_PCRECOMP_H
#define X2_PCRECOMP_H

#include "cpu64.h"
#include "x2/pe64.h"

/* HLE import implementations: take arguments from the CPU state by the Win64 convention; x2_hle_return sets the return value and pops the return address */
typedef void (*x2_hle_fn)(CPU *c);
typedef struct {
    const char *dll;
    const char *name;
    x2_hle_fn fn;
} x2_hle_entry;

/* Each AOT module is compiled from its own generated directory. Callbacks live only in host metadata;
 * the guest IAT still holds only global import sentinels or guest addresses. */
typedef struct {
    uint64_t slot;
    const char *dll, *name;
} x2_guest_import;

typedef struct {
    const char *name;
    const uint8_t *pe;
    size_t pe_len;
    x2_hle_fn (*lookup)(uint64_t va);
    uint32_t import_count;
    void (*import_at)(uint32_t i, x2_guest_import *out);
} x2_aot_module;

/* Argument i (from 0); the first 4 are in rcx/rdx/r8/r9, the rest on the caller's stack after the return address and the 32-byte shadow space */
static inline uint64_t x2_arg(CPU *c, int i)
{
    switch (i) {
    case 0: return c->rcx;
    case 1: return c->rdx;
    case 2: return c->r8;
    case 3: return c->r9;
    default: return rd64(c->rsp + 8 + 8 * (uint64_t)i);
    }
}

static inline void x2_hle_return(CPU *c, uint64_t rax)
{
    c->rax = rax;
    c->rsp += 8;
}

/* Map the image (it must be at its preferred base), replace IAT slots with sentinels and bind HLE by name; tables is NULL-terminated, earlier ones win.
 * Unimplemented imports report an error only when called. */
int x2_rt_load(const uint8_t *pe, size_t len, const x2_hle_entry *const *tables, x2_image *out);
/* Load the extra AOT modules after the main image and before the guest runs. Every module still needs delta = 0 for now.
 * This interface only loads and binds; the Win64 host is in charge of the order of TLS / DllMain calls. */
int x2_rt_load_aot(const x2_aot_module *module, const x2_hle_entry *const *tables, x2_image *out);
/* Returns only guest image bases and export VAs; name accepts the #ordinal form import tables use. */
uint64_t x2_rt_module_handle(const char *name);
uint64_t x2_rt_module_base(uint64_t address);
/* Pseudo module handles and export addresses of DLLs implemented only by HLE (LoadLibrary/GetProcAddress). */
uint64_t x2_rt_hle_module(const char *name, int load);
uint64_t x2_rt_hle_export(uint64_t module, const char *name);

/* x87 control word (per thread): saved and restored by fnstcw / fldcw, Win64 initial value 0x027F. x87 arithmetic is not lifted; only the bookkeeping */
uint16_t x2_fpu_cw(void);
void x2_fpu_set_cw(uint16_t cw);
const char *x2_rt_module_name(uint64_t base);
uint64_t x2_rt_export(uint64_t base, const char *name);
uint32_t x2_rt_module_count(void);
const x2_image *x2_rt_module_image(uint32_t index);
int x2_rt_module_depends(uint32_t from, uint32_t on);
CPU *x2_rt_current_cpu(void);
extern int x2_dispatch_all;   /* see x2_lifted.h */
/* Call a guest function on the guest stack by the Win64 convention, with up to 4 integer arguments */
uint64_t x2_guest_call(CPU *c, uint64_t fn, int argc, const uint64_t *args);
/* Release the image; releasing the main image also releases the extra modules and import bindings. */
void x2_rt_unload(x2_image *im);
/* Initialize the CPU and guest stack and start executing at the entry */
void x2_rt_init_cpu(CPU *c, uint8_t *stack, size_t stack_size);

/* Host functions registered at run time: returns a guest-callable address. COM vtables, callback pointers and the like hold only this
 * address in guest memory: it is not executable and not a host pointer (under arm64e host pointers must not appear in guest memory). When the guest calls it,
 * the dispatcher runs fn by the x2_hle_fn convention (as for import HLE: x2_hle_return pops the return address).
 * The same (fn, ctx) is registered once; while fn runs, ctx is available from x2_rt_host_ctx(). */
uint64_t x2_rt_host_callable(x2_hle_fn fn, const void *ctx);
const void *x2_rt_host_ctx(void);

/* On a host crash (access violation and the like) print the current guest rip, registers and recent dispatch targets */
void x2_rt_install_crash_handler(void);

/* Targets that cannot be translated statically (an interpreter will take them later). By default prints and aborts. */
extern void (*x2_unresolved_hook)(CPU *c, uint64_t target);

#endif
