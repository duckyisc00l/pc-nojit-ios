/* The console host's stand-in sound device: with X2_AUDIO_DUMP=<path> it pulls the mix at 48 kHz in 10 ms periods by real time
 * and writes a 16-bit stereo WAV. It takes the same device-driven path as the iOS device callback, to check the mix locally. */
#include "x2_audio.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

extern uint64_t x2_win64_monotonic_ns(void);

enum { RATE = 48000, PERIOD = 480 };
static FILE *g_wav;

static void write_header(uint32_t data_bytes)
{
    uint8_t h[44] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0 };
    uint32_t v = 36 + data_bytes; memcpy(h + 4, &v, 4);
    v = RATE; memcpy(h + 24, &v, 4);
    v = RATE * 4; memcpy(h + 28, &v, 4);
    h[32] = 4; h[34] = 16;
    memcpy(h + 36, "data", 4); memcpy(h + 40, &data_bytes, 4);
    fseek(g_wav, 0, SEEK_SET); fwrite(h, 1, sizeof h, g_wav); fseek(g_wav, 0, SEEK_END);
}

static void pump(void)
{
    static float mixed[PERIOD * 2];
    static int16_t pcm[PERIOD * 2];
    uint64_t start = x2_win64_monotonic_ns(), done = 0;
    for (;;) {
        uint64_t due = (x2_win64_monotonic_ns() - start) * RATE / 1000000000ull;
        while (done + PERIOD <= due) {
            x2_audio_render(mixed, PERIOD);
            for (unsigned i = 0; i < PERIOD * 2; i++) pcm[i] = (int16_t)(mixed[i] * 32767.0f);
            fwrite(pcm, sizeof pcm, 1, g_wav);
            done += PERIOD;
            /* The process may be ended outright at the observation limit, so the header is updated every period */
            write_header((uint32_t)(done * 4));
            fflush(g_wav);
        }
#ifdef _WIN32
        Sleep(2);
#else
        struct timespec t = { 0, 2000000 };
        nanosleep(&t, NULL);
#endif
    }
}

#ifdef _WIN32
static DWORD WINAPI pump_thread(void *unused) { (void)unused; pump(); return 0; }
#else
static void *pump_thread(void *unused) { (void)unused; pump(); return NULL; }
#endif

void x2_audio_dump_start(const char *path)
{
    g_wav = fopen(path, "wb");
    if (!g_wav) { fprintf(stderr, "x2 audio: cannot write %s\n", path); abort(); }
    write_header(0);
    x2_audio_attach(RATE, PERIOD);
#ifdef _WIN32
    if (!CreateThread(NULL, 0, pump_thread, NULL, 0, NULL)) abort();
#else
    pthread_t t;
    if (pthread_create(&t, NULL, pump_thread, NULL)) abort();
    pthread_detach(t);
#endif
}
