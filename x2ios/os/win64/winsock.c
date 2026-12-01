/* Winsock 1/2 basics on a host without a network stack.
 *
 * Startup, byte-order helpers and error state are real; socket operations
 * report the usual failure values so a title that probes for an online
 * service can fall back to offline behaviour instead of treating fd 0 as a
 * live socket.  The recovered tree lost the original full layer.
 */
#include "win64.h"

#include <string.h>

#define SOCKET_ERROR (-1)
#define INVALID_SOCKET (~(uint64_t)0)
#define WSAENETUNREACH 10051
#define WSAEINVAL 10022

static _Thread_local int t_wsa_error;

static void h_WSAStartup(CPU *c)
{
    uint32_t version = (uint32_t)c->rcx;
    uint64_t data = c->rdx;
    if (data) {
        uint8_t w[408];
        memset(w, 0, sizeof w);
        uint16_t v = (uint16_t)(version ? version : 0x0202);
        memcpy(w, &v, 2);
        memcpy(w + 2, &v, 2);
        const char *desc = "WinSock 2.0";
        memcpy(w + 4, desc, strlen(desc));
        memcpy((void *)(uintptr_t)data, w, sizeof w);
    }
    x2_hle_return(c, 0);
}

static void h_WSACleanup(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_WSAGetLastError(CPU *c) { x2_hle_return(c, (uint32_t)t_wsa_error); }
static void h_WSASetLastError(CPU *c) { t_wsa_error = (int)(uint32_t)c->rcx; x2_hle_return(c, 0); }

static void h_htons(CPU *c) { x2_hle_return(c, (uint16_t)((c->rcx & 0xff) << 8 | (c->rcx >> 8 & 0xff))); }
static void h_ntohs(CPU *c) { h_htons(c); }
static void h_htonl(CPU *c)
{
    uint32_t v = (uint32_t)c->rcx;
    x2_hle_return(c, (uint32_t)(v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24));
}
static void h_ntohl(CPU *c) { h_htonl(c); }

static void h_gethostname(CPU *c)
{
    uint64_t buf = c->rcx;
    uint64_t len = c->rdx;
    const char *name = "x2ios";
    size_t n = strlen(name);
    if (!buf || len <= n) { t_wsa_error = WSAEINVAL; x2_hle_return(c, SOCKET_ERROR); return; }
    memcpy((void *)(uintptr_t)buf, name, n + 1);
    x2_hle_return(c, 0);
}

static void h_socket_fail(CPU *c) { (void)c; t_wsa_error = WSAENETUNREACH; x2_hle_return(c, INVALID_SOCKET); }
static void h_io_fail(CPU *c) { (void)c; t_wsa_error = WSAENETUNREACH; x2_hle_return(c, SOCKET_ERROR); }
static void h_getaddrinfo_fail(CPU *c) { (void)c; x2_hle_return(c, 11001); }   /* EAI_NONAME */
static void h_addr_fail(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_fdisset(CPU *c)
{
    uint64_t fd = c->rcx, set = c->rdx;
    if (!set || fd >= 64) { x2_hle_return(c, 0); return; }
    uint64_t word;
    memcpy(&word, (void *)(uintptr_t)set, 8);
    x2_hle_return(c, (word >> fd) & 1);
}

const x2_hle_entry x2_win64_hle_winsock[] = {
    { "ws2_32.dll", "WSAStartup", h_WSAStartup },
    { "ws2_32.dll", "WSACleanup", h_WSACleanup },
    { "ws2_32.dll", "#116", h_WSACleanup },   /* ws2_32 ordinal: WSACleanup */
    { "ws2_32.dll", "#2", h_io_fail },        /* bind */
    { "ws2_32.dll", "#3", h_io_fail },        /* closesocket */
    { "ws2_32.dll", "WSAGetLastError", h_WSAGetLastError },
    { "ws2_32.dll", "WSASetLastError", h_WSASetLastError },
    { "ws2_32.dll", "htons", h_htons },
    { "ws2_32.dll", "ntohs", h_ntohs },
    { "ws2_32.dll", "htonl", h_htonl },
    { "ws2_32.dll", "ntohl", h_ntohl },
    { "ws2_32.dll", "gethostname", h_gethostname },
    { "ws2_32.dll", "socket", h_socket_fail },
    { "ws2_32.dll", "connect", h_io_fail },
    { "ws2_32.dll", "bind", h_io_fail },
    { "ws2_32.dll", "listen", h_io_fail },
    { "ws2_32.dll", "accept", h_socket_fail },
    { "ws2_32.dll", "send", h_io_fail },
    { "ws2_32.dll", "recv", h_io_fail },
    { "ws2_32.dll", "sendto", h_io_fail },
    { "ws2_32.dll", "recvfrom", h_io_fail },
    { "ws2_32.dll", "select", h_io_fail },
    { "ws2_32.dll", "ioctlsocket", h_io_fail },
    { "ws2_32.dll", "closesocket", h_io_fail },
    { "ws2_32.dll", "getaddrinfo", h_getaddrinfo_fail },
    { "ws2_32.dll", "freeaddrinfo", h_addr_fail },
    { "ws2_32.dll", "gethostbyname", h_addr_fail },
    { "ws2_32.dll", "getservbyname", h_addr_fail },
    { "ws2_32.dll", "inet_addr", h_addr_fail },
    { "ws2_32.dll", "inet_pton", h_io_fail },
    { "ws2_32.dll", "inet_ntop", h_addr_fail },
    { "ws2_32.dll", "__WSAFDIsSet", h_fdisset },
    { 0, 0, 0 },
};

void x2_win64_winsock_reset(void)
{
    t_wsa_error = 0;
}
