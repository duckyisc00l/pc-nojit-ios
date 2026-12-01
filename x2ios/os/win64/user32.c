/* USER32: window classes, windows, message queues, display/cursor/keyboard-layout queries.
 *
 * For now a headless backend: windows exist only in the tables here, with no host window and no input events; window procedures (guest code)
 * receive creation, show, size and other messages synchronously in Windows' order. Windows have no frame: the window rectangle equals the client area,
 * and AdjustWindowRect leaves rectangles unchanged. Host windows and input will connect later as backends and post messages to the queues here. */
#include "win64.h"
#include "x2_display.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static SRWLOCK g_lock = SRWLOCK_INIT;
#define u_lock() AcquireSRWLockExclusive(&g_lock)
#define u_unlock() ReleaseSRWLockExclusive(&g_lock)
#else
#include <pthread.h>
#include <time.h>
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define u_lock() pthread_mutex_lock(&g_lock)
#define u_unlock() pthread_mutex_unlock(&g_lock)
#endif

/* ---- Messages ---- */
#define WM_CREATE 0x0001
#define WM_DESTROY 0x0002
#define WM_MOVE 0x0003
#define WM_SIZE 0x0005
#define WM_ACTIVATE 0x0006
#define WM_SETFOCUS 0x0007
#define WM_ENABLE 0x000A
#define WM_SETTEXT 0x000C
#define WM_CLOSE 0x0010
#define WM_QUIT 0x0012
#define WM_ERASEBKGND 0x0014
#define WM_SHOWWINDOW 0x0018
#define WM_ACTIVATEAPP 0x001C
#define WM_GETMINMAXINFO 0x0024
#define WM_NCCREATE 0x0081
#define WM_NCDESTROY 0x0082
#define WM_NCACTIVATE 0x0086
#define WM_SYSCOMMAND 0x0112
#define SC_CLOSE 0xF060

#define CW_USEDEFAULT ((int32_t)0x80000000)
#define WS_VISIBLE 0x10000000u

#define WM_GETTEXT 0x000D
#define WM_GETTEXTLENGTH 0x000E
#define WM_SETFONT 0x0030
#define WM_GETFONT 0x0031
#define WM_INITDIALOG 0x0110
#define WM_COMMAND 0x0111
#define WS_CHILD 0x40000000u

#define HWND_BASE 0x00A00000ull
#define ATOM_BASE 0xC000u
#define MAX_CLASSES 64
#define MAX_WINDOWS 256
#define MAX_QUEUE 1024

/* Predefined system controls: window procedures implemented by the host */
enum { CTL_NONE, CTL_BUTTON, CTL_EDIT, CTL_STATIC, CTL_LIST, CTL_COMBO };

typedef struct {
    char *text;
    uint64_t data;
} ctl_item;

typedef struct {
    int used;
    char name[128];
    uint64_t wndproc;
    uint32_t style;
    int32_t wnd_extra;
    uint64_t cursor;
} wnd_class;

typedef struct {
    int used;
    uint64_t hwnd, wndproc, parent, userdata, id;
    uint32_t cls, style, exstyle, owner_tid;
    int32_t x, y, w, h;
    int visible, shown_once, enabled;
    char title[256];
    uint8_t *extra;
    int32_t nextra;
    /* controls */
    int ctl;
    uint32_t check, limit;
    ctl_item *items;
    uint32_t nitems, cap_items;
    int32_t cursel;
    /* dialogs */
    uint64_t dlgproc, dlg_result;
    int dlg_ended;
} window;

typedef struct {
    uint32_t tid;
    uint64_t hwnd, wparam, lparam;
    uint32_t message, time;
} queued;

static wnd_class g_classes[MAX_CLASSES];
static window g_windows[MAX_WINDOWS];
static queued g_queue[MAX_QUEUE];
static uint32_t g_qhead, g_qcount;
static struct { uint32_t tid; int pending; uint64_t code; } g_quit[16];
static int32_t g_cursor_x, g_cursor_y, g_cursor_count;
static uint64_t g_cursor, g_capture;
static uint32_t g_hook_next = 1;

static void die(const char *what)
{
    fprintf(stderr, "x2 user32: unsupported %s\n", what);
    abort();
}

static uint32_t now_ms(void) { return (uint32_t)(x2_win64_monotonic_ns() / 1000000); }

static void idle_sleep(void)
{
#ifdef _WIN32
    Sleep(1);
#else
    struct timespec ts = { 0, 1000000 };
    nanosleep(&ts, NULL);
#endif
}

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? *a + 32 : *a, y = *b >= 'A' && *b <= 'Z' ? *b + 32 : *b;
        if (x != y) return 0;
    }
    return *a == *b;
}

static window *win_of(uint64_t hwnd)
{
    if (hwnd < HWND_BASE || (hwnd - HWND_BASE) % 4) return NULL;
    uint64_t i = (hwnd - HWND_BASE) / 4;
    return i < MAX_WINDOWS && g_windows[i].used ? &g_windows[i] : NULL;
}

static uint64_t g_active_hwnd;

/* A real window-table entry for the desktop so GetClientRect/GetWindowRect
 * and monitor queries work on the handle returned by GetDesktopWindow. */
static uint64_t desktop_window(void)
{
    window *w = &g_windows[0];
    if (!w->used) {
        const x2_display_mode *d = x2_gfx_display();
        memset(w, 0, sizeof *w);
        w->used = 1;
        w->hwnd = HWND_BASE;
        w->w = (int32_t)d->width;
        w->h = (int32_t)d->height;
        w->visible = 1;
        w->enabled = 1;
        snprintf(w->title, sizeof w->title, "Desktop");
    }
    return w->hwnd;
}

static uint64_t control_proc(CPU *c, window *w, uint32_t msg, uint64_t wp, uint64_t lp, int wide);

/* Call the window procedure synchronously on the same thread (SendMessage semantics). wide: whether string arguments are UTF-16 (...W entries) or ANSI */
static uint64_t send_msg_ex(CPU *c, window *w, uint32_t msg, uint64_t wp, uint64_t lp, int wide)
{
    if (!w) return 0;
    if (w->ctl) return control_proc(c, w, msg, wp, lp, wide);
    uint64_t proc = w->dlgproc ? w->dlgproc : w->wndproc;
    if (!proc) return 0;
    uint64_t args[4] = { w->hwnd, msg, wp, lp };
    return x2_guest_call(c, proc, 4, args);
}

static uint64_t send_msg(CPU *c, window *w, uint32_t msg, uint64_t wp, uint64_t lp)
{
    return send_msg_ex(c, w, msg, wp, lp, 0);
}

static void post_msg(uint32_t tid, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp)
{
    u_lock();
    if (g_qcount == MAX_QUEUE) { u_unlock(); return; }      /* a full queue drops the message, as on Windows */
    queued *q = &g_queue[(g_qhead + g_qcount++) % MAX_QUEUE];
    q->tid = tid; q->hwnd = hwnd; q->message = msg; q->wparam = wp; q->lparam = lp; q->time = now_ms();
    u_unlock();
}

static uint64_t make_lparam(int32_t lo, int32_t hi) { return (uint64_t)(uint32_t)((uint16_t)lo | (uint32_t)(uint16_t)hi << 16); }

/* ---- Classes ---- */
/* RegisterClassExA(const WNDCLASSEXA *): cbSize@0 style@4 lpfnWndProc@8 cbClsExtra@16 cbWndExtra@20
 * hInstance@24 hIcon@32 hCursor@40 hbrBackground@48 lpszMenuName@56 lpszClassName@64 hIconSm@72 */
static void h_RegisterClassExA(CPU *c)
{
    uint64_t wc = c->rcx;
    if (!wc || rd32(wc) != 80) { x2_win64_set_last_error(87); x2_hle_return(c, 0); return; }
    uint64_t name = rd64(wc + 64);
    if (name < 0x10000) die("window class registered by atom");
    const char *n = (const char *)(uintptr_t)name;
    for (int i = 0; i < MAX_CLASSES; i++)
        if (g_classes[i].used && ieq(g_classes[i].name, n)) {
            x2_win64_set_last_error(1410);    /* ERROR_CLASS_ALREADY_EXISTS */
            x2_hle_return(c, 0);
            return;
        }
    for (int i = 0; i < MAX_CLASSES; i++) {
        if (g_classes[i].used) continue;
        wnd_class *k = &g_classes[i];
        k->used = 1;
        snprintf(k->name, sizeof k->name, "%s", n);
        k->style = rd32(wc + 4);
        k->wndproc = rd64(wc + 8);
        k->wnd_extra = (int32_t)rd32(wc + 20);
        k->cursor = rd64(wc + 40);
        fprintf(stderr, "x2 user32: RegisterClassExW '%s' atom %#x\n", n, ATOM_BASE + i);
        x2_hle_return(c, ATOM_BASE + (uint32_t)i);
        return;
    }
    die("more than 64 window classes");
}

static int find_class_name(const char *name);

/* RegisterClassExW: same layout, class name is UTF-16. */
static void h_RegisterClassExW(CPU *c)
{
    uint64_t wc = c->rcx;
    if (!wc || rd32(wc) != 80) { x2_win64_set_last_error(87); x2_hle_return(c, 0); return; }
    uint64_t name = rd64(wc + 64);
    if (name < 0x10000) die("window class registered by atom");
    char n[128];
    x2_utf16_to_utf8(name, -1, n, sizeof n);
    n[sizeof n - 1] = 0;
    if (find_class_name(n) >= 0) {
        x2_win64_set_last_error(1410);
        x2_hle_return(c, 0);
        return;
    }
    for (int i = 0; i < MAX_CLASSES; i++) {
        if (g_classes[i].used) continue;
        wnd_class *k = &g_classes[i];
        k->used = 1;
        snprintf(k->name, sizeof k->name, "%s", n);
        k->style = rd32(wc + 4);
        k->wndproc = rd64(wc + 8);
        k->wnd_extra = (int32_t)rd32(wc + 20);
        k->cursor = rd64(wc + 40);
        x2_hle_return(c, ATOM_BASE + (uint32_t)i);
        return;
    }
    die("more than 64 window classes");
}

static int find_class_name(const char *name)
{
    for (int i = 0; i < MAX_CLASSES; i++)
        if (g_classes[i].used && ieq(g_classes[i].name, name)) return i;
    return -1;
}

static int find_class(uint64_t name)
{
    if (name < 0x10000) {
        uint32_t i = (uint32_t)name - ATOM_BASE;
        return name >= ATOM_BASE && i < MAX_CLASSES && g_classes[i].used ? (int)i : -1;
    }
    return find_class_name((const char *)(uintptr_t)name);
}

/* ---- Windows ---- */
static void show_window(CPU *c, window *w, int visible)
{
    if (w->visible == visible) return;
    w->visible = visible;
    send_msg(c, w, WM_SHOWWINDOW, (uint64_t)visible, 0);
    if (!visible || w->shown_once) return;
    w->shown_once = 1;
    g_active_hwnd = w->hwnd;
    /* first shown: becomes the foreground window */
    send_msg(c, w, WM_ACTIVATEAPP, 1, x2_win64_thread_id());
    send_msg(c, w, WM_NCACTIVATE, 1, 0);
    send_msg(c, w, WM_ACTIVATE, 1, 0);                                     /* WA_ACTIVE */
    send_msg(c, w, WM_SETFOCUS, 0, 0);
    send_msg(c, w, WM_SIZE, 0, make_lparam(w->w, w->h));                   /* SIZE_RESTORED */
    send_msg(c, w, WM_MOVE, 0, make_lparam(w->x, w->y));
}

/* CreateWindowExA(exstyle, class, title, style, x, y, w, h, parent, menu, hinst, param) */
static void h_CreateWindowExA(CPU *c)
{
    uint32_t exstyle = (uint32_t)c->rcx, style = (uint32_t)c->r9;
    uint64_t cls_name = c->rdx, title = c->r8;
    int32_t x = (int32_t)x2_arg(c, 4), y = (int32_t)x2_arg(c, 5), cx = (int32_t)x2_arg(c, 6), cy = (int32_t)x2_arg(c, 7);
    uint64_t parent = x2_arg(c, 8), menu = x2_arg(c, 9), hinst = x2_arg(c, 10), param = x2_arg(c, 11);
    int k = find_class(cls_name);
    if (k < 0) { x2_win64_set_last_error(1407); x2_hle_return(c, 0); return; }   /* ERROR_CANNOT_FIND_WND_CLASS */
    int slot = -1;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (!g_windows[i].used) { slot = i; break; }
    if (slot < 0) die("more than 256 windows");
    const x2_display_mode *d = x2_gfx_display();
    window *w = &g_windows[slot];
    memset(w, 0, sizeof *w);
    w->used = 1;
    w->hwnd = HWND_BASE + 4ull * (uint64_t)slot;
    w->cls = (uint32_t)k;
    w->wndproc = g_classes[k].wndproc;
    w->style = style & ~WS_VISIBLE;
    w->exstyle = exstyle;
    w->parent = parent;
    w->id = menu;
    w->enabled = 1;
    w->owner_tid = x2_win64_thread_id();
    w->x = x == CW_USEDEFAULT ? 0 : x;
    w->y = x == CW_USEDEFAULT ? 0 : y;
    w->w = cx == CW_USEDEFAULT ? (int32_t)d->width : cx;
    w->h = cx == CW_USEDEFAULT ? (int32_t)d->height : cy;
    if (title) snprintf(w->title, sizeof w->title, "%s", (const char *)(uintptr_t)title);
    w->nextra = g_classes[k].wnd_extra > 0 ? g_classes[k].wnd_extra : 0;
    w->extra = w->nextra ? calloc(1, (size_t)w->nextra) : NULL;

    /* CREATESTRUCTA: lpCreateParams@0 hInstance@8 hMenu@16 hwndParent@24 cy@32 cx@36 y@40 x@44
     * style@48 lpszName@56 lpszClass@64 dwExStyle@72 */
    uint8_t *cs = calloc(1, 80);
    if (!cs) abort();
    uint64_t csp = (uint64_t)(uintptr_t)cs;
    wr64(csp, param); wr64(csp + 8, hinst); wr64(csp + 16, menu); wr64(csp + 24, parent);
    wr32(csp + 32, (uint32_t)w->h); wr32(csp + 36, (uint32_t)w->w); wr32(csp + 40, (uint32_t)w->y); wr32(csp + 44, (uint32_t)w->x);
    wr32(csp + 48, style); wr64(csp + 56, title); wr64(csp + 64, cls_name); wr32(csp + 72, exstyle);
    uint64_t hwnd = w->hwnd;
    if (!send_msg(c, w, WM_NCCREATE, 0, csp) || (int64_t)(int32_t)send_msg(c, w, WM_CREATE, 0, csp) == -1) {
        free(cs);
        send_msg(c, w, WM_NCDESTROY, 0, 0);
        free(w->extra);
        memset(w, 0, sizeof *w);
        x2_hle_return(c, 0);
        return;
    }
    free(cs);
    if (style & WS_VISIBLE) show_window(c, win_of(hwnd), 1);
    x2_hle_return(c, hwnd);
}

/* CreateWindowExW: class and title are UTF-16; the create struct keeps the
 * guest's wide pointers, which is what a W window procedure expects. */
static void h_CreateWindowExW(CPU *c)
{
    uint32_t exstyle = (uint32_t)c->rcx, style = (uint32_t)c->r9;
    uint64_t cls_name = c->rdx, title = c->r8;
    int32_t x = (int32_t)x2_arg(c, 4), y = (int32_t)x2_arg(c, 5), cx = (int32_t)x2_arg(c, 6), cy = (int32_t)x2_arg(c, 7);
    uint64_t parent = x2_arg(c, 8), menu = x2_arg(c, 9), hinst = x2_arg(c, 10), param = x2_arg(c, 11);
    char cls_utf8[128], title_utf8[256];
    cls_utf8[0] = title_utf8[0] = 0;
    if (cls_name >= 0x10000) {
        x2_utf16_to_utf8(cls_name, -1, cls_utf8, sizeof cls_utf8);
        cls_utf8[sizeof cls_utf8 - 1] = 0;
    }
    if (title >= 0x10000) {
        x2_utf16_to_utf8(title, -1, title_utf8, sizeof title_utf8);
        title_utf8[sizeof title_utf8 - 1] = 0;
    }
    int k = cls_name < 0x10000 ? find_class(cls_name) : find_class_name(cls_utf8);
    if (k < 0) {
        fprintf(stderr, "x2 user32: CreateWindowExW cannot find class '%s'\n", cls_utf8);
        x2_win64_set_last_error(1407);
        x2_hle_return(c, 0);
        return;
    }
    fprintf(stderr, "x2 user32: CreateWindowExW '%s' title '%s' %dx%d style %#x\n",
            cls_utf8, title_utf8, cx, cy, style);
    int slot = -1;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (!g_windows[i].used) { slot = i; break; }
    if (slot < 0) die("more than 256 windows");
    const x2_display_mode *d = x2_gfx_display();
    window *w = &g_windows[slot];
    memset(w, 0, sizeof *w);
    w->used = 1;
    w->hwnd = HWND_BASE + 4ull * (uint64_t)slot;
    w->cls = (uint32_t)k;
    w->wndproc = g_classes[k].wndproc;
    w->style = style & ~WS_VISIBLE;
    w->exstyle = exstyle;
    w->parent = parent;
    w->id = menu;
    w->enabled = 1;
    w->owner_tid = x2_win64_thread_id();
    w->x = x == CW_USEDEFAULT ? 0 : x;
    w->y = x == CW_USEDEFAULT ? 0 : y;
    w->w = cx == CW_USEDEFAULT ? (int32_t)d->width : cx;
    w->h = cx == CW_USEDEFAULT ? (int32_t)d->height : cy;
    snprintf(w->title, sizeof w->title, "%s", title_utf8);
    w->nextra = g_classes[k].wnd_extra > 0 ? g_classes[k].wnd_extra : 0;
    w->extra = w->nextra ? calloc(1, (size_t)w->nextra) : NULL;

    uint8_t *cs = calloc(1, 80);
    if (!cs) abort();
    uint64_t csp = (uint64_t)(uintptr_t)cs;
    wr64(csp, param); wr64(csp + 8, hinst); wr64(csp + 16, menu); wr64(csp + 24, parent);
    wr32(csp + 32, (uint32_t)w->h); wr32(csp + 36, (uint32_t)w->w); wr32(csp + 40, (uint32_t)w->y); wr32(csp + 44, (uint32_t)w->x);
    wr32(csp + 48, style); wr64(csp + 56, title); wr64(csp + 64, cls_name); wr32(csp + 72, exstyle);
    uint64_t hwnd = w->hwnd;
    if (!send_msg_ex(c, w, WM_NCCREATE, 0, csp, 1) ||
        (int64_t)(int32_t)send_msg_ex(c, w, WM_CREATE, 0, csp, 1) == -1) {
        free(cs);
        send_msg_ex(c, w, WM_NCDESTROY, 0, 0, 1);
        free(w->extra);
        memset(w, 0, sizeof *w);
        x2_hle_return(c, 0);
        return;
    }
    free(cs);
    if (style & WS_VISIBLE) show_window(c, win_of(hwnd), 1);
    x2_hle_return(c, hwnd);
}

static void free_items(window *w)
{
    for (uint32_t i = 0; i < w->nitems; i++) free(w->items[i].text);
    w->nitems = 0;
}

/* WM_DESTROY to the window first, then destroy the child windows, WM_NCDESTROY last */
static void destroy_window(CPU *c, window *w)
{
    uint64_t hwnd = w->hwnd;
    send_msg(c, w, WM_DESTROY, 0, 0);
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_windows[i].used && g_windows[i].parent == hwnd && (g_windows[i].style & WS_CHILD))
            destroy_window(c, &g_windows[i]);
    w = win_of(hwnd);
    if (!w) return;
    send_msg(c, w, WM_NCDESTROY, 0, 0);
    w = win_of(hwnd);
    if (!w) return;
    free_items(w);
    free(w->items);
    free(w->extra);
    memset(w, 0, sizeof *w);
    if (g_capture == hwnd) g_capture = 0;
}

static void h_DestroyWindow(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w) { x2_win64_set_last_error(1400); x2_hle_return(c, 0); return; }   /* ERROR_INVALID_WINDOW_HANDLE */
    destroy_window(c, w);
    x2_hle_return(c, 1);
}

static void h_DefWindowProcA(CPU *c)
{
    uint64_t hwnd = c->rcx, wp = c->r8, lp = c->r9;
    uint32_t msg = (uint32_t)c->rdx;
    window *w = win_of(hwnd);
    uint64_t r = 0;
    switch (msg) {
    case WM_NCCREATE: r = 1; break;
    case WM_NCACTIVATE: r = 1; break;
    case WM_ERASEBKGND: r = 1; break;
    case WM_CLOSE: if (w) destroy_window(c, w); break;
    case WM_SYSCOMMAND: if ((wp & 0xFFF0) == SC_CLOSE && w) send_msg(c, w, WM_CLOSE, 0, 0); break;
    case WM_SETTEXT:
        if (w && lp) snprintf(w->title, sizeof w->title, "%s", (const char *)(uintptr_t)lp);
        r = 1;
        break;
    default: break;
    }
    x2_hle_return(c, r);
}

/* ShowWindow(hwnd, cmd): returns whether it was visible before */
static void h_ShowWindow(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w) { x2_hle_return(c, 0); return; }
    int was = w->visible;
    show_window(c, w, (uint32_t)c->rdx != 0);              /* SW_HIDE = 0 */
    x2_hle_return(c, (uint64_t)was);
}

/* SetWindowPos(hwnd, after, x, y, cx, cy, flags) */
static void h_SetWindowPos(CPU *c)
{
    uint64_t hwnd = c->rcx;
    window *w = win_of(hwnd);
    if (!w) { x2_win64_set_last_error(1400); x2_hle_return(c, 0); return; }
    int32_t x = (int32_t)c->r8, y = (int32_t)c->r9, cx = (int32_t)x2_arg(c, 4), cy = (int32_t)x2_arg(c, 5);
    uint32_t flags = (uint32_t)x2_arg(c, 6);
    int moved = 0, sized = 0;
    if (!(flags & 0x2) && (w->x != x || w->y != y)) { w->x = x; w->y = y; moved = 1; }       /* SWP_NOMOVE */
    if (!(flags & 0x1) && (w->w != cx || w->h != cy)) { w->w = cx; w->h = cy; sized = 1; }   /* SWP_NOSIZE */
    if (sized) send_msg(c, w, WM_SIZE, 0, make_lparam(cx, cy));
    if ((w = win_of(hwnd)) && moved) send_msg(c, w, WM_MOVE, 0, make_lparam(x, y));
    if ((w = win_of(hwnd)) && (flags & 0x40)) show_window(c, w, 1);                                 /* SWP_SHOWWINDOW */
    if ((w = win_of(hwnd)) && (flags & 0x80)) show_window(c, w, 0);                                 /* SWP_HIDEWINDOW */
    x2_hle_return(c, 1);
}

/* SetWindowLongA(hwnd, index, LONG value): returns the old value */
static void h_SetWindowLongA(CPU *c)
{
    window *w = win_of(c->rcx);
    int32_t index = (int32_t)c->rdx;
    uint32_t v = (uint32_t)c->r8, old = 0;
    if (!w) { x2_win64_set_last_error(1400); x2_hle_return(c, 0); return; }
    switch (index) {
    case -16: old = w->style; w->style = v & ~WS_VISIBLE; break;                 /* GWL_STYLE */
    case -20: old = w->exstyle; w->exstyle = v; break;                           /* GWL_EXSTYLE */
    case -21: old = (uint32_t)w->userdata; w->userdata = v; break;               /* GWL_USERDATA */
    case -12: old = (uint32_t)w->id; w->id = v; break;                           /* GWL_ID */
    case -4: die("SetWindowLongA(GWL_WNDPROC): a 32-bit value cannot hold a 64-bit window procedure address");
    default:
        if (index < 0 || index + 4 > w->nextra) { x2_win64_set_last_error(1413); x2_hle_return(c, 0); return; }
        memcpy(&old, w->extra + index, 4);
        memcpy(w->extra + index, &v, 4);
    }
    x2_win64_set_last_error(0);
    x2_hle_return(c, old);
}

/* Window state queries: reflect only the visible/enabled/style we record; no real desktop is simulated. */
static void h_IsWindow(CPU *c) { x2_hle_return(c, win_of(c->rcx) != NULL); }
static void h_IsWindowVisible(CPU *c)
{
    window *w = win_of(c->rcx);
    x2_hle_return(c, w && w->visible);
}
static void h_IsWindowEnabled(CPU *c)
{
    window *w = win_of(c->rcx);
    x2_hle_return(c, w && w->enabled);
}
static void h_IsWindowUnicode(CPU *c) { x2_hle_return(c, win_of(c->rcx) != NULL); }
static void h_IsIconic(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_IsZoomed(CPU *c)
{
    window *w = win_of(c->rcx);
    x2_hle_return(c, w && (w->style & 0x01000000u) != 0);   /* WS_MAXIMIZE */
}
static void h_GetParent(CPU *c)
{
    window *w = win_of(c->rcx);
    x2_hle_return(c, w ? w->parent : 0);
}

/* GetWindowLongW / SetWindowLongW: LONG_PTR-sized values, including GWLP_WNDPROC. */
static void h_GetWindowLongW(CPU *c)
{
    window *w = win_of(c->rcx);
    int32_t index = (int32_t)c->rdx;
    uint64_t r = 0;
    if (!w) { x2_win64_set_last_error(1400); x2_hle_return(c, 0); return; }
    switch (index) {
    case -4: r = w->wndproc; break;
    case -6: r = 0; break;
    case -8: r = w->parent; break;
    case -12: r = w->id; break;
    case -16: r = w->style; break;
    case -20: r = w->exstyle; break;
    case -21: r = w->userdata; break;
    default:
        if (index < 0 || index + 8 > w->nextra) {
            x2_win64_set_last_error(1413);
            x2_hle_return(c, 0);
            return;
        }
        memcpy(&r, w->extra + index, 8);
        break;
    }
    x2_hle_return(c, r);
}

static void h_SetWindowLongW(CPU *c)
{
    window *w = win_of(c->rcx);
    int32_t index = (int32_t)c->rdx;
    uint64_t v = c->r8, old = 0;
    if (!w) { x2_win64_set_last_error(1400); x2_hle_return(c, 0); return; }
    switch (index) {
    case -4: old = w->wndproc; w->wndproc = v; break;
    case -16: old = w->style; w->style = (uint32_t)v & ~WS_VISIBLE; break;
    case -20: old = w->exstyle; w->exstyle = (uint32_t)v; break;
    case -21: old = w->userdata; w->userdata = v; break;
    case -12: old = w->id; w->id = (uint32_t)v; break;
    default:
        if (index < 0 || index + 8 > w->nextra) {
            x2_win64_set_last_error(1413);
            x2_hle_return(c, 0);
            return;
        }
        memcpy(&old, w->extra + index, 8);
        memcpy(w->extra + index, &v, 8);
        break;
    }
    x2_win64_set_last_error(0);
    x2_hle_return(c, old);
}

static void write_rect(uint64_t r, int32_t l, int32_t t, int32_t rr, int32_t b)
{
    wr32(r, (uint32_t)l); wr32(r + 4, (uint32_t)t); wr32(r + 8, (uint32_t)rr); wr32(r + 12, (uint32_t)b);
}

static void h_GetClientRect(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w || !c->rdx) { x2_win64_set_last_error(1400); x2_hle_return(c, 0); return; }
    write_rect(c->rdx, 0, 0, w->w, w->h);
    x2_hle_return(c, 1);
}

static void h_GetWindowRect(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w || !c->rdx) { x2_win64_set_last_error(1400); x2_hle_return(c, 0); return; }
    write_rect(c->rdx, w->x, w->y, w->x + w->w, w->y + w->h);
    x2_hle_return(c, 1);
}

/* No frame: the window rectangle is the client area */
static void h_AdjustWindowRect(CPU *c) { x2_hle_return(c, c->rcx ? 1 : 0); }

static void h_ClientToScreen(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w || !c->rdx) { x2_hle_return(c, 0); return; }
    wr32(c->rdx, rd32(c->rdx) + (uint32_t)w->x);
    wr32(c->rdx + 4, rd32(c->rdx + 4) + (uint32_t)w->y);
    x2_hle_return(c, 1);
}

static void h_ScreenToClient(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w || !c->rdx) { x2_hle_return(c, 0); return; }
    wr32(c->rdx, rd32(c->rdx) - (uint32_t)w->x);
    wr32(c->rdx + 4, rd32(c->rdx + 4) - (uint32_t)w->y);
    x2_hle_return(c, 1);
}

static void h_EnableWindow(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w) { x2_hle_return(c, 0); return; }
    int was_disabled = !w->enabled;
    int now = (uint32_t)c->rdx != 0;
    if (w->enabled != now) {
        w->enabled = now;
        send_msg(c, w, WM_ENABLE, (uint64_t)now, 0);
    }
    x2_hle_return(c, (uint64_t)was_disabled);
}

static void h_SetWindowTextA(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w) { x2_hle_return(c, 0); return; }
    snprintf(w->title, sizeof w->title, "%s", c->rdx ? (const char *)(uintptr_t)c->rdx : "");
    x2_hle_return(c, 1);
}

static void h_SetWindowTextW(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w) { x2_hle_return(c, 0); return; }
    w->title[0] = 0;
    if (c->rdx) x2_utf16_to_utf8(c->rdx, -1, w->title, sizeof w->title);
    w->title[sizeof w->title - 1] = 0;
    x2_hle_return(c, 1);
}

/* GetWindowTextA(hwnd, buf, max): returns the number of characters copied (without the terminating 0) */
static void h_GetWindowTextA(CPU *c)
{
    window *w = win_of(c->rcx);
    int32_t cap = (int32_t)c->r8;
    if (!w || !c->rdx || cap <= 0) { x2_hle_return(c, 0); return; }
    size_t n = strlen(w->title);
    if (n > (size_t)cap - 1) n = (size_t)cap - 1;
    memcpy((void *)(uintptr_t)c->rdx, w->title, n);
    wr8(c->rdx + n, 0);
    x2_hle_return(c, n);
}

static void h_FlashWindowEx(CPU *c) { x2_hle_return(c, 0); }

/* SendMessageW(hwnd, msg, wp, lp): calls the window procedure directly on the same thread */
static void h_SendMessageW(CPU *c)
{
    uint64_t hwnd = c->rcx, wp = c->r8, lp = c->r9;
    uint32_t msg = (uint32_t)c->rdx;
    window *w = win_of(hwnd);
    if (!w) { x2_hle_return(c, 0); return; }
    if (w->owner_tid != x2_win64_thread_id()) die("cross-thread SendMessage");
    x2_hle_return(c, send_msg_ex(c, w, msg, wp, lp, 1));
}

int x2_window_client_size(uint64_t hwnd, uint32_t *width, uint32_t *height)
{
    window *w = win_of(hwnd);
    if (!w) return 0;
    *width = (uint32_t)(w->w > 0 ? w->w : 0);
    *height = (uint32_t)(w->h > 0 ? w->h : 0);
    return 1;
}

/* ---- Message queue ---- */
/* MSG: hwnd@0 message@8 wParam@16 lParam@24 time@32 pt@36 lPrivate@44 */
static void write_msg(uint64_t m, uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp, uint32_t time)
{
    wr64(m, hwnd); wr32(m + 8, msg); wr32(m + 12, 0); wr64(m + 16, wp); wr64(m + 24, lp);
    wr32(m + 32, time); wr32(m + 36, (uint32_t)g_cursor_x); wr32(m + 40, (uint32_t)g_cursor_y); wr32(m + 44, 0);
}

static int quit_slot(uint32_t tid, int create)
{
    for (int i = 0; i < 16; i++)
        if (g_quit[i].tid == tid) return i;
    if (!create) return -1;
    for (int i = 0; i < 16; i++)
        if (!g_quit[i].tid) { g_quit[i].tid = tid; return i; }
    return -1;
}

/* PeekMessageA(MSG *, hwnd, min, max, remove) */
static void h_PeekMessageA(CPU *c)
{
    uint64_t m = c->rcx, hwnd = c->rdx;
    uint32_t lo = (uint32_t)c->r8, hi = (uint32_t)c->r9, remove = (uint32_t)x2_arg(c, 4) & 1;
    uint32_t tid = x2_win64_thread_id();
    u_lock();
    for (uint32_t k = 0; k < g_qcount; k++) {
        queued *q = &g_queue[(g_qhead + k) % MAX_QUEUE];
        if (q->tid != tid) continue;
        if (hwnd == (uint64_t)-1 ? q->hwnd != 0 : (hwnd && q->hwnd != hwnd)) continue;
        if ((lo || hi) && (q->message < lo || q->message > hi)) continue;
        queued got = *q;
        if (remove) {                                   /* keep the remaining messages in order */
            for (uint32_t j = k; j + 1 < g_qcount; j++)
                g_queue[(g_qhead + j) % MAX_QUEUE] = g_queue[(g_qhead + j + 1) % MAX_QUEUE];
            g_qcount--;
        }
        u_unlock();
        write_msg(m, got.hwnd, got.message, got.wparam, got.lparam, got.time);
        x2_hle_return(c, 1);
        return;
    }
    int qs = quit_slot(tid, 0);
    if (qs >= 0 && g_quit[qs].pending && (!lo && !hi ? 1 : (WM_QUIT >= lo && WM_QUIT <= hi))) {
        uint64_t code = g_quit[qs].code;
        if (remove) g_quit[qs].pending = 0;
        u_unlock();
        write_msg(m, 0, WM_QUIT, code, 0, now_ms());
        x2_hle_return(c, 1);
        return;
    }
    u_unlock();
    x2_hle_return(c, 0);
}

/* GetMessageW: blocks (in 1 ms host slices) until a queued message or WM_QUIT. */
static void h_GetMessageW(CPU *c)
{
    uint64_t m = c->rcx, hwnd = c->rdx;
    uint32_t lo = (uint32_t)c->r8, hi = (uint32_t)c->r9;
    uint32_t tid = x2_win64_thread_id();
    for (;;) {
        u_lock();
        for (uint32_t k = 0; k < g_qcount; k++) {
            queued *q = &g_queue[(g_qhead + k) % MAX_QUEUE];
            if (q->tid != tid) continue;
            if (hwnd == (uint64_t)-1 ? q->hwnd != 0 : (hwnd && q->hwnd != hwnd)) continue;
            if ((lo || hi) && (q->message < lo || q->message > hi)) continue;
            queued got = *q;
            for (uint32_t j = k; j + 1 < g_qcount; j++)
                g_queue[(g_qhead + j) % MAX_QUEUE] = g_queue[(g_qhead + j + 1) % MAX_QUEUE];
            g_qcount--;
            u_unlock();
            write_msg(m, got.hwnd, got.message, got.wparam, got.lparam, got.time);
            x2_hle_return(c, 1);
            return;
        }
        int qs = quit_slot(tid, 0);
        if (qs >= 0 && g_quit[qs].pending && (!lo && !hi ? 1 : (WM_QUIT >= lo && WM_QUIT <= hi))) {
            uint64_t code = g_quit[qs].code;
            g_quit[qs].pending = 0;
            u_unlock();
            write_msg(m, 0, WM_QUIT, code, 0, now_ms());
            x2_hle_return(c, 0);
            return;
        }
        u_unlock();
        idle_sleep();
    }
}

static void h_PostQuitMessage(CPU *c)
{
    u_lock();
    int qs = quit_slot(x2_win64_thread_id(), 1);
    if (qs >= 0) { g_quit[qs].pending = 1; g_quit[qs].code = (uint32_t)c->rcx; }
    u_unlock();
    x2_hle_return(c, 0);
}

static void h_DispatchMessageA(CPU *c)
{
    uint64_t m = c->rcx;
    window *w = win_of(rd64(m));
    if (!w) { x2_hle_return(c, 0); return; }
    x2_hle_return(c, send_msg(c, w, rd32(m + 8), rd64(m + 16), rd64(m + 24)));
}

/* Without input there are no key messages; with an input backend, WM_CHAR is generated here from the keyboard layout */
static void h_TranslateMessage(CPU *c) { x2_hle_return(c, 0); }
static void h_GetMessageExtraInfo(CPU *c) { x2_hle_return(c, 0); }

/* ---- Predefined controls ---- */
#define BM_GETCHECK 0x00F0
#define BM_SETCHECK 0x00F1
#define BM_GETSTATE 0x00F2
#define BM_CLICK 0x00F5
#define EM_SETSEL 0x00B1
#define EM_LIMITTEXT 0x00C5
#define CB_ADDSTRING 0x0143
#define CB_DELETESTRING 0x0144
#define CB_GETCOUNT 0x0146
#define CB_GETCURSEL 0x0147
#define CB_GETLBTEXT 0x0148
#define CB_GETLBTEXTLEN 0x0149
#define CB_INSERTSTRING 0x014A
#define CB_RESETCONTENT 0x014B
#define CB_SELECTSTRING 0x014D
#define CB_SETCURSEL 0x014E
#define CB_GETITEMDATA 0x0150
#define CB_SETITEMDATA 0x0151
#define CB_FINDSTRINGEXACT 0x0158
#define CB_SETDROPPEDWIDTH 0x0160
#define CB_ERR ((uint64_t)-1)

/* Guest string (UTF-16 or ANSI) -> host UTF-8 */
static void guest_text(uint64_t p, int wide, char *out, size_t cap)
{
    out[0] = 0;
    if (!p) return;
    if (wide) x2_utf16_to_utf8(p, -1, out, cap);
    else snprintf(out, cap, "%s", (const char *)(uintptr_t)p);
    out[cap - 1] = 0;
}

/* Host UTF-8 -> guest buffer (cap in characters, with the terminating 0). Returns the character count without the terminating 0 */
static uint64_t put_text(const char *s, uint64_t dst, uint64_t cap, int wide)
{
    if (!dst || !cap) return 0;
    if (wide) {
        size_t n = x2_utf8_to_utf16(s, -1, 0, 0) - 1;
        if (n > cap - 1) n = cap - 1;
        x2_utf8_to_utf16(s, (int64_t)strlen(s), dst, n);
        wr16(dst + 2 * n, 0);
        return n;
    }
    size_t n = strlen(s);
    if (n > cap - 1) n = cap - 1;
    memcpy((void *)(uintptr_t)dst, s, n);
    wr8(dst + n, 0);
    return n;
}

static uint64_t text_length(const char *s, int wide) { return wide ? x2_utf8_to_utf16(s, -1, 0, 0) - 1 : strlen(s); }

static int istrcmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int x = *a >= 'A' && *a <= 'Z' ? *a + 32 : (unsigned char)*a, y = *b >= 'A' && *b <= 'Z' ? *b + 32 : (unsigned char)*b;
        if (x != y || !x) return x - y;
    }
}

/* Insert at index (index out of range or -1 means the end; alphabetical with CBS_SORT / LBS_SORT). Returns the position */
static int32_t insert_item(window *w, int32_t index, const char *text, int sorted)
{
    if (w->nitems == w->cap_items) {
        w->cap_items = w->cap_items ? w->cap_items * 2 : 16;
        w->items = realloc(w->items, w->cap_items * sizeof *w->items);
        if (!w->items) abort();
    }
    if (sorted) {
        index = 0;
        while ((uint32_t)index < w->nitems && istrcmp(w->items[index].text, text) <= 0) index++;
    } else if (index < 0 || (uint32_t)index > w->nitems) index = (int32_t)w->nitems;
    memmove(&w->items[index + 1], &w->items[index], (w->nitems - (uint32_t)index) * sizeof *w->items);
    size_t n = strlen(text) + 1;
    w->items[index].text = malloc(n);
    if (!w->items[index].text) abort();
    memcpy(w->items[index].text, text, n);
    w->items[index].data = 0;
    w->nitems++;
    if (w->cursel >= index) w->cursel++;
    return index;
}

static void click(CPU *c, window *w);

static uint64_t control_proc(CPU *c, window *w, uint32_t msg, uint64_t wp, uint64_t lp, int wide)
{
    char text[512];
    switch (msg) {
    case WM_SETTEXT:
        guest_text(lp, wide, w->title, sizeof w->title);
        return 1;
    case WM_GETTEXT: return put_text(w->title, lp, wp, wide);
    case WM_GETTEXTLENGTH: return text_length(w->title, wide);
    case WM_ENABLE: case WM_SETFONT: case WM_GETFONT: case WM_SHOWWINDOW:
    case WM_DESTROY: case WM_NCDESTROY:
        return 0;
    default: break;
    }
    if (w->ctl == CTL_BUTTON) {
        switch (msg) {
        case BM_GETCHECK: case BM_GETSTATE: return w->check;
        case BM_SETCHECK: w->check = (uint32_t)wp; return 0;
        case BM_CLICK: click(c, w); return 0;
        default: break;
        }
    } else if (w->ctl == CTL_EDIT) {
        switch (msg) {
        case EM_LIMITTEXT: w->limit = (uint32_t)wp; return 0;
        case EM_SETSEL: return 0;
        default: break;
        }
    } else if (w->ctl == CTL_COMBO) {
        int sorted = (w->style & 0x100) != 0;              /* CBS_SORT */
        int32_t i = (int32_t)wp;
        switch (msg) {
        case CB_ADDSTRING:
            guest_text(lp, wide, text, sizeof text);
            return (uint64_t)(int64_t)insert_item(w, -1, text, sorted);
        case CB_INSERTSTRING:
            guest_text(lp, wide, text, sizeof text);
            return (uint64_t)(int64_t)insert_item(w, i, text, 0);
        case CB_DELETESTRING:
            if (i < 0 || (uint32_t)i >= w->nitems) return CB_ERR;
            free(w->items[i].text);
            memmove(&w->items[i], &w->items[i + 1], (w->nitems - (uint32_t)i - 1) * sizeof *w->items);
            w->nitems--;
            if (w->cursel == i) w->cursel = -1;
            else if (w->cursel > i) w->cursel--;
            return w->nitems;
        case CB_RESETCONTENT: free_items(w); w->cursel = -1; return 0;
        case CB_GETCOUNT: return w->nitems;
        case CB_GETCURSEL: return (uint64_t)(int64_t)w->cursel;
        case CB_SETCURSEL:
            if (i < 0 || (uint32_t)i >= w->nitems) { w->cursel = -1; return CB_ERR; }
            w->cursel = i;
            snprintf(w->title, sizeof w->title, "%s", w->items[i].text);
            return (uint64_t)i;
        case CB_GETLBTEXT:
            if (i < 0 || (uint32_t)i >= w->nitems) return CB_ERR;
            return put_text(w->items[i].text, lp, ~0ull >> 1, wide);
        case CB_GETLBTEXTLEN:
            if (i < 0 || (uint32_t)i >= w->nitems) return CB_ERR;
            return text_length(w->items[i].text, wide);
        case CB_GETITEMDATA:
            if (i < 0 || (uint32_t)i >= w->nitems) return CB_ERR;
            return w->items[i].data;
        case CB_SETITEMDATA:
            if (i < 0 || (uint32_t)i >= w->nitems) return CB_ERR;
            w->items[i].data = lp;
            return 1;
        case CB_FINDSTRINGEXACT: case CB_SELECTSTRING: {
            guest_text(lp, wide, text, sizeof text);
            size_t n = strlen(text);
            for (uint32_t k = 0; k < w->nitems; k++) {
                uint32_t j = (uint32_t)(i + 1 + (int32_t)k) % w->nitems;      /* starting after wParam, wrapping around */
                if (i < 0) j = k;
                int hit = msg == CB_FINDSTRINGEXACT ? !istrcmp(w->items[j].text, text)
                                                    : !strncmp(w->items[j].text, text, n);
                if (!hit) continue;
                if (msg == CB_SELECTSTRING) {
                    w->cursel = (int32_t)j;
                    snprintf(w->title, sizeof w->title, "%s", w->items[j].text);
                }
                return j;
            }
            return CB_ERR;
        }
        case CB_SETDROPPEDWIDTH: return wp;
        default: break;
        }
    } else if (w->ctl == CTL_STATIC) {
        return 0;
    }
    char what[96];
    snprintf(what, sizeof what, "control message %#x (control kind %d)", msg, w->ctl);
    die(what);
    return 0;
}

static window *dlg_item(uint64_t dlg, uint32_t id)
{
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_windows[i].used && g_windows[i].parent == dlg && (uint32_t)g_windows[i].id == id) return &g_windows[i];
    return NULL;
}

/* A button pressed: an auto check box toggles, an auto radio button selects itself and clears the others in its group, then the parent is notified */
static void click(CPU *c, window *w)
{
    uint32_t type = w->style & 0xF;
    if (type == 3 || type == 6) w->check = w->check ? 0 : 1;          /* BS_AUTOCHECKBOX, BS_AUTO3STATE */
    if (type == 9) {                                                   /* BS_AUTORADIOBUTTON */
        /* Group: from the nearest preceding WS_GROUP control up to the next WS_GROUP control (in creation order) */
        int self = (int)((w->hwnd - HWND_BASE) / 4), start = self, end = self + 1;
        while (start > 0 && !(g_windows[start].style & 0x20000) && g_windows[start - 1].used &&
               g_windows[start - 1].parent == w->parent)
            start--;
        while (end < MAX_WINDOWS && g_windows[end].used && g_windows[end].parent == w->parent &&
               !(g_windows[end].style & 0x20000))
            end++;
        for (int i = start; i < end; i++)
            if (g_windows[i].ctl == CTL_BUTTON && (g_windows[i].style & 0xF) == 9) g_windows[i].check = i == self;
    }
    window *parent = win_of(w->parent);
    if (parent) send_msg(c, parent, WM_COMMAND, (uint32_t)w->id & 0xFFFF, w->hwnd);   /* BN_CLICKED = 0 */
}

static void h_GetDlgItem(CPU *c)
{
    window *w = dlg_item(c->rcx, (uint32_t)c->rdx);
    if (!w) x2_win64_set_last_error(1421);                             /* ERROR_CONTROL_ID_NOT_FOUND */
    x2_hle_return(c, w ? w->hwnd : 0);
}

static void h_SendDlgItemMessageA(CPU *c)
{
    window *w = dlg_item(c->rcx, (uint32_t)c->rdx);
    if (!w) { x2_hle_return(c, 0); return; }
    x2_hle_return(c, send_msg_ex(c, w, (uint32_t)c->r8, c->r9, x2_arg(c, 4), 0));
}

static void h_CheckDlgButton(CPU *c)
{
    window *w = dlg_item(c->rcx, (uint32_t)c->rdx);
    if (!w) { x2_hle_return(c, 0); return; }
    send_msg(c, w, BM_SETCHECK, (uint32_t)c->r8, 0);
    x2_hle_return(c, 1);
}

static void h_IsDlgButtonChecked(CPU *c)
{
    window *w = dlg_item(c->rcx, (uint32_t)c->rdx);
    x2_hle_return(c, w ? send_msg(c, w, BM_GETCHECK, 0, 0) : 0);
}

static void h_SetDlgItemTextW(CPU *c)
{
    window *w = dlg_item(c->rcx, (uint32_t)c->rdx);
    if (!w) { x2_hle_return(c, 0); return; }
    x2_hle_return(c, send_msg_ex(c, w, WM_SETTEXT, 0, c->r8, 1));
}

static void h_GetDlgItemTextA(CPU *c)
{
    window *w = dlg_item(c->rcx, (uint32_t)c->rdx);
    if (!w) { if (c->r8 && (uint32_t)c->r9) wr8(c->r8, 0); x2_hle_return(c, 0); return; }
    x2_hle_return(c, send_msg_ex(c, w, WM_GETTEXT, (uint32_t)c->r9, c->r8, 0));
}

static void h_SetDlgItemInt(CPU *c)
{
    window *w = dlg_item(c->rcx, (uint32_t)c->rdx);
    if (!w) { x2_hle_return(c, 0); return; }
    if ((uint32_t)c->r9) snprintf(w->title, sizeof w->title, "%d", (int32_t)c->r8);
    else snprintf(w->title, sizeof w->title, "%u", (uint32_t)c->r8);
    x2_hle_return(c, 1);
}

/* GetDlgItemInt(dlg, id, BOOL *translated, signed): leading and trailing blanks and (when signed) a minus sign are allowed; any other character fails */
static void h_GetDlgItemInt(CPU *c)
{
    window *w = dlg_item(c->rcx, (uint32_t)c->rdx);
    uint64_t ok = c->r8;
    int is_signed = (uint32_t)c->r9 != 0;
    if (ok) wr32(ok, 0);
    if (!w) { x2_hle_return(c, 0); return; }
    const char *p = w->title;
    while (*p == ' ' || *p == '\t') p++;
    int neg = 0;
    if (is_signed && *p == '-') { neg = 1; p++; }
    uint64_t v = 0;
    const char *digits = p;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (uint64_t)(*p++ - '0');
        if (v > (is_signed ? 0x80000000ull : 0xFFFFFFFFull)) { x2_hle_return(c, 0); return; }
    }
    while (*p == ' ' || *p == '\t') p++;
    if (p == digits || *p || (is_signed && !neg && v > 0x7FFFFFFF)) { x2_hle_return(c, 0); return; }
    if (ok) wr32(ok, 1);
    x2_hle_return(c, (uint32_t)(neg ? (uint32_t)(-(int64_t)v) : (uint32_t)v));
}

static void h_EndDialog(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w || !w->dlgproc) { x2_win64_set_last_error(1400); x2_hle_return(c, 0); return; }
    w->dlg_ended = 1;
    w->dlg_result = c->rdx;
    x2_hle_return(c, 1);
}

/* ---- Dialog templates ---- */
/* sz_Or_Ord: 0 = empty, 0xFFFF followed by a number, otherwise a 0-terminated UTF-16 string. Returns the position after it; *ord is the number (0 for a string) */
static uint64_t sz_or_ord(uint64_t p, uint32_t *ord, char *text, size_t cap)
{
    if (ord) *ord = 0;
    if (text) text[0] = 0;
    uint16_t first = rd16(p);
    if (first == 0xFFFF) { if (ord) *ord = rd16(p + 2); return p + 4; }
    if (text) { x2_utf16_to_utf8(p, -1, text, cap); text[cap - 1] = 0; }
    while (rd16(p)) p += 2;
    return p + 2;
}

static int control_type(uint32_t ord, const char *name)
{
    if (ord) return ord == 0x80 ? CTL_BUTTON : ord == 0x81 ? CTL_EDIT : ord == 0x82 ? CTL_STATIC :
                    ord == 0x83 ? CTL_LIST : ord == 0x85 ? CTL_COMBO : -1;
    if (!istrcmp(name, "button")) return CTL_BUTTON;
    if (!istrcmp(name, "edit")) return CTL_EDIT;
    if (!istrcmp(name, "static")) return CTL_STATIC;
    if (!istrcmp(name, "listbox")) return CTL_LIST;
    if (!istrcmp(name, "combobox")) return CTL_COMBO;
    return -1;
}

static window *new_window(void)
{
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (!g_windows[i].used) {
            window *w = &g_windows[i];
            memset(w, 0, sizeof *w);
            w->used = 1;
            w->hwnd = HWND_BASE + 4ull * (uint64_t)i;
            w->enabled = 1;
            w->cursel = -1;
            w->owner_tid = x2_win64_thread_id();
            return w;
        }
    die("more than 256 windows");
    return NULL;
}

/* Build a dialog and its controls from DLGTEMPLATE(EX). Dialog units are converted with the base units of 8-point MS Shell Dlg (6x13 pixels) */
static window *build_dialog(uint64_t tpl, uint64_t parent, uint64_t dlgproc)
{
    int ex = rd16(tpl) == 1 && rd16(tpl + 2) == 0xFFFF;
    uint64_t p = tpl;
    uint32_t style, exstyle, count;
    if (ex) { exstyle = rd32(p + 8); style = rd32(p + 12); count = rd16(p + 16); p += 18; }
    else { style = rd32(p); exstyle = rd32(p + 4); count = rd16(p + 8); p += 10; }
    int32_t dx = (int16_t)rd16(p), dy = (int16_t)rd16(p + 2), dcx = (int16_t)rd16(p + 4), dcy = (int16_t)rd16(p + 6);
    p += 8;
    uint32_t ord;
    char cls[64], text[256];
    p = sz_or_ord(p, NULL, NULL, 0);                                  /* menu */
    p = sz_or_ord(p, &ord, cls, sizeof cls);                          /* window class */
    if (ord || cls[0]) die("dialog with a custom class");
    p = sz_or_ord(p, NULL, text, sizeof text);                        /* title */
    if (style & 0x40) {                                               /* DS_SETFONT: point size, [weight, italic, charset], font name */
        p += ex ? 6 : 2;
        p = sz_or_ord(p, NULL, NULL, 0);
    }
    window *d = new_window();
    uint64_t hdlg = d->hwnd;
    d->style = style & ~WS_VISIBLE;
    d->exstyle = exstyle;
    d->parent = parent;
    d->dlgproc = dlgproc;
    d->x = dx * 6 / 4; d->y = dy * 13 / 8; d->w = dcx * 6 / 4; d->h = dcy * 13 / 8;
    snprintf(d->title, sizeof d->title, "%s", text);
    d->nextra = 48;                                                   /* DLGWINDOWEXTRA (Win64) */
    d->extra = calloc(1, 48);
    for (uint32_t i = 0; i < count; i++) {
        p = tpl + ((p - tpl + 3) & ~3ull);
        uint32_t cstyle, cexstyle, id;
        if (ex) { cexstyle = rd32(p + 4); cstyle = rd32(p + 8); p += 12; }
        else { cstyle = rd32(p); cexstyle = rd32(p + 4); p += 8; }
        int32_t x = (int16_t)rd16(p), y = (int16_t)rd16(p + 2), cx = (int16_t)rd16(p + 4), cy = (int16_t)rd16(p + 6);
        p += 8;
        if (ex) { id = rd32(p); p += 4; } else { id = rd16(p); p += 2; }
        p = sz_or_ord(p, &ord, cls, sizeof cls);
        int type = control_type(ord, cls);
        if (type < 0) {
            char what[96];
            snprintf(what, sizeof what, "dialog control class %s (%#x)", cls, ord);
            die(what);
        }
        uint32_t title_ord;
        p = sz_or_ord(p, &title_ord, text, sizeof text);
        p += 2 + rd16(p);                                             /* creation data */
        window *w = new_window();
        w->ctl = type;
        w->style = cstyle | WS_CHILD;
        w->exstyle = cexstyle;
        w->parent = hdlg;
        w->id = id;
        w->x = x * 6 / 4; w->y = y * 13 / 8; w->w = cx * 6 / 4; w->h = cy * 13 / 8;
        w->visible = (cstyle & WS_VISIBLE) != 0;
        if (!title_ord) snprintf(w->title, sizeof w->title, "%s", text);
    }
    return win_of(hdlg);
}

/* DialogBoxParamW(hinst, template, parent, dlgproc, param).
 * A headless backend has no user input: after WM_INITDIALOG the default button is pressed (BS_DEFPUSHBUTTON, or IDOK if none),
 * as if the user accepted the dialog's initial settings. */
static void h_DialogBoxParamW(CPU *c)
{
    uint64_t hinst = c->rcx, name = c->rdx, parent = c->r8, proc = c->r9, param = x2_arg(c, 4);
    uint32_t size;
    uint64_t tpl = x2_win64_find_resource(hinst, 5, name, &size);    /* RT_DIALOG */
    if (!tpl || !proc) { x2_win64_set_last_error(1814); x2_hle_return(c, (uint64_t)-1); return; }  /* ERROR_RESOURCE_NAME_NOT_FOUND */
    window *d = build_dialog(tpl, parent, proc);
    uint64_t hdlg = d->hwnd;
    window *focus = NULL;
    uint32_t def_id = 1;                                              /* IDOK */
    for (int i = 0; i < MAX_WINDOWS; i++) {
        window *w = &g_windows[i];
        if (!w->used || w->parent != hdlg) continue;
        if (!focus && (w->style & 0x10000) && !(w->style & 0x08000000)) focus = w;   /* WS_TABSTOP, not WS_DISABLED */
        if (w->ctl == CTL_BUTTON && (w->style & 0xF) == 1) def_id = (uint32_t)w->id;  /* BS_DEFPUSHBUTTON */
    }
    send_msg(c, d, WM_INITDIALOG, focus ? focus->hwnd : 0, param);
    d = win_of(hdlg);
    if (d && !d->dlg_ended) {
        window *b = dlg_item(hdlg, def_id);
        char line[384];
        int n = snprintf(line, sizeof line, "x2 user32: dialog \"%s\" has no input; pressing default button %u\n", d->title, def_id);
        if (n > 0) x2_win64_proc()->std_write(2, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
        send_msg(c, d, WM_COMMAND, def_id & 0xFFFF, b ? b->hwnd : 0);
        d = win_of(hdlg);
    }
    if (!d || !d->dlg_ended) die("dialog still open after its default button (real input needed)");
    uint64_t result = d->dlg_result;
    destroy_window(c, d);
    x2_hle_return(c, result);
}

/* ---- Displays ---- */
static void h_MonitorFromWindow(CPU *c) { x2_hle_return(c, X2_HMONITOR_PRIMARY); }

/* GetMonitorInfoA(hmon, MONITORINFO(EX)A *): cbSize@0 rcMonitor@4 rcWork@20 dwFlags@36 [szDevice[32]@40] */
static void h_GetMonitorInfoA(CPU *c)
{
    uint64_t mi = c->rdx;
    if (c->rcx != X2_HMONITOR_PRIMARY || !mi) { x2_hle_return(c, 0); return; }
    uint32_t size = rd32(mi);
    if (size != 40 && size != 72) { x2_hle_return(c, 0); return; }
    const x2_display_mode *d = x2_gfx_display();
    write_rect(mi + 4, 0, 0, (int32_t)d->width, (int32_t)d->height);
    write_rect(mi + 20, 0, 0, (int32_t)d->width, (int32_t)d->height);
    wr32(mi + 36, 1);                                  /* MONITORINFOF_PRIMARY */
    if (size == 72) {
        memset((void *)(uintptr_t)(mi + 40), 0, 32);
        memcpy((void *)(uintptr_t)(mi + 40), "\\\\.\\DISPLAY1", 12);
    }
    x2_hle_return(c, 1);
}

/* EnumDisplaySettingsA(device, mode, DEVMODEA *): dmDeviceName@0 dmSize@36 dmFields@40 dmBitsPerPel@104
 * dmPelsWidth@108 dmPelsHeight@112 dmDisplayFlags@116 dmDisplayFrequency@120 */
static void h_EnumDisplaySettingsA(CPU *c)
{
    int32_t mode = (int32_t)c->rdx;
    uint64_t dm = c->r8;
    if (!dm) { x2_hle_return(c, 0); return; }
    if (c->rcx && strcmp((const char *)(uintptr_t)c->rcx, "\\\\.\\DISPLAY1")) { x2_hle_return(c, 0); return; }
    const x2_display_mode *d = x2_gfx_display();
    uint32_t w = d->width, h = d->height;
    if (mode >= 0) {
        uint32_t modes[32][2], n = x2_gfx_mode_list(modes, 32);
        if ((uint32_t)mode >= n) { x2_hle_return(c, 0); return; }
        w = modes[mode][0];
        h = modes[mode][1];
    } else if (mode != -1 && mode != -2) {             /* ENUM_CURRENT_SETTINGS / ENUM_REGISTRY_SETTINGS */
        x2_hle_return(c, 0);
        return;
    }
    uint16_t size = (uint16_t)rd32(dm + 36);
    memset((void *)(uintptr_t)dm, 0, size >= 124 ? size : 156);
    memcpy((void *)(uintptr_t)dm, "\\\\.\\DISPLAY1", 12);
    wr16(dm + 32, 0x0401);                             /* DM_SPECVERSION */
    wr16(dm + 36, size >= 124 ? size : 156);
    wr32(dm + 40, 0x40000u | 0x80000u | 0x100000u | 0x200000u | 0x400000u);
    wr32(dm + 104, 32);
    wr32(dm + 108, w);
    wr32(dm + 112, h);
    wr32(dm + 120, d->refresh_hz);
    x2_hle_return(c, 1);
}

/* SystemParametersInfoA(action, param, pv, winini): work area, sticky/toggle/filter keys, the screen saver switch */
static uint8_t g_sticky[8], g_toggle[8], g_filter[24];

static void h_SystemParametersInfoA(CPU *c)
{
    uint32_t action = (uint32_t)c->rcx;
    uint64_t pv = c->r8;
    const x2_display_mode *d = x2_gfx_display();
    switch (action) {
    case 0x0030:                                       /* SPI_GETWORKAREA */
        if (!pv) break;
        write_rect(pv, 0, 0, (int32_t)d->width, (int32_t)d->height);
        x2_hle_return(c, 1);
        return;
    case 0x0010: if (pv) wr32(pv, 0); x2_hle_return(c, 1); return;   /* SPI_GETSCREENSAVEACTIVE */
    case 0x0011: x2_hle_return(c, 1); return;                        /* SPI_SETSCREENSAVEACTIVE */
    case 0x003A: case 0x0034: case 0x0032: {           /* SPI_GET{STICKY,TOGGLE,FILTER}KEYS */
        uint8_t *src = action == 0x3A ? g_sticky : action == 0x34 ? g_toggle : g_filter;
        uint32_t size = action == 0x32 ? 24 : 8;
        if (!pv || rd32(pv) != size) break;
        memcpy((void *)(uintptr_t)(pv + 4), src + 4, size - 4);
        x2_hle_return(c, 1);
        return;
    }
    case 0x003B: case 0x0035: case 0x0033: {           /* SPI_SET{STICKY,TOGGLE,FILTER}KEYS */
        uint8_t *dst = action == 0x3B ? g_sticky : action == 0x35 ? g_toggle : g_filter;
        uint32_t size = action == 0x33 ? 24 : 8;
        if (!pv || rd32(pv) != size) break;
        memcpy(dst, (const void *)(uintptr_t)pv, size);
        x2_hle_return(c, 1);
        return;
    }
    default: {
        char what[64];
        snprintf(what, sizeof what, "SystemParametersInfoA(%#x)", action);
        die(what);
    }
    }
    x2_win64_set_last_error(87);
    x2_hle_return(c, 0);
}

/* ---- Cursor ---- */
static void h_LoadCursorA(CPU *c) { x2_hle_return(c, 0x10000ull + (c->rdx & 0xFFFF)); }
static void h_SetCursor(CPU *c) { uint64_t old = g_cursor; g_cursor = c->rcx; x2_hle_return(c, old); }

static void h_ShowCursor(CPU *c)
{
    g_cursor_count += (uint32_t)c->rcx ? 1 : -1;
    x2_hle_return(c, (uint64_t)(uint32_t)g_cursor_count);
}

static void trace_cursor(const char *what, int32_t a, int32_t b, int32_t r, int32_t d)
{
    static unsigned count[3];
    const char *trace = getenv("X2_INPUT_TRACE");
    unsigned i = what[0] == 'G' ? 0 : what[0] == 'S' ? 1 : 2;
    if (trace && trace[0] == '1' && count[i]++ < 4) fprintf(stderr, "x2 cursor: %s %d,%d %d,%d\n", what, a, b, r, d);
}

static void h_GetCursorPos(CPU *c)
{
    trace_cursor("GetCursorPos", g_cursor_x, g_cursor_y, 0, 0);
    if (!c->rcx) { x2_hle_return(c, 0); return; }
    wr32(c->rcx, (uint32_t)g_cursor_x);
    wr32(c->rcx + 4, (uint32_t)g_cursor_y);
    x2_hle_return(c, 1);
}

/* The ClipCursor rectangle (right and bottom edges exclusive); the whole primary display when unset */
static int g_clipped;
static int32_t g_clip[4];
static void clamp_cursor(void)
{
    const x2_display_mode *d = x2_gfx_display();
    int32_t l = g_clipped ? g_clip[0] : 0, t = g_clipped ? g_clip[1] : 0;
    int32_t r = g_clipped ? g_clip[2] : (int32_t)d->width, b = g_clipped ? g_clip[3] : (int32_t)d->height;
    if (g_cursor_x >= r) g_cursor_x = r - 1;
    if (g_cursor_y >= b) g_cursor_y = b - 1;
    if (g_cursor_x < l) g_cursor_x = l;
    if (g_cursor_y < t) g_cursor_y = t;
}

static void h_SetCursorPos(CPU *c)
{
    u_lock();
    g_cursor_x = (int32_t)c->rcx;
    g_cursor_y = (int32_t)c->rdx;
    clamp_cursor();
    u_unlock();
    trace_cursor("SetCursorPos", (int32_t)c->rcx, (int32_t)c->rdx, g_cursor_x, g_cursor_y);
    x2_hle_return(c, 1);
}

/* ClipCursor(const RECT *): NULL removes the limit */
static void h_ClipCursor(CPU *c)
{
    u_lock();
    g_clipped = c->rcx != 0;
    if (g_clipped)
        for (int i = 0; i < 4; i++) g_clip[i] = (int32_t)rd32(c->rcx + 4ull * i);
    if (g_clipped && (g_clip[2] <= g_clip[0] || g_clip[3] <= g_clip[1])) g_clipped = 0;
    clamp_cursor();
    u_unlock();
    trace_cursor("ClipCursor", g_clip[0], g_clip[1], g_clipped ? g_clip[2] : 0, g_clipped ? g_clip[3] : 0);
    x2_hle_return(c, 1);
}
static void h_SetCapture(CPU *c) { uint64_t old = g_capture; g_capture = c->rcx; x2_hle_return(c, old); }
static void h_ReleaseCapture(CPU *c) { g_capture = 0; x2_hle_return(c, 1); }

/* ---- Keyboard layout (US) ---- */
/* VK -> scan code (set 1, extended keys without E0) */
static const uint8_t VK_SCAN[256] = {
    [0x1B] = 0x01, ['1'] = 0x02, ['2'] = 0x03, ['3'] = 0x04, ['4'] = 0x05, ['5'] = 0x06, ['6'] = 0x07,
    ['7'] = 0x08, ['8'] = 0x09, ['9'] = 0x0A, ['0'] = 0x0B, [0xBD] = 0x0C, [0xBB] = 0x0D, [0x08] = 0x0E,
    [0x09] = 0x0F, ['Q'] = 0x10, ['W'] = 0x11, ['E'] = 0x12, ['R'] = 0x13, ['T'] = 0x14, ['Y'] = 0x15,
    ['U'] = 0x16, ['I'] = 0x17, ['O'] = 0x18, ['P'] = 0x19, [0xDB] = 0x1A, [0xDD] = 0x1B, [0x0D] = 0x1C,
    [0x11] = 0x1D, [0xA2] = 0x1D, [0xA3] = 0x1D, ['A'] = 0x1E, ['S'] = 0x1F, ['D'] = 0x20, ['F'] = 0x21,
    ['G'] = 0x22, ['H'] = 0x23, ['J'] = 0x24, ['K'] = 0x25, ['L'] = 0x26, [0xBA] = 0x27, [0xDE] = 0x28,
    [0xC0] = 0x29, [0x10] = 0x2A, [0xA0] = 0x2A, [0xDC] = 0x2B, ['Z'] = 0x2C, ['X'] = 0x2D, ['C'] = 0x2E,
    ['V'] = 0x2F, ['B'] = 0x30, ['N'] = 0x31, ['M'] = 0x32, [0xBC] = 0x33, [0xBE] = 0x34, [0xBF] = 0x35,
    [0xA1] = 0x36, [0x6A] = 0x37, [0x12] = 0x38, [0xA4] = 0x38, [0xA5] = 0x38, [0x20] = 0x39, [0x14] = 0x3A,
    [0x70] = 0x3B, [0x71] = 0x3C, [0x72] = 0x3D, [0x73] = 0x3E, [0x74] = 0x3F, [0x75] = 0x40, [0x76] = 0x41,
    [0x77] = 0x42, [0x78] = 0x43, [0x79] = 0x44, [0x90] = 0x45, [0x91] = 0x46, [0x67] = 0x47, [0x68] = 0x48,
    [0x69] = 0x49, [0x6D] = 0x4A, [0x64] = 0x4B, [0x65] = 0x4C, [0x66] = 0x4D, [0x6B] = 0x4E, [0x61] = 0x4F,
    [0x62] = 0x50, [0x63] = 0x51, [0x60] = 0x52, [0x6E] = 0x53, [0xE2] = 0x56, [0x7A] = 0x57, [0x7B] = 0x58,
    [0x24] = 0x47, [0x26] = 0x48, [0x21] = 0x49, [0x25] = 0x4B, [0x0C] = 0x4C, [0x27] = 0x4D, [0x23] = 0x4F,
    [0x28] = 0x50, [0x22] = 0x51, [0x2D] = 0x52, [0x2E] = 0x53, [0x6F] = 0x35, [0x5B] = 0x5B, [0x5C] = 0x5C,
    [0x5D] = 0x5D, [0x13] = 0x45,
};
/* Scan code -> VK: the keypad maps to the navigation keys it has with NumLock off */
static uint8_t scan_vk(uint32_t scan)
{
    static const uint8_t nav[] = { 0x24, 0x26, 0x21, 0x6D, 0x25, 0x0C, 0x27, 0x6B, 0x23, 0x28, 0x22, 0x2D, 0x2E };
    if (scan >= 0x47 && scan <= 0x53) return nav[scan - 0x47];
    static const uint8_t first[] = { 0x1B, '1','2','3','4','5','6','7','8','9','0', 0xBD, 0xBB, 0x08, 0x09,
        'Q','W','E','R','T','Y','U','I','O','P', 0xDB, 0xDD, 0x0D, 0x11, 'A','S','D','F','G','H','J','K','L',
        0xBA, 0xDE, 0xC0, 0x10, 0xDC, 'Z','X','C','V','B','N','M', 0xBC, 0xBE, 0xBF, 0x10, 0x6A, 0x12, 0x20,
        0x14, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x90, 0x91 };
    if (scan >= 0x01 && scan <= 0x46) return first[scan - 1];
    if (scan == 0x56) return 0xE2;
    if (scan == 0x57) return 0x7A;
    if (scan == 0x58) return 0x7B;
    return 0;
}

/* VK -> character without modifiers (MAPVK_VK_TO_CHAR semantics: letters in upper case) */
static uint16_t vk_char(uint32_t vk, int shift)
{
    if (vk >= 'A' && vk <= 'Z') return (uint16_t)(shift ? vk : vk + 32);
    if (vk >= '0' && vk <= '9') return shift ? (uint16_t)")!@#$%^&*("[vk - '0'] : (uint16_t)vk;
    if (vk >= 0x60 && vk <= 0x69) return (uint16_t)('0' + vk - 0x60);
    switch (vk) {
    case 0x20: return ' ';
    case 0x0D: return '\r';
    case 0x08: return 8;
    case 0x09: return 9;
    case 0x1B: return 27;
    case 0x6A: return '*';
    case 0x6B: return '+';
    case 0x6D: return '-';
    case 0x6E: return '.';
    case 0x6F: return '/';
    case 0xBA: return shift ? ':' : ';';
    case 0xBB: return shift ? '+' : '=';
    case 0xBC: return shift ? '<' : ',';
    case 0xBD: return shift ? '_' : '-';
    case 0xBE: return shift ? '>' : '.';
    case 0xBF: return shift ? '?' : '/';
    case 0xC0: return shift ? '~' : '`';
    case 0xDB: return shift ? '{' : '[';
    case 0xDC: return shift ? '|' : '\\';
    case 0xDD: return shift ? '}' : ']';
    case 0xDE: return shift ? '"' : '\'';
    default: return 0;
    }
}

/* Extended keys: arrows, the six editing keys, right Ctrl/Alt, keypad divide, Win, Apps */
static int is_extended_vk(uint32_t vk)
{
    switch (vk) {
    case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: case 0x28:
    case 0x2D: case 0x2E: case 0xA3: case 0xA5: case 0x6F: case 0x5B: case 0x5C: case 0x5D:
        return 1;
    default:
        return 0;
    }
}

static void h_GetKeyboardLayout(CPU *c) { x2_hle_return(c, 0x04090409ull); }

/* Host input (scripts, key tables) takes the set 1 scan code and extended-key flag for a VK */
uint16_t x2_win64_vk_scan(uint32_t vk, int *extended)
{
    *extended = vk < 256 && is_extended_vk(vk);
    return vk < 256 ? VK_SCAN[vk] : 0;
}

/* MapVirtualKeyExA(code, type, hkl) */
static void h_MapVirtualKeyExA(CPU *c)
{
    uint32_t code = (uint32_t)c->rcx, type = (uint32_t)c->rdx;
    uint32_t r = 0;
    switch (type) {
    case 0: r = code < 256 ? VK_SCAN[code] : 0; break;                       /* MAPVK_VK_TO_VSC */
    case 1: r = scan_vk(code & 0xFF); break;                                 /* MAPVK_VSC_TO_VK */
    case 2: {                                                                /* MAPVK_VK_TO_CHAR */
        uint16_t ch = code < 256 ? vk_char(code, 0) : 0;
        r = code >= 'A' && code <= 'Z' ? code : ch;
        break;
    }
    case 3:                                                                  /* MAPVK_VSC_TO_VK_EX */
        r = (code & 0xFF) == 0x2A ? 0xA0 : (code & 0xFF) == 0x36 ? 0xA1 : (code & 0xFF) == 0x1D ? 0xA2 :
            (code & 0xFF) == 0x38 ? 0xA4 : scan_vk(code & 0xFF);
        break;
    case 4:                                                                  /* MAPVK_VK_TO_VSC_EX: extended keys carry the 0xE0 prefix */
        r = code < 256 ? VK_SCAN[code] : 0;
        if (r && is_extended_vk(code)) r |= 0xE000;
        break;
    default: {
        char what[64];
        snprintf(what, sizeof what, "mapping type %u of MapVirtualKeyExA", type);
        die(what);
    }
    }
    x2_hle_return(c, r);
}

/* ToUnicodeEx(vk, scan, keystate[256], buf, cch, flags, hkl): returns the number of characters written */
static void h_ToUnicodeEx(CPU *c)
{
    uint32_t vk = (uint32_t)c->rcx, scan = (uint32_t)c->rdx;
    uint64_t ks = c->r8, buf = c->r9;
    int32_t cap = (int32_t)x2_arg(c, 4);
    if ((scan & 0x8000) || !ks || !buf || cap <= 0 || vk >= 256) { x2_hle_return(c, 0); return; }
    uint8_t shift = rd8(ks + 0x10) & 0x80, caps = rd8(ks + 0x14) & 1;
    uint8_t ctrl = rd8(ks + 0x11) & 0x80, alt = rd8(ks + 0x12) & 0x80;
    uint16_t ch;
    if (ctrl && alt) ch = 0;                                   /* the US layout has no AltGr characters */
    else if (ctrl) ch = vk >= 'A' && vk <= 'Z' ? (uint16_t)(vk - 'A' + 1) : 0;
    else {
        int up = shift != 0;
        if (vk >= 'A' && vk <= 'Z' && caps) up = !up;
        ch = vk_char(vk, up);
    }
    if (!ch) { x2_hle_return(c, 0); return; }
    wr16(buf, ch);
    if (cap > 1) wr16(buf + 2, 0);
    x2_hle_return(c, 1);
}

/* ---- Raw input ----
 * Host threads deliver keyboard and mouse events through x2_win64_raw_key / x2_win64_raw_mouse: an x64-layout RAWINPUT record is built
 * and WM_INPUT posted to the registered target window (the first visible top-level window if none), with the record handle in lParam.
 * RAWINPUTHEADER, 24 bytes: dwType@0 dwSize@4 hDevice@8 wParam@16.
 * RAWMOUSE, 24 bytes: usFlags@0 usButtonFlags@4 usButtonData@6 ulRawButtons@8 lLastX@12 lLastY@16 ulExtraInformation@20.
 * RAWKEYBOARD, 16 bytes: MakeCode@0 Flags@2 Reserved@4 VKey@6 Message@8 ExtraInformation@12. */
#define WM_INPUT 0x00FF
#define RAW_HANDLE_BASE 0x00A0000000000000ull
enum { RAW_RING = 512 };
static struct { uint64_t seq; uint32_t size; uint8_t data[48]; } g_raw[RAW_RING];
static uint64_t g_raw_seq;
static struct { int registered; uint32_t flags; uint64_t target; } g_raw_devices[2];   /* 0 mouse, 1 keyboard */
static uint8_t g_key_down[256];
static uint16_t g_mouse_keys;   /* MK_LBUTTON 1, MK_RBUTTON 2, MK_MBUTTON 0x10 */

/* RegisterRawInputDevices(const RAWINPUTDEVICE *, count, cbSize): usUsagePage@0 usUsage@2 dwFlags@4 hwndTarget@8 */
static void h_RegisterRawInputDevices(CPU *c)
{
    uint64_t list = c->rcx;
    uint32_t count = (uint32_t)c->rdx, size = (uint32_t)c->r8;
    if (!list || !count || size != 16) { x2_win64_set_last_error(87); x2_hle_return(c, 0); return; }
    u_lock();
    for (uint32_t i = 0; i < count; i++) {
        uint64_t d = list + 16ull * i;
        uint16_t page = rd16(d), usage = rd16(d + 2);
        uint32_t flags = rd32(d + 4);
        int kind = page == 1 && usage == 2 ? 0 : page == 1 && usage == 6 ? 1 : -1;
        if (kind < 0) continue;                                   /* other HID usages have no host device */
        g_raw_devices[kind].registered = !(flags & 1);            /* RIDEV_REMOVE */
        g_raw_devices[kind].flags = flags & 1 ? 0 : flags;
        g_raw_devices[kind].target = rd64(d + 8);
        const char *trace = getenv("X2_INPUT_TRACE");
        if (trace && trace[0] == '1')
            fprintf(stderr, "x2 rawinput: register %s flags=0x%x target=%#llx\n", kind ? "keyboard" : "mouse", flags,
                    (unsigned long long)g_raw_devices[kind].target);
    }
    u_unlock();
    x2_hle_return(c, 1);
}

static void post_raw(int kind, const uint8_t *body, uint32_t body_size)
{
    u_lock();
    if (!g_raw_devices[kind].registered) { u_unlock(); return; }
    uint64_t hwnd = g_raw_devices[kind].target;
    window *w = hwnd ? win_of(hwnd) : NULL;
    for (uint32_t i = 0; !w && i < MAX_WINDOWS; i++)
        if (g_windows[i].used && g_windows[i].visible && !g_windows[i].parent) w = &g_windows[i];
    if (!w) { u_unlock(); return; }
    uint64_t seq = ++g_raw_seq;
    uint32_t slot = (uint32_t)(seq % RAW_RING), size = 24 + body_size;
    memset(g_raw[slot].data, 0, sizeof g_raw[slot].data);
    uint32_t type = (uint32_t)kind;
    uint64_t device = 1 + (uint64_t)kind;
    memcpy(g_raw[slot].data, &type, 4); memcpy(g_raw[slot].data + 4, &size, 4); memcpy(g_raw[slot].data + 8, &device, 8);
    memcpy(g_raw[slot].data + 24, body, body_size);
    g_raw[slot].size = size; g_raw[slot].seq = seq;
    uint32_t tid = w->owner_tid; hwnd = w->hwnd;
    u_unlock();
    post_msg(tid, hwnd, WM_INPUT, 0, RAW_HANDLE_BASE + seq);   /* wParam RIM_INPUT */
}

/* Without RIDEV_NOLEGACY (0x30) Windows also produces the ordinary keyboard and
 * mouse messages, moves the cursor and keeps the key state, as for any input
 * that is not registered for raw delivery. The keyboard goes to the first
 * visible top-level window, the mouse to the capture window if one is set. */
static window *input_window(int mouse)
{
    window *w = mouse && g_capture ? win_of(g_capture) : NULL;
    for (uint32_t i = 0; !w && i < MAX_WINDOWS; i++)
        if (g_windows[i].used && g_windows[i].visible && !g_windows[i].parent) w = &g_windows[i];
    return w;
}

static void legacy_mouse(int32_t dx, int32_t dy, uint16_t button_flags, int16_t wheel)
{
    static const struct { uint16_t raw; uint32_t message; uint16_t key; } buttons[] = {
        { 0x0001, 0x0201, 0x01 }, { 0x0002, 0x0202, 0x01 }, { 0x0004, 0x0204, 0x02 },
        { 0x0008, 0x0205, 0x02 }, { 0x0010, 0x0207, 0x10 }, { 0x0020, 0x0208, 0x10 },
    };
    u_lock();
    window *w = input_window(1);
    g_cursor_x += dx; g_cursor_y += dy; clamp_cursor();
    int32_t x = g_cursor_x, y = g_cursor_y;
    uint32_t tid = w ? w->owner_tid : 0; uint64_t hwnd = w ? w->hwnd : 0;
    int32_t cx = w ? x - w->x : 0, cy = w ? y - w->y : 0;
    u_unlock();
    if (!hwnd) return;
    if (dx || dy) post_msg(tid, hwnd, 0x0200, g_mouse_keys, make_lparam(cx, cy));        /* WM_MOUSEMOVE */
    for (unsigned i = 0; i < sizeof buttons / sizeof *buttons; i++) {
        if (!(button_flags & buttons[i].raw)) continue;
        if (buttons[i].message & 1) g_mouse_keys |= buttons[i].key; else g_mouse_keys &= (uint16_t)~buttons[i].key;
        post_msg(tid, hwnd, buttons[i].message, g_mouse_keys, make_lparam(cx, cy));
    }
    if (button_flags & 0x0400)                                                           /* WM_MOUSEWHEEL: screen coordinates */
        post_msg(tid, hwnd, 0x020A, (uint64_t)(uint16_t)wheel << 16 | g_mouse_keys, make_lparam(x, y));
}

static void legacy_key(uint16_t vkey, uint16_t make_code, int extended, int down)
{
    window *w;
    u_lock();
    w = input_window(0);
    uint32_t tid = w ? w->owner_tid : 0; uint64_t hwnd = w ? w->hwnd : 0;
    int was_down = g_key_down[vkey & 0xFF];
    g_key_down[vkey & 0xFF] = (uint8_t)down;
    int alt = g_key_down[0x12];
    u_unlock();
    if (!hwnd) return;
    /* lParam: repeat count 1, scan code, extended key, Alt context, previous state, transition state */
    uint64_t lp = 1u | (uint32_t)(make_code & 0xFF) << 16 | (extended ? 1u << 24 : 0) | (alt ? 1u << 29 : 0) |
                  (was_down ? 1u << 30 : 0) | (down ? 0 : 1u << 31);
    uint32_t message = (alt || vkey == 0x12) ? (down ? 0x0104u : 0x0105u) : (down ? 0x0100u : 0x0101u);
    post_msg(tid, hwnd, message, vkey, lp);
}

void x2_win64_raw_mouse(int32_t dx, int32_t dy, uint16_t button_flags, int16_t wheel)
{
    uint8_t m[24] = { 0 };
    memcpy(m + 4, &button_flags, 2); memcpy(m + 6, &wheel, 2);
    memcpy(m + 12, &dx, 4); memcpy(m + 16, &dy, 4);
    post_raw(0, m, sizeof m);
    if (!(g_raw_devices[0].registered && (g_raw_devices[0].flags & 0x30) == 0x30)) legacy_mouse(dx, dy, button_flags, wheel);
}

void x2_win64_raw_key(uint16_t vkey, uint16_t make_code, int extended, int down)
{
    uint8_t k[16] = { 0 };
    uint16_t flags = (uint16_t)((down ? 0 : 1) | (extended ? 2 : 0));   /* RI_KEY_BREAK, RI_KEY_E0 */
    uint32_t message = down ? 0x0100u : 0x0101u;                        /* WM_KEYDOWN / WM_KEYUP */
    memcpy(k, &make_code, 2); memcpy(k + 2, &flags, 2); memcpy(k + 6, &vkey, 2); memcpy(k + 8, &message, 4);
    post_raw(1, k, sizeof k);
    if (!(g_raw_devices[1].registered && (g_raw_devices[1].flags & 0x30) == 0x30)) legacy_key(vkey, make_code, extended, down);
}

/* GetRawInputData(hRawInput, command, data, *size, cbSizeHeader): RID_INPUT 0x10000003, RID_HEADER 0x10000005 */
static void h_GetRawInputData(CPU *c)
{
    uint64_t handle = c->rcx, data = c->r8, psize = c->r9;
    uint32_t command = (uint32_t)c->rdx, header = (uint32_t)x2_arg(c, 4);
    if (header != 24 || !psize || (command != 0x10000003u && command != 0x10000005u)) {
        x2_win64_set_last_error(87); x2_hle_return(c, 0xFFFFFFFFu); return;
    }
    uint8_t record[48]; uint32_t size = 0;
    u_lock();
    if (handle > RAW_HANDLE_BASE) {
        uint64_t seq = handle - RAW_HANDLE_BASE;
        uint32_t slot = (uint32_t)(seq % RAW_RING);
        if (g_raw[slot].seq == seq) { size = g_raw[slot].size; memcpy(record, g_raw[slot].data, size); }
    }
    u_unlock();
    if (!size) { x2_win64_set_last_error(6); x2_hle_return(c, 0xFFFFFFFFu); return; }   /* the handle is invalid or already overwritten */
    if (command == 0x10000005u) size = 24;
    if (!data) { wr32(psize, size); x2_hle_return(c, 0); return; }
    if (rd32(psize) < size) { x2_win64_set_last_error(122); x2_hle_return(c, 0xFFFFFFFFu); return; }
    memcpy((void *)(uintptr_t)data, record, size);
    static uint32_t delivered;
    const char *trace = getenv("X2_INPUT_TRACE");
    if (trace && trace[0] == '1' && (++delivered == 1 || delivered % 50 == 0))
        fprintf(stderr, "x2 rawinput: GetRawInputData delivered %u records (last type %u)\n", delivered, record[0]);
    x2_hle_return(c, size);
}

/* ---- Hooks, clipboard ---- */

static void h_SetWindowsHookExA(CPU *c) { x2_hle_return(c, 0x7000ull + g_hook_next++); }
static void h_UnhookWindowsHookEx(CPU *c) { x2_hle_return(c, 1); }
static void h_CallNextHookEx(CPU *c) { x2_hle_return(c, 0); }

static void h_OpenClipboard(CPU *c) { x2_hle_return(c, 1); }
static void h_CloseClipboard(CPU *c) { x2_hle_return(c, 1); }
static void h_EmptyClipboard(CPU *c) { x2_hle_return(c, 1); }
static void h_GetClipboardData(CPU *c) { x2_hle_return(c, 0); }
static void h_SetClipboardData(CPU *c) { x2_hle_return(c, c->rdx); }

/* ---- Message boxes: the content goes to standard error, and the default button is returned ---- */
static uint64_t message_box_result(uint32_t type)
{
    static const uint8_t buttons[7][3] = {
        { 1, 0, 0 }, { 1, 2, 0 }, { 3, 4, 5 }, { 6, 7, 2 }, { 6, 7, 0 }, { 4, 2, 0 }, { 2, 10, 11 },
    };
    uint32_t kind = type & 0xF, def = (type >> 8) & 0xF;
    if (kind > 6) kind = 0;
    if (def > 2 || !buttons[kind][def]) def = 0;
    return buttons[kind][def];
}

static void message_box(CPU *c, const char *caption, const char *text, uint32_t type)
{
    char line[2048];
    int n = snprintf(line, sizeof line, "x2 MessageBox [%s] %s\n", caption ? caption : "", text ? text : "");
    if (n > 0) x2_win64_proc()->std_write(2, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
    x2_hle_return(c, message_box_result(type));
}

static void h_MessageBoxA(CPU *c)
{
    message_box(c, c->r8 ? (const char *)(uintptr_t)c->r8 : NULL,
                c->rdx ? (const char *)(uintptr_t)c->rdx : NULL, (uint32_t)c->r9);
}

static void h_MessageBoxW(CPU *c)
{
    char text[1500] = "", caption[256] = "";
    if (c->rdx) x2_utf16_to_utf8(c->rdx, -1, text, sizeof text);
    if (c->r8) x2_utf16_to_utf8(c->r8, -1, caption, sizeof caption);
    text[sizeof text - 1] = caption[sizeof caption - 1] = 0;
    message_box(c, caption, text, (uint32_t)c->r9);
}

/* ---- W entry points and desktop/system queries ---- */
static void h_GetDesktopWindow(CPU *c) { x2_hle_return(c, desktop_window()); }
static void h_GetForegroundWindow(CPU *c) { x2_hle_return(c, g_active_hwnd); }
static void h_GetActiveWindow(CPU *c) { x2_hle_return(c, g_active_hwnd); }

/* Window relationships.  Windows here are top-level and have no children or
 * owned popups, and the Z order holds the active window on top. */
static void h_GetTopWindow(CPU *c)
{
    /* NULL asks for the top of the top-level Z order; a window has no children. */
    x2_hle_return(c, c->rcx ? 0 : g_active_hwnd);
}

/* GetWindow(hwnd, cmd): GW_HWNDFIRST 0, GW_HWNDLAST 1, GW_HWNDNEXT 2,
 * GW_HWNDPREV 3, GW_OWNER 4, GW_CHILD 5, GW_ENABLEDPOPUP 6. */
static void h_GetWindow(CPU *c)
{
    window *w = win_of(c->rcx);
    uint32_t cmd = (uint32_t)c->rdx;
    if (!w) { x2_win64_set_last_error(1400); x2_hle_return(c, 0); return; }
    if (cmd > 6) { x2_win64_set_last_error(87); x2_hle_return(c, 0); return; }
    x2_hle_return(c, cmd <= 1 ? g_active_hwnd : 0);
}

/* GetWindowThreadProcessId(hwnd, *pid): the creating thread's id. */
static void h_GetWindowThreadProcessId(CPU *c)
{
    window *w = win_of(c->rcx);
    if (!w) { x2_win64_set_last_error(1400); x2_hle_return(c, 0); return; }
    if (c->rdx) wr32(c->rdx, x2_win64_process_id());
    x2_hle_return(c, w->owner_tid);
}

static void h_SetActiveWindow(CPU *c)
{
    uint64_t old = g_active_hwnd;
    if (win_of(c->rcx)) g_active_hwnd = c->rcx;
    x2_hle_return(c, old);
}

static void h_SetForegroundWindow(CPU *c)
{
    if (win_of(c->rcx)) g_active_hwnd = c->rcx;
    x2_hle_return(c, 1);
}
static void h_SetFocus(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_UpdateWindow(CPU *c) { x2_hle_return(c, 1); }

static uint32_t g_timer_next = 0x400;
static void h_SetTimer(CPU *c)
{
    uint64_t id = c->rdx;
    if (!id) id = g_timer_next++;
    x2_hle_return(c, id);
}
static void h_KillTimer(CPU *c) { (void)c; x2_hle_return(c, 1); }

static void h_GetSystemMetrics(CPU *c)
{
    int n = (int)(uint32_t)c->rcx;
    const x2_display_mode *d = x2_gfx_display();
    uint64_t r = 0;
    switch (n) {
    case 0: case 16: case 78: r = d->width; break;      /* CXSCREEN / CXFULLSCREEN / CXVIRTUALSCREEN */
    case 1: case 17: case 79: r = d->height; break;     /* CYSCREEN / CYFULLSCREEN / CYVIRTUALSCREEN */
    case 4: r = 23; break;                              /* CYCAPTION */
    case 11: case 12: r = 32; break;                    /* CXICON / CYICON */
    case 13: case 14: r = 32; break;                    /* CXCURSOR / CYCURSOR */
    case 19: r = 1; break;                              /* MOUSEPRESENT */
    case 28: case 29: r = 112; break;                   /* CXMIN / CYMIN */
    case 30: case 31: r = 160; break;                   /* CXMAXTRACK / CYMAXTRACK */
    default: break;
    }
    x2_hle_return(c, r);
}

static void h_FindWindowW(CPU *c)
{
    char cls[128], title[256];
    cls[0] = title[0] = 0;
    if (c->rcx >= 0x10000) x2_utf16_to_utf8(c->rcx, -1, cls, sizeof cls);
    if (c->rdx >= 0x10000) x2_utf16_to_utf8(c->rdx, -1, title, sizeof title);
    cls[sizeof cls - 1] = title[sizeof title - 1] = 0;
    int k = cls[0] ? find_class_name(cls) : -1;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        window *w = &g_windows[i];
        if (!w->used || (k >= 0 && (int)w->cls != k)) continue;
        if (title[0] && !ieq(w->title, title)) continue;
        x2_hle_return(c, w->hwnd);
        return;
    }
    x2_hle_return(c, 0);
}

static void h_GetDC(CPU *c) { (void)c; x2_hle_return(c, 0x00DC0000ull); }
static void h_GetAsyncKeyState(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_GetKeyState(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_GetKeyboardState(CPU *c)
{
    if (c->rcx) memset((void *)(uintptr_t)c->rcx, 0, 256);
    x2_hle_return(c, 1);
}
static void h_GetProcessWindowStation(CPU *c) { x2_hle_return(c, 0x00F00000ull); }

static void h_GetUserObjectInformationW(CPU *c)
{
    uint64_t info = c->r8, needed = x2_arg(c, 4);
    uint32_t len = (uint32_t)c->r9;
    int index = (int)(uint32_t)c->rdx;
    const char *s = index == 2 ? "WinSta0" : index == 1 ? "WindowStation" : NULL;
    if (!s) { if (needed) wr32(needed, 0); x2_hle_return(c, 0); return; }
    uint32_t bytes = (uint32_t)(strlen(s) + 1) * 2, n = 0;
    if (info && len >= bytes) {
        x2_utf8_to_utf16(s, -1, info, len / 2);
        n = bytes;
    }
    if (needed) wr32(needed, n ? n : bytes);
    x2_hle_return(c, n ? 1 : 0);
}

static void h_LoadIconW(CPU *c) { (void)c; x2_hle_return(c, 0x10000ull + (c->rdx & 0xFFFF)); }
static void h_LoadCursorW(CPU *c) { x2_hle_return(c, 0x10000ull + (c->rdx & 0xFFFF)); }

static void h_PostMessageW(CPU *c)
{
    window *w = win_of(c->rcx);
    uint32_t tid = w ? w->owner_tid : x2_win64_thread_id();
    post_msg(tid, c->rcx, (uint32_t)c->rdx, c->r8, c->r9);
    x2_hle_return(c, 1);
}

static void h_DefWindowProcW(CPU *c)
{
    window *w = win_of(c->rcx);
    if ((uint32_t)c->rdx == WM_SETTEXT) {
        if (w && c->r9) {
            w->title[0] = 0;
            x2_utf16_to_utf8(c->r9, -1, w->title, sizeof w->title);
            w->title[sizeof w->title - 1] = 0;
        }
        x2_hle_return(c, 1);
        return;
    }
    h_DefWindowProcA(c);
}

const x2_hle_entry x2_win64_hle_user32[] = {
    { "user32.dll", "RegisterClassExW", h_RegisterClassExW },
    { "user32.dll", "CreateWindowExW", h_CreateWindowExW },
    { "user32.dll", "DefWindowProcW", h_DefWindowProcW },
    { "user32.dll", "DispatchMessageW", h_DispatchMessageA },
    { "user32.dll", "PeekMessageW", h_PeekMessageA },
    { "user32.dll", "GetMessageW", h_GetMessageW },
    { "user32.dll", "PostMessageW", h_PostMessageW },
    { "user32.dll", "GetWindowLongW", h_GetWindowLongW },
    { "user32.dll", "GetWindowLongA", h_GetWindowLongW },
    { "user32.dll", "GetWindowLongPtrA", h_GetWindowLongW },
    { "user32.dll", "GetWindowLongPtrW", h_GetWindowLongW },
    { "user32.dll", "GetTopWindow", h_GetTopWindow },
    { "user32.dll", "GetWindow", h_GetWindow },
    { "user32.dll", "GetWindowThreadProcessId", h_GetWindowThreadProcessId },
    { "user32.dll", "SetWindowLongW", h_SetWindowLongW },
    { "user32.dll", "IsWindow", h_IsWindow },
    { "user32.dll", "IsWindowVisible", h_IsWindowVisible },
    { "user32.dll", "IsWindowEnabled", h_IsWindowEnabled },
    { "user32.dll", "IsWindowUnicode", h_IsWindowUnicode },
    { "user32.dll", "IsIconic", h_IsIconic },
    { "user32.dll", "IsZoomed", h_IsZoomed },
    { "user32.dll", "GetParent", h_GetParent },
    { "user32.dll", "GetDesktopWindow", h_GetDesktopWindow },
    { "user32.dll", "GetForegroundWindow", h_GetForegroundWindow },
    { "user32.dll", "GetActiveWindow", h_GetActiveWindow },
    { "user32.dll", "SetActiveWindow", h_SetActiveWindow },
    { "user32.dll", "SetForegroundWindow", h_SetForegroundWindow },
    { "user32.dll", "SetFocus", h_SetFocus },
    { "user32.dll", "UpdateWindow", h_UpdateWindow },
    { "user32.dll", "SetTimer", h_SetTimer },
    { "user32.dll", "KillTimer", h_KillTimer },
    { "user32.dll", "GetSystemMetrics", h_GetSystemMetrics },
    { "user32.dll", "FindWindowW", h_FindWindowW },
    { "user32.dll", "GetDC", h_GetDC },
    { "user32.dll", "GetAsyncKeyState", h_GetAsyncKeyState },
    { "user32.dll", "GetKeyState", h_GetKeyState },
    { "user32.dll", "GetKeyboardState", h_GetKeyboardState },
    { "user32.dll", "GetProcessWindowStation", h_GetProcessWindowStation },
    { "user32.dll", "GetUserObjectInformationW", h_GetUserObjectInformationW },
    { "user32.dll", "LoadIconW", h_LoadIconW },
    { "user32.dll", "LoadCursorW", h_LoadCursorW },
    { "user32.dll", "RegisterClassExA", h_RegisterClassExA },
    { "user32.dll", "CreateWindowExA", h_CreateWindowExA },
    { "user32.dll", "DestroyWindow", h_DestroyWindow },
    { "user32.dll", "DefWindowProcA", h_DefWindowProcA },
    { "user32.dll", "ShowWindow", h_ShowWindow },
    { "user32.dll", "SetWindowPos", h_SetWindowPos },
    { "user32.dll", "SetWindowLongA", h_SetWindowLongA },
    { "user32.dll", "GetClientRect", h_GetClientRect },
    { "user32.dll", "GetWindowRect", h_GetWindowRect },
    { "user32.dll", "AdjustWindowRect", h_AdjustWindowRect },
    { "user32.dll", "ClientToScreen", h_ClientToScreen },
    { "user32.dll", "ScreenToClient", h_ScreenToClient },
    { "user32.dll", "EnableWindow", h_EnableWindow },
    { "user32.dll", "SetWindowTextA", h_SetWindowTextA },
    { "user32.dll", "SetWindowTextW", h_SetWindowTextW },
    { "user32.dll", "GetWindowTextA", h_GetWindowTextA },
    { "user32.dll", "FlashWindowEx", h_FlashWindowEx },
    { "user32.dll", "SendMessageW", h_SendMessageW },
    { "user32.dll", "PeekMessageA", h_PeekMessageA },
    { "user32.dll", "PostQuitMessage", h_PostQuitMessage },
    { "user32.dll", "DispatchMessageA", h_DispatchMessageA },
    { "user32.dll", "TranslateMessage", h_TranslateMessage },
    { "user32.dll", "GetMessageExtraInfo", h_GetMessageExtraInfo },
    { "user32.dll", "MonitorFromWindow", h_MonitorFromWindow },
    { "user32.dll", "GetMonitorInfoA", h_GetMonitorInfoA },
    { "user32.dll", "EnumDisplaySettingsA", h_EnumDisplaySettingsA },
    { "user32.dll", "SystemParametersInfoA", h_SystemParametersInfoA },
    { "user32.dll", "LoadCursorA", h_LoadCursorA },
    { "user32.dll", "SetCursor", h_SetCursor },
    { "user32.dll", "ShowCursor", h_ShowCursor },
    { "user32.dll", "GetCursorPos", h_GetCursorPos },
    { "user32.dll", "SetCursorPos", h_SetCursorPos },
    { "user32.dll", "ClipCursor", h_ClipCursor },
    { "user32.dll", "SetCapture", h_SetCapture },
    { "user32.dll", "ReleaseCapture", h_ReleaseCapture },
    { "user32.dll", "GetKeyboardLayout", h_GetKeyboardLayout },
    { "user32.dll", "MapVirtualKeyExA", h_MapVirtualKeyExA },
    { "user32.dll", "ToUnicodeEx", h_ToUnicodeEx },
    { "user32.dll", "RegisterRawInputDevices", h_RegisterRawInputDevices },
    { "user32.dll", "GetRawInputData", h_GetRawInputData },
    { "user32.dll", "SetWindowsHookExA", h_SetWindowsHookExA },
    { "user32.dll", "UnhookWindowsHookEx", h_UnhookWindowsHookEx },
    { "user32.dll", "CallNextHookEx", h_CallNextHookEx },
    { "user32.dll", "OpenClipboard", h_OpenClipboard },
    { "user32.dll", "CloseClipboard", h_CloseClipboard },
    { "user32.dll", "EmptyClipboard", h_EmptyClipboard },
    { "user32.dll", "GetClipboardData", h_GetClipboardData },
    { "user32.dll", "SetClipboardData", h_SetClipboardData },
    { "user32.dll", "DialogBoxParamW", h_DialogBoxParamW },
    { "user32.dll", "EndDialog", h_EndDialog },
    { "user32.dll", "GetDlgItem", h_GetDlgItem },
    { "user32.dll", "SendDlgItemMessageA", h_SendDlgItemMessageA },
    { "user32.dll", "CheckDlgButton", h_CheckDlgButton },
    { "user32.dll", "IsDlgButtonChecked", h_IsDlgButtonChecked },
    { "user32.dll", "SetDlgItemTextW", h_SetDlgItemTextW },
    { "user32.dll", "GetDlgItemTextA", h_GetDlgItemTextA },
    { "user32.dll", "SetDlgItemInt", h_SetDlgItemInt },
    { "user32.dll", "GetDlgItemInt", h_GetDlgItemInt },
    { "user32.dll", "MessageBoxA", h_MessageBoxA },
    { "user32.dll", "MessageBoxW", h_MessageBoxW },
    { 0, 0, 0 },
};
