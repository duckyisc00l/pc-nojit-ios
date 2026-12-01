/* Without CRT we supply the static TLS directory ourselves (the same layout as MSVC's tlssup.c), plus one TLS callback. */
#include <windows.h>

ULONG _tls_index = 0;

#pragma data_seg(".tls")
char _tls_start = 0;
#pragma data_seg(".tls$ZZZ")
char _tls_end = 0;
#pragma data_seg()

#pragma section(".CRT$XLA", long, read)
#pragma section(".CRT$XLB", long, read)
#pragma section(".CRT$XLZ", long, read)
#pragma section(".rdata$T", long, read)

/* The callback counts by reason, and the guest prints the result: process attach once, thread attach/detach each = number of threads */
volatile LONG g_tls_cb_count[4];

static void NTAPI tls_cb(PVOID h, DWORD reason, PVOID reserved)
{
    (void)h; (void)reserved;
    if (reason < 4) InterlockedIncrement(&g_tls_cb_count[reason]);
}

__declspec(allocate(".CRT$XLA")) PIMAGE_TLS_CALLBACK __xl_a = 0;
__declspec(allocate(".CRT$XLB")) PIMAGE_TLS_CALLBACK __xl_b = tls_cb;
__declspec(allocate(".CRT$XLZ")) PIMAGE_TLS_CALLBACK __xl_z = 0;

__declspec(allocate(".rdata$T")) const IMAGE_TLS_DIRECTORY64 _tls_used = {
    (ULONGLONG)&_tls_start, (ULONGLONG)&_tls_end, (ULONGLONG)&_tls_index,
    (ULONGLONG)(&__xl_a + 1), 0, 0,
};
