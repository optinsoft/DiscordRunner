#pragma once
#include <stdint.h>
#include <wchar.h>

#ifdef REDIR_EXPORTS
#define REDIR_API __declspec(dllexport)
#else
#define REDIR_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define REDIR_TCP 6
#define REDIR_UDP 17

/* Decision for a new flow */
#define REDIR_PASS     0   /* let it pass as is (goes directly) */
#define REDIR_REDIRECT 1   /* redirect to the proxy */
#define REDIR_DROP     2   /* silently drop (for QUIC -> the browser falls back to TCP) */

/* Called from the socket-events thread (cached for 3 s per pid).
   Return 1 if the process is a target. */
typedef int (__stdcall *redir_target_cb)(uint32_t pid);

/* Called once for a new flow of a target process.
   dst_ip is 16 bytes; IPv4 as ::ffff:a.b.c.d. Return REDIR_*. NULL = always REDIRECT. */
typedef int (__stdcall *redir_flow_cb)(uint32_t pid, int proto,
                                       const uint8_t* dst_ip16, uint16_t dst_port);

typedef struct {
    uint16_t tcp_port;          /* TCP proxy port, host order */
    uint16_t udp_port;          /* UDP proxy port; 0 = do not redirect UDP */
    int      net_threads;       /* packet processing threads; 0 -> 2 */
    redir_target_cb target_cb;
    redir_flow_cb   flow_cb;
    /* Wintun backend only (the WinDivert backend ignores these): */
    const wchar_t*  adapter_name;   /* NULL -> L"ProxyMapTun" */
    const char*     tun_ipv4;       /* NULL -> "10.66.66.1" (/24) */
    const char*     tun_ipv6;       /* NULL -> "fd66:6666::1" (/64) */
} redir_options;

typedef struct {
    uint8_t  orig_ip[16];       /* original destination address (mapped for v4) */
    uint16_t orig_port;         /* original destination port */
    uint16_t client_port;       /* local port of the application */
    uint32_t pid;
    uint8_t  client_ip[16];     /* local address of the application */
    uint8_t  is_target;         /* 1 = target process; 0 = (Wintun) the proxy must connect directly */
    uint8_t  pad[3];
} redir_info;

/* 0 = success, otherwise a GetLastError() code */
REDIR_API int  redir_start(const redir_options* opt);
REDIR_API void redir_stop(void);

/* remote_ip/remote_port - the RemoteEndPoint of an accepted proxy connection (TCP)
   or of a datagram sender (UDP). For v4 pass the mapped form. */
REDIR_API int  redir_lookup(int proto, const uint8_t remote_ip16[16],
                            uint16_t remote_port, redir_info* out);

/* Index of the physical interface with the best default route (bypassing the tunnel).
   Needed to bind the proxy's outbound sockets (IP_UNICAST_IF), otherwise they would
   end up back in Wintun. The WinDivert backend returns 0 (binding is not needed). */
REDIR_API uint32_t redir_physical_ifindex(int ipv6);

#ifdef __cplusplus
}
#endif
