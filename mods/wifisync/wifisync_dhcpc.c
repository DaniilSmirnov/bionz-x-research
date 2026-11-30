/* wifisync_dhcpc: minimal DHCPv4 client for WiFiSync station mode.
 *
 * The camera firmware has no DHCP client (no udhcpc, dhclient or dhcpcd), so
 * station mode would need a fixed address. This is a static, libc-free ARM
 * Linux binary (raw EABI syscalls, like the mod) that runs DISCOVER ->
 * OFFER -> REQUEST -> ACK once on one interface and prints
 *
 *     ip=A.B.C.D mask=A.B.C.D router=A.B.C.D lease=SECONDS
 *
 * on stdout, exit 0. ap.sh applies it with ifconfig/route. It sets nothing
 * itself and writes no file. Exit codes: 2 usage, 3 socket setup, 4 no
 * offer, 5 no ack (or NAK).
 *
 * Usage: wifisync_dhcpc IFACE [TIMEOUT_SEC]
 *
 * It sends with the BROADCAST flag from a UDP socket bound to :68 and to the
 * device (SO_BINDTODEVICE), so the replies arrive as broadcasts before the
 * interface has an address. No lease renewal: ap.sh runs it again at the
 * next `up`.
 *
 * Built with -DWS_DHCPC_HOST it uses libc instead, for the host tests
 * (tests/test_wifisync_dhcpc.py).
 */
#include <stdint.h>

#define DHCP_DISCOVER 1
#define DHCP_OFFER    2
#define DHCP_REQUEST  3
#define DHCP_ACK      5
#define DHCP_NAK      6
#define DHCP_MAGIC    0x63825363u
#define PKT_MAX       576

/* ------------------------------------------------------------ syscalls */
#ifdef WS_DHCPC_HOST
#include <unistd.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <time.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdlib.h>
static int k_socket(int d, int t, int p) { return socket(d, t, p); }
static int k_setsockopt(int fd, int l, int o, const void *v, uint32_t n) { return setsockopt(fd, l, o, v, n); }
static int k_bind(int fd, const void *a, uint32_t n) { return bind(fd, a, n); }
static int k_sendto(int fd, const void *b, uint32_t n, const void *a, uint32_t an) { return (int)sendto(fd, b, n, 0, a, an); }
static int k_recv(int fd, void *b, uint32_t n) { return (int)recv(fd, b, n, 0); }
static int k_poll(int fd, int ms) { struct pollfd p = { fd, POLLIN, 0 }; return poll(&p, 1, ms); }
static int k_write(int fd, const void *b, uint32_t n) { return (int)write(fd, b, n); }
static int k_close(int fd) { return close(fd); }
static uint32_t k_now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
static uint32_t k_seed(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (uint32_t)(t.tv_nsec ^ (t.tv_sec << 7) ^ getpid()); }
/* Host tests: MAC from the environment, server port and address overridable. */
static int k_hwaddr(int fd, const char *ifn, uint8_t mac[6]) {
    (void)fd; (void)ifn;
    for (int i = 0; i < 6; i++) mac[i] = (uint8_t)(0x02 + i);
    return 0;
}
static int bind_device(int fd, const char *ifn) { (void)fd; (void)ifn; return 0; }
static uint16_t port_client(void) { const char *e = getenv("DHCPC_CLIENT_PORT"); return e ? (uint16_t)atoi(e) : 68; }
static uint16_t port_server(void) { const char *e = getenv("DHCPC_SERVER_PORT"); return e ? (uint16_t)atoi(e) : 67; }
static uint32_t dest_addr(void) { return getenv("DHCPC_SERVER_PORT") ? 0x7F000001u : 0xFFFFFFFFu; }
#define k_exit exit
#else
/* ARM EABI Linux syscall numbers. */
#define NR_exit        1
#define NR_write       4
#define NR_close       6
#define NR_getpid      20
#define NR_ioctl       54
#define NR_gettimeofday 78
#define NR_poll        168
#define NR_clock_gettime 263
#define NR_socket      281
#define NR_bind        282
#define NR_sendto      290
#define NR_recvfrom    292
#define NR_setsockopt  294

static long sys6(long n, long a, long b, long c, long d, long e, long f) {
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    register long r3 __asm__("r3") = d;
    register long r4 __asm__("r4") = e;
    register long r5 __asm__("r5") = f;
    register long r7 __asm__("r7") = n;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7) : "memory");
    return r0;
}
#define sys3(n, a, b, c) sys6((n), (long)(a), (long)(b), (long)(c), 0, 0, 0)

struct k_sockaddr_in { uint16_t family; uint16_t port; uint32_t addr; uint8_t zero[8]; };
struct k_pollfd { int fd; short events; short revents; };
struct k_timespec { long sec; long nsec; };
struct k_ifreq { char name[16]; union { struct { uint16_t family; uint8_t data[14]; } hw; uint8_t pad[16]; } u; };

#define AF_INET 2
#define SOCK_DGRAM 2
#define SOL_SOCKET 1
#define SO_REUSEADDR 2
#define SO_BROADCAST 6
#define SO_BINDTODEVICE 25
#define SIOCGIFHWADDR 0x8927
#define POLLIN 1
typedef struct k_sockaddr_in sockaddr_in_t;

static int k_socket(int d, int t, int p) { return (int)sys3(NR_socket, d, t, p); }
static int k_setsockopt(int fd, int l, int o, const void *v, uint32_t n) { return (int)sys6(NR_setsockopt, fd, l, o, (long)v, (long)n, 0); }
static int k_bind(int fd, const void *a, uint32_t n) { return (int)sys3(NR_bind, fd, a, n); }
static int k_sendto(int fd, const void *b, uint32_t n, const void *a, uint32_t an) { return (int)sys6(NR_sendto, fd, (long)b, (long)n, 0, (long)a, (long)an); }
static int k_recv(int fd, void *b, uint32_t n) { return (int)sys6(NR_recvfrom, fd, (long)b, (long)n, 0, 0, 0); }
static int k_poll(int fd, int ms) { struct k_pollfd p; p.fd = fd; p.events = POLLIN; p.revents = 0; return (int)sys3(NR_poll, &p, 1, ms); }
static int k_write(int fd, const void *b, uint32_t n) { return (int)sys3(NR_write, fd, b, n); }
static int k_close(int fd) { return (int)sys3(NR_close, fd, 0, 0); }
__attribute__((noreturn)) static void k_exit(int c) { for (;;) sys3(NR_exit, c, 0, 0); }
static uint32_t k_now_ms(void) {
    struct k_timespec t;
    if (sys3(NR_clock_gettime, 1, &t, 0) != 0) return 0;
    return (uint32_t)t.sec * 1000u + (uint32_t)t.nsec / 1000000u;
}
static uint32_t k_seed(void) {
    struct k_timespec t;
    sys3(NR_clock_gettime, 0, &t, 0);
    return (uint32_t)t.nsec ^ ((uint32_t)t.sec << 7) ^ (uint32_t)sys3(NR_getpid, 0, 0, 0);
}
static int k_hwaddr(int fd, const char *ifn, uint8_t mac[6]) {
    struct k_ifreq r;
    uint32_t i;
    for (i = 0; i < sizeof(r); i++) ((uint8_t *)&r)[i] = 0;
    for (i = 0; ifn[i] && i < 15u; i++) r.name[i] = ifn[i];
    if (sys3(NR_ioctl, fd, SIOCGIFHWADDR, &r) != 0) return -1;
    for (i = 0; i < 6u; i++) mac[i] = r.u.hw.data[i];
    return 0;
}
static int bind_device(int fd, const char *ifn) {
    uint32_t n = 0;
    while (ifn[n]) n++;
    return k_setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ifn, n + 1u);
}
static uint16_t port_client(void) { return 68; }
static uint16_t port_server(void) { return 67; }
static uint32_t dest_addr(void) { return 0xFFFFFFFFu; }

/* The compiler may emit calls to these for struct/array initialisation. */
void *memset(void *d, int c, unsigned long n) { uint8_t *p = d; while (n--) *p++ = (uint8_t)c; return d; }
void *memcpy(void *d, const void *s, unsigned long n) { uint8_t *p = d; const uint8_t *q = s; while (n--) *p++ = *q++; return d; }
#endif

#ifdef WS_DHCPC_HOST
typedef struct sockaddr_in sockaddr_in_t;
#endif

/* ------------------------------------------------------------- helpers */
static uint16_t be16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
static uint32_t be32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
}
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t get32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static uint32_t out_len;
static char out_buf[160];
static void out_s(const char *s) { while (*s && out_len + 1u < sizeof(out_buf)) out_buf[out_len++] = *s++; }
static void out_u(uint32_t v) {
    char t[11];
    int i = 0;
    do { t[i++] = (char)('0' + v % 10u); v /= 10u; } while (v && i < 10);
    while (i) { if (out_len + 1u < sizeof(out_buf)) out_buf[out_len++] = t[--i]; else i--; }
}
static void out_ip(uint32_t ip) {
    out_u(ip >> 24); out_s("."); out_u((ip >> 16) & 255u); out_s(".");
    out_u((ip >> 8) & 255u); out_s("."); out_u(ip & 255u);
}

/* ------------------------------------------------------------- packets */
typedef struct {
    uint8_t  type;
    uint32_t yiaddr, server_id, mask, router, lease;
} dhcp_reply;

/* Build a DISCOVER (req_ip == 0) or REQUEST into pkt; returns its length. */
static uint32_t build(uint8_t *pkt, uint32_t xid, const uint8_t mac[6],
                      uint8_t type, uint32_t req_ip, uint32_t server_id) {
    uint32_t i, o;
    for (i = 0; i < PKT_MAX; i++) pkt[i] = 0;
    pkt[0] = 1;            /* BOOTREQUEST */
    pkt[1] = 1;            /* Ethernet */
    pkt[2] = 6;
    put32(pkt + 4, xid);
    pkt[10] = 0x80;        /* BROADCAST flag: reply before we have an address */
    for (i = 0; i < 6u; i++) pkt[28 + i] = mac[i];
    put32(pkt + 236, DHCP_MAGIC);
    o = 240;
    pkt[o++] = 53; pkt[o++] = 1; pkt[o++] = type;
    pkt[o++] = 61; pkt[o++] = 7; pkt[o++] = 1;
    for (i = 0; i < 6u; i++) pkt[o++] = mac[i];
    if (req_ip) { pkt[o++] = 50; pkt[o++] = 4; put32(pkt + o, req_ip); o += 4; }
    if (server_id) { pkt[o++] = 54; pkt[o++] = 4; put32(pkt + o, server_id); o += 4; }
    pkt[o++] = 12; pkt[o++] = 9;       /* host name */
    { const char *h = "ILCE-6400"; while (*h) pkt[o++] = (uint8_t)*h++; }
    pkt[o++] = 55; pkt[o++] = 3; pkt[o++] = 1; pkt[o++] = 3; pkt[o++] = 51;
    pkt[o++] = 255;
    return o < 300u ? 300u : o;        /* pad to the BOOTP minimum */
}

/* Parse a reply for xid/mac; 0 when it is ours and well-formed. */
static int parse(const uint8_t *pkt, int n, uint32_t xid, const uint8_t mac[6], dhcp_reply *r) {
    int o, i;
    if (n < 244 || pkt[0] != 2 || get32(pkt + 4) != xid || get32(pkt + 236) != DHCP_MAGIC) return -1;
    for (i = 0; i < 6; i++) if (pkt[28 + i] != mac[i]) return -1;
    r->type = 0; r->server_id = 0; r->mask = 0; r->router = 0; r->lease = 0;
    r->yiaddr = get32(pkt + 16);
    o = 240;
    while (o < n) {
        uint8_t code = pkt[o++], len;
        if (code == 255) break;
        if (code == 0) continue;
        if (o >= n) return -1;
        len = pkt[o++];
        if (o + len > n) return -1;
        if (code == 53 && len >= 1) r->type = pkt[o];
        else if (code == 54 && len >= 4) r->server_id = get32(pkt + o);
        else if (code == 1 && len >= 4) r->mask = get32(pkt + o);
        else if (code == 3 && len >= 4) r->router = get32(pkt + o);
        else if (code == 51 && len >= 4) r->lease = get32(pkt + o);
        o += len;
    }
    return r->type ? 0 : -1;
}

/* Send pkt, then wait up to ms for a reply of one of the wanted types. */
static int exchange(int fd, const uint8_t *pkt, uint32_t len, uint32_t xid, const uint8_t mac[6],
                    uint8_t want_a, uint8_t want_b, uint32_t ms, dhcp_reply *r) {
    static uint8_t in[1500];
    sockaddr_in_t to;
    uint32_t start = k_now_ms(), i;
    for (i = 0; i < sizeof(to); i++) ((uint8_t *)&to)[i] = 0;
#ifdef WS_DHCPC_HOST
    to.sin_family = AF_INET; to.sin_port = be16(port_server()); to.sin_addr.s_addr = be32(dest_addr());
#else
    to.family = AF_INET; to.port = be16(port_server()); to.addr = be32(dest_addr());
#endif
    if (k_sendto(fd, pkt, len, &to, sizeof(to)) < 0) return -1;
    for (;;) {
        uint32_t el = k_now_ms() - start;
        int n;
        if (el >= ms) return -1;
        if (k_poll(fd, (int)(ms - el)) <= 0) continue;
        n = k_recv(fd, in, sizeof(in));
        if (n <= 0) continue;
        if (parse(in, n, xid, mac, r) == 0 && (r->type == want_a || r->type == want_b)) return 0;
    }
}

static int run(int argc, char **argv) {
    static uint8_t pkt[PKT_MAX];
    const char *ifn;
    uint8_t mac[6];
    uint32_t timeout_s = 10, xid, deadline, tries, i;
    int fd, one = 1;
    sockaddr_in_t me;
    dhcp_reply offer, ack;

    if (argc < 2) { k_write(2, "usage: wifisync_dhcpc IFACE [TIMEOUT_SEC]\n", 42); return 2; }
    ifn = argv[1];
    if (argc > 2) {
        uint32_t v = 0;
        for (const char *p = argv[2]; *p >= '0' && *p <= '9'; p++) v = v * 10u + (uint32_t)(*p - '0');
        if (v >= 2u && v <= 60u) timeout_s = v;
    }
    fd = k_socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 3;
    k_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (k_setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)) != 0) return 3;
    if (bind_device(fd, ifn) != 0) return 3;
    if (k_hwaddr(fd, ifn, mac) != 0) return 3;
    for (i = 0; i < sizeof(me); i++) ((uint8_t *)&me)[i] = 0;
#ifdef WS_DHCPC_HOST
    me.sin_family = AF_INET; me.sin_port = be16(port_client());
#else
    me.family = AF_INET; me.port = be16(port_client());
#endif
    if (k_bind(fd, &me, sizeof(me)) != 0) return 3;

    xid = k_seed();
    deadline = k_now_ms() + timeout_s * 1000u;
    for (tries = 0; ; tries++) {
        uint32_t len, now = k_now_ms(), wait;
        if ((int32_t)(deadline - now) <= 0) { k_close(fd); return 4; }
        wait = (deadline - now) < 2000u ? (deadline - now) : 2000u;
        len = build(pkt, xid, mac, DHCP_DISCOVER, 0, 0);
        if (exchange(fd, pkt, len, xid, mac, DHCP_OFFER, DHCP_OFFER, wait, &offer) == 0 && offer.yiaddr) break;
    }
    for (tries = 0; tries < 3u; tries++) {
        uint32_t len = build(pkt, xid, mac, DHCP_REQUEST, offer.yiaddr, offer.server_id);
        if (exchange(fd, pkt, len, xid, mac, DHCP_ACK, DHCP_NAK, 2000u, &ack) == 0) {
            if (ack.type == DHCP_NAK) { k_close(fd); return 5; }
            k_close(fd);
            out_s("ip="); out_ip(ack.yiaddr ? ack.yiaddr : offer.yiaddr);
            out_s(" mask="); out_ip(ack.mask ? ack.mask : (offer.mask ? offer.mask : 0xFFFFFF00u));
            out_s(" router="); out_ip(ack.router ? ack.router : offer.router);
            out_s(" lease="); out_u(ack.lease ? ack.lease : offer.lease);
            out_s("\n");
            k_write(1, out_buf, out_len);
            return 0;
        }
    }
    k_close(fd);
    return 5;
}

#ifdef WS_DHCPC_HOST
int main(int argc, char **argv) { return run(argc, argv); }
#else
/* Entry from the kernel: sp -> argc, argv[0..argc-1], NULL, envp... */
__attribute__((naked, noreturn, used)) void _start(void) {
    __asm__ volatile(
        "mov r0, sp\n"
        "bl  c_start\n");
}
__attribute__((used, noreturn)) void c_start(long *sp) {
    k_exit(run((int)sp[0], (char **)(sp + 1)));
}
#endif
