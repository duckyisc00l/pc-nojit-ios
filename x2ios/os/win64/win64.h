/* Windows x64 personality layer: static TLS, threads, HLE implementations of kernel32 / vcruntime. */
#ifndef X2_WIN64_H
#define X2_WIN64_H

#include "x2_pcrecomp.h"

#define X2_DLL_PROCESS_DETACH 0
#define X2_DLL_PROCESS_ATTACH 1
#define X2_DLL_THREAD_ATTACH 2
#define X2_DLL_THREAD_DETACH 3

/* Called before the process entry: registers the TLS directory, allocates the main thread's TLS and runs TLS callbacks with PROCESS_ATTACH */
int x2_win64_process_attach(CPU *c, const x2_image *im);
/* Before the process exits: runs TLS/DLL callbacks with PROCESS_DETACH / THREAD_DETACH */
void x2_win64_process_detach(CPU *c, int terminating);
/* Called when each guest thread starts and ends */
void x2_win64_thread_attach(CPU *c, uint32_t reason);
void x2_win64_thread_detach(CPU *c);

/* Runs fn(arg) on a host thread with a large stack; generated code takes one C stack frame per guest call level */
typedef void (*x2_thread_fn)(void *arg);
void *x2_host_thread_start(x2_thread_fn fn, void *arg, size_t stack_size);
void x2_host_thread_join(void *t);

extern const x2_hle_entry x2_win64_hle[];        /* threads, C++ exceptions */
extern const x2_hle_entry x2_win64_hle_base[];   /* heaps, process, time, synchronization, code pages, modules */
extern const x2_hle_entry x2_win64_hle_files[];  /* files and standard handles */
extern const x2_hle_entry x2_win64_hle_shell[];  /* ShellExecute and other shell calls */
extern const x2_hle_entry x2_win64_hle_xinput[]; /* XInput controller state */
extern const x2_hle_entry x2_win64_hle_sync[];   /* events, semaphores and waiting on them */

/* kernel32.c asks this layer first; 0 means "not a sync handle, use threads". */
int x2_sync_wait_single(uint64_t handle, uint32_t timeout, uint64_t *result);
int x2_sync_wait_multiple(uint32_t count, uint64_t handles, int wait_all,
                          uint32_t timeout, uint64_t *result);
int x2_sync_close(uint64_t handle);

/* The external environment of one guest process run, set by the host program before x2_rt_load */
typedef struct {
    int argc;
    const char *const *argv;          /* UTF-8; argv[0] is the program name */
    const char *workdir;              /* root of guest relative paths (UTF-8, host path) */
    const char *asset_root;           /* root of read-only game data; NULL = not mounted (UTF-8, host path) */
    const char *module_path;          /* the Windows path GetModuleFileNameW returns */
    void (*std_write)(int fd, const char *buf, size_t n);   /* fd 1 = stdout, 2 = stderr */
    void (*exit_process)(uint32_t code);                    /* does not return */
    uint64_t image_base;
} x2_win64_process;

/* Reset all Win64 layer state and register a new process; call before every reload of the image */
void x2_win64_begin_process(const x2_win64_process *p);
const x2_win64_process *x2_win64_proc(void);

/* Per-thread value of GetLastError / SetLastError */
void x2_win64_set_last_error(uint32_t e);
uint32_t x2_win64_last_error(void);

/* Conversion between guest UTF-16 (need not be aligned) and host UTF-8; n = -1 means 0-terminated. Returns the units written */
size_t x2_utf16_to_utf8(uint64_t src, int64_t n, char *dst, size_t cap);
size_t x2_utf8_to_utf16(const char *src, int64_t n, uint64_t dst, size_t cap);

uint32_t x2_win64_process_id(void);   /* the GetCurrentProcessId value */

#endif


extern const x2_hle_entry x2_win64_hle_winsock[]; /* Winsock (placeholder) */
extern const x2_hle_entry x2_win64_hle_winmm[]; /* multimedia timers */
extern const x2_hle_entry x2_win64_hle_ole[];  /* OLE32 / OLEAUT32: COM initialization, GUIDs, BSTR */
extern const x2_hle_entry x2_win64_hle_misc[]; /* IMM32, D3D9 performance markers, D3DX11, DirectInput, AGS, CryptoAPI */
extern const x2_hle_entry x2_win64_hle_steam[]; /* Steam SDK: client unavailable */
extern const x2_hle_entry x2_win64_hle_dwm[];   /* desktop composition */
extern const x2_hle_entry x2_win64_hle_user32[]; /* windows, message queues, displays, cursor, keyboard layout */
extern const x2_hle_entry x2_win64_hle_gdi32[];  /* stock GDI objects */
extern const x2_hle_entry x2_win64_hle_hid[];    /* HID / SetupAPI device enumeration */

uint32_t x2_win64_allocate_thread_id(void);   /* a new thread ID unique in the process */
void x2_win64_set_thread_id(uint32_t id);
uint32_t x2_win64_thread_id(void);   /* ID of the current guest thread (the GetCurrentThreadId value) */

/* Resource directory: lookup by module base, type and name (resource.c) */
uint32_t x2_win64_resource_count(uint64_t module, uint64_t type);
uint64_t x2_win64_find_resource(uint64_t module, uint64_t type, uint64_t name, uint32_t *size);

/* Closing synchronization object handles, and the reset before every guest process starts (sync.c) */
int x2_win64_close_sync_handle(uint64_t value);
void x2_win64_sync_reset(void);

/* Host controller state: XInput's digital buttons and two triggers, four stick axes (-32768..32767) */
typedef struct {
    uint16_t buttons;
    uint8_t left_trigger, right_trigger;
    int16_t thumb_lx, thumb_ly, thumb_rx, thumb_ry;
} x2_gamepad;

void x2_win64_set_gamepad_source(int (*source)(uint32_t index, x2_gamepad *out));
/* Host keyboard and mouse events, delivered as raw input (WM_INPUT) to windows that registered a keyboard/mouse; may be called on any host thread.
 * button_flags are RI_MOUSE_* bits, wheel is the wheel delta (WHEEL_DELTA=120); make_code is a PS/2 set 1 scan code */
void x2_win64_raw_mouse(int32_t dx, int32_t dy, uint16_t button_flags, int16_t wheel);
void x2_win64_raw_key(uint16_t vkey, uint16_t make_code, int extended, int down);
/* Controller state injected by scripts (merged with the host controller source): set/clear are XInput button bits,
 * left/right_trigger -1 means unchanged. Used by the pad steps of X2_INPUT_SCRIPT. */
void x2_win64_script_pad(uint16_t set, uint16_t clear, int left_trigger, int right_trigger);


uint64_t x2_win64_monotonic_ns(void);
void x2_win64_mark_entry(void);          /* the host calls this before jumping to the guest entry */
double x2_win64_since_entry(void);       /* for logs: seconds since the guest entry */
uint16_t x2_win64_vk_scan(uint32_t vk, int *extended);
int x2_win64_input_script_start(const char *script);   /* X2_INPUT_SCRIPT; see input_script.c */