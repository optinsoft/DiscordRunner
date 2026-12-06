/*
 * redirector_wintun.c - the Wintun backend with the same API (redirector.h) as the
 * WinDivert backend.
 *
 * Idea: ALL outbound traffic is wrapped into the Wintun adapter (/1 routes), then the same
 * "reflect" applies: client packets are rewritten and returned into Wintun as incoming,
 * the OS delivers them to the local proxy; proxy replies arrive back in Wintun and get
 * unwrapped. A userspace TCP/IP stack is not needed: TCP is terminated by the OS itself
 * (like the "system stack" in sing-box).
 *
 * Difference from WinDivert: Wintun knows nothing about processes and cannot "pass"
 * a packet through to the network.
 *  - the PID is determined by the local port via GetExtendedTcpTable/UdpTable;
 *  - non-target traffic also goes to the proxy, but with is_target = 0: the proxy must
 *    connect it directly (sockets are bound to the physical interface, see
 *    redir_physical_ifindex);
 *  - REDIR_PASS from flow_cb means the same ("directly through the proxy");
 *  - ICMP and IPv6 with extension headers are dropped, fragmented packets too.
 *
 * Build: see CMakeLists.txt. wintun.dll is placed next to the binary.
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define REDIR_EXPORTS
#include "redirector.h"

#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ws2_32.lib")

/* ---------- Wintun API (dynamic loading, wintun.h is not needed) ---------- */

typedef void *WT_ADAPTER;
typedef void *WT_SESSION;
typedef WT_ADAPTER (WINAPI *PFN_CreateAdapter)(LPCWSTR, LPCWSTR, const GUID *);
typedef WT_ADAPTER (WINAPI *PFN_OpenAdapter)(LPCWSTR);
typedef void       (WINAPI *PFN_CloseAdapter)(WT_ADAPTER);
typedef void       (WINAPI *PFN_GetLuid)(WT_ADAPTER, NET_LUID *);
typedef WT_SESSION (WINAPI *PFN_StartSession)(WT_ADAPTER, DWORD);
typedef void       (WINAPI *PFN_EndSession)(WT_SESSION);
typedef HANDLE     (WINAPI *PFN_GetReadWait)(WT_SESSION);
typedef BYTE *     (WINAPI *PFN_Receive)(WT_SESSION, DWORD *);
typedef void       (WINAPI *PFN_Release)(WT_SESSION, const BYTE *);
typedef BYTE *     (WINAPI *PFN_AllocSend)(WT_SESSION, DWORD);
typedef void       (WINAPI *PFN_Send)(WT_SESSION, const BYTE *);

static PFN_CreateAdapter g_create; static PFN_OpenAdapter g_open; static PFN_CloseAdapter g_close;
static PFN_GetLuid g_luidfn; static PFN_StartSession g_start; static PFN_EndSession g_end;
static PFN_GetReadWait g_getev; static PFN_Receive g_recv; static PFN_Release g_release;
static PFN_AllocSend g_alloc; static PFN_Send g_send;

static int load_wintun(void) {
    HMODULE self = NULL; wchar_t path[MAX_PATH];
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&load_wintun, &self);
    DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    while (n && path[n - 1] != L'\\') n--;
    path[n] = 0;
    wcscat_s(path, MAX_PATH, L"wintun.dll");                       /* next to our binary */
    HMODULE m = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) return 0;
#define LOADFN(var, name) var = (void *)GetProcAddress(m, name); if (!var) return 0;
    LOADFN(g_create, "WintunCreateAdapter") LOADFN(g_open, "WintunOpenAdapter")
    LOADFN(g_close, "WintunCloseAdapter")   LOADFN(g_luidfn, "WintunGetAdapterLUID")
    LOADFN(g_start, "WintunStartSession")   LOADFN(g_end, "WintunEndSession")
    LOADFN(g_getev, "WintunGetReadWaitEvent") LOADFN(g_recv, "WintunReceivePacket")
    LOADFN(g_release, "WintunReleaseReceivePacket") LOADFN(g_alloc, "WintunAllocateSendPacket")
    LOADFN(g_send, "WintunSendPacket")
#undef LOADFN
    return 1;
}

/* ---------- state and flow tables (like in the WinDivert backend) ---------- */

typedef struct { uint8_t b[16]; } ip16_t;           /* v4 = ::ffff:a.b.c.d */

typedef struct flow flow_t;
struct flow {
    flow_t *fnext, *rnext;
    ip16_t cip, sip;
    uint32_t pid;
    uint64_t expire;
    uint16_t cport, sport, xport;
    uint8_t proto, action, fin, is_target;
};

#define PI(p) ((p) == 6 ? 0 : 1)
#define HBITS 16
#define HSIZE (1u << HBITS)
#define HMASK (HSIZE - 1)

static volatile LONG g_running;
static HANDLE g_stop, g_threads[2]; static int g_nthreads;
static WT_ADAPTER g_adapter; static WT_SESSION g_sess; static NET_LUID g_luid;
static uint16_t g_proxy_port[2];
static DWORD g_self_pid;
static redir_target_cb g_target_cb; static redir_flow_cb g_flow_cb;

static SRWLOCK g_lock = SRWLOCK_INIT;
static flow_t *g_fwd[HSIZE], *g_rev[HSIZE];
static uint32_t g_xnext;

static uint32_t fnv(uint32_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p; while (n--) { h ^= *b++; h *= 16777619u; } return h;
}
static uint32_t h_fwd(int proto, const ip16_t *c, uint16_t cp, const ip16_t *s, uint16_t sp) {
    uint32_t h = 2166136261u; uint8_t pr = (uint8_t)proto;
    h = fnv(h, &pr, 1); h = fnv(h, c, 16); h = fnv(h, &cp, 2); h = fnv(h, s, 16); h = fnv(h, &sp, 2);
    return h & HMASK;
}
static uint32_t h_rev(int proto, const ip16_t *s, uint16_t xp) {
    uint32_t h = 2166136261u; uint8_t pr = (uint8_t)proto;
    h = fnv(h, &pr, 1); h = fnv(h, s, 16); h = fnv(h, &xp, 2);
    return h & HMASK;
}
static flow_t *fwd_find(int proto, const ip16_t *c, uint16_t cp, const ip16_t *s, uint16_t sp) {
    for (flow_t *f = g_fwd[h_fwd(proto, c, cp, s, sp)]; f; f = f->fnext)
        if (f->proto == proto && f->cport == cp && f->sport == sp &&
            !memcmp(&f->cip, c, 16) && !memcmp(&f->sip, s, 16)) return f;
    return NULL;
}
static flow_t *rev_find(int proto, const ip16_t *s, uint16_t xp) {
    for (flow_t *f = g_rev[h_rev(proto, s, xp)]; f; f = f->rnext)
        if (f->proto == proto && f->xport == xp && !memcmp(&f->sip, s, 16)) return f;
    return NULL;
}
static void flow_unlink(flow_t *f) {
    flow_t **pp = &g_fwd[h_fwd(f->proto, &f->cip, f->cport, &f->sip, f->sport)];
    while (*pp && *pp != f) pp = &(*pp)->fnext;
    if (*pp) *pp = f->fnext;
    if (f->action == REDIR_REDIRECT) {
        pp = &g_rev[h_rev(f->proto, &f->sip, f->xport)];
        while (*pp && *pp != f) pp = &(*pp)->rnext;
        if (*pp) *pp = f->rnext;
    }
    free(f);
}
static uint16_t alloc_xport(int proto, const ip16_t *sip, uint16_t pref) {
    if (pref && !rev_find(proto, sip, pref)) return pref;
    for (int i = 0; i < 40000; i++) {
        uint16_t p = (uint16_t)(20000 + (g_xnext++ % 40000));
        if (!rev_find(proto, sip, p)) return p;
    }
    return 0;
}
static uint64_t ttl_ms(const flow_t *f) {
    if (f->proto == REDIR_UDP) return 120000;
    if (f->fin & 4) return 5000;
    if ((f->fin & 3) == 3) return 60000;
    return 3600000;
}

/* ---------- packet parsing and assembly ---------- */

typedef struct {
    int v6, proto;
    uint8_t *l4; uint32_t l4len;
    ip16_t src, dst;
    uint16_t sport, dport;
    uint8_t flags;                                  /* TCP flags */
} parsed_t;

static int parse(const uint8_t *p, DWORD len, parsed_t *o) {
    if (len < 20) return 0;
    int ver = p[0] >> 4;
    if (ver == 4) {
        uint32_t ihl = (p[0] & 15) * 4, total = (p[2] << 8) | p[3];
        if (ihl < 20 || total > len || total < ihl) return 0;
        if (((p[6] << 8 | p[7]) & 0x3fff) != 0) return 0;          /* fragment: not supported */
        o->v6 = 0; o->proto = p[9];
        memset(o->src.b, 0, 10); o->src.b[10] = o->src.b[11] = 0xff; memcpy(&o->src.b[12], p + 12, 4);
        memset(o->dst.b, 0, 10); o->dst.b[10] = o->dst.b[11] = 0xff; memcpy(&o->dst.b[12], p + 16, 4);
        o->l4 = (uint8_t *)p + ihl; o->l4len = total - ihl;
    } else if (ver == 6) {
        if (len < 40) return 0;
        uint32_t pl = (p[4] << 8) | p[5];
        if (40 + pl > len) return 0;
        o->v6 = 1; o->proto = p[6];
        memcpy(o->src.b, p + 8, 16); memcpy(o->dst.b, p + 24, 16);
        o->l4 = (uint8_t *)p + 40; o->l4len = pl;
    } else return 0;

    if (o->proto == 6) {
        if (o->l4len < 20) return 0;
        o->flags = o->l4[13];
    } else if (o->proto == 17) {
        if (o->l4len < 8) return 0;
        o->flags = 0;
    } else return 0;                                /* ICMP and the like: dropped */
    o->sport = (o->l4[0] << 8) | o->l4[1];
    o->dport = (o->l4[2] << 8) | o->l4[3];
    return 1;
}

static uint32_t csum_add(uint32_t s, const uint8_t *p, size_t n) {
    while (n > 1) { s += (p[0] << 8) | p[1]; p += 2; n -= 2; }
    if (n) s += p[0] << 8;
    return s;
}
static uint16_t csum_fold(uint32_t s) { while (s >> 16) s = (s & 0xffff) + (s >> 16); return (uint16_t)~s; }

static void fix_checksums(uint8_t *p, uint32_t l3, uint32_t l4len, int v6, int proto) {
    uint8_t *l4 = p + l3, *ck = l4 + (proto == 6 ? 16 : 6);
    ck[0] = ck[1] = 0;
    uint32_t s = v6 ? csum_add(0, p + 8, 32) : csum_add(0, p + 12, 8);   /* pseudo-header */
    s += (uint32_t)proto; s += l4len;
    s = csum_add(s, l4, l4len);
    uint16_t c = csum_fold(s);
    if (proto == 17 && c == 0) c = 0xffff;
    ck[0] = (uint8_t)(c >> 8); ck[1] = (uint8_t)c;
    if (!v6) {
        p[10] = p[11] = 0;
        uint16_t h = csum_fold(csum_add(0, p, l3));
        p[10] = (uint8_t)(h >> 8); p[11] = (uint8_t)h;
    }
}

/* A copy of the packet with rewritten addresses/ports -> back into Wintun as incoming */
static void emit(const uint8_t *pkt, const parsed_t *pp, const ip16_t *src, const ip16_t *dst,
                 uint16_t sp, uint16_t dp) {
    uint32_t l3 = (uint32_t)(pp->l4 - pkt), len = l3 + pp->l4len;
    BYTE *o = g_alloc(g_sess, len);
    if (!o) return;                                 /* ring overflow: drop */
    memcpy(o, pkt, len);
    if (pp->v6) { memcpy(o + 8, src->b, 16); memcpy(o + 24, dst->b, 16); }
    else        { memcpy(o + 12, &src->b[12], 4); memcpy(o + 16, &dst->b[12], 4); }
    uint8_t *l4 = o + l3;
    l4[0] = (uint8_t)(sp >> 8); l4[1] = (uint8_t)sp; l4[2] = (uint8_t)(dp >> 8); l4[3] = (uint8_t)dp;
    fix_checksums(o, l3, pp->l4len, pp->v6, pp->proto);
    g_send(g_sess, o);
}

static int special_ip(const ip16_t *a, int v6) {
    if (!v6) { const uint8_t *q = &a->b[12]; return q[0] == 0 || q[0] == 127 || q[0] >= 224 || (q[0] == 169 && q[1] == 254); }
    if (a->b[0] == 0xff) return 1;
    if (a->b[0] == 0xfe && (a->b[1] & 0xc0) == 0x80) return 1;
    static const uint8_t lo[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
    return !memcmp(a->b, lo, 16);
}

/* ---------- PID by local port (OS tables) ---------- */

static uint32_t g_pidmap[2][65536];
static ULONGLONG g_pid_t;

static void *get_table(int tcp, ULONG family) {
    DWORD sz = 0; void *b = NULL;
    for (int i = 0; i < 5; i++) {
        DWORD rc = tcp ? GetExtendedTcpTable(b, &sz, FALSE, family, TCP_TABLE_OWNER_PID_ALL, 0)
                       : GetExtendedUdpTable(b, &sz, FALSE, family, UDP_TABLE_OWNER_PID, 0);
        if (rc == NO_ERROR) return b;
        free(b); b = NULL;
        if (rc != ERROR_INSUFFICIENT_BUFFER) return NULL;
        b = malloc(sz + 1024); if (!b) return NULL;
    }
    free(b); return NULL;
}

static void refresh_pids(void) {
    memset(g_pidmap, 0, sizeof g_pidmap);
    void *t;
    if ((t = get_table(1, AF_INET))) { PMIB_TCPTABLE_OWNER_PID r = t;
        for (DWORD i = 0; i < r->dwNumEntries; i++) { MIB_TCPROW_OWNER_PID *w = &r->table[i];
            if (w->dwState == MIB_TCP_STATE_LISTEN || w->dwState == MIB_TCP_STATE_TIME_WAIT || w->dwState == MIB_TCP_STATE_CLOSED) continue;
            g_pidmap[0][ntohs((u_short)w->dwLocalPort)] = w->dwOwningPid; } free(t); }
    if ((t = get_table(1, AF_INET6))) { PMIB_TCP6TABLE_OWNER_PID r = t;
        for (DWORD i = 0; i < r->dwNumEntries; i++) { MIB_TCP6ROW_OWNER_PID *w = &r->table[i];
            if (w->dwState == MIB_TCP_STATE_LISTEN || w->dwState == MIB_TCP_STATE_TIME_WAIT || w->dwState == MIB_TCP_STATE_CLOSED) continue;
            g_pidmap[0][ntohs((u_short)w->dwLocalPort)] = w->dwOwningPid; } free(t); }
    if ((t = get_table(0, AF_INET))) { PMIB_UDPTABLE_OWNER_PID r = t;
        for (DWORD i = 0; i < r->dwNumEntries; i++)
            g_pidmap[1][ntohs((u_short)r->table[i].dwLocalPort)] = r->table[i].dwOwningPid; free(t); }
    if ((t = get_table(0, AF_INET6))) { PMIB_UDP6TABLE_OWNER_PID r = t;
        for (DWORD i = 0; i < r->dwNumEntries; i++)
            g_pidmap[1][ntohs((u_short)r->table[i].dwLocalPort)] = r->table[i].dwOwningPid; free(t); }
    g_pid_t = GetTickCount64();
}

/* called only from the Wintun thread */
static uint32_t pid_for(int pi, uint16_t port) {
    ULONGLONG now = GetTickCount64();
    if (now - g_pid_t > 100) refresh_pids();
    uint32_t p = g_pidmap[pi][port];
    if (!p && GetTickCount64() - g_pid_t >= 2) { refresh_pids(); p = g_pidmap[pi][port]; }
    return p;
}

typedef struct { DWORD pid; ULONGLONG t; int res; } pcache_t;
static pcache_t g_pc[4096];
static int is_target(DWORD pid) {
    pcache_t *c = &g_pc[pid & 4095]; ULONGLONG now = GetTickCount64();
    if (c->pid == pid && now - c->t < 3000) return c->res;
    int r = g_target_cb ? g_target_cb(pid) : 0;
    c->pid = pid; c->t = now; c->res = r;
    return r;
}

/* ---------- packet handling from Wintun ---------- */

static void handle(const uint8_t *pkt, DWORD len) {
    parsed_t p;
    if (!parse(pkt, len, &p)) return;
    const int pi = PI(p.proto);

    /* 1. proxy reply -> client */
    if (g_proxy_port[pi] && p.sport == g_proxy_port[pi]) {
        AcquireSRWLockExclusive(&g_lock);
        flow_t *f = rev_find(p.proto, &p.dst, p.dport);
        if (!f) { ReleaseSRWLockExclusive(&g_lock); return; }
        if (p.proto == 6) { if (p.flags & 0x01) f->fin |= 2; if (p.flags & 0x04) f->fin |= 4; }
        f->expire = GetTickCount64() + ttl_ms(f);
        ip16_t S = f->sip, C = f->cip; uint16_t sp = f->sport, cp = f->cport;
        ReleaseSRWLockExclusive(&g_lock);
        emit(pkt, &p, &S, &C, sp, cp);
        return;
    }

    /* 2. client -> server */
    if (special_ip(&p.dst, p.v6)) return;
    const int pure_syn = p.proto == 6 && (p.flags & 0x02) && !(p.flags & 0x10);

    AcquireSRWLockExclusive(&g_lock);
    flow_t *f = fwd_find(p.proto, &p.src, p.sport, &p.dst, p.dport);
    if (!f) {
        if (!(p.proto == REDIR_UDP || pure_syn)) { ReleaseSRWLockExclusive(&g_lock); return; }
        ReleaseSRWLockExclusive(&g_lock);

        uint32_t pid = pid_for(pi, p.sport);
        int tgt = 0, action = REDIR_REDIRECT;
        if (pid == g_self_pid) action = REDIR_DROP;                 /* loop protection */
        else if (pid && is_target(pid)) {
            tgt = 1;
            if (g_flow_cb) action = g_flow_cb(pid, p.proto, p.dst.b, p.dport);
            if (action == REDIR_PASS) { action = REDIR_REDIRECT; tgt = 0; }   /* PASS = directly (through the proxy) */
        }
        if (action == REDIR_REDIRECT && !g_proxy_port[pi]) action = REDIR_DROP;

        AcquireSRWLockExclusive(&g_lock);
        f = fwd_find(p.proto, &p.src, p.sport, &p.dst, p.dport);
        if (!f) {
            f = (flow_t *)calloc(1, sizeof *f);
            if (!f) { ReleaseSRWLockExclusive(&g_lock); return; }
            f->proto = (uint8_t)p.proto; f->cip = p.src; f->sip = p.dst;
            f->cport = p.sport; f->sport = p.dport; f->pid = pid;
            f->action = (uint8_t)action; f->is_target = (uint8_t)tgt;
            if (action == REDIR_REDIRECT) {
                f->xport = alloc_xport(p.proto, &p.dst, p.sport);
                if (!f->xport) f->action = REDIR_DROP;
            }
            uint32_t hf = h_fwd(p.proto, &p.src, p.sport, &p.dst, p.dport);
            f->fnext = g_fwd[hf]; g_fwd[hf] = f;
            if (f->action == REDIR_REDIRECT) {
                uint32_t hr = h_rev(p.proto, &p.dst, f->xport);
                f->rnext = g_rev[hr]; g_rev[hr] = f;
            }
        }
    }
    if (p.proto == 6) { if (p.flags & 0x01) f->fin |= 1; if (p.flags & 0x04) f->fin |= 4; }
    f->expire = GetTickCount64() + ttl_ms(f);
    int act = f->action; ip16_t S = f->sip, C = f->cip; uint16_t xp = f->xport;
    ReleaseSRWLockExclusive(&g_lock);

    if (act != REDIR_REDIRECT) return;                              /* DROP */
    emit(pkt, &p, &S, &C, xp, g_proxy_port[pi]);                    /* src=S:xport dst=C:proxy, as incoming */
}

static DWORD WINAPI tun_thread(LPVOID arg) {
    (void)arg;
    HANDLE ev = g_getev(g_sess);
    while (g_running) {
        DWORD len; BYTE *pkt = g_recv(g_sess, &len);
        if (pkt) { handle(pkt, len); g_release(g_sess, pkt); continue; }
        if (GetLastError() != ERROR_NO_MORE_ITEMS) break;
        HANDLE h[2] = { ev, g_stop };
        if (WaitForMultipleObjects(2, h, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) break;
    }
    return 0;
}

static DWORD WINAPI janitor_thread(LPVOID arg) {
    (void)arg;
    while (WaitForSingleObject(g_stop, 5000) == WAIT_TIMEOUT) {
        ULONGLONG now = GetTickCount64();
        AcquireSRWLockExclusive(&g_lock);
        for (uint32_t i = 0; i < HSIZE; i++) {
            flow_t *f = g_fwd[i];
            while (f) { flow_t *n = f->fnext; if (f->expire < now) flow_unlink(f); f = n; }
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    return 0;
}

/* ---------- adapter setup: addresses, routes, MTU ---------- */

static void add_address(NET_LUID luid, ADDRESS_FAMILY fam, const char *text, UINT8 prefix) {
    MIB_UNICASTIPADDRESS_ROW r; InitializeUnicastIpAddressEntry(&r);
    r.InterfaceLuid = luid; r.Address.si_family = fam;
    if (InetPtonA(fam, text, fam == AF_INET ? (void *)&r.Address.Ipv4.sin_addr : (void *)&r.Address.Ipv6.sin6_addr) != 1) return;
    r.OnLinkPrefixLength = prefix; r.DadState = IpDadStatePreferred;
    CreateUnicastIpAddressEntry(&r);                                /* ERROR_OBJECT_ALREADY_EXISTS is ignored */
}

static void add_route(NET_LUID luid, ADDRESS_FAMILY fam, uint8_t first_byte, UINT8 prefix) {
    MIB_IPFORWARD_ROW2 r; InitializeIpForwardEntry(&r);
    r.InterfaceLuid = luid;
    r.DestinationPrefix.Prefix.si_family = fam; r.DestinationPrefix.PrefixLength = prefix;
    r.NextHop.si_family = fam;                                      /* on-link */
    if (fam == AF_INET) *(uint8_t *)&r.DestinationPrefix.Prefix.Ipv4.sin_addr = first_byte;
    else r.DestinationPrefix.Prefix.Ipv6.sin6_addr.u.Byte[0] = first_byte;
    r.Metric = 0; r.Protocol = MIB_IPPROTO_NETMGMT; r.Origin = NlroManual;
    CreateIpForwardEntry2(&r);
}

static void set_mtu(NET_LUID luid, ADDRESS_FAMILY fam, ULONG mtu) {
    MIB_IPINTERFACE_ROW r; InitializeIpInterfaceEntry(&r);
    r.Family = fam; r.InterfaceLuid = luid;
    if (GetIpInterfaceEntry(&r) != NO_ERROR) return;
    if (fam == AF_INET) r.SitePrefixLength = 0;                     /* a known API quirk */
    r.NlMtu = mtu;
    SetIpInterfaceEntry(&r);
}

/* ---------- public API ---------- */

/* used below: skip IPv6 capture when there is no usable IPv6 default route */
REDIR_API uint32_t redir_physical_ifindex(int ipv6);

REDIR_API int redir_start(const redir_options *o) {
    if (!o || !o->tcp_port) return ERROR_INVALID_PARAMETER;
    if (InterlockedCompareExchange(&g_running, 1, 0)) return ERROR_ALREADY_EXISTS;
    g_proxy_port[0] = o->tcp_port; g_proxy_port[1] = o->udp_port;
    g_target_cb = o->target_cb; g_flow_cb = o->flow_cb;
    g_self_pid = GetCurrentProcessId();

    if (!load_wintun()) { g_running = 0; return ERROR_MOD_NOT_FOUND; }  /* wintun.dll is not next to the binary */

    const wchar_t *name = o->adapter_name ? o->adapter_name : L"ProxyMapTun";
    g_adapter = g_open(name);
    if (!g_adapter) g_adapter = g_create(name, L"ProxyMap", NULL);
    if (!g_adapter) { int e = (int)GetLastError(); g_running = 0; return e ? e : ERROR_GEN_FAILURE; }
    g_luidfn(g_adapter, &g_luid);

    g_sess = g_start(g_adapter, 0x400000);
    if (!g_sess) { int e = (int)GetLastError(); g_close(g_adapter); g_adapter = NULL; g_running = 0; return e; }

    g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_threads[g_nthreads++] = CreateThread(NULL, 0, tun_thread, NULL, 0, NULL);
    g_threads[g_nthreads++] = CreateThread(NULL, 0, janitor_thread, NULL, 0, NULL);

    /* routes last: the reader is already running */
    add_address(g_luid, AF_INET,  o->tun_ipv4 ? o->tun_ipv4 : "10.66.66.1", 24);
    set_mtu(g_luid, AF_INET, 1500);
    add_route(g_luid, AF_INET, 0x00, 1);  add_route(g_luid, AF_INET, 0x80, 1);      /* 0.0.0.0/1, 128.0.0.0/1 */

    /* IPv6 is captured only when the machine has a usable IPv6 default route:
       otherwise v6 traffic would be blackholed by the tunnel (every v6 dial would
       time out instead of the OS falling back to IPv4 - IPv4 becomes preferred). */
    if (redir_physical_ifindex(1) != 0) {
        add_address(g_luid, AF_INET6, o->tun_ipv6 ? o->tun_ipv6 : "fd66:6666::1", 64);
        set_mtu(g_luid, AF_INET6, 1500);
        add_route(g_luid, AF_INET6, 0x00, 1); add_route(g_luid, AF_INET6, 0x80, 1); /* ::/1, 8000::/1 */
    }
    return 0;
}

REDIR_API void redir_stop(void) {
    if (!g_running) return;
    InterlockedExchange(&g_running, 0);
    if (g_stop) SetEvent(g_stop);
    if (g_nthreads) WaitForMultipleObjects(g_nthreads, g_threads, TRUE, 5000);
    for (int i = 0; i < g_nthreads; i++) CloseHandle(g_threads[i]);
    g_nthreads = 0;
    if (g_sess) { g_end(g_sess); g_sess = NULL; }
    if (g_adapter) { g_close(g_adapter); g_adapter = NULL; }       /* along with the addresses and routes */
    if (g_stop) { CloseHandle(g_stop); g_stop = NULL; }
    AcquireSRWLockExclusive(&g_lock);
    for (uint32_t i = 0; i < HSIZE; i++) while (g_fwd[i]) flow_unlink(g_fwd[i]);
    memset(g_rev, 0, sizeof g_rev);
    ReleaseSRWLockExclusive(&g_lock);
}

REDIR_API int redir_lookup(int proto, const uint8_t ip16[16], uint16_t port, redir_info *out) {
    if (!out || (proto != REDIR_TCP && proto != REDIR_UDP)) return 0;
    ip16_t s; memcpy(&s, ip16, 16);
    int ok = 0;
    AcquireSRWLockExclusive(&g_lock);
    flow_t *f = rev_find(proto, &s, port);
    if (f) {
        memcpy(out->orig_ip, f->sip.b, 16); out->orig_port = f->sport;
        out->client_port = f->cport; out->pid = f->pid;
        memcpy(out->client_ip, f->cip.b, 16);
        out->is_target = f->is_target;
        ok = 1;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

/* Physical interface: the default route with the best metric, excluding our adapter */
REDIR_API uint32_t redir_physical_ifindex(int ipv6) {
    ADDRESS_FAMILY fam = ipv6 ? AF_INET6 : AF_INET;
    PMIB_IPFORWARD_TABLE2 t = NULL;
    if (GetIpForwardTable2(fam, &t) != NO_ERROR) return 0;
    uint32_t best = 0, bestm = 0xffffffffu;
    for (ULONG i = 0; i < t->NumEntries; i++) {
        MIB_IPFORWARD_ROW2 *r = &t->Table[i];
        if (r->DestinationPrefix.PrefixLength != 0 || r->InterfaceLuid.Value == g_luid.Value) continue;
        MIB_IPINTERFACE_ROW ir; InitializeIpInterfaceEntry(&ir);
        ir.Family = fam; ir.InterfaceIndex = r->InterfaceIndex;
        uint32_t m = r->Metric;
        if (GetIpInterfaceEntry(&ir) == NO_ERROR) m += ir.Metric;
        if (m < bestm) { bestm = m; best = r->InterfaceIndex; }
    }
    FreeMibTable(t);
    return best;
}
