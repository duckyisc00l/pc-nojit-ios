/* Host-only GPU backend registration.
 *
 * d3d11.c talks to whichever backend the host installs; NULL keeps the null
 * backend that only maintains CPU-visible resource contents.  The Metal host
 * installs x2_gpu_api before guest threads start.
 */
#include "x2_gpu.h"

static const x2_gpu_api *g_backend;

void x2_gpu_install(const x2_gpu_api *api)
{
    g_backend = api;
}

const x2_gpu_api *x2_gpu_backend(void)
{
    return g_backend;
}
