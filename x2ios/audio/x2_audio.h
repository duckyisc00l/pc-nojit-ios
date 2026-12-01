/* The HLE tables the audio layer exposes to the host */
#ifndef X2_AUDIO_H
#define X2_AUDIO_H

#include "x2_pcrecomp.h"

extern const x2_hle_entry x2_audio_hle_dsound[];   /* dsound.dll: device, primary and secondary buffers */

/* Host sound device: once attached, play positions advance with what the device consumes; render outputs interleaved stereo float and may be called on the device thread.
 * period is the estimated frames per read; render updates it from the actual requests. */
void x2_audio_attach(uint32_t rate, uint32_t period);
void x2_audio_render(float *out, uint32_t frames);
/* Console host: write the mix as WAV in real time (X2_AUDIO_DUMP) */
void x2_audio_dump_start(const char *path);

#endif
