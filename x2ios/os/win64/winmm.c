/* Multimedia timer HLE: the timer-resolution calls and timeGetTime.
 *
 * timeGetTime is the system tick in milliseconds; the host monotonic clock
 * has the same progress and no wraparound concerns beyond the 32-bit result.
 */
#include "win64.h"

static void h_timeBeginPeriod(CPU *c) { x2_hle_return(c, 0); }   /* TIMERR_NOERROR */
static void h_timeEndPeriod(CPU *c) { x2_hle_return(c, 0); }
static void h_timeGetTime(CPU *c)
{
    x2_hle_return(c, (uint32_t)(x2_win64_monotonic_ns() / 1000000));
}

/* The waveform (MME) device lists are empty: sound output is offered through
 * DirectSound only (audio/dsound.c), so middleware that probes several output
 * APIs settles on that one. */
static void h_waveGetNumDevs(CPU *c) { x2_hle_return(c, 0); }

const x2_hle_entry x2_win64_hle_winmm[] = {
    { "winmm.dll", "timeBeginPeriod", h_timeBeginPeriod },
    { "winmm.dll", "timeEndPeriod", h_timeEndPeriod },
    { "winmm.dll", "timeGetTime", h_timeGetTime },
    { "winmm.dll", "waveOutGetNumDevs", h_waveGetNumDevs },
    { "winmm.dll", "waveInGetNumDevs", h_waveGetNumDevs },
    { 0, 0, 0 },
};

void x2_win64_winmm_reset(void)
{
}
