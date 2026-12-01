/* Small HLE answers for optional platform services.
 *
 * These are all "feature not present" answers with the platform's failure
 * convention, not silent success: IME, D3D9 performance markers, D3DX11 file
 * saving, DirectInput, AMD AGS and the CryptoAPI certificate stores.
 */
#include "win64.h"
#include "x2_com.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define E_FAIL 0x80004005u

static void h_fail(CPU *c) { (void)c; x2_hle_return(c, E_FAIL); }
static void h_zero(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_true(CPU *c) { (void)c; x2_hle_return(c, 1); }

/* imm32: no IME on the host; the game only disables it. */
static void h_ImmDisableIME(CPU *c) { (void)c; x2_hle_return(c, 0); }

/* d3d9: D3DPERF_GetStatus, used for the performance overlay. */
static void h_D3DPERF_GetStatus(CPU *c) { (void)c; x2_hle_return(c, 0); }

/* AMD AGS: initialization fails, so the game keeps its default path. */
static void h_ags_fail(CPU *c) { (void)c; x2_hle_return(c, 1); }

/* WinRT activation. The engine initializes the Windows Runtime and queries
 * activation factories for shell/UI services; offline those are unavailable,
 * but initialization itself succeeds. */
static void h_RoInitialize(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_RoUninitialize(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_RoFail(CPU *c) { (void)c; x2_hle_return(c, 0x80004005u); }   /* E_FAIL */

/* ETW provider registration. ConcRT creates a trace provider during scheduler
 * construction and treats registration failure as a resource error, so the
 * calls must succeed even though nothing is traced. */
static void h_RegisterTraceGuidsW(CPU *c)
{
    (void)c;                                  /* the handle is not used by the stubs */
    x2_hle_return(c, 0);                      /* ERROR_SUCCESS */
}
static void h_trace_ok(CPU *c) { (void)c; x2_hle_return(c, 0); }

/* CryptoAPI certificate/crypto providers are absent. */
static void h_crypt_fail(CPU *c) { (void)c; x2_hle_return(c, 0); }

/* GetUserNameW/A: offline profile name exposed to the engine. */
static const char g_user_name[] = "x2player";
static void h_GetUserNameW(CPU *c)
{
    uint64_t buf = c->rcx, pcb = c->rdx;
    size_t need = sizeof g_user_name;          /* includes the terminator */
    uint32_t cap = pcb ? rd32(pcb) : 0;
    if (!buf || !pcb || cap < need) {
        if (pcb) wr32(pcb, (uint32_t)need);
        x2_win64_set_last_error(122);          /* ERROR_INSUFFICIENT_BUFFER */
        x2_hle_return(c, 0);
        return;
    }
    x2_utf8_to_utf16(g_user_name, -1, buf, cap);
    wr32(pcb, (uint32_t)need);
    x2_hle_return(c, 1);
}
static void h_GetUserNameA(CPU *c)
{
    uint64_t buf = c->rcx, pcb = c->rdx;
    uint32_t need = (uint32_t)sizeof g_user_name, cap = pcb ? rd32(pcb) : 0;
    if (!buf || !pcb || cap < need) {
        if (pcb) wr32(pcb, need);
        x2_win64_set_last_error(122);
        x2_hle_return(c, 0);
        return;
    }
    memcpy((void *)(uintptr_t)buf, g_user_name, need);
    wr32(pcb, need);
    x2_hle_return(c, 1);
}

/* ---- ID3DBlob / D3DGetBlobPart ---------------------------------------- */
#define IID_ID3DBlob X2_IID(0x8ba5fb08, 0x5195, 0x40e2, 0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02)

typedef struct { uint8_t *data; size_t size; } blob_state;

static void blob_destroy(x2_com_obj *o)
{
    blob_state *s = x2_com_state(o);
    free(s->data);
    free(s);
}
static void blob_get_pointer(CPU *c)
{
    blob_state *s = x2_com_state(x2_com_self(c));
    x2_hle_return(c, (uint64_t)(uintptr_t)s->data);
}
static void blob_get_size(CPU *c)
{
    blob_state *s = x2_com_state(x2_com_self(c));
    x2_hle_return(c, (uint64_t)s->size);
}
static const x2_iid BLOB_IIDS[] = { IID_ID3DBlob };
static const char *const BLOB_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "GetBufferPointer", "GetBufferSize"
};
static const x2_hle_fn BLOB_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, blob_get_pointer, blob_get_size
};
static const x2_com_iface IF_BLOB = { "ID3DBlob", BLOB_IIDS, 1, 5, BLOB_METHODS, BLOB_NAMES };

static const uint8_t *dxbc_chunk(const uint8_t *d, size_t n, const char *fourcc, uint32_t *size)
{
    if (n < 0x20 || memcmp(d, "DXBC", 4)) return NULL;
    uint32_t count, off;
    memcpy(&count, d + 0x1c, 4);
    if (count == 0 || count > 64 || 0x20ull + 4ull * count > n) return NULL;
    for (uint32_t i = 0; i < count; i++) {
        memcpy(&off, d + 0x20 + 4ull * i, 4);
        if ((uint64_t)off + 8 > n) continue;
        if (memcmp(d + off, fourcc, 4)) continue;
        memcpy(size, d + off + 4, 4);
        if ((uint64_t)off + 8 + *size > n) return NULL;
        return d + off;
    }
    return NULL;
}

/* D3DGetBlobPart(src, size, part, flags, **blob): a new DXBC blob holding the
 * requested signature chunk(s), matching d3dcompiler's behaviour closely
 * enough for the engine's reflection path. */
static void h_D3DGetBlobPart(CPU *c)
{
    const uint8_t *src = (const uint8_t *)(uintptr_t)c->rcx;
    size_t n = (size_t)c->rdx;
    uint32_t part = (uint32_t)c->r8;
    uint64_t pp = x2_arg(c, 4);
    if (!src || !pp || part > 4) { x2_hle_return(c, 0x80070057u); return; }

    const char *names[3];
    int want = 0;
    switch (part) {
    case 0: names[want++] = "ISGN"; break;
    case 1: names[want++] = "OSGN"; break;
    case 2: names[want++] = "ISGN"; names[want++] = "OSGN"; break;
    case 3: names[want++] = "PCSG"; break;
    case 4: names[want++] = "ISGN"; names[want++] = "OSGN"; names[want++] = "PCSG"; break;
    }
    fprintf(stderr, "x2 d3dcompiler: D3DGetBlobPart part=%u size=%zu\n", part, n);
    const uint8_t *chunk[3];
    uint32_t csize[3];
    int found = 0;
    for (int i = 0; i < want; i++) {
        chunk[found] = dxbc_chunk(src, n, names[i], &csize[found]);
        if (chunk[found]) found++;
    }
    if (!found) {
        fprintf(stderr, "x2 d3dcompiler: part %u not present\n", part);
        x2_hle_return(c, 0x80004005u);
        return;
    }

    size_t hdr = 0x20 + 4ull * (size_t)found, total = hdr;
    size_t off[3];
    for (int i = 0; i < found; i++) {
        total = (total + 3) & ~(size_t)3;
        off[i] = total;
        total += 8 + csize[i];
    }
    total = (total + 3) & ~(size_t)3;

    uint8_t *out = calloc(1, total);
    if (!out) { x2_hle_return(c, 0x8007000Eu); return; }
    memcpy(out, "DXBC", 4);
    uint32_t v = 1;
    memcpy(out + 0x14, &v, 4);                 /* unknown, always 1 */
    v = (uint32_t)total;
    memcpy(out + 0x18, &v, 4);                 /* total container size */
    v = (uint32_t)found;
    memcpy(out + 0x1c, &v, 4);                 /* chunk count */
    for (int i = 0; i < found; i++) {
        v = (uint32_t)off[i]; memcpy(out + 0x20 + 4 * i, &v, 4);
        memcpy(out + off[i], names[i], 4);
        memcpy(out + off[i] + 4, &csize[i], 4);
        memcpy(out + off[i] + 8, chunk[i] + 8, csize[i]);
    }

    blob_state *s = calloc(1, sizeof *s);
    if (!s) { free(out); x2_hle_return(c, 0x8007000Eu); return; }
    s->data = out;
    s->size = total;
    x2_com_obj *o = x2_com_new(&IF_BLOB, NULL, s, blob_destroy);
    wr64(pp, x2_com_guest(o));
    x2_hle_return(c, 0);
}

/* ---- DirectInput8 placeholder -----------------------------------------
 * The engine panics if DirectInput initialization fails, even though the
 * actual input comes through XInput/raw input.  Hand out an empty device: the
 * API succeeds, GetDeviceState returns a zeroed state, no objects enumerate. */
#define IID_IDirectInput8A X2_IID(0xbf798030, 0x483a, 0x4da2, 0x99, 0xbd, 0x48, 0x05, 0x87, 0x06, 0x12, 0x68)
#define IID_IDirectInput8W X2_IID(0xbf798031, 0x483a, 0x4da2, 0x99, 0xbd, 0x48, 0x05, 0x87, 0x06, 0x12, 0x68)
#define IID_IDirectInputDevice8A X2_IID(0x54d41080, 0xdc15, 0x4833, 0xa4, 0x1b, 0x74, 0x8f, 0x73, 0xa3, 0x81, 0x79)
#define IID_IDirectInputDevice8W X2_IID(0x54d41081, 0xdc15, 0x4833, 0xa4, 0x1b, 0x74, 0x8f, 0x73, 0xa3, 0x81, 0x79)
#define IID_IDirectInputDevice7W X2_IID(0x57d7c6bc, 0x8e09, 0x4ec7, 0x9a, 0x1b, 0x5a, 0x06, 0xa6, 0xd7, 0xd5, 0x1e)

static void di_ok(CPU *c) { (void)c; x2_hle_return(c, 0); }

static void di_GetDeviceState(CPU *c)
{
    uint32_t n = (uint32_t)c->rdx;
    if (c->r8 && n) memset((void *)(uintptr_t)c->r8, 0, n > 1024 ? 1024 : n);
    x2_hle_return(c, 0);
}
static void di_GetCapabilities(CPU *c)
{
    if (c->rdx) memset((void *)(uintptr_t)c->rdx, 0, 44);
    x2_hle_return(c, 0);
}
static void di_GetDeviceData(CPU *c)
{
    if (c->r9) wr32(c->r9, 0);
    x2_hle_return(c, 0);
}
static void di_EnumDevices(CPU *c) { (void)c; x2_hle_return(c, 0); }
static const x2_com_iface IF_DIDEV;
static void di_CreateDevice(CPU *c)
{
    if (!c->r8) { x2_hle_return(c, 0x80070057u); return; }
    x2_com_obj *d = x2_com_new(&IF_DIDEV, NULL, NULL, NULL);
    wr64(c->r8, x2_com_guest(d));
    x2_hle_return(c, 0);
}

static const x2_iid DI8_IIDS[] = { IID_IDirectInput8A, IID_IDirectInput8W };
static const char *const DI8_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "CreateDevice", "EnumDevices", "GetDeviceStatus",
    "RunControlPanel", "Initialize", "FindDevice", "EnumDevicesBySemantics", "ConfigureDevices"
};
static const x2_hle_fn DI8_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, di_CreateDevice, di_EnumDevices, di_ok,
    di_ok, di_ok, di_ok, di_ok, di_ok
};
static const x2_com_iface IF_DI8 = { "IDirectInput8", DI8_IIDS, 2, 11, DI8_METHODS, DI8_NAMES };

static const x2_iid DIDEV_IIDS[] = {
    IID_IDirectInputDevice8A, IID_IDirectInputDevice8W, IID_IDirectInputDevice7W
};
static const char *const DIDEV_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "GetCapabilities", "EnumObjects", "GetProperty",
    "SetProperty", "Acquire", "Unacquire", "GetDeviceState", "GetDeviceData", "SetDataFormat",
    "SetEventNotification", "SetCooperativeLevel", "GetObjectInfo", "GetDeviceInfo",
    "RunControlPanel", "Initialize", "CreateEffect", "EnumEffects", "GetEffectInfo",
    "GetForceFeedbackState", "SendForceFeedbackCommand", "EnumCreatedEffectObjects", "Escape",
    "Poll", "SendDeviceData", "EnumEffectsInFile", "WriteEffectToFile", "BuildActionMap",
    "SetActionMap", "GetImageInfo"
};
static const x2_hle_fn DIDEV_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, di_GetCapabilities, di_ok, di_ok,
    di_ok, di_ok, di_ok, di_GetDeviceState, di_GetDeviceData, di_ok,
    di_ok, di_ok, di_ok, di_ok,
    di_ok, di_ok, di_ok, di_ok, di_ok,
    di_ok, di_ok, di_ok, di_ok,
    di_ok, di_ok, di_ok, di_ok, di_ok,
    di_ok, di_ok
};
static const x2_com_iface IF_DIDEV = { "IDirectInputDevice8", DIDEV_IIDS, 3, 32, DIDEV_METHODS, DIDEV_NAMES };

static void h_DirectInput8Create(CPU *c)
{
    uint32_t version = (uint32_t)c->rdx;
    uint64_t riid = c->r8, out = c->r9;
    (void)version;
    if (!out) { x2_hle_return(c, 0x80070057u); return; }
    x2_com_obj *o = x2_com_new(&IF_DI8, NULL, NULL, NULL);
    uint32_t d1 = 0;
    if (riid) memcpy(&d1, (const void *)(uintptr_t)riid, 4);
    if (d1 == 0xbf798031u || d1 == 0xbf798030u) {
        uint64_t g = x2_com_guest(o);
        wr64(out, g);
        x2_hle_return(c, 0);
        return;
    }
    uint32_t hr = x2_com_query(o, riid, out);
    x2_com_release(o);
    if (hr) {
        uint32_t d1; uint16_t d2, d3;
        memcpy(&d1, (const void *)(uintptr_t)riid, 4);
        memcpy(&d2, (const void *)(uintptr_t)(riid + 4), 2);
        memcpy(&d3, (const void *)(uintptr_t)(riid + 6), 2);
        fprintf(stderr, "x2 dinput: DirectInput8Create riid unsupported {%08x-%04x-%04x}\n",
                d1, d2, d3);
    }
    x2_hle_return(c, hr);
}

/* ---- CryptoAPI placeholder --------------------------------------------
 * The engine creates a provider, hashes/signs data (Steam ticket and config
 * paths).  A provider and hash objects succeed with deterministic synthetic
 * output so initialization can proceed; cryptographic verification against
 * Steam is handled by the fake Steam layer anyway. */
#define CRYPT_HASH_MAX 64
#define CRYPT_HASH_BASE 0x00C20000ull
typedef struct { int used; uint64_t state; uint32_t size; } crypt_hash;
static crypt_hash g_hashes[CRYPT_HASH_MAX];
static uint64_t g_rand_state = 0x9E3779B97F4A7C15ull;

static uint64_t crypt_rand64(void)
{
    uint64_t x = g_rand_state;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    g_rand_state = x;
    return x;
}
static crypt_hash *crypt_hash_of(uint64_t h)
{
    uint64_t i = (h - CRYPT_HASH_BASE) / 4;
    return h >= CRYPT_HASH_BASE && (h - CRYPT_HASH_BASE) % 4 == 0 &&
           i < CRYPT_HASH_MAX && g_hashes[i].used ? &g_hashes[i] : NULL;
}
/* SystemFunction036 = RtlGenRandom: fill the caller's buffer. */
static void h_SystemFunction036(CPU *c)
{
    uint32_t n = (uint32_t)c->rdx;
    uint64_t p = c->rcx;
    if (p) for (uint32_t i = 0; i < n; i++) wr8(p + i, (uint8_t)crypt_rand64());
    x2_hle_return(c, 1);
}

static void h_CryptAcquireContext(CPU *c)
{
    if (c->rcx) wr64(c->rcx, 0x00C10000ull);
    x2_hle_return(c, 1);
}
static void h_CryptReleaseContext(CPU *c) { (void)c; x2_hle_return(c, 1); }
static void h_CryptGenRandom(CPU *c)
{
    uint32_t n = (uint32_t)c->rdx;
    uint64_t p = c->r8;
    if (p) for (uint32_t i = 0; i < n; i++) wr8(p + i, (uint8_t)crypt_rand64());
    x2_hle_return(c, 1);
}
static void h_CryptCreateHash(CPU *c)
{
    uint64_t pp = x2_arg(c, 4);
    for (int i = 0; i < CRYPT_HASH_MAX; i++) {
        if (g_hashes[i].used) continue;
        g_hashes[i].used = 1;
        g_hashes[i].state = 0xcbf29ce484222325ull;
        g_hashes[i].size = 20;
        if (pp) wr64(pp, CRYPT_HASH_BASE + 4ull * (uint64_t)i);
        x2_hle_return(c, 1);
        return;
    }
    x2_hle_return(c, 0);
}
static void h_CryptHashData(CPU *c)
{
    crypt_hash *h = crypt_hash_of(c->rcx);
    if (!h) { x2_hle_return(c, 0); return; }
    uint32_t n = (uint32_t)c->r8;
    uint64_t p = c->rdx;
    for (uint32_t i = 0; i < n; i++) {
        h->state ^= rd8(p + i);
        h->state *= 0x100000001b3ull;
    }
    x2_hle_return(c, 1);
}
static void h_CryptGetHashParam(CPU *c)
{
    crypt_hash *h = crypt_hash_of(c->rcx);
    uint32_t param = (uint32_t)c->rdx;
    uint64_t buf = c->r8, lenp = c->r9;
    if (!h || !lenp) { x2_hle_return(c, 0); return; }
    uint32_t cap = rd32(lenp);
    if (param == 4) {                                   /* HP_HASHSIZE */
        if (buf && cap >= 4) wr32(buf, h->size);
        wr32(lenp, 4);
        x2_hle_return(c, 1);
        return;
    }
    if (param != 2) { x2_hle_return(c, 0); return; }    /* HP_HASHVAL */
    uint32_t n = h->size;
    if (buf && cap >= n) {
        uint64_t s = h->state;
        for (uint32_t i = 0; i < n; i++) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            wr8(buf + i, (uint8_t)(s >> 24));
        }
    }
    wr32(lenp, n);
    x2_hle_return(c, 1);
}
static void h_CryptDestroyHash(CPU *c)
{
    crypt_hash *h = crypt_hash_of(c->rcx);
    if (h) h->used = 0;
    x2_hle_return(c, 1);
}
static void h_CryptSetHashParam(CPU *c) { (void)c; x2_hle_return(c, 1); }
static void h_CryptGetProvParam(CPU *c)
{
    if (c->r9) wr32(c->r9, 0);
    x2_hle_return(c, 1);
}
static void h_CryptEnumProviders(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_CryptGetUserKey(CPU *c)
{
    if (c->r8) wr64(c->r8, 0x00C30000ull);
    x2_hle_return(c, 1);
}
static void h_CryptSignHash(CPU *c)
{
    uint64_t sig = x2_arg(c, 4), lenp = x2_arg(c, 5);
    uint32_t n = 256;
    if (sig && lenp && rd32(lenp) >= n) {
        for (uint32_t i = 0; i < n; i++) wr8(sig + i, (uint8_t)crypt_rand64());
        wr32(lenp, n);
        x2_hle_return(c, 1);
    }
    if (lenp) wr32(lenp, n);
    x2_hle_return(c, 0);
}
static void h_CryptExportKey(CPU *c)
{
    uint64_t lenp = x2_arg(c, 5);
    if (lenp) wr32(lenp, 0);
    x2_hle_return(c, 0);
}
static void h_CryptDecrypt(CPU *c)
{
    uint64_t lenp = x2_arg(c, 5);
    (void)lenp;
    x2_hle_return(c, 1);
}
static void h_CryptDestroyKey(CPU *c) { (void)c; x2_hle_return(c, 1); }

/* The registry is empty: opening any key reports ERROR_FILE_NOT_FOUND and
 * leaves the result handle NULL, so no valid key handle ever exists and the
 * per-handle calls answer ERROR_INVALID_HANDLE.  Programs read optional
 * settings from it and fall back to their defaults. */
static void h_RegOpenKey(CPU *c)
{
    /* RegOpenKeyEx(hkey, subkey, options, sam, *result) / RegOpenKey(hkey, subkey, *result) */
    x2_hle_return(c, 2);
}
static void h_reg_invalid_handle(CPU *c) { x2_hle_return(c, 6); }

const x2_hle_entry x2_win64_hle_misc[] = {
    { "imm32.dll", "ImmDisableIME", h_ImmDisableIME },
    { "d3d9.dll", "D3DPERF_GetStatus", h_D3DPERF_GetStatus },
    { "d3dx11_43.dll", "D3DX11SaveTextureToFileW", h_fail },
    { "d3dcompiler_43.dll", "D3DGetBlobPart", h_D3DGetBlobPart },
    { "dinput8.dll", "DirectInput8Create", h_DirectInput8Create },
    { "amd_ags_x64.dll", "agsInit", h_ags_fail },
    { "combase.dll", "RoInitialize", h_RoInitialize },
    { "combase.dll", "RoUninitialize", h_RoUninitialize },
    { "combase.dll", "RoGetActivationFactory", h_RoFail },
    { "combase.dll", "RoActivateInstance", h_RoFail },
    { "amd_ags_x64.dll", "agsDeInit", h_zero },
    { "amd_ags_x64.dll", "agsSetDisplayMode", h_ags_fail },
    { "crypt32.dll", "CertOpenStore", h_crypt_fail },
    { "crypt32.dll", "CertFindCertificateInStore", h_crypt_fail },
    { "crypt32.dll", "CertEnumCertificatesInStore", h_crypt_fail },
    { "crypt32.dll", "CertDuplicateCertificateContext", h_crypt_fail },
    { "crypt32.dll", "CertGetCertificateContextProperty", h_crypt_fail },
    { "crypt32.dll", "CertFreeCertificateContext", h_crypt_fail },
    { "crypt32.dll", "CertCloseStore", h_crypt_fail },
    { "advapi32.dll", "RegOpenKeyExA", h_RegOpenKey },
    { "advapi32.dll", "RegOpenKeyExW", h_RegOpenKey },
    { "advapi32.dll", "RegOpenKeyA", h_RegOpenKey },
    { "advapi32.dll", "RegOpenKeyW", h_RegOpenKey },
    { "advapi32.dll", "RegQueryValueExA", h_reg_invalid_handle },
    { "advapi32.dll", "RegQueryValueExW", h_reg_invalid_handle },
    { "advapi32.dll", "RegEnumKeyA", h_reg_invalid_handle },
    { "advapi32.dll", "RegCloseKey", h_reg_invalid_handle },
    { "advapi32.dll", "RegisterTraceGuidsW", h_RegisterTraceGuidsW },
    { "advapi32.dll", "UnregisterTraceGuids", h_trace_ok },
    { "advapi32.dll", "TraceEvent", h_trace_ok },
    { "advapi32.dll", "GetTraceLoggerHandle", h_zero },
    { "advapi32.dll", "GetTraceEnableLevel", h_zero },
    { "advapi32.dll", "GetTraceEnableFlags", h_zero },
    { "advapi32.dll", "InitializeSecurityDescriptor", h_true },
    { "advapi32.dll", "SetSecurityDescriptorDacl", h_true },
    { "advapi32.dll", "GetUserNameW", h_GetUserNameW },
    { "advapi32.dll", "GetUserNameA", h_GetUserNameA },
    { "advapi32.dll", "SystemFunction036", h_SystemFunction036 },
    { "advapi32.dll", "CryptAcquireContextA", h_CryptAcquireContext },
    { "advapi32.dll", "CryptAcquireContextW", h_CryptAcquireContext },
    { "advapi32.dll", "CryptReleaseContext", h_CryptReleaseContext },
    { "advapi32.dll", "CryptGenRandom", h_CryptGenRandom },
    { "advapi32.dll", "CryptCreateHash", h_CryptCreateHash },
    { "advapi32.dll", "CryptHashData", h_CryptHashData },
    { "advapi32.dll", "CryptGetHashParam", h_CryptGetHashParam },
    { "advapi32.dll", "CryptSetHashParam", h_CryptSetHashParam },
    { "advapi32.dll", "CryptDestroyHash", h_CryptDestroyHash },
    { "advapi32.dll", "CryptGetProvParam", h_CryptGetProvParam },
    { "advapi32.dll", "CryptEnumProvidersW", h_CryptEnumProviders },
    { "advapi32.dll", "CryptGetUserKey", h_CryptGetUserKey },
    { "advapi32.dll", "CryptSignHashW", h_CryptSignHash },
    { "advapi32.dll", "CryptExportKey", h_CryptExportKey },
    { "advapi32.dll", "CryptDecrypt", h_CryptDecrypt },
    { "advapi32.dll", "CryptDestroyKey", h_CryptDestroyKey },
    { 0, 0, 0 },
};
