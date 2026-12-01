/* steam_api64 HLE: no real Steam client on the target.
 *
 * The game's startup checks the flat accessors for NULL before it even asks
 * for a language or the installed depots, so the accessors hand out small
 * guest-side objects whose vtables are host-callable sentinels.  Each slot
 * logs the first few calls and returns a plausible offline value; this both
 * keeps the title moving and records exactly which Steam methods it needs.
 */
#include "win64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    X2_SI_APPS, X2_SI_UTILS, X2_SI_USER, X2_SI_USERSTATS, X2_SI_FRIENDS, X2_SI_CLIENT,
    SI_REMOTE, SI_MATCHMAKING, SI_NETWORKING, SI_COUNT
};

static const char *const IFACE_NAMES[SI_COUNT] = {
    "SteamApps", "SteamUtils", "SteamUser", "SteamUserStats", "SteamFriends",
    "SteamClient", "SteamRemoteStorage", "SteamMatchmaking", "SteamNetworking"
};

#define STEAM_VT_SLOTS 96
#define STEAM_APPID 814380u            /* 0xC6D2C */
#define DEPOT_ENGLISH 0xC6D30u

typedef struct { uint8_t iface, slot; } steam_slot_ctx;

static uint64_t g_obj[SI_COUNT];                 /* one-qword guest object */
static uint64_t g_vt[SI_COUNT][STEAM_VT_SLOTS];
static steam_slot_ctx g_sctx[SI_COUNT][STEAM_VT_SLOTS];
static uint8_t g_logged[SI_COUNT][STEAM_VT_SLOTS];
static int g_ready;

static void steam_method(CPU *c)
{
    const steam_slot_ctx *s = x2_rt_host_ctx();
    int i = s->iface, n = s->slot;
    if (!g_logged[i][n] || g_logged[i][n] < 4) {
        if (g_logged[i][n] < 4)
            fprintf(stderr, "x2 steam: %s[%d] (this %#llx, a1 %#llx, a2 %#llx)\n",
                    IFACE_NAMES[i], n, (unsigned long long)c->rcx,
                    (unsigned long long)c->rdx, (unsigned long long)c->r8);
        g_logged[i][n]++;
    }

    uint64_t r = 0;
    if (i == X2_SI_APPS) {
        if (n == 4) r = (uint64_t)(uintptr_t)"english";        /* GetCurrentGameLanguage */
        else if (n == 5) r = (uint64_t)(uintptr_t)"english";   /* GetAvailableGameLanguages */
        else if (n == 6) r = 1;                                /* BIsSubscribedApp */
        else if (n == 7) r = 0;                                /* BIsDlcInstalled */
        else if (n == 17) {                                    /* GetInstalledDepots */
            uint64_t buf = c->rdx, cap = c->r8;
            if (buf && cap) {
                wr32(buf, DEPOT_ENGLISH);
                r = 1;
            }
        }
    } else if (i == X2_SI_UTILS) {
        if (n == 9) r = STEAM_APPID;                           /* GetAppID */
        else if (n == 23) r = (uint64_t)(uintptr_t)"english";  /* GetSteamUILanguage */
        else if (n == 0) r = 1;                                /* GetSecondsSinceAppActive */
    } else if (i == X2_SI_USER) {
        if (n == 0) r = 1;                                     /* BLoggedOn */
        else if (n == 1) r = 0x0110000100000001ull;            /* GetSteamID: valid account id */
    } else if (i == X2_SI_USERSTATS) {
        if (n == 0) r = 1;                                     /* RequestCurrentStats */
        else if (n == 1 || n == 2) {                           /* GetStat float/int */
            if (c->r8) wr32(c->r8, 0);
            r = 1;
        } else if (n == 3 || n == 4 || n == 10) r = 1;         /* SetStat / StoreStats */
    } else if (i == X2_SI_CLIENT) {
        if (n == 0) r = 1;                                     /* CreateSteamPipe */
        else if (n == 2) r = 1;                                /* ConnectToGlobalUser */
        else if (n == 5) r = g_obj[X2_SI_USER];                   /* GetISteamUser */
        else if (n == 8) r = g_obj[X2_SI_FRIENDS];                /* GetISteamFriends */
        else if (n == 9) r = g_obj[X2_SI_UTILS];                  /* GetISteamUtils */
        else if (n == 13) r = g_obj[X2_SI_USERSTATS];             /* GetISteamUserStats */
        else if (n == 15) r = g_obj[X2_SI_APPS];                  /* GetISteamApps */
        else if (n == 17) r = g_obj[SI_REMOTE];                /* GetISteamRemoteStorage */
    }
    x2_hle_return(c, r);
}

static void steam_init(void)
{
    if (g_ready) return;
    g_ready = 1;
    for (int i = 0; i < SI_COUNT; i++) {
        uint64_t *obj = calloc(1, sizeof(uint64_t));
        if (!obj) abort();
        for (int n = 0; n < STEAM_VT_SLOTS; n++) {
            g_sctx[i][n].iface = (uint8_t)i;
            g_sctx[i][n].slot = (uint8_t)n;
            g_vt[i][n] = x2_rt_host_callable(steam_method, &g_sctx[i][n]);
        }
        obj[0] = (uint64_t)(uintptr_t)g_vt[i];
        g_obj[i] = (uint64_t)(uintptr_t)obj;
    }
}

static void h_SteamAPI_Init(CPU *c)
{
    fprintf(stderr, "x2 steam: SteamAPI_Init -> true (caller %#llx)\n",
            (unsigned long long)rd64(c->rsp));
    steam_init();
    x2_hle_return(c, 1);
}
static void h_SteamAPI_Shutdown(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_SteamAPI_RunCallbacks(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_SteamAPI_RegisterCallback(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_SteamAPI_UnregisterCallback(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_SteamAPI_RegisterCallResult(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_SteamAPI_UnregisterCallResult(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_SteamAPI_Restart(CPU *c)
{
    fprintf(stderr, "x2 steam: RestartAppIfNecessary -> false\n");
    x2_hle_return(c, 0);
}

#define ACCESSOR(enum_name, name) \
    static void h_##name(CPU *c) { \
        steam_init(); \
        x2_hle_return(c, g_obj[enum_name]); \
    }
ACCESSOR(X2_SI_APPS, SteamApps)
ACCESSOR(X2_SI_UTILS, SteamUtils)
ACCESSOR(X2_SI_USER, SteamUser)
ACCESSOR(X2_SI_USERSTATS, SteamUserStats)
ACCESSOR(X2_SI_FRIENDS, SteamFriends)
ACCESSOR(X2_SI_CLIENT, SteamClient)
ACCESSOR(SI_REMOTE, SteamRemoteStorage)
ACCESSOR(SI_MATCHMAKING, SteamMatchmaking)
ACCESSOR(SI_NETWORKING, SteamNetworking)

const x2_hle_entry x2_win64_hle_steam[] = {
    { "steam_api64.dll", "SteamAPI_Init", h_SteamAPI_Init },
    { "steam_api64.dll", "SteamAPI_Shutdown", h_SteamAPI_Shutdown },
    { "steam_api64.dll", "SteamAPI_RunCallbacks", h_SteamAPI_RunCallbacks },
    { "steam_api64.dll", "SteamAPI_RegisterCallback", h_SteamAPI_RegisterCallback },
    { "steam_api64.dll", "SteamAPI_UnregisterCallback", h_SteamAPI_UnregisterCallback },
    { "steam_api64.dll", "SteamAPI_RegisterCallResult", h_SteamAPI_RegisterCallResult },
    { "steam_api64.dll", "SteamAPI_UnregisterCallResult", h_SteamAPI_UnregisterCallResult },
    { "steam_api64.dll", "SteamAPI_RestartAppIfNecessary", h_SteamAPI_Restart },
    { "steam_api64.dll", "SteamUtils", h_SteamUtils },
    { "steam_api64.dll", "SteamUserStats", h_SteamUserStats },
    { "steam_api64.dll", "SteamApps", h_SteamApps },
    { "steam_api64.dll", "SteamUser", h_SteamUser },
    { "steam_api64.dll", "SteamFriends", h_SteamFriends },
    { "steam_api64.dll", "SteamRemoteStorage", h_SteamRemoteStorage },
    { "steam_api64.dll", "SteamMatchmaking", h_SteamMatchmaking },
    { "steam_api64.dll", "SteamNetworking", h_SteamNetworking },
    { "steam_api64.dll", "SteamClient", h_SteamClient },
    { 0, 0, 0 },
};
