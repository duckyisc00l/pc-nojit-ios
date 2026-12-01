/* Shell user folders map to the host working directory; the standard folders of a virtual user profile are created on demand. */
#include "win64.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#define make_dir(p) mkdir((p), 0755)
#endif

static int ensure_dir(const char *path)
{
    if (make_dir(path) == 0) return 0;
    struct stat st;
    return errno == EEXIST && stat(path, &st) == 0 && (st.st_mode & S_IFDIR) ? 0 : -1;
}

static void h_SHGetFolderPathW(CPU *c)
{
    uint32_t folder = (uint32_t)c->rdx;
    uint64_t dest = x2_arg(c, 4);
    if (dest) wr16(dest, 0);
    if (!dest || c->r8 || c->r9 > 1) {
        x2_hle_return(c, 0x80070057u);     /* E_INVALIDARG */
        return;
    }
    if ((folder & 0xff) != 0x1a || (folder & ~0xc0ffu)) {
        fprintf(stderr, "x2 shell32: unsupported CSIDL %#x\n", folder);
        abort();
    }
    const char *work = x2_win64_proc()->workdir;
    char path[1200];
    const char *parts[] = { "AppData", "AppData/Roaming" };
    for (size_t i = 0; !(folder & 0x4000) && i < sizeof parts / sizeof parts[0]; i++) {
        int n = snprintf(path, sizeof path, "%s/%s", work, parts[i]);
        if (n < 0 || (size_t)n >= sizeof path || ensure_dir(path)) {
            x2_hle_return(c, 0x80070005u); /* HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) */
            return;
        }
    }
    x2_utf8_to_utf16("C:\\x2\\work\\AppData\\Roaming", -1, dest, 260);
    x2_hle_return(c, 0);                  /* S_OK */
}

static const char *base_name(const char *p)
{
    const char *b = p;
    for (; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':') b = p + 1;
    return b;
}

static int name_equal(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? *a + 32 : *a, y = *b >= 'A' && *b <= 'Z' ? *b + 32 : *b;
        if (x != y) return 0;
    }
    return *a == *b;
}

/* ExtractIconA(hinst, file, index): knows only the main image itself (counted by RT_GROUP_ICON); index = -1 returns the number of icons.
 * Icon handles are opaque numbers; other files count as having no icon (NULL) */
static void h_ExtractIconA(CPU *c)
{
    const char *file = c->rdx ? (const char *)(uintptr_t)c->rdx : "";
    const char *main_path = x2_win64_proc()->module_path;
    uint32_t index = (uint32_t)c->r8;
    uint32_t n = main_path && name_equal(base_name(file), base_name(main_path)) ? x2_win64_resource_count(0, 14) : 0;
    if (index == 0xFFFFFFFFu) { x2_hle_return(c, n); return; }
    x2_hle_return(c, index < n ? 0x6000ull + 4ull * index : 0);
}

/* CommandLineToArgvW: Windows applies its own quote/backslash rules and frees
 * the result with LocalFree.  The whole array and its strings live in one
 * block with the same 16-byte header LocalFree expects. */
#define NO_TOKEN ((size_t)-1)

static size_t token_scan(uint64_t *pp, uint64_t end, int first, uint16_t *dst)
{
    uint64_t p = *pp;
    for (;;) {
        if (p >= end) { *pp = p; return NO_TOKEN; }
        uint16_t ch = rd16(p);
        if (ch != ' ' && ch != '\t') break;
        p += 2;
    }
    if (!rd16(p)) { *pp = p; return NO_TOKEN; }
    size_t n = 0;
    int quote = 0;
    if (first) {
        /* argv[0] stops at the closing quote (if it opens with one) or at the
         * first blank; the escaping rules apply to the remaining arguments. */
        if (rd16(p) == '"') { quote = 1; p += 2; }
        for (;;) {
            if (p >= end) break;
            uint16_t ch = rd16(p);
            if (!ch) break;
            if (quote) {
                if (ch == '"') { p += 2; break; }
            } else if (ch == ' ' || ch == '\t') break;
            if (dst) dst[n] = ch;
            n++; p += 2;
        }
        *pp = p;
        return n;
    }
    for (;;) {
        if (p >= end) break;
        uint16_t ch = rd16(p);
        if (!ch) break;
        if (ch == ' ' || ch == '\t') break;
        if (ch == '\\') {
            uint64_t q = p;
            size_t bs = 0;
            while (q < end && rd16(q) == '\\') { bs++; q += 2; }
            if (q < end && rd16(q) == '"') {
                for (size_t k = 0; k < bs / 2; k++) { if (dst) dst[n] = '\\'; n++; }
                if (bs & 1) { if (dst) dst[n] = '"'; n++; q += 2; }
                else { quote = !quote; q += 2; }
                p = q;
                continue;
            }
            for (size_t k = 0; k < bs; k++) { if (dst) dst[n] = '\\'; n++; }
            p = q;
            continue;
        }
        if (ch == '"') { quote = !quote; p += 2; continue; }
        if (dst) dst[n] = ch;
        n++; p += 2;
    }
    *pp = p;
    return n;
}

static void h_CommandLineToArgvW(CPU *c)
{
    uint64_t numptr = c->rdx;
    if (numptr) wr32(numptr, 0);

    uint16_t module_w[1200];
    const char *mp = x2_win64_proc()->module_path;
    if (!mp || !*mp) mp = "x2.exe";
    x2_utf8_to_utf16(mp, -1, (uint64_t)(uintptr_t)module_w, 1200);

    uint64_t src = c->rcx;
    if (!src || !rd16(src)) src = (uint64_t)(uintptr_t)module_w;
    uint64_t end = src;
    while (rd16(end)) end += 2;

    uint64_t p = src;
    size_t argc = 0, units = 0;
    int first = 1;
    for (;;) {
        size_t n = token_scan(&p, end, first, NULL);
        if (n == NO_TOKEN) break;
        argc++;
        units += n + 1;
        first = 0;
    }
    if (argc == 0) {                       /* blank command line: argv[0] only */
        src = (uint64_t)(uintptr_t)module_w;
        end = src;
        while (rd16(end)) end += 2;
        p = src;
        size_t n = token_scan(&p, end, 1, NULL);
        argc = 1;
        units = n + 1;
    }
    if (argc > 0x10000 || units > 0x100000) {
        x2_win64_set_last_error(87);       /* ERROR_INVALID_PARAMETER */
        x2_hle_return(c, 0);
        return;
    }

    size_t arr_bytes = (argc + 1) * sizeof(uint64_t);
    size_t payload = arr_bytes + units * 2;
    uint8_t *base = calloc(1, payload + 16);
    if (!base) {
        x2_win64_set_last_error(8);        /* ERROR_NOT_ENOUGH_MEMORY */
        x2_hle_return(c, 0);
        return;
    }
    memcpy(base, &payload, 8);
    uint8_t *blk = base + 16;
    uint64_t str = (uint64_t)(uintptr_t)(blk + arr_bytes);

    p = src;
    first = 1;
    for (size_t i = 0; i < argc; i++) {
        wr64((uint64_t)(uintptr_t)(blk + i * sizeof(uint64_t)), str);
        size_t n = token_scan(&p, end, first, (uint16_t *)(uintptr_t)str);
        str += (n + 1) * 2;
        first = 0;
    }
    wr64((uint64_t)(uintptr_t)(blk + argc * sizeof(uint64_t)), 0);
    if (numptr) wr32(numptr, (uint32_t)argc);
    x2_hle_return(c, (uint64_t)(uintptr_t)blk);
}

const x2_hle_entry x2_win64_hle_shell[] = {
    { "shell32.dll", "CommandLineToArgvW", h_CommandLineToArgvW },
    { "shell32.dll", "ExtractIconA", h_ExtractIconA },
    { "shell32.dll", "SHGetFolderPathW", h_SHGetFolderPathW },
    { 0, 0, 0 },
};
