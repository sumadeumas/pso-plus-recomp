/* Online play: the game's network link and socket API on host sockets.
 *
 * The game ships its own TCP/IP stack (ACCESS AVE-TCP) with broadband
 * adapter and modem drivers underneath.  None of that is run: the functions
 * the game itself calls -- bring the link up, DNS lookups, tcp_* -- are
 * replaced here, and the adapter is simply reported as present.
 *
 * API conventions (from the game's TTcpSocket): addresses are passed
 * byte-reversed (a.b.c.d arrives as the value 0xDDCCBBAA), ports are not, and
 * tcp_receive is asynchronous: it completes by calling notify(size, handle).
 *
 * psorecomp.cfg:  server=<host or ip>   every DNS lookup resolves to it
 *                                        (the original hostnames are dead).
 */
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
typedef SOCKET sock_t;
#define SOCK_NONE INVALID_SOCKET
#define sock_close closesocket
static int sock_would_block(void) { int e = WSAGetLastError(); return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
static void sock_nonblock(sock_t s) { u_long on = 1; ioctlsocket(s, FIONBIO, &on); }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_NONE (-1)
#define sock_close close
static int sock_would_block(void) { return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS; }
static void sock_nonblock(sock_t s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#endif

#define NET_ERR (-5)
#define DNS_ERR (-66)

enum { TS_FREE, TS_CREATED, TS_CONNECTING, TS_CONNECTED, TS_FAILED };

typedef struct TcpSlot {
    int state;
    sock_t sock;
    u32 recv_cb, recv_buf;
    int recv_len, recv_pending;
} TcpSlot;

#define MAX_TCP 8
static TcpSlot g_tcp[MAX_TCP];
static struct { int used, ok; u32 ip; } g_dns[8];
static int g_link_up;

static void net_start(void) {
#ifdef _WIN32
    static int started;
    WSADATA w;
    if (!started) { WSAStartup(MAKEWORD(2, 2), &w); started = 1; }
#endif
}

/* 0xAABBCCDD for a.b.c.d, or 0 */
static u32 resolve(const char *name) {
    const char *over = rt_config("server");
    struct addrinfo hints, *res = NULL;
    u32 ip = 0;
    net_start();
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(over && *over ? over : name, NULL, &hints, &res) == 0 && res) {
        ip = ntohl(((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr);
        freeaddrinfo(res);
    }
    printf("[net] resolve %s%s%s -> %u.%u.%u.%u\n", name, over && *over ? " via server=" : "", over && *over ? over : "",
           ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    fflush(stdout);
    return ip;
}

static TcpSlot *slot(u32 nh) {
    nh &= 0xFFFF;
    return nh < MAX_TCP && g_tcp[nh].state != TS_FREE ? &g_tcp[nh] : NULL;
}

static void slot_close(TcpSlot *t) {
    if (t->sock != SOCK_NONE) sock_close(t->sock);
    t->sock = SOCK_NONE;
    t->recv_pending = 0;
}

/* Has a non-blocking connect finished? */
static void check_connect(TcpSlot *t) {
    fd_set wr, ex;
    struct timeval tv = { 0, 0 };
    if (t->state != TS_CONNECTING) return;
    FD_ZERO(&wr);
    FD_ZERO(&ex);
    FD_SET(t->sock, &wr);
    FD_SET(t->sock, &ex);
    if (select((int)t->sock + 1, NULL, &wr, &ex, &tv) <= 0) return;
    if (FD_ISSET(t->sock, &ex)) {
        t->state = TS_FAILED;
    } else {
        int err = 0;
        socklen_t len = sizeof err;
        getsockopt(t->sock, SOL_SOCKET, SO_ERROR, (char *)&err, &len);
        t->state = err ? TS_FAILED : TS_CONNECTED;
    }
    printf("[net] connection %s\n", t->state == TS_CONNECTED ? "established" : "failed");
    fflush(stdout);
}

/* Called once per video retrace: complete pending receives. */
void rt_net_poll(void) {
    int i;
    for (i = 0; i < MAX_TCP; i++) {
        TcpSlot *t = &g_tcp[i];
        int n;
        check_connect(t);
        if (t->state != TS_CONNECTED || !t->recv_pending) continue;
        n = recv(t->sock, (char *)GUEST_PTR(t->recv_buf), t->recv_len, 0);
        if (n < 0 && sock_would_block()) continue;
        t->recv_pending = 0;
        if (n <= 0) {
            printf("[net] connection closed by the server\n");
            fflush(stdout);
            t->state = TS_FAILED;
        }
        if (t->recv_cb) rt_defer_call(t->recv_cb, (u32)(n > 0 ? n : 0), (u32)i);
    }
}

/* ---- link ---------------------------------------------------------------- */
/* Start the network (the original initialises the stack, the adapter, DHCP or PPPoE). 0 = connected. */
HLE_FUNC(TLobby__sub_80146908) {
    net_start();
    g_link_up = 1;
    WR32(ADDR_connect_pending_flags, RD32(ADDR_connect_pending_flags) | 1);
    WR32(ADDR_lobby_connect_active_flag, 0);
    WR32(ADDR_dns_initialized, 0);
    WR32(ADDR_lobby_local_ip_addr, 0x0200000Au); /* 10.0.0.2, byte-reversed like every address in this API */
    printf("[net] link up (host sockets)\n");
    fflush(stdout);
    RET(0);
}
HLE_FUNC(run_connect_sequence__6TLobbyFv) { RET(0); }
HLE_FUNC(cleanup__6TLobbyFv) {
    int i;
    (void)s;
    for (i = 0; i < MAX_TCP; i++) {
        if (g_tcp[i].state != TS_FREE) slot_close(&g_tcp[i]);
        g_tcp[i].state = TS_FREE;
    }
    if (g_link_up) { printf("[net] link down\n"); fflush(stdout); }
    g_link_up = 0;
    WR32(ADDR_connect_pending_flags, RD32(ADDR_connect_pending_flags) & ~0xFFu);
}
HLE_FUNC(get_link_status__Fv) { RET(g_link_up); }
HLE_FUNC(exi_read_status_byte) { RET(0); }

/* ---- DNS ----------------------------------------------------------------- */
/* s16 dns_open_addr(char *name, s16 len, s32 type) */
HLE_FUNC(dns_open_addr) {
    int i;
    for (i = 0; i < 8 && g_dns[i].used; i++) {}
    if (i == 8) { RET(DNS_ERR); return; }
    g_dns[i].used = 1;
    g_dns[i].ip = resolve((const char *)GUEST_PTR(ARG(0)));
    g_dns[i].ok = g_dns[i].ip != 0;
    RET(i);
}
/* s16 dns_get_addr(s16 handle, NetworkAddress *addr, s16 *count, void*, s16 *cname_len, s32 timeout) */
HLE_FUNC(dns_get_addr) {
    u32 h = ARG(0) & 0xFFFF;
    if (h >= 8 || !g_dns[h].used || !g_dns[h].ok) { RET(DNS_ERR); return; }
    WR32(ARG(1), 4);
    WR32(ARG(1) + 4, BSWAP32(g_dns[h].ip));
    if (ARG(2)) WR16(ARG(2), 1);
    if (ARG(4)) WR16(ARG(4), 0);
    RET(0);
}
HLE_FUNC(dns_close) {
    u32 h = ARG(0) & 0xFFFF;
    if (h < 8) g_dns[h].used = 0;
    RET(0);
}

/* ---- TCP ----------------------------------------------------------------- */
HLE_FUNC(tcp_create) {
    int i;
    for (i = 0; i < MAX_TCP && g_tcp[i].state != TS_FREE; i++) {}
    if (i == MAX_TCP) { RET(NET_ERR); return; }
    memset(&g_tcp[i], 0, sizeof g_tcp[i]);
    g_tcp[i].state = TS_CREATED;
    g_tcp[i].sock = SOCK_NONE;
    RET(i);
}
HLE_FUNC(tcp_get_opt) { RET(0); }
HLE_FUNC(tcp_bind) { RET(slot(ARG(0)) ? 0 : -4); }

/* s32 tcp_connect(s32 nh, NetworkAddress *addr, u16 port, NetIpOption *opt) */
HLE_FUNC(tcp_connect) {
    TcpSlot *t = slot(ARG(0));
    struct sockaddr_in sa;
    u32 ip = BSWAP32(RD32(ARG(1) + 4)), port = ARG(2) & 0xFFFF; /* the address is byte-reversed, the port is not */
    int one = 1;
    if (!t) { RET(-4); return; }
    net_start();
    slot_close(t);
    t->sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (t->sock == SOCK_NONE) { RET(NET_ERR); return; }
    setsockopt(t->sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    sock_nonblock(t->sock);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(ip);
    sa.sin_port = htons((u16)port);
    printf("[net] connect %u.%u.%u.%u:%u\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, port);
    fflush(stdout);
    if (connect(t->sock, (struct sockaddr *)&sa, sizeof sa) != 0 && !sock_would_block()) {
        t->state = TS_FAILED;
        RET(NET_ERR);
        return;
    }
    t->state = TS_CONNECTING;
    RET(0);
}

/* s32 tcp_stat(s32 nh, s16 *stat, s16 *backlog, u32 *sendwin, u32 *recvwin)
 * stat: < 0 error, < 4 still connecting, >= 4 established. */
HLE_FUNC(tcp_stat) {
    TcpSlot *t = slot(ARG(0));
    int st;
    if (!t) { RET(-4); return; }
    check_connect(t);
    st = t->state == TS_CONNECTED ? 4 : t->state == TS_CONNECTING ? 2 : t->state == TS_CREATED ? 0 : NET_ERR;
    if (ARG(1)) WR16(ARG(1), (u32)st);
    if (ARG(2)) WR16(ARG(2), 0);
    if (ARG(3)) WR32(ARG(3), 0x8000);
    if (ARG(4)) WR32(ARG(4), 0x8000);
    RET(0);
}

/* s16 tcp_send(s32 nh, TcpCompletion notify, char bufnum, struct send_buffs { s16 len; u8 *buff; } *sb) */
HLE_FUNC(tcp_send) {
    TcpSlot *t = slot(ARG(0));
    u32 notify = ARG(1), sb = ARG(3), total = 0;
    int bufs = (int)(s8)ARG(2), i;
    if (!t || t->state != TS_CONNECTED) { RET(-9); return; }
    for (i = 0; i < bufs; i++) {
        const char *p = (const char *)GUEST_PTR(RD32(sb + (u32)i * 8 + 4));
        int len = (int)(s16)RD16(sb + (u32)i * 8), sent = 0, guard = 0;
        while (sent < len) {
            int n = send(t->sock, p + sent, len - sent, 0);
            if (n > 0) { sent += n; continue; }
            if (!sock_would_block() || ++guard > 2000) { t->state = TS_FAILED; RET(NET_ERR); return; }
            rt_host_sleep_nanos(1000000);
        }
        total += (u32)len;
    }
    if (notify) rt_defer_call(notify, total, ARG(0) & 0xFFFF);
    RET(0);
}

/* s16 tcp_receive(s32 nh, TcpCompletion cb, s32 len, void *buf): completes through cb(size, nh). */
HLE_FUNC(tcp_receive) {
    TcpSlot *t = slot(ARG(0));
    if (!t) { RET(-4); return; }
    if (t->recv_pending) { RET(-9); return; }
    t->recv_cb = ARG(1);
    t->recv_len = (int)ARG(2) > 0x7FFF ? 0x7FFF : (int)ARG(2);
    t->recv_buf = ARG(3);
    t->recv_pending = 1;
    RET(-1); /* in progress */
}

HLE_FUNC(tcp_abort) {
    TcpSlot *t = slot(ARG(0));
    if (!t) { RET(-4); return; }
    slot_close(t);
    t->state = TS_CREATED;
    RET(0);
}
HLE_FUNC(tcp_delete) {
    TcpSlot *t = slot(ARG(0));
    if (t) { slot_close(t); t->state = TS_FREE; }
    RET(0);
}

/* UDP is not used on the paths exercised so far. */
HLE_FUNC(udp_open) { RET(NET_ERR); }
HLE_FUNC(udp_send) { RET(NET_ERR); }
HLE_FUNC(udp_close) { RET(0); }

/* ---- saved network settings -------------------------------------------------
 * On a console these live on the memory card, written by the disc's separate
 * network setup program; without them the game launches that program instead
 * of going online.  The host provides the connection, so the settings are
 * simply reported as present.  The settings library itself is never started,
 * and its getters then return "not available". */
HLE_FUNC(TLobby__sub_803F3BF8) { (void)s; }
HLE_FUNC(TLobby__sub_803F3D60) { (void)s; }
HLE_FUNC(update_network_info_request__Fv) { (void)s; }
HLE_FUNC(request_network_info_exists__Fl) { RET(0); }
HLE_FUNC(take_network_info_exists_result__FPlPl) {
    WR32(ARG(0), 0);
    WR32(ARG(1), 0);
    RET(0);
}
HLE_FUNC(get_network_info_file_size__Fv) { RET(0x2000); }
HLE_FUNC(request_network_info_load__FlPv) { RET(0); }
HLE_FUNC(take_network_info_request_result__FPlPl) {
    WR32(ARG(0), 0);
    WR32(ARG(1), 0);
    RET(0);
}
