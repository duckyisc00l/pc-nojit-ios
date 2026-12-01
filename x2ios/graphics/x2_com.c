#include "x2_com.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static SRWLOCK g_lock = SRWLOCK_INIT;
#define com_lock() AcquireSRWLockExclusive(&g_lock)
#define com_unlock() ReleaseSRWLockExclusive(&g_lock)
#else
#include <pthread.h>
#include <time.h>
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* Every D3D method looks its object up under this lock, from all threads that
 * record or submit; time spent waiting for it is counted (x2_com_contention). */
static uint64_t g_contended_ns, g_contended_n;
static uint64_t com_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void com_lock(void)
{
    if (!pthread_mutex_trylock(&g_lock)) return;
    uint64_t t0 = com_now();
    pthread_mutex_lock(&g_lock);
    g_contended_ns += com_now() - t0;
    g_contended_n++;
}
#define com_unlock() pthread_mutex_unlock(&g_lock)
#endif

void x2_com_contention(uint64_t *ns, uint64_t *waits)
{
#ifdef _WIN32
    *ns = *waits = 0;
#else
    com_lock();
    *ns = g_contended_ns; *waits = g_contended_n;
    g_contended_ns = g_contended_n = 0;
    com_unlock();
#endif
}

const x2_iid X2_IID_IUnknown = X2_IID(0x00000000, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);

#define MAX_TEAROFFS 6
#define MAX_PRIVATE 16

typedef struct {
    x2_iid guid;
    uint32_t size;
    uint8_t *data;
    x2_com_obj *iface;          /* the object stored by SetPrivateDataInterface (holds a reference) */
} private_item;

struct x2_com_obj {
    const x2_com_iface *primary;
    const x2_com_iface *const *also;
    uint8_t *guest;                              /* the main interface's 16-byte guest object */
    struct { const x2_com_iface *iface; uint8_t *guest; } tear[MAX_TEAROFFS];
    int ntear;
    volatile long refs;
    void *state;
    void (*destroy)(x2_com_obj *);
    x2_com_obj *parent;
    private_item priv[MAX_PRIVATE];
    int npriv;
};

/* Look up guest interface addresses without dereferencing an unknown or
 * released pointer. The table grows with live interfaces, not allocations.
 *
 * Every D3D method looks its object up here, from the submitting thread and
 * all recording threads.  Under one mutex that was about 10,000 waits and
 * 60-95 ms of waiting summed over threads per frame (Sekiro, measured), so
 * lookups take no lock: writers (register/unregister, under com_lock) make
 * g_seq odd while they change the table, and a reader retries when g_seq was
 * odd or changed.  A replaced table is never freed, so a reader still probing
 * it reads valid memory; capacities double, so the old ones add up to less
 * than the current table. */
typedef struct { uint64_t guest; x2_com_obj *owner; } interface_entry;
typedef struct { size_t capacity; interface_entry e[]; } interface_table;
static interface_table *g_table;
static size_t g_interface_count;
static unsigned g_seq;

static size_t interface_hash(uint64_t guest)
{
    uint64_t hash = guest >> 4;
    hash ^= hash >> 16;
    hash *= UINT64_C(0x9e3779b97f4a7c15);
    hash ^= hash >> 32;
    return (size_t)hash;
}

/* Writers only (com_lock held). */
static size_t interface_slot(const interface_table *t, uint64_t guest)
{
    size_t mask = t->capacity - 1, i = interface_hash(guest) & mask;
    while (t->e[i].guest && t->e[i].guest != guest) i = (i + 1) & mask;
    return i;
}

static void interface_put(interface_table *t, size_t i, interface_entry v)
{
#ifdef _MSC_VER
    t->e[i] = v;
#else
    __atomic_store_n(&t->e[i].owner, v.owner, __ATOMIC_RELAXED);
    __atomic_store_n(&t->e[i].guest, v.guest, __ATOMIC_RELAXED);
#endif
}

static void seq_begin(void)
{
#ifdef _MSC_VER
    g_seq++;
#else
    __atomic_store_n(&g_seq, g_seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static void seq_end(void)
{
#ifdef _MSC_VER
    g_seq++;
#else
    __atomic_store_n(&g_seq, g_seq + 1, __ATOMIC_RELEASE);
#endif
}

static void interface_register(uint64_t guest, x2_com_obj *owner)
{
    seq_begin();
    interface_table *t = g_table;
    if (!t || g_interface_count >= t->capacity / 2) {
        size_t capacity = t ? t->capacity * 2 : 256;
        interface_table *grown = calloc(1, sizeof *grown + capacity * sizeof grown->e[0]);
        if (!grown) abort();
        grown->capacity = capacity;
        for (size_t i = 0; t && i < t->capacity; ++i)
            if (t->e[i].guest) grown->e[interface_slot(grown, t->e[i].guest)] = t->e[i];
#ifdef _MSC_VER
        g_table = grown;
        free(t);                /* lookups hold com_lock on this compiler */
#else
        __atomic_store_n(&g_table, grown, __ATOMIC_RELEASE);
#endif
        t = grown;
    }
    interface_put(t, interface_slot(t, guest), (interface_entry){guest, owner});
    ++g_interface_count;
    seq_end();
}

static void interface_unregister(uint8_t *guest)
{
    seq_begin();
    interface_table *t = g_table;
    size_t i = interface_slot(t, (uint64_t)(uintptr_t)guest);
    interface_put(t, i, (interface_entry){0});
    size_t mask = t->capacity - 1;
    /* Repair the probe chain after removing a key. */
    for (i = (i + 1) & mask; t->e[i].guest; i = (i + 1) & mask) {
        interface_entry entry = t->e[i];
        interface_put(t, i, (interface_entry){0});
        interface_put(t, interface_slot(t, entry.guest), entry);
    }
    --g_interface_count;
    seq_end();
}

#ifndef _MSC_VER
static x2_com_obj *interface_find(uint64_t guest)
{
    for (;;) {
        unsigned s = __atomic_load_n(&g_seq, __ATOMIC_ACQUIRE);
        if (s & 1) continue;
        const interface_table *t = __atomic_load_n(&g_table, __ATOMIC_ACQUIRE);
        x2_com_obj *found = NULL;
        if (t) {
            size_t mask = t->capacity - 1, i = interface_hash(guest) & mask;
            for (size_t n = 0; n < t->capacity; n++, i = (i + 1) & mask) {
                uint64_t g = __atomic_load_n(&t->e[i].guest, __ATOMIC_RELAXED);
                if (!g) break;
                if (g == guest) { found = __atomic_load_n(&t->e[i].owner, __ATOMIC_RELAXED); break; }
            }
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&g_seq, __ATOMIC_RELAXED) == s) return found;
    }
}
#endif

size_t x2_com_live_interfaces(void)
{
    com_lock();
    size_t count = g_interface_count;
    com_unlock();
    return count;
}

/* ---- Vtables: one per interface description, built on first use ---- */
typedef struct { const x2_com_iface *iface; uint32_t slot; } missing_ctx;
typedef struct { const x2_com_iface *iface; uint64_t *table; missing_ctx *ctx; } vtable_cache;
static vtable_cache g_vt[256];
static int g_nvt;

/* Dispatch asks this to name a host callable that belongs to a COM vtable. */
static const missing_ctx *g_ctxreg[8192];
static int g_nctxreg;
static int com_describe(const void *ctx, const char **iface, int *slot)
{
    for (int i = 0; i < g_nctxreg; i++)
        if (g_ctxreg[i] == ctx) {
            *iface = g_ctxreg[i]->iface->name;
            *slot = (int)g_ctxreg[i]->slot;
            return 1;
        }
    return 0;
}
extern int (*x2_com_trace_hook)(const void *ctx, const char **iface, int *slot);

static const char *slot_name(const missing_ctx *m)
{
    return m && m->iface->names && m->iface->names[m->slot] ? m->iface->names[m->slot] : "?";
}

/* Every method is registered as (interface, slot), so a running method can get its own name */
const char *x2_com_method_name(void) { return slot_name(x2_rt_host_ctx()); }

static void missing_method(CPU *c)
{
    const missing_ctx *m = x2_rt_host_ctx();
    const char *name = slot_name(m);
    fprintf(stderr, "x2 COM: %s::%s not implemented (slot %u, rip %#llx)\n", m->iface->name, name, m->slot,
            (unsigned long long)c->rip);
    abort();
}

static uint64_t vtable_of(const x2_com_iface *iface)
{
    for (int i = 0; i < g_nvt; i++)
        if (g_vt[i].iface == iface) return (uint64_t)(uintptr_t)g_vt[i].table;
    if (g_nvt == (int)(sizeof g_vt / sizeof g_vt[0])) {
        fprintf(stderr, "x2 COM: more than 256 interface kinds\n");
        abort();
    }
    vtable_cache *v = &g_vt[g_nvt++];
    v->iface = iface;
    v->table = calloc(iface->nslots, 8);
    v->ctx = calloc(iface->nslots, sizeof *v->ctx);
    if (!v->table || !v->ctx) abort();
    x2_com_trace_hook = com_describe;
    for (uint32_t i = 0; i < iface->nslots; i++) {
        x2_hle_fn fn = iface->methods[i];
        v->ctx[i].iface = iface;
        v->ctx[i].slot = i;
        v->table[i] = x2_rt_host_callable(fn ? fn : missing_method, &v->ctx[i]);
        if (g_nctxreg < (int)(sizeof g_ctxreg / sizeof g_ctxreg[0]))
            g_ctxreg[g_nctxreg++] = &v->ctx[i];
    }
    return (uint64_t)(uintptr_t)v->table;
}

static uint8_t *new_guest_object(const x2_com_iface *iface, x2_com_obj *owner)
{
    uint8_t *g = calloc(1, 16);
    if (!g) abort();
    uint64_t vt = vtable_of(iface);
    memcpy(g, &vt, 8);
    interface_register((uint64_t)(uintptr_t)g, owner);
    return g;
}

x2_com_obj *x2_com_new(const x2_com_iface *primary, const x2_com_iface *const *also,
                       void *state, void (*destroy)(x2_com_obj *))
{
    x2_com_obj *o = calloc(1, sizeof *o);
    if (!o) abort();
    o->primary = primary;
    o->also = also;
    o->refs = 1;
    o->state = state;
    o->destroy = destroy;
    com_lock();
    o->guest = new_guest_object(primary, o);
    com_unlock();
    return o;
}

uint64_t x2_com_guest(x2_com_obj *o) { return (uint64_t)(uintptr_t)o->guest; }
void *x2_com_state(x2_com_obj *o) { return o->state; }
const x2_com_iface *x2_com_primary(x2_com_obj *o) { return o->primary; }

x2_com_obj *x2_com_from_guest(uint64_t p)
{
    if (!p) return NULL;
#ifdef _MSC_VER
    com_lock();
    x2_com_obj *o = g_table ? g_table->e[interface_slot(g_table, p)].owner : NULL;
    com_unlock();
    return o;
#else
    return interface_find(p);
#endif
}

x2_com_obj *x2_com_self(CPU *c)
{
    x2_com_obj *o = x2_com_from_guest(c->rcx);
    if (!o) {
        fprintf(stderr, "x2 COM: this %#llx is not a host-implemented object (rip %#llx)\n",
                (unsigned long long)c->rcx, (unsigned long long)c->rip);
        abort();
    }
    return o;
}

void x2_com_set_parent(x2_com_obj *o, x2_com_obj *parent)
{
    if (parent) x2_com_addref(parent);
    if (o->parent) x2_com_release(o->parent);
    o->parent = parent;
}

#ifdef _WIN32
static long atomic_add(volatile long *p, long d) { return InterlockedAdd(p, d); }
#else
static long atomic_add(volatile long *p, long d) { return __atomic_add_fetch(p, d, __ATOMIC_ACQ_REL); }
#endif

long x2_com_addref(x2_com_obj *o) { return atomic_add(&o->refs, 1); }

long x2_com_release(x2_com_obj *o)
{
    long n = atomic_add(&o->refs, -1);
    if (n) return n;
    com_lock();
    interface_unregister(o->guest);
    for (int i = 0; i < o->ntear; i++) interface_unregister(o->tear[i].guest);
    com_unlock();
    if (o->destroy) o->destroy(o);
    for (int i = 0; i < o->npriv; i++) {
        free(o->priv[i].data);
        if (o->priv[i].iface) x2_com_release(o->priv[i].iface);
    }
    if (o->parent) x2_com_release(o->parent);
    free(o->guest);
    for (int i = 0; i < o->ntear; i++) free(o->tear[i].guest);
    free(o);
    return 0;
}

int x2_iid_eq(uint64_t guest_iid, const x2_iid *iid)
{
    return guest_iid && !memcmp((const void *)(uintptr_t)guest_iid, iid->b, 16);
}

static int answers(const x2_com_iface *iface, uint64_t riid)
{
    for (uint32_t i = 0; i < iface->niids; i++)
        if (x2_iid_eq(riid, &iface->iids[i])) return 1;
    return 0;
}

uint32_t x2_com_query(x2_com_obj *o, uint64_t riid, uint64_t ppv)
{
    if (!ppv) return X2_E_POINTER;
    if (x2_iid_eq(riid, &X2_IID_IUnknown) || answers(o->primary, riid)) {
        x2_com_addref(o);
        wr64(ppv, (uint64_t)(uintptr_t)o->guest);
        return X2_S_OK;
    }
    for (const x2_com_iface *const *a = o->also; a && *a; a++) {
        if (!answers(*a, riid)) continue;
        uint8_t *g = NULL;
        com_lock();
        for (int i = 0; i < o->ntear; i++)
            if (o->tear[i].iface == *a) g = o->tear[i].guest;
        if (!g) {
            if (o->ntear == MAX_TEAROFFS) { com_unlock(); abort(); }
            g = new_guest_object(*a, o);
            o->tear[o->ntear].iface = *a;
            o->tear[o->ntear++].guest = g;
        }
        com_unlock();
        x2_com_addref(o);
        wr64(ppv, (uint64_t)(uintptr_t)g);
        return X2_S_OK;
    }
    wr64(ppv, 0);
    return X2_E_NOINTERFACE;
}

/* ---- Shared methods ---- */
static int com_trace(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("X2_TRACE_COM");
        on = e && *e && *e != '0';
    }
    return on;
}

void x2_com_QueryInterface(CPU *c)
{
    x2_com_obj *o = x2_com_self(c);
    uint32_t hr = x2_com_query(o, c->rdx, c->r8);
    if (com_trace()) {
        uint8_t b[16] = { 0 };
        memcpy(b, (const void *)(uintptr_t)c->rdx, 16);
        uint32_t d1;
        uint16_t d2, d3;
        memcpy(&d1, b, 4); memcpy(&d2, b + 4, 2); memcpy(&d3, b + 6, 2);
        fprintf(stderr, "x2 COM: QueryInterface %s {%08x-%04x-%04x} rip=%#llx -> %#x\n",
                o && o->primary ? o->primary->name : "?", d1, d2, d3,
                (unsigned long long)c->rip, hr);
    }
    x2_hle_return(c, hr);
}
void x2_com_AddRef(CPU *c) { x2_hle_return(c, (uint32_t)x2_com_addref(x2_com_self(c))); }
void x2_com_Release(CPU *c) { x2_hle_return(c, (uint32_t)x2_com_release(x2_com_self(c))); }

static private_item *find_private(x2_com_obj *o, uint64_t guid)
{
    for (int i = 0; i < o->npriv; i++)
        if (x2_iid_eq(guid, &o->priv[i].guid)) return &o->priv[i];
    return NULL;
}

static void clear_private(private_item *p)
{
    free(p->data);
    p->data = NULL;
    p->size = 0;
    if (p->iface) x2_com_release(p->iface);
    p->iface = NULL;
}

static private_item *slot_for(x2_com_obj *o, uint64_t guid)
{
    private_item *p = find_private(o, guid);
    if (p) { clear_private(p); return p; }
    if (o->npriv == MAX_PRIVATE) return NULL;
    p = &o->priv[o->npriv++];
    memcpy(p->guid.b, (const void *)(uintptr_t)guid, 16);
    return p;
}

void x2_com_SetPrivateData(CPU *c)
{
    x2_com_obj *o = x2_com_self(c);
    uint32_t size = (uint32_t)c->r8;
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    if (!size || !c->r9) {                        /* size 0 or NULL data: delete the entry */
        private_item *p = find_private(o, c->rdx);
        if (p) clear_private(p);
        x2_hle_return(c, X2_S_OK);
        return;
    }
    private_item *p = slot_for(o, c->rdx);
    if (!p) { x2_hle_return(c, X2_E_OUTOFMEMORY); return; }
    p->data = malloc(size);
    if (!p->data) { x2_hle_return(c, X2_E_OUTOFMEMORY); return; }
    memcpy(p->data, (const void *)(uintptr_t)c->r9, size);
    p->size = size;
    x2_hle_return(c, X2_S_OK);
}

void x2_com_SetPrivateDataInterface(CPU *c)
{
    x2_com_obj *o = x2_com_self(c);
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    if (!c->r8) {                                 /* NULL: delete the entry */
        private_item *p = find_private(o, c->rdx);
        if (p) clear_private(p);
        x2_hle_return(c, X2_S_OK);
        return;
    }
    x2_com_obj *v = x2_com_from_guest(c->r8);
    if (c->r8 && !v) {
        fprintf(stderr, "x2 COM: SetPrivateDataInterface got an object the guest implements itself; unsupported\n");
        abort();
    }
    private_item *p = slot_for(o, c->rdx);
    if (!p) { x2_hle_return(c, X2_E_OUTOFMEMORY); return; }
    if (v) {
        x2_com_addref(v);
        p->iface = v;
        p->size = 8;
    }
    x2_hle_return(c, X2_S_OK);
}

/* GetPrivateData(this, guid, UINT *size, void *data): with data NULL only the size is reported; when the buffer is too small
 * the needed size is reported with DXGI_ERROR_MORE_DATA; a missing entry returns DXGI_ERROR_NOT_FOUND. */
void x2_com_GetPrivateData(CPU *c)
{
    x2_com_obj *o = x2_com_self(c);
    if (!c->rdx || !c->r8) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    private_item *p = find_private(o, c->rdx);
    if (!p) { wr32(c->r8, 0); x2_hle_return(c, 0x887A0002u); return; }
    uint32_t cap = rd32(c->r8);
    wr32(c->r8, p->size);
    if (!c->r9) { x2_hle_return(c, X2_S_OK); return; }
    if (cap < p->size) { x2_hle_return(c, 0x887A0003u); return; }
    if (p->iface) {
        x2_com_addref(p->iface);
        wr64(c->r9, x2_com_guest(p->iface));
    } else {
        memcpy((void *)(uintptr_t)c->r9, p->data, p->size);
    }
    x2_hle_return(c, X2_S_OK);
}

void x2_com_GetParent(CPU *c)
{
    x2_com_obj *o = x2_com_self(c);
    if (!c->r8) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    if (!o->parent) { wr64(c->r8, 0); x2_hle_return(c, X2_E_NOINTERFACE); return; }
    x2_hle_return(c, x2_com_query(o->parent, c->rdx, c->r8));
}
