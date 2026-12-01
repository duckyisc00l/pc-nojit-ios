#ifndef X2_EH_H
#define X2_EH_H

#include <setjmp.h>
#include "x2_pcrecomp.h"
#include "eh64.h"

/* A landing frame per lifted function that can catch.  The embedded
 * es3_ehframe_t is what pcrecomp's FH3 throw walks; entry_rsp/scope let the
 * C SEH path distinguish recursive frames and select a scope table. */
typedef struct x2_eh_landing {
    es3_ehframe_t eh;
    struct x2_eh_landing *prev;
    uint64_t entry_rsp, scope;
} x2_eh_landing;

/* The landing frame lives in the lifted function's own host frame: it is
 * unlinked on return (x2_eh_leave) or when a jump lands in an outer frame
 * (x2_eh_landed), never freed.  _setjmp/_longjmp skip the signal mask, which
 * Darwin's setjmp saves with a system call on every function entry. */
#if defined(_MSC_VER)
#define X2_SETJMP(b) setjmp(b)
#define X2_LONGJMP(b, v) longjmp(b, v)
#else
#define X2_SETJMP(b) _setjmp(b)
#define X2_LONGJMP(b, v) _longjmp(b, v)
#endif
x2_eh_landing *x2_eh_enter(x2_eh_landing *f, uint64_t fn, uint64_t scope, uint64_t rsp, jmp_buf *jb);
void x2_eh_leave(x2_eh_landing *f);
void x2_eh_landed(x2_eh_landing *f);
void x2_eh_reset(void);
/* CPU is already at the RaiseException return PC, with its return address popped. */
int x2_seh_raise(CPU *c, uint32_t code, uint32_t flags, uint32_t count, uint64_t arguments);
/* An indirect jump into a live landing frame's function (longjmp): never returns
 * when it applies; returns 0 otherwise. */
int x2_eh_nonlocal_jump(CPU *c, uint64_t target);

#define X2_EH_ENTER(fn, scope)                                                  \
    jmp_buf _ehjb;                                                             \
    x2_eh_landing _ehframe;                                                    \
    x2_eh_landing *const _ehf = x2_eh_enter(&_ehframe, (fn), (scope), c->rsp, &_ehjb); \
    if (X2_SETJMP(_ehjb)) { x2_eh_landed(_ehf); _ind = _ehf->eh.resume; goto _ljump; }
#define X2_EH_LEAVE() x2_eh_leave(_ehf)

#endif /* X2_EH_H */
