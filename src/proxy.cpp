// proxy.cpp - local SOCKS5 relay for the redirector (Wintun backend).
//
// TCP: we listen on a local port (dual-stack). A client reflected by the redirector
// arrives "on behalf of" the original server: RemoteEndPoint = (orig_addr, xport).
// redir_lookup() returns the real port and the target-process flag for it.
//
// UDP: similarly, a datagram arrives on our UDP port from (server, xport); the reply
// to the client is sent from the same socket to (server, xport) - the redirector
// recognizes its flow and restores the "from server:real_port" appearance.
//
// Our own outbound sockets (SOCKS5 connections and direct connections of non-target
// traffic) are bound to the physical interface (IP_UNICAST_IF / IPV6_UNICAST_IF),
// otherwise they would follow the default route back into Wintun (a loop).
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <string>
#include <map>
#include <mutex>
#include <atomic>
#include <memory>

#define REDIR_EXPORTS      /* redirector_wintun.c is compiled into this same exe */
#include "redirector.h"
#include "proxy.h"
#include "i18n.h"

#ifndef IPV6_UNICAST_IF
#define IPV6_UNICAST_IF 31
#endif

static ProxyConfig g_cfg;
static std::atomic<bool> g_run{ false };
static SOCKET g_tcp_listen = INVALID_SOCKET;
static SOCKET g_udp = INVALID_SOCKET;
static uint32_t g_ifx4 = 0, g_ifx6 = 0;

static FILE* g_log_file = NULL;

void proxy_log_set_file(FILE* f) { g_log_file = f; }

std::string utf8(const wchar_t* w) {
    if (!w || !*w) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return std::string();
    std::string r((size_t)n - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &r[0], n - 1, nullptr, nullptr);
    return r;
}

void proxy_logw(const wchar_t* fmt, ...) {
    wchar_t wline[4096];
    SYSTEMTIME st; GetLocalTime(&st);
    int n = swprintf(wline, 4095, L"%02u:%02u:%02u ", st.wHour, st.wMinute, st.wSecond);
    va_list a; va_start(a, fmt);
    _vsnwprintf_s(wline + n, (size_t)(4095 - n), _TRUNCATE, fmt, a);
    va_end(a);
    std::string u = utf8(wline);
    u += '\n';
    fputs(u.c_str(), stdout);
    if (g_log_file) { fputs(u.c_str(), g_log_file); fflush(g_log_file); }
    fflush(stdout);
}

void proxy_log(const char* fmt, ...) {
    SYSTEMTIME st; GetLocalTime(&st);
    char line[4096];
    int n = sprintf_s(line, "%02u:%02u:%02u ", st.wHour, st.wMinute, st.wSecond);
    va_list a; va_start(a, fmt);
    n += _vsnprintf_s(line + n, sizeof(line) - (size_t)n, _TRUNCATE, fmt, a);
    va_end(a);
    fputs(line, stdout);
    if (g_log_file) { fputs(line, g_log_file); fflush(g_log_file); }
    fflush(stdout);
}

/* ---------- small utilities ---------- */

static bool ip16_v4(const uint8_t* ip) {
    for (int i = 0; i < 10; i++) if (ip[i]) return false;
    return ip[10] == 0xff && ip[11] == 0xff;
}

static sockaddr_storage to_ss(const uint8_t ip[16], uint16_t port) {
    sockaddr_storage ss; memset(&ss, 0, sizeof ss);
    bool v4 = ip16_v4(ip);
    ss.ss_family = v4 ? AF_INET : AF_INET6;
    if (v4) {
        sockaddr_in* a = (sockaddr_in*)&ss;
        a->sin_port = htons(port);
        memcpy(&a->sin_addr, ip + 12, 4);
    } else {
        sockaddr_in6* a = (sockaddr_in6*)&ss;
        a->sin6_port = htons(port);
        memcpy(&a->sin6_addr, ip, 16);
    }
    return ss;
}

static void ip2str(const uint8_t ip[16], char* buf, size_t n) {
    sockaddr_storage ss = to_ss(ip, 0);
    void* p = ss.ss_family == AF_INET ? (void*)&((sockaddr_in*)&ss)->sin_addr
                                      : (void*)&((sockaddr_in6*)&ss)->sin6_addr;
    if (!inet_ntop(ss.ss_family, p, buf, (socklen_t)n)) strcpy_s(buf, n, "?");
}

/* Bind an outbound socket to the physical interface (bypassing the Wintun route).
   IMPORTANT: IP_UNICAST_IF expects the index in network byte order,
   IPV6_UNICAST_IF - in host byte order. */
static bool bind_physical(SOCKET s, int v6) {
    uint32_t idx = v6 ? g_ifx6 : g_ifx4;
    if (!idx) return false;
    if (v6) {
        DWORD i = idx;  /* host byte order */
        return setsockopt(s, IPPROTO_IPV6, IPV6_UNICAST_IF, (const char*)&i, sizeof i) == 0;
    }
    DWORD i = htonl(idx);
    return setsockopt(s, IPPROTO_IP, IP_UNICAST_IF, (const char*)&i, sizeof i) == 0;
}

static int recv_exact(SOCKET s, uint8_t* b, int n) {
    int got = 0;
    while (got < n) {
        int k = recv(s, (char*)b + got, n - got, 0);
        if (k <= 0) return -1;
        got += k;
    }
    return 0;
}

/* SOCKS5 reply error texts (RFC 1928) and Winsock codes - for diagnostics. */
static const char* socks5_rep_text(uint8_t c) {
    switch (c) {
    case 1: return "general SOCKS server failure";
    case 2: return "connection not allowed by ruleset";
    case 3: return "network unreachable";
    case 4: return "host unreachable";
    case 5: return "connection refused";
    case 6: return "TTL expired";
    case 7: return "command not supported";
    case 8: return "address type not supported";
    default: return "unknown error";
    }
}

static const char* wsa_text(int e) {
    switch (e) {
    case 10060: return "connection timed out";
    case 10061: return "connection refused - is the proxy listening on this address:port?";
    case 10065: return "no route to host";
    case 10051: return "network is unreachable";
    case 10013: return "access denied (firewall?)";
    case 10049: return "invalid address";
    case 10048: return "address already in use";
    default: return "see Winsock error";
    }
}

static void set_nodelay(SOCKET s) {
    BOOL on = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&on, sizeof on);
}

/* ---------- SOCKS5 client ---------- */

/* why - stage diagnostics for protocol errors; for OS errors check WSAGetLastError. */
static int socks5_handshake(SOCKET s, bool need_auth, const char** why) {
    static thread_local char t[160];
    uint8_t b[515]; int n = 0;
    b[n++] = 5; b[n++] = need_auth ? 2 : 1; b[n++] = 0;           /* NO AUTH */
    if (need_auth) b[n++] = 2;                                    /* USER/PASS */
    if (send(s, (char*)b, n, 0) != n) { *why = "failed to send greeting"; return -1; }
    if (recv_exact(s, b, 2)) {
        *why = "server closed connection instead of greeting (is it SOCKS5? correct port?)";
        return -1;
    }
    if (b[0] != 5) {
        sprintf_s(t, "not SOCKS5: server replied with version 0x%02X (HTTP proxy?)", b[0]);
        *why = t;
        return -1;
    }
    if (b[1] == 0) return 0;                                      /* NO AUTH accepted */
    if (b[1] == 2) {
        if (!need_auth) {
            *why = "server requires username/password - use socks5://user:pass@host:port";
            return -1;
        }
        int ul = (int)g_cfg.proxy_user.size(), pl = (int)g_cfg.proxy_pass.size();
        b[0] = 1; b[1] = (uint8_t)ul;
        memcpy(b + 2, g_cfg.proxy_user.c_str(), ul);
        b[2 + ul] = (uint8_t)pl;
        memcpy(b + 3 + ul, g_cfg.proxy_pass.c_str(), pl);
        int m = 3 + ul + pl;
        if (send(s, (char*)b, m, 0) != m) { *why = "failed to send credentials"; return -1; }
        if (recv_exact(s, b, 2)) { *why = "server closed connection during authentication"; return -1; }
        if (b[1] != 0) {
            sprintf_s(t, "authentication rejected (code %u) - check credentials", b[1]);
            *why = t;
            return -1;
        }
        return 0;
    }
    sprintf_s(t, "server selected unsupported auth method 0x%02X", b[1]);
    *why = t;
    return -1;
}

/* CONNECT / UDP ASSOCIATE to the target ip16:port (ip16 is mapped IPv4 or IPv6). */
static int socks5_cmd(SOCKET s, uint8_t cmd, const uint8_t ip16[16], uint16_t port, const char** why) {
    static thread_local char t[160];
    uint8_t b[280]; int n = 0;
    b[n++] = 5; b[n++] = cmd; b[n++] = 0;
    if (ip16_v4(ip16)) {
        b[n++] = 1; memcpy(b + n, ip16 + 12, 4); n += 4;
    } else {
        b[n++] = 4; memcpy(b + n, ip16, 16); n += 16;
    }
    b[n++] = (uint8_t)(port >> 8); b[n++] = (uint8_t)port;
    if (send(s, (char*)b, n, 0) != n) { *why = "failed to send command"; return -1; }
    uint8_t r[4];
    if (recv_exact(s, r, 4)) { *why = "server closed connection instead of reply"; return -1; }
    if (r[0] != 5) {
        sprintf_s(t, "not SOCKS5 reply: version 0x%02X", r[0]);
        *why = t;
        return -1;
    }
    if (r[1] != 0) {
        sprintf_s(t, "SOCKS5 cmd=%u: %s (code %u)", cmd, socks5_rep_text(r[1]), r[1]);
        *why = t;
        return -1;
    }
    int len = r[3] == 1 ? 4 : r[3] == 4 ? 16 : 0;   /* skip BND.ADDR */
    if (!len || recv_exact(s, r, len) || recv_exact(s, r, 2)) {
        *why = "incomplete command reply";
        return -1;
    }
    return 0;
}

static void close2(SOCKET& s) { if (s != INVALID_SOCKET) { closesocket(s); s = INVALID_SOCKET; } }

/* ---------- TCP ---------- */

/* Bidirectional pump with half-close (EOF -> shutdown the sender). */
static void relay(SOCKET a, SOCKET b) {
    char buf[65536];
    int eof = 0;                                     /* bit 0: for a, bit 1: for b */
    while (eof != 3) {
        fd_set r; FD_ZERO(&r);
        if (!(eof & 1)) FD_SET(a, &r);
        if (!(eof & 2)) FD_SET(b, &r);
        timeval tv; tv.tv_sec = 3; tv.tv_usec = 0;
        if (select(0, &r, NULL, NULL, &tv) <= 0) continue;
        for (int i = 0; i < 2; i++) {
            if (eof & (i + 1)) continue;
            SOCKET s = i == 0 ? a : b;
            if (!FD_ISSET(s, &r)) continue;
            SOCKET o = i == 0 ? b : a;
            int k = recv(s, buf, sizeof buf, 0);
            if (k == 0) { shutdown(o, SD_SEND); eof |= i + 1; }
            else if (k < 0) return;
            else {
                int off = 0;
                while (off < k) {
                    int w = send(o, buf + off, k - off, 0);
                    if (w <= 0) return;
                    off += w;
                }
            }
        }
    }
}

static void handle_tcp_conn(SOCKET c) {
    sockaddr_in6 peer; memset(&peer, 0, sizeof peer);
    int pl = sizeof peer;
    if (getpeername(c, (sockaddr*)&peer, &pl) != 0) { close2(c); return; }
    uint16_t xport = ntohs(peer.sin6_port);

    redir_info ri; memset(&ri, 0, sizeof ri);
    if (!redir_lookup(REDIR_TCP, peer.sin6_addr.u.Byte, xport, &ri)) { close2(c); return; }
    if (ri.pid == GetCurrentProcessId()) { close2(c); return; }   /* reflection of our own dial - do not loop */

    char ip[64]; ip2str(ri.orig_ip, ip, sizeof ip);
    bool via_proxy = ri.is_target == 1;
    /* Dial socket family:
       - SOCKS5 path: the PROXY's family (the target family is encoded in the SOCKS5
         request as ATYP 1/4 and may differ, e.g. an IPv6 target via an IPv4 proxy -
         otherwise the v6-family socket fails to connect to a v4 proxy with
         WSAEAFNOSUPPORT, 10047);
       - direct path: the TARGET's family. */
    bool d6 = via_proxy ? (g_cfg.proxy_addr.ss_family == AF_INET6)
                        : !ip16_v4(ri.orig_ip);
    SOCKET d = socket(d6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    if (d == INVALID_SOCKET) { close2(c); return; }
    set_nodelay(c); set_nodelay(d);
    bind_physical(d, d6);
    if (via_proxy) {
        const char* why = NULL;
        if (connect(d, (const sockaddr*)&g_cfg.proxy_addr, sizeof g_cfg.proxy_addr) != 0) {
            int e = WSAGetLastError();
            proxy_log("tcp  %s:%u pid=%u -> socks5: connect to proxy failed (WSA %d: %s)\n",
                      ip, ri.orig_port, ri.pid, e, wsa_text(e));
            close2(d); close2(c); return;
        }
        if (socks5_handshake(d, !g_cfg.proxy_user.empty(), &why) != 0 ||
            socks5_cmd(d, 1 /* CONNECT */, ri.orig_ip, ri.orig_port, &why) != 0) {
            if (why)
                proxy_log("tcp  %s:%u pid=%u -> socks5: %s\n", ip, ri.orig_port, ri.pid, why);
            else {
                int e = WSAGetLastError();
                proxy_log("tcp  %s:%u pid=%u -> socks5: connect to proxy failed (WSA %d: %s)\n",
                          ip, ri.orig_port, ri.pid, e, wsa_text(e));
            }
            close2(d); close2(c); return;
        }
        if (g_cfg.verbose)
            proxy_log("tcp  %s:%u pid=%u -> socks5\n", ip, ri.orig_port, ri.pid);
    } else {
        sockaddr_storage dst = to_ss(ri.orig_ip, ri.orig_port);
        if (connect(d, (const sockaddr*)&dst, sizeof dst) != 0) {
            int e = WSAGetLastError();
            proxy_log("tcp  %s:%u pid=%u -> direct: connect failed (WSA %d: %s)\n",
                      ip, ri.orig_port, ri.pid, e, wsa_text(e));
            close2(d); close2(c); return;
        }
        if (g_cfg.verbose)
            proxy_log("tcp  %s:%u pid=%u -> direct\n", ip, ri.orig_port, ri.pid);
    }
    relay(c, d);
    close2(c); close2(d);
}

static unsigned __stdcall tcp_worker(void* p) {
    handle_tcp_conn((SOCKET)(uintptr_t)p);
    return 0;
}

static DWORD WINAPI tcp_thread_fn(LPVOID) {
    while (g_run) {
        SOCKET c = accept(g_tcp_listen, NULL, NULL);
        if (c == INVALID_SOCKET) break;
        uintptr_t h = _beginthreadex(NULL, 0, tcp_worker, (void*)(uintptr_t)c, 0, NULL);
        if (h) CloseHandle((HANDLE)h); else close2(c);
    }
    return 0;
}

/* ---------- UDP ---------- */

struct UdpFlow {
    uint8_t  sip[16];        /* original server address */
    uint16_t xport;          /* pseudo port (source port of incoming datagrams) */
    uint16_t sport;          /* real server port */
    int      target;         /* 1 = via SOCKS5 UDP ASSOCIATE, 0 = direct */
    SOCKET   rsock = INVALID_SOCKET;
    SOCKET   ctl   = INVALID_SOCKET;      /* SOCKS5 control connection (keeps the association alive) */
    sockaddr_storage relay{};             /* relay address from the ASSOCIATE reply */
};

static std::mutex g_flows_m;
static std::map<std::string, UdpFlow*> g_flows;

/* Remove the flow from the map. The object itself is deleted by its owner (the flow
   thread via unique_ptr) - here we only unregister to avoid a double free. */
static void udp_flow_erase(const std::string& key, UdpFlow* f) {
    std::lock_guard<std::mutex> l(g_flows_m);
    auto it = g_flows.find(key);
    if (it != g_flows.end() && it->second == f) g_flows.erase(it);
}

/* One UDP-flow thread: reads relay/server replies and delivers them to the client
   through the shared UDP socket (the redirector rewrites the sender as
   server:real_port). */
static unsigned __stdcall udp_flow_thread(void* p) {
    std::unique_ptr<UdpFlow> f((UdpFlow*)p);
    std::string key((const char*)f->sip, 16);
    key += std::string((const char*)&f->xport, 2);

    std::unique_ptr<uint8_t[]> buf(new uint8_t[65552]);
    for (;;) {
        fd_set r; FD_ZERO(&r); FD_SET(f->rsock, &r);
        timeval tv; tv.tv_sec = 30; tv.tv_usec = 0;
        if (select(0, &r, NULL, NULL, &tv) <= 0) break;          /* inactivity */
        sockaddr_in6 from; memset(&from, 0, sizeof from);
        int fl = sizeof from;
        int k = recvfrom(f->rsock, (char*)buf.get(), 65552, 0, (sockaddr*)&from, &fl);
        if (k <= 0) break;

        uint8_t* pay = buf.get();
        if (f->target) {
            /* SOCKS5 UDP header: RSV(2) FRAG(1) ATYP(1) ADDR PORT */
            if (k < 10 || buf[0] || buf[1] || buf[2]) continue;
            int hl;
            if      (buf[3] == 1) hl = 4 + 4 + 2;
            else if (buf[3] == 4) hl = 4 + 16 + 2;
            else continue;
            if (k < hl) continue;
            pay = buf.get() + hl; k -= hl;
        }

        /* is the flow still alive? (protection against xport reuse) */
        redir_info ri; memset(&ri, 0, sizeof ri);
        if (!redir_lookup(REDIR_UDP, f->sip, f->xport, &ri) || ri.orig_port != f->sport) break;

        sockaddr_storage to = to_ss(f->sip, f->xport);
        sendto(g_udp, (const char*)pay, k, 0, (const sockaddr*)&to, sizeof to);
    }
    udp_flow_erase(key, f.get());
    return 0;   /* unique_ptr deletes f - the single owner */
}

/* SOCKS5 control connection + UDP ASSOCIATE. Returns the ctl socket (keeps the
   association alive), fills in the relay address. */
static SOCKET socks5_associate(const sockaddr_storage* proxy, sockaddr_storage* relay, const char** why) {
    static thread_local char t[200];
    int pf = proxy->ss_family;
    SOCKET c = socket(pf, SOCK_STREAM, 0);
    if (c == INVALID_SOCKET) return INVALID_SOCKET;
    bind_physical(c, pf == AF_INET6);
    if (connect(c, (const sockaddr*)proxy, sizeof *proxy) != 0) {
        int e = WSAGetLastError();
        sprintf_s(t, "connect to proxy failed (WSA %d: %s)", e, wsa_text(e));
        *why = t;
        close2(c); return INVALID_SOCKET;
    }
    if (socks5_handshake(c, !g_cfg.proxy_user.empty(), why)) { close2(c); return INVALID_SOCKET; }
    /* CMD=3 UDP ASSOCIATE, visible side 0.0.0.0:0 */
    uint8_t req[10] = { 5, 3, 0, 1, 0, 0, 0, 0, 0, 0 };
    if (send(c, (char*)req, 10, 0) != 10) { *why = "failed to send command"; close2(c); return INVALID_SOCKET; }
    uint8_t r[4];
    if (recv_exact(c, r, 4) || r[0] != 5) {
        sprintf_s(t, "not SOCKS5 reply to UDP ASSOCIATE (version 0x%02X)", r[0]);
        *why = t;
        close2(c); return INVALID_SOCKET;
    }
    if (r[1] != 0) {
        sprintf_s(t, "UDP ASSOCIATE rejected: %s (code %u) - proxy does not support UDP? use --no-udp",
                  socks5_rep_text(r[1]), r[1]);
        *why = t;
        close2(c); return INVALID_SOCKET;
    }

    memset(relay, 0, sizeof *relay);
    if (r[3] == 1) {
        uint8_t a[6];
        if (recv_exact(c, a, 6)) { *why = "incomplete UDP ASSOCIATE reply"; close2(c); return INVALID_SOCKET; }
        /* BND.ADDR == 0.0.0.0 means "the address of the control connection".
           If our control connection is IPv6, the relay will be IPv6 too. */
        if (a[0] || a[1] || a[2] || a[3]) {
            sockaddr_in* o = (sockaddr_in*)relay;
            o->sin_family = AF_INET;
            memcpy(&o->sin_addr, a, 4);
            memcpy(&o->sin_port, a + 4, 2);
        } else if (pf == AF_INET6) {
            sockaddr_in6* o = (sockaddr_in6*)relay;
            o->sin6_family = AF_INET6;
            memcpy(&o->sin6_addr, &((const sockaddr_in6*)proxy)->sin6_addr, 16);
            memcpy(&o->sin6_port, a + 4, 2);
        } else {
            memcpy(relay, proxy, sizeof *relay);   /* the proxy address and port, but the port is replaced with the one from the reply */
            memcpy((char*)relay + offsetof(sockaddr_in, sin_port), a + 4, 2);
        }
    } else if (r[3] == 4) {
        uint8_t a[18];
        if (recv_exact(c, a, 18)) { *why = "incomplete UDP ASSOCIATE reply"; close2(c); return INVALID_SOCKET; }
        sockaddr_in6* o = (sockaddr_in6*)relay;
        o->sin6_family = AF_INET6;
        memcpy(&o->sin6_addr, a, 16);
        memcpy(&o->sin6_port, a + 16, 2);
        bool zero = true;
        for (int i = 0; i < 16; i++) if (o->sin6_addr.u.Byte[i]) { zero = false; break; }
        if (zero) memcpy((char*)relay + offsetof(sockaddr_in6, sin6_port), a + 16, 2);
        if (zero && pf == AF_INET6) memcpy(&o->sin6_addr, &((const sockaddr_in6*)proxy)->sin6_addr, 16);
    } else {
        sprintf_s(t, "unexpected ATYP in UDP ASSOCIATE reply: 0x%02X", r[3]);
        *why = t;
        close2(c); return INVALID_SOCKET;
    }
    return c;
}

static void udp_send_relay(UdpFlow* f, const uint8_t* data, int len) {
    uint8_t hdr[26]; int n = 0;
    hdr[n++] = 0; hdr[n++] = 0; hdr[n++] = 0;
    bool v4 = f->relay.ss_family == AF_INET;
    if (v4) { hdr[n++] = 1; memcpy(hdr + n, f->sip + 12, 4); n += 4; }
    else    { hdr[n++] = 4; memcpy(hdr + n, f->sip, 16); n += 16; }
    hdr[n++] = (uint8_t)(f->sport >> 8); hdr[n++] = (uint8_t)f->sport;

    std::unique_ptr<uint8_t[]> pkt(new uint8_t[n + len]);
    memcpy(pkt.get(), hdr, n);
    memcpy(pkt.get() + n, data, len);
    sendto(f->rsock, (const char*)pkt.get(), n + len, 0, (const sockaddr*)&f->relay, sizeof f->relay);
}

/* Main UDP reader: receives datagrams reflected by the redirector, routes them per flow. */
static DWORD WINAPI udp_thread_fn(LPVOID) {
    std::unique_ptr<uint8_t[]> buf(new uint8_t[65536]);
    while (g_run) {
        sockaddr_in6 src; memset(&src, 0, sizeof src);
        int sl = sizeof src;
        int k = recvfrom(g_udp, (char*)buf.get(), 65536, 0, (sockaddr*)&src, &sl);
        if (k <= 0) break;

        uint16_t xport = ntohs(src.sin6_port);
        redir_info ri; memset(&ri, 0, sizeof ri);
        if (!redir_lookup(REDIR_UDP, src.sin6_addr.u.Byte, xport, &ri)) continue;
        if (ri.pid == GetCurrentProcessId()) continue;   /* reflection of our own datagram - skip */

        /* broadcast noise of the tunnel subnet (NetBIOS on 10.66.66.255 etc.) */
        if (ip16_v4(ri.orig_ip) && ri.orig_ip[12] == 10 && ri.orig_ip[13] == 66 &&
            ri.orig_ip[14] == 66 && ri.orig_ip[15] == 255) continue;

        std::string key((const char*)ri.orig_ip, 16);
        key += std::string((const char*)&xport, 2);
        char ip[64]; ip2str(ri.orig_ip, ip, sizeof ip);

        UdpFlow* f;
        bool created = false, target = false;
        {
            std::lock_guard<std::mutex> l(g_flows_m);
            auto it = g_flows.find(key);
            if (it != g_flows.end()) {
                f = it->second;
            } else {
                f = new UdpFlow;
                memcpy(f->sip, ri.orig_ip, 16);
                f->xport = xport;
                f->sport = ri.orig_port;
                f->target = ri.is_target == 1;
                if (f->target) {
                    const char* why = NULL;
                    f->ctl = socks5_associate(&g_cfg.proxy_addr, &f->relay, &why);
                    if (f->ctl == INVALID_SOCKET) {
                        proxy_log("udp  %s:%u pid=%u -> socks5: %s\n", ip, ri.orig_port, ri.pid,
                                  why ? why : "SOCKS5 error");
                        delete f; continue;
                    }
                    f->rsock = socket(f->relay.ss_family, SOCK_DGRAM, 0);
                    if (f->rsock == INVALID_SOCKET || !bind_physical(f->rsock, f->relay.ss_family == AF_INET6)) {
                        close2(f->ctl); close2(f->rsock); delete f; continue;
                    }
                } else {
                    f->rsock = socket(ip16_v4(ri.orig_ip) ? AF_INET : AF_INET6, SOCK_DGRAM, 0);
                    if (f->rsock == INVALID_SOCKET || !bind_physical(f->rsock, !ip16_v4(ri.orig_ip))) {
                        close2(f->rsock); delete f; continue;
                    }
                }
                g_flows[key] = f;
                created = true;
            }
            /* send under the lock: the flow thread may erase+close at any moment */
            target = f->target;
            if (f->target) udp_send_relay(f, buf.get(), k);
            else {
                sockaddr_storage o = to_ss(ri.orig_ip, ri.orig_port);
                sendto(f->rsock, (const char*)buf.get(), k, 0, (const sockaddr*)&o, sizeof o);
            }
        }

        if (created && g_cfg.verbose)
            proxy_log("udp  %s:%u pid=%u -> %s\n", ip, ri.orig_port, ri.pid,
                      target ? "socks5 (udp assoc)" : "direct");

        if (created) {
            uintptr_t h = _beginthreadex(NULL, 0, udp_flow_thread, f, 0, NULL);
            if (h) CloseHandle((HANDLE)h);
            else { udp_flow_erase(key, f); delete f; }   /* thread could not be created - clean up */
        }
    }
    return 0;
}

static void log_physical(uint32_t idx, int v6) {
    wchar_t alias[256] = L"?";
    NET_LUID luid;
    if (idx && ConvertInterfaceIndexToLuid(idx, &luid) == NO_ERROR &&
        ConvertInterfaceLuidToAlias(&luid, alias, 256) == NO_ERROR)
        proxy_log("Physical %hs interface: idx=%u alias=%ls\n", v6 ? "IPv6" : "IPv4", idx, alias);
    else
        proxy_log("Physical %hs interface: NOT DEFINED%s\n", v6 ? "IPv6" : "IPv4",
                  idx ? "" : " (no default route)");
}

/* ---------- start/stop ---------- */

int proxy_start(const ProxyConfig& cfg) {
    g_cfg = cfg;
    g_ifx4 = redir_physical_ifindex(0);
    g_ifx6 = redir_physical_ifindex(1);
    log_physical(g_ifx4, 0);
    log_physical(g_ifx6, 1);

    /* dual-stack listeners: v4 clients arrive as ::ffff:a.b.c.d - exactly what
       redir_lookup() expects */
    int v6only = 0;

    g_tcp_listen = socket(AF_INET6, SOCK_STREAM, 0);
    if (g_tcp_listen == INVALID_SOCKET ||
        setsockopt(g_tcp_listen, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&v6only, sizeof v6only) != 0) {
        close2(g_tcp_listen);
        return -1;
    }
    sockaddr_in6 a; memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_any;
    a.sin6_port = htons(cfg.tcp_port);
    if (bind(g_tcp_listen, (const sockaddr*)&a, sizeof a) != 0 || listen(g_tcp_listen, 128) != 0) {
        close2(g_tcp_listen);
        return -1;
    }

    if (!cfg.no_udp) {
        g_udp = socket(AF_INET6, SOCK_DGRAM, 0);
        if (g_udp == INVALID_SOCKET ||
            setsockopt(g_udp, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&v6only, sizeof v6only) != 0) {
            close2(g_tcp_listen); close2(g_udp);
            return -1;
        }
        int rcv = 4 * 1024 * 1024;
        setsockopt(g_udp, SOL_SOCKET, SO_RCVBUF, (const char*)&rcv, sizeof rcv);
        a.sin6_port = htons(cfg.udp_port);
        if (bind(g_udp, (const sockaddr*)&a, sizeof a) != 0) {
            close2(g_tcp_listen); close2(g_udp);
            return -1;
        }
    }

    g_run = true;
    HANDLE t1 = CreateThread(NULL, 0, tcp_thread_fn, NULL, 0, NULL);
    if (t1) CloseHandle(t1);
    if (g_udp != INVALID_SOCKET) {
        HANDLE t2 = CreateThread(NULL, 0, udp_thread_fn, NULL, 0, NULL);
        if (t2) CloseHandle(t2);
    }
    return 0;
}

void proxy_stop() {
    g_run = false;
    close2(g_tcp_listen);   /* wakes accept() */
    close2(g_udp);          /* wakes recvfrom() */
}
