/* Landing frames shared by the generated C and pcrecomp's FH3 throw.
 *
 * The pinned upstream checkout supplies the guest virtual unwind and FuncInfo
 * interpretation.  This file keeps its frame stack and adds the bookkeeping
 * the C SEH path needs.  The original C SEH virtual unwinder was lost in the
 * repository recovery; x2_seh_raise still stops explicitly instead of
 * pretending an exception was handled.
 */
#include "x2_eh.h"

#include <stdio.h>
#include <stdlib.h>

#if !defined(_MSC_VER)
/* pcrecomp's throw longjmps into the X2_SETJMP buffers; keep the pair matched. */
#define longjmp _longjmp
#endif
#include "eh64.c"

#ifndef X2_TLS
#if defined(_MSC_VER)
#define X2_TLS __declspec(thread)
#else
#define X2_TLS _Thread_local
#endif
#endif

static X2_TLS x2_eh_landing *x2_landing_top;

x2_eh_landing *x2_eh_enter(x2_eh_landing *f, uint64_t fn, uint64_t scope, uint64_t rsp, jmp_buf *jb)
{
    f->prev = x2_landing_top;
    f->entry_rsp = rsp;
    f->scope = scope;
    es3_eh_push(&f->eh, fn, jb);
    x2_landing_top = f;
    return f;
}

void x2_eh_landed(x2_eh_landing *f)
{
    while (x2_landing_top != f) {
        if (!x2_landing_top) abort();
        x2_landing_top = x2_landing_top->prev;   /* frames of functions the jump left */
    }
}

void x2_eh_leave(x2_eh_landing *f)
{
    es3_eh_pop(&f->eh);
    if (x2_landing_top == f) x2_landing_top = f->prev;
}

void x2_eh_reset(void)
{
    x2_landing_top = NULL;
    eh_top = NULL;
    ctx_top = NULL;
}

int x2_seh_raise(CPU *c, uint32_t code, uint32_t flags, uint32_t count, uint64_t arguments)
{
    (void)flags; (void)count; (void)arguments;
    fprintf(stderr, "x2 SEH: exception %#x raised at rip %#llx; C SEH unwind not restored\n",
            code, (unsigned long long)c->rip);
    abort();
}

/* The .pdata entry that owns `rva`, following UNW_FLAG_CHAININFO back to the
 * function's primary chunk. */
static rfunc_t *primary_chunk(uint32_t rva)
{
    rfunc_t *rf = pdata_find(rva);
    for (int depth = 0; rf && depth < 8; depth++) {
        const uint8_t *u = img(rf->unwind);
        if (!((u[0] >> 3) & 4)) break;                     /* not chained */
        uint32_t chained = rf->unwind + 4 + ((u[2] + 1u) & ~1u) * 2;
        rf = pdata_find(ru32(chained));
    }
    return rf;
}

/* longjmp: the guest has restored its registers (rsp included) and jumps to a
 * resume point in the middle of the function that called setjmp.  That
 * function is still live on the host stack with a landing frame; return to it
 * with the host longjmp and continue at the target.  The frame is the
 * innermost one whose entry RSP is above the restored RSP; it must belong to
 * the function that contains the target, otherwise this is not a longjmp. */
int x2_eh_nonlocal_jump(CPU *c, uint64_t target)
{
    eh_init();
    if (!pdata || target < es3_eh_image_base || target - es3_eh_image_base > 0xffffffffu) return 0;
    rfunc_t *want = primary_chunk((uint32_t)(target - es3_eh_image_base));
    if (!want) return 0;
    for (x2_eh_landing *f = x2_landing_top; f; f = f->prev) {
        if (f->entry_rsp <= c->rsp) continue;              /* the guest has unwound past it */
        if (f->eh.func < es3_eh_image_base ||
            primary_chunk((uint32_t)(f->eh.func - es3_eh_image_base)) != want) return 0;
        f->eh.resume = target;
        c->rip = target;
        es3_cs_depth_set(f->eh.cs_depth);
        eh_top = &f->eh;
        ctx_top = (eh_catchctx_t *)f->eh.ctx;
        longjmp(*f->eh.jb, 1);
    }
    return 0;
}
