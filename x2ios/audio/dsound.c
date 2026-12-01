/* DirectSound: one default device, a primary buffer and secondary buffers.
 *
 * Buffer contents, formats, volume/pan/frequency, locked regions and status follow DirectSound's semantics. Once the host attaches a sound device
 * (x2_audio_attach), the device callback mixes every playing secondary buffer through x2_audio_render and the play position advances with what is actually consumed,
 * as with a hardware buffer; without a device the play cursor advances by real time and byte rate: position semantics only, no sound. */
#include "x2_com.h"
#include "x2_audio.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static SRWLOCK g_lock = SRWLOCK_INIT;
static void lock(void) { AcquireSRWLockExclusive(&g_lock); }
static void unlock(void) { ReleaseSRWLockExclusive(&g_lock); }
#else
#include <pthread.h>
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void lock(void) { pthread_mutex_lock(&g_lock); }
static void unlock(void) { pthread_mutex_unlock(&g_lock); }
#endif

extern uint64_t x2_win64_monotonic_ns(void);

#define DSERR_INVALIDPARAM 0x80070057u
#define DSERR_CONTROLUNAVAIL 0x8878001Eu
#define DSERR_INVALIDCALL 0x88780032u
#define DSERR_ALREADYINITIALIZED 0x88780082u

#define DSBCAPS_PRIMARYBUFFER 0x1u
#define DSBCAPS_CTRL3D 0x10u
#define DSBCAPS_CTRLFREQUENCY 0x20u
#define DSBCAPS_CTRLPAN 0x40u
#define DSBCAPS_CTRLVOLUME 0x80u

#define IID_IDirectSound X2_IID(0x279afa83, 0x4981, 0x11ce, 0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60)
#define IID_IDirectSound8 X2_IID(0xc50a7e93, 0xf395, 0x4834, 0x9e, 0xf6, 0x7f, 0xa9, 0x9d, 0xe5, 0x09, 0x66)
#define IID_IDirectSoundBuffer X2_IID(0x279afa85, 0x4981, 0x11ce, 0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60)
#define IID_IDirectSoundBuffer8 X2_IID(0x6825a449, 0x7524, 0x4d82, 0x92, 0x0f, 0x50, 0xe3, 0x6a, 0xb3, 0xab, 0x1e)

typedef struct {
    uint32_t flags, size;
    uint8_t format[40];          /* WAVEFORMATEX(TENSIBLE); the primary buffer's is set by SetFormat */
    uint8_t *data;
    int playing, looping;
    uint64_t start_ns;           /* when playing started, and from where */
    uint32_t start_pos, pos;     /* position when stopped */
    int32_t volume, pan;
    uint32_t frequency;          /* 0 = the format's own sample rate */
    double frac;                 /* device-driven: resampling position past pos, less than one frame */
} buffer;

/* Playing secondary buffers are mixed by the device callback; a device sample rate of 0 means no device is attached */
static buffer *g_live[64];
static unsigned g_nlive;
static uint32_t g_device_rate, g_device_period;

typedef struct {
    uint32_t coop;
    int initialized;
} device;

static void die(const char *what)
{
    fprintf(stderr, "x2 dsound: unsupported %s\n", what);
    abort();
}

static uint32_t fmt_rate(const buffer *b) { uint32_t r; memcpy(&r, b->format + 4, 4); return r; }
static uint32_t fmt_avg_bytes(const buffer *b) { uint32_t r; memcpy(&r, b->format + 8, 4); return r; }
static uint32_t fmt_align(const buffer *b) { uint16_t r; memcpy(&r, b->format + 12, 2); return r ? r : 1; }

/* Bytes advanced per second: the format's byte rate scaled by SetFrequency */
static uint64_t byte_rate(const buffer *b)
{
    uint64_t avg = fmt_avg_bytes(b), rate = fmt_rate(b);
    if (b->frequency && rate) avg = avg * b->frequency / rate;
    return avg;
}

static uint32_t play_pos(buffer *b)
{
    if (g_device_rate || !b->playing || !b->size) return b->pos;   /* device-driven: the mixer advances it */
    uint64_t moved = (x2_win64_monotonic_ns() - b->start_ns) * byte_rate(b) / 1000000000ull;
    moved -= moved % fmt_align(b);
    if (!b->looping && b->start_pos + moved >= b->size) {   /* not looping: stops at the end */
        b->playing = 0;
        b->pos = 0;
        return 0;
    }
    return (uint32_t)((b->start_pos + moved) % b->size);
}

static int valid_format(uint64_t wfx)
{
    if (!wfx) return 0;
    uint16_t tag = rd16(wfx), ch = rd16(wfx + 2), align = rd16(wfx + 12), bits = rd16(wfx + 14);
    uint32_t rate = rd32(wfx + 4);
    if (tag != 1 && tag != 3 && tag != 0xFFFE) return 0;      /* PCM, IEEE_FLOAT, EXTENSIBLE */
    return ch && ch <= 8 && rate >= 100 && rate <= 200000 && bits && align == ch * bits / 8;
}

static void copy_format(buffer *b, uint64_t wfx)
{
    uint16_t tag = rd16(wfx);
    size_t n = tag == 0xFFFE ? 40 : 18;
    memset(b->format, 0, sizeof b->format);
    memcpy(b->format, (const void *)(uintptr_t)wfx, n);
}

static void destroy_buffer(x2_com_obj *o)
{
    buffer *b = x2_com_state(o);
    lock();
    for (unsigned i = 0; i < g_nlive; i++)
        if (g_live[i] == b) { g_live[i] = g_live[--g_nlive]; break; }
    unlock();
    free(b->data);
    free(b);
}

/* How far the write cursor leads the play cursor: about 10 ms, and at least two device read periods (the mixer may already have read that data) */
static uint32_t write_lead(const buffer *b)
{
    uint64_t lead = byte_rate(b) / 100;
    if (g_device_rate) {
        uint64_t period = (uint64_t)g_device_period * 2 * byte_rate(b) / g_device_rate;
        if (period > lead) lead = period;
    }
    if (lead >= b->size) lead = b->size / 2;
    return (uint32_t)(lead - lead % fmt_align(b));
}

static buffer *self_buffer(CPU *c) { return x2_com_state(x2_com_self(c)); }

/* ---- IDirectSoundBuffer8 ---- */
/* GetCaps(DSBCAPS *): dwSize@0 dwFlags@4 dwBufferBytes@8 dwUnlockTransferRate@12 dwPlayCpuOverhead@16 */
static void b_GetCaps(CPU *c)
{
    buffer *b = self_buffer(c);
    uint64_t caps = c->rdx;
    if (!caps || rd32(caps) != 20) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    wr32(caps + 4, b->flags);
    wr32(caps + 8, b->size);
    wr32(caps + 12, 0);
    wr32(caps + 16, 0);
    x2_hle_return(c, X2_S_OK);
}

/* GetCurrentPosition(DWORD *play, DWORD *write): the write cursor leads the play cursor by about 10 ms */
static void b_GetCurrentPosition(CPU *c)
{
    buffer *b = self_buffer(c);
    uint32_t play = play_pos(b), write = play;
    if (b->playing && b->size) write = (play + write_lead(b)) % b->size;
    if (c->rdx) wr32(c->rdx, play);
    if (c->r8) wr32(c->r8, write);
    x2_hle_return(c, X2_S_OK);
}

/* GetFormat(WAVEFORMATEX *, size, DWORD *written) */
static void b_GetFormat(CPU *c)
{
    buffer *b = self_buffer(c);
    uint64_t out = c->rdx, written = c->r9;
    uint32_t cap = (uint32_t)c->r8, n = rd16((uint64_t)(uintptr_t)b->format) == 0xFFFE ? 40 : 18;
    if (!out && !written) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    if (out) {
        if (cap < n) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
        memcpy((void *)(uintptr_t)out, b->format, n);
    }
    if (written) wr32(written, n);
    x2_hle_return(c, X2_S_OK);
}

static void b_GetVolume(CPU *c)
{
    buffer *b = self_buffer(c);
    if (!(b->flags & DSBCAPS_CTRLVOLUME)) { x2_hle_return(c, DSERR_CONTROLUNAVAIL); return; }
    if (!c->rdx) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    wr32(c->rdx, (uint32_t)b->volume);
    x2_hle_return(c, X2_S_OK);
}

static void b_GetPan(CPU *c)
{
    buffer *b = self_buffer(c);
    if (!(b->flags & DSBCAPS_CTRLPAN)) { x2_hle_return(c, DSERR_CONTROLUNAVAIL); return; }
    if (!c->rdx) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    wr32(c->rdx, (uint32_t)b->pan);
    x2_hle_return(c, X2_S_OK);
}

static void b_GetFrequency(CPU *c)
{
    buffer *b = self_buffer(c);
    if (!(b->flags & DSBCAPS_CTRLFREQUENCY)) { x2_hle_return(c, DSERR_CONTROLUNAVAIL); return; }
    if (!c->rdx) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    wr32(c->rdx, b->frequency ? b->frequency : fmt_rate(b));
    x2_hle_return(c, X2_S_OK);
}

/* GetStatus: DSBSTATUS_PLAYING 1, LOOPING 4 */
static void b_GetStatus(CPU *c)
{
    buffer *b = self_buffer(c);
    if (!c->rdx) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    play_pos(b);
    wr32(c->rdx, b->playing ? 1u | (b->looping ? 4u : 0) : 0);
    x2_hle_return(c, X2_S_OK);
}

static void b_Initialize(CPU *c) { (void)self_buffer(c); x2_hle_return(c, DSERR_ALREADYINITIALIZED); }

/* Lock(offset, bytes, void **p1, DWORD *n1, void **p2, DWORD *n2, flags):
 * DSBLOCK_FROMWRITECURSOR 1, DSBLOCK_ENTIREBUFFER 2. A region that wraps past the end comes in two parts */
static void b_Lock(CPU *c)
{
    buffer *b = self_buffer(c);
    uint32_t offset = (uint32_t)c->rdx, bytes = (uint32_t)c->r8, flags = (uint32_t)x2_arg(c, 7);
    uint64_t p1 = c->r9, n1 = x2_arg(c, 4), p2 = x2_arg(c, 5), n2 = x2_arg(c, 6);
    if (!b->data) { x2_hle_return(c, DSERR_INVALIDCALL); return; }           /* the primary buffer is not writable */
    if (!p1 || !n1) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    if (flags & 1) {
        offset = (play_pos(b) + (b->playing ? write_lead(b) : 0)) % b->size;
    }
    if (flags & 2) bytes = b->size;
    if (offset >= b->size || !bytes || bytes > b->size) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    uint32_t first = bytes < b->size - offset ? bytes : b->size - offset;
    wr64(p1, (uint64_t)(uintptr_t)(b->data + offset));
    wr32(n1, first);
    if (p2) wr64(p2, first < bytes ? (uint64_t)(uintptr_t)b->data : 0);
    if (n2) wr32(n2, bytes - first);
    x2_hle_return(c, X2_S_OK);
}

/* Play(reserved, priority, flags): DSBPLAY_LOOPING 1 */
static void b_Play(CPU *c)
{
    buffer *b = self_buffer(c);
    uint32_t flags = (uint32_t)x2_arg(c, 3);
    if (b->flags & DSBCAPS_PRIMARYBUFFER) {
        if (!(flags & 1)) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }  /* the primary buffer only plays looping */
        b->playing = b->looping = 1;
        x2_hle_return(c, X2_S_OK);
        return;
    }
    uint32_t pos = play_pos(b);
    b->looping = flags & 1;
    if (!b->playing) {
        b->playing = 1;
        b->start_pos = pos;
        b->start_ns = x2_win64_monotonic_ns();
    }
    x2_hle_return(c, X2_S_OK);
}

static void b_SetCurrentPosition(CPU *c)
{
    buffer *b = self_buffer(c);
    uint32_t pos = (uint32_t)c->rdx;
    if (!b->data || pos >= b->size) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    pos -= pos % fmt_align(b);
    b->pos = b->start_pos = pos;
    b->frac = 0;
    b->start_ns = x2_win64_monotonic_ns();
    x2_hle_return(c, X2_S_OK);
}

static void b_SetFormat(CPU *c)
{
    buffer *b = self_buffer(c);
    if (!(b->flags & DSBCAPS_PRIMARYBUFFER)) { x2_hle_return(c, DSERR_INVALIDCALL); return; }
    if (!valid_format(c->rdx)) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    copy_format(b, c->rdx);
    x2_hle_return(c, X2_S_OK);
}

static void b_SetVolume(CPU *c)
{
    buffer *b = self_buffer(c);
    int32_t v = (int32_t)c->rdx;
    if (!(b->flags & DSBCAPS_CTRLVOLUME)) { x2_hle_return(c, DSERR_CONTROLUNAVAIL); return; }
    if (v < -10000 || v > 0) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    b->volume = v;
    x2_hle_return(c, X2_S_OK);
}

static void b_SetPan(CPU *c)
{
    buffer *b = self_buffer(c);
    int32_t v = (int32_t)c->rdx;
    if (!(b->flags & DSBCAPS_CTRLPAN)) { x2_hle_return(c, DSERR_CONTROLUNAVAIL); return; }
    if (v < -10000 || v > 10000) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    b->pan = v;
    x2_hle_return(c, X2_S_OK);
}

static void b_SetFrequency(CPU *c)
{
    buffer *b = self_buffer(c);
    uint32_t f = (uint32_t)c->rdx;
    if (!(b->flags & DSBCAPS_CTRLFREQUENCY)) { x2_hle_return(c, DSERR_CONTROLUNAVAIL); return; }
    if (f && (f < 100 || f > 200000)) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    uint32_t pos = play_pos(b);                         /* settle the position played so far before the rate changes */
    b->start_pos = pos;
    b->start_ns = x2_win64_monotonic_ns();
    b->frequency = f;
    x2_hle_return(c, X2_S_OK);
}

static void b_Stop(CPU *c)
{
    buffer *b = self_buffer(c);
    b->pos = play_pos(b);
    b->playing = 0;
    x2_hle_return(c, X2_S_OK);
}

/* Locked regions point straight at the buffer's memory; Unlock copies nothing */
static void b_Unlock(CPU *c) { (void)self_buffer(c); x2_hle_return(c, X2_S_OK); }
static void b_Restore(CPU *c) { (void)self_buffer(c); x2_hle_return(c, X2_S_OK); }

#define LOCKED(fn) static void fn##_locked(CPU *c) { lock(); fn(c); unlock(); }
LOCKED(b_GetCaps) LOCKED(b_GetCurrentPosition) LOCKED(b_GetFormat) LOCKED(b_GetVolume) LOCKED(b_GetPan)
LOCKED(b_GetFrequency) LOCKED(b_GetStatus) LOCKED(b_Lock) LOCKED(b_Play) LOCKED(b_SetCurrentPosition)
LOCKED(b_SetFormat) LOCKED(b_SetVolume) LOCKED(b_SetPan) LOCKED(b_SetFrequency) LOCKED(b_Stop)

static const char *const BUFFER_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "GetCaps", "GetCurrentPosition", "GetFormat", "GetVolume", "GetPan",
    "GetFrequency", "GetStatus", "Initialize", "Lock", "Play", "SetCurrentPosition", "SetFormat", "SetVolume",
    "SetPan", "SetFrequency", "Stop", "Unlock", "Restore", "SetFX", "AcquireResources", "GetObjectInPath",
};
static const x2_hle_fn BUFFER_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, b_GetCaps_locked, b_GetCurrentPosition_locked,
    b_GetFormat_locked, b_GetVolume_locked, b_GetPan_locked, b_GetFrequency_locked, b_GetStatus_locked, b_Initialize,
    b_Lock_locked, b_Play_locked, b_SetCurrentPosition_locked, b_SetFormat_locked, b_SetVolume_locked,
    b_SetPan_locked, b_SetFrequency_locked, b_Stop_locked, b_Unlock, b_Restore, NULL, NULL, NULL,
};
static const x2_iid PRIMARY_IIDS[] = { IID_IDirectSoundBuffer };
static const x2_iid SECONDARY_IIDS[] = { IID_IDirectSoundBuffer, IID_IDirectSoundBuffer8 };
static const x2_com_iface IF_PRIMARY = { "IDirectSoundBuffer", PRIMARY_IIDS, 1, 21, BUFFER_METHODS, BUFFER_NAMES };
static const x2_com_iface IF_SECONDARY = { "IDirectSoundBuffer8", SECONDARY_IIDS, 2, 24, BUFFER_METHODS, BUFFER_NAMES };

/* ---- IDirectSound8 ---- */
/* CreateSoundBuffer(const DSBUFFERDESC *, IDirectSoundBuffer **, IUnknown *outer):
 * dwSize@0 dwFlags@4 dwBufferBytes@8 dwReserved@12 lpwfxFormat@16 guid3DAlgorithm@24 */
static void ds_CreateSoundBuffer(CPU *c)
{
    (void)x2_com_self(c);
    uint64_t desc = c->rdx, pp = c->r8;
    /* On Win64 DSBUFFERDESC is 40 bytes; the older DSBUFFERDESC1 without guid3DAlgorithm is 24 */
    if (!desc || !pp || c->r9 || (rd32(desc) != 40 && rd32(desc) != 24)) {
        const char *t = getenv("X2_AUDIO_TRACE");
        if (t && t[0] == '1')
            fprintf(stderr, "x2 dsound: CreateSoundBuffer rejected (desc size %u)\n", desc ? rd32(desc) : 0);
        x2_hle_return(c, DSERR_INVALIDPARAM);
        return;
    }
    uint32_t flags = rd32(desc + 4), bytes = rd32(desc + 8);
    uint64_t wfx = rd64(desc + 16);
    buffer *b = calloc(1, sizeof *b);
    if (!b) die("out of memory");
    b->flags = flags;
    if (flags & DSBCAPS_PRIMARYBUFFER) {
        if (bytes || wfx) { free(b); x2_hle_return(c, DSERR_INVALIDPARAM); return; }
        /* The primary buffer's default format: 22.05 kHz 8-bit stereo */
        static const uint8_t def[18] = { 1, 0, 2, 0, 0x22, 0x56, 0, 0, 0x44, 0xAC, 0, 0, 2, 0, 8, 0, 0, 0 };
        memcpy(b->format, def, sizeof def);
        b->size = 4096;
    } else {
        if (!valid_format(wfx) || bytes < 4 || bytes > 0x0FFFFFFF) { free(b); x2_hle_return(c, DSERR_INVALIDPARAM); return; }
        copy_format(b, wfx);
        b->size = bytes - bytes % fmt_align(b);
        b->data = calloc(1, b->size);
        if (!b->data) die("out of memory");
        lock();
        if (g_nlive == sizeof g_live / sizeof *g_live) die("too many secondary buffers at once");
        g_live[g_nlive++] = b;
        unlock();
    }
    const char *trace = getenv("X2_AUDIO_TRACE");
    if (trace && trace[0] == '1')
        fprintf(stderr, "x2 dsound: buffer flags=0x%x bytes=%u tag=0x%x channels=%u rate=%u bits=%u\n", flags, b->size,
                rd16((uint64_t)(uintptr_t)b->format), rd16((uint64_t)(uintptr_t)b->format + 2), fmt_rate(b),
                rd16((uint64_t)(uintptr_t)b->format + 14));
    x2_com_obj *o = x2_com_new(flags & DSBCAPS_PRIMARYBUFFER ? &IF_PRIMARY : &IF_SECONDARY, NULL, b, destroy_buffer);
    wr64(pp, x2_com_guest(o));
    x2_hle_return(c, X2_S_OK);
}

/* GetCaps(DSCAPS *): 96 bytes; reports software mixing only */
static void ds_GetCaps(CPU *c)
{
    (void)x2_com_self(c);
    uint64_t caps = c->rdx;
    if (!caps || rd32(caps) != 96) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    memset((void *)(uintptr_t)(caps + 4), 0, 92);
    wr32(caps + 4, 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x100 | 0x200 | 0x400 | 0x800);
    wr32(caps + 8, 100);
    wr32(caps + 12, 200000);
    wr32(caps + 16, 1);
    x2_hle_return(c, X2_S_OK);
}

static void ds_SetCooperativeLevel(CPU *c)
{
    device *d = x2_com_state(x2_com_self(c));
    uint32_t level = (uint32_t)c->r8;
    if (level < 1 || level > 3) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    d->coop = level;
    x2_hle_return(c, X2_S_OK);
}

static void ds_Compact(CPU *c) { (void)x2_com_self(c); x2_hle_return(c, X2_S_OK); }

static void ds_GetSpeakerConfig(CPU *c)
{
    (void)x2_com_self(c);
    if (!c->rdx) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    wr32(c->rdx, 4);                                    /* DSSPEAKER_STEREO */
    x2_hle_return(c, X2_S_OK);
}

static void ds_SetSpeakerConfig(CPU *c) { (void)x2_com_self(c); x2_hle_return(c, X2_S_OK); }

static void ds_Initialize(CPU *c)
{
    device *d = x2_com_state(x2_com_self(c));
    if (d->initialized) { x2_hle_return(c, DSERR_ALREADYINITIALIZED); return; }
    d->initialized = 1;
    x2_hle_return(c, X2_S_OK);
}

static void ds_VerifyCertification(CPU *c)
{
    (void)x2_com_self(c);
    if (c->rdx) wr32(c->rdx, 1);                        /* DS_CERTIFIED */
    x2_hle_return(c, X2_S_OK);
}

static const char *const DEVICE_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "CreateSoundBuffer", "GetCaps", "DuplicateSoundBuffer",
    "SetCooperativeLevel", "Compact", "GetSpeakerConfig", "SetSpeakerConfig", "Initialize", "VerifyCertification",
};
static const x2_hle_fn DEVICE_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, ds_CreateSoundBuffer, ds_GetCaps, NULL,
    ds_SetCooperativeLevel, ds_Compact, ds_GetSpeakerConfig, ds_SetSpeakerConfig, ds_Initialize,
    ds_VerifyCertification,
};
static const x2_iid DEVICE_IIDS[] = { IID_IDirectSound, IID_IDirectSound8 };
static const x2_com_iface IF_DEVICE = { "IDirectSound8", DEVICE_IIDS, 2, 12, DEVICE_METHODS, DEVICE_NAMES };

/* DirectSoundCreate8(const GUID *device, IDirectSound8 **, IUnknown *outer): the default device only */
static void h_DirectSoundCreate8(CPU *c)
{
    if (!c->rdx || c->r8) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    device *d = calloc(1, sizeof *d);
    if (!d) die("out of memory");
    d->initialized = 1;
    wr64(c->rdx, x2_com_guest(x2_com_new(&IF_DEVICE, NULL, d, NULL)));
    x2_hle_return(c, X2_S_OK);
}

/* DirectSoundEnumerateA/W(callback, context): callback (GUID *, description, module, context); returning
 * FALSE stops. As on Windows, the primary sound driver comes first (GUID NULL), then each device with its GUID;
 * some programs only take entries with a GUID and read "primary driver only" as "no device". There is one output device here. */
static uint8_t g_device_guid[16] = { 0x58, 0x32, 0x44, 0x53, 0x01, 0x00, 0x00, 0x40,
                                     0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };

static void h_DirectSoundEnumerateA(CPU *c)
{
    static char primary[] = "Primary Sound Driver", output[] = "Speakers (X2 Audio)", none[] = "",
                module[] = "{0.0.0.00000000}.{58324453-0001-4000-8000-00aa00389b71}";
    uint64_t cb = c->rcx, ctx = c->rdx;
    if (!cb) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    uint64_t first[4] = { 0, (uint64_t)(uintptr_t)primary, (uint64_t)(uintptr_t)none, ctx };
    if ((uint32_t)x2_guest_call(c, cb, 4, first)) {
        uint64_t second[4] = { (uint64_t)(uintptr_t)g_device_guid, (uint64_t)(uintptr_t)output,
                               (uint64_t)(uintptr_t)module, ctx };
        x2_guest_call(c, cb, 4, second);
    }
    x2_hle_return(c, X2_S_OK);
}

static void h_DirectSoundEnumerateW(CPU *c)
{
    static uint16_t primary[32], output[32], module[64], none[1];
    static const char *const text[3] = { "Primary Sound Driver", "Speakers (X2 Audio)",
                                         "{0.0.0.00000000}.{58324453-0001-4000-8000-00aa00389b71}" };
    uint16_t *const wide[3] = { primary, output, module };
    for (int i = 0; i < 3; i++)
        for (size_t k = 0; text[i][k]; k++) wide[i][k] = (uint8_t)text[i][k];
    uint64_t cb = c->rcx, ctx = c->rdx;
    if (!cb) { x2_hle_return(c, DSERR_INVALIDPARAM); return; }
    uint64_t first[4] = { 0, (uint64_t)(uintptr_t)primary, (uint64_t)(uintptr_t)none, ctx };
    if ((uint32_t)x2_guest_call(c, cb, 4, first)) {
        uint64_t second[4] = { (uint64_t)(uintptr_t)g_device_guid, (uint64_t)(uintptr_t)output,
                               (uint64_t)(uintptr_t)module, ctx };
        x2_guest_call(c, cb, 4, second);
    }
    x2_hle_return(c, X2_S_OK);
}

const x2_hle_entry x2_audio_hle_dsound[] = {
    { "dsound.dll", "#11", h_DirectSoundCreate8 },
    { "dsound.dll", "DirectSoundCreate8", h_DirectSoundCreate8 },
    { "dsound.dll", "#1", h_DirectSoundCreate8 },          /* DirectSoundCreate: same object, older IID */
    { "dsound.dll", "DirectSoundCreate", h_DirectSoundCreate8 },
    { "dsound.dll", "#3", h_DirectSoundEnumerateW },
    { "dsound.dll", "DirectSoundEnumerateW", h_DirectSoundEnumerateW },
    { "dsound.dll", "#2", h_DirectSoundEnumerateA },
    { "dsound.dll", "DirectSoundEnumerateA", h_DirectSoundEnumerateA },
    { 0, 0, 0 },
};

/* ---- Host mixing ---- */

/* Sample format: the first two bytes of WAVE_FORMAT_EXTENSIBLE's subformat GUID are PCM(1)/IEEE_FLOAT(3) */
static float sample(const buffer *b, uint32_t frame, unsigned ch)
{
    uint16_t tag = rd16((uint64_t)(uintptr_t)b->format), bits = rd16((uint64_t)(uintptr_t)b->format + 14);
    if (tag == 0xFFFE) tag = rd16((uint64_t)(uintptr_t)b->format + 24);
    const uint8_t *p = b->data + (size_t)frame * fmt_align(b) + ch * (bits / 8);
    if (tag == 3 && bits == 32) { float v; memcpy(&v, p, 4); return v; }
    switch (bits) {
    case 8: return ((int)p[0] - 128) / 128.0f;
    case 16: { int16_t v; memcpy(&v, p, 2); return v / 32768.0f; }
    case 24: return (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) / 2147483648.0f;
    case 32: { int32_t v; memcpy(&v, p, 4); return v / 2147483648.0f; }
    default: return 0;
    }
}

/* DSBVOLUME/DSBPAN are in 1/100 dB: amplitude = 10^(value/2000); a positive pan attenuates the left channel, a negative one the right */
static float attenuation(int32_t hundredths)
{
    return hundredths <= -10000 ? 0.0f : powf(10.0f, hundredths / 2000.0f);
}

static void mix_buffer(buffer *b, float *out, uint32_t frames)
{
    uint32_t align = fmt_align(b), total = b->size / align;
    uint16_t channels = rd16((uint64_t)(uintptr_t)b->format + 2);
    if (!total) return;
    float left = attenuation(b->volume + (b->pan > 0 ? -b->pan : 0));
    float right = attenuation(b->volume + (b->pan < 0 ? b->pan : 0));
    double step = (double)(b->frequency ? b->frequency : fmt_rate(b)) / g_device_rate;
    double cursor = b->pos / align + b->frac;
    for (uint32_t i = 0; i < frames; i++) {
        uint32_t f0 = (uint32_t)cursor, f1 = f0 + 1 < total ? f0 + 1 : b->looping ? 0 : f0;
        float t = (float)(cursor - f0);
        float l0 = sample(b, f0, 0), l1 = sample(b, f1, 0);
        float r0 = channels > 1 ? sample(b, f0, 1) : l0, r1 = channels > 1 ? sample(b, f1, 1) : l1;
        out[2 * i] += (l0 + (l1 - l0) * t) * left;
        out[2 * i + 1] += (r0 + (r1 - r0) * t) * right;
        cursor += step;
        if (cursor >= total) {
            if (!b->looping) { b->playing = 0; cursor = 0; break; }   /* not looping: stop at the end, position back to 0 */
            cursor -= total;
        }
    }
    b->pos = (uint32_t)cursor * align;
    b->frac = cursor - (uint32_t)cursor;
}

void x2_audio_attach(uint32_t rate, uint32_t period)
{
    lock();
    /* Before switching to device-driven playback, settle every buffer's position by the clock once */
    for (unsigned i = 0; i < g_nlive; i++) { g_live[i]->pos = play_pos(g_live[i]); g_live[i]->frac = 0; }
    g_device_rate = rate;
    g_device_period = period;
    unlock();
}

void x2_audio_render(float *out, uint32_t frames)
{
    memset(out, 0, (size_t)frames * 2 * sizeof *out);
    lock();
    if (frames > g_device_period) g_device_period = frames;
    if (g_device_rate)
        for (unsigned i = 0; i < g_nlive; i++)
            if (g_live[i]->playing) mix_buffer(g_live[i], out, frames);
    unlock();
    for (uint32_t i = 0; i < frames * 2; i++) out[i] = out[i] > 1.0f ? 1.0f : out[i] < -1.0f ? -1.0f : out[i];
    /* X2_AUDIO_TRACE: report the device callback's output level about every 5 seconds */
    static int trace = -1;
    static double energy, peak;
    static uint64_t rendered, calls;
    if (trace < 0) { const char *t = getenv("X2_AUDIO_TRACE"); trace = t && t[0] == '1'; }
    if (!trace) return;
    for (uint32_t i = 0; i < frames * 2; i++) { energy += (double)out[i] * out[i]; if (fabs(out[i]) > peak) peak = fabs(out[i]); }
    rendered += frames; calls++;
    if (g_device_rate && rendered >= (uint64_t)g_device_rate * 5) {
        fprintf(stderr, "x2 audio: %llu frames in %llu callbacks rms=%.4f peak=%.4f\n", (unsigned long long)rendered,
                (unsigned long long)calls, sqrt(energy / (rendered * 2)), peak);
        energy = peak = 0; rendered = calls = 0;
    }
}
