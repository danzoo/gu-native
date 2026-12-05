// Crossplay link through the hub server, or straight between the games on the same local network (xplink.h). The same
// file in both ports.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET xsock;
#define XBAD INVALID_SOCKET
#define xclose closesocket
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
typedef int xsock;
#define XBAD (-1)
#define xclose close
#endif
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xplink.h"

// ---- the hub server's protocol (server/server.go)
enum { S_LIST = 1, S_HOST, S_ATTACH, S_JOIN, S_UPDATE, S_PING, S_HUBS = 16, S_HOSTED, S_INCOMING, S_SPLICED, S_ERROR };
enum { L_HELLO = 1, L_WELCOME, L_JOIN, L_LEAVE, L_DATA, L_BYE, L_FULL };
#define HDR 24
#define PEER_REC 140
#define MAX_FRAME (0x10000 + 64)
#define RXQ 256
#define EVQ 64
#define LINK_VERSION 1

static void (*g_log)(const char *fmt, ...);
#define XLOG(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)
static char g_server[128] = "127.0.0.1";
static uint8_t g_room[16];
// The hub server's last answer to a list, a hub or a join: 0 it answered, XPL_ERR_* (its ERROR frame's code: VERSION,
// a server that doesn't take the crossplay link), or -1 no answer (not reached, closed, timed out)
static volatile int g_srv_err;
static void server_answer(int n, uint8_t type, const uint8_t *buf, uint8_t want) {
    if (n >= 0 && type == want) g_srv_err = 0;
    else if (n >= 4 && type == S_ERROR) memcpy((void *)&g_srv_err, buf, 4);
    else g_srv_err = -1;
}
int xpl_server_error(void) { return g_srv_err; }

// ---- small SHA-256 (the matchmaking key's hash)
typedef struct { uint32_t h[8]; uint8_t b[64]; uint64_t n; } Sha;
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
    0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
    0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(Sha *s, const uint8_t *p) {
    uint32_t w[64], a[8];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(a, s->h, sizeof a);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = a[7] + (ROR(a[4], 6) ^ ROR(a[4], 11) ^ ROR(a[4], 25)) + ((a[4] & a[5]) ^ (~a[4] & a[6])) + K256[i] + w[i];
        uint32_t t2 = (ROR(a[0], 2) ^ ROR(a[0], 13) ^ ROR(a[0], 22)) + ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
        memmove(a + 1, a, 7 * sizeof *a);
        a[4] += t1;
        a[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) s->h[i] += a[i];
}
static void sha_init(Sha *s) {
    static const uint32_t h0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, h0, sizeof h0);
    s->n = 0;
}
static void sha_update(Sha *s, const void *d, size_t n) {
    const uint8_t *p = d;
    while (n--) {
        s->b[s->n++ % 64] = *p++;
        if (s->n % 64 == 0) sha_block(s, s->b);
    }
}
static void sha_final(Sha *s, uint8_t out[32]) {
    uint64_t bits = s->n * 8;
    uint8_t one = 0x80, zero = 0;
    sha_update(s, &one, 1);
    while (s->n % 64 != 56) sha_update(s, &zero, 1);
    for (int i = 7; i >= 0; i--) {
        uint8_t b = (uint8_t)(bits >> (8 * i));
        sha_update(s, &b, 1);
    }
    for (int i = 0; i < 8; i++) out[4 * i] = s->h[i] >> 24, out[4 * i + 1] = s->h[i] >> 16, out[4 * i + 2] = s->h[i] >> 8, out[4 * i + 3] = s->h[i];
}

// ---- sockets
static uint64_t now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
#endif
}
static void net_init(void) {
#ifdef _WIN32
    static bool done;
    if (!done) {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
        done = true;
    }
#endif
}
static void set_timeout(xsock s, int ms) {
#ifdef _WIN32
    DWORD t = (DWORD)ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof t);
#else
    struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
}
static bool send_all(xsock s, const void *b, size_t n) {
    for (const char *p = b; n;) {
        int k = send(s, p, (int)n, 0);
        if (k <= 0) return false;
        p += k, n -= (size_t)k;
    }
    return true;
}
static bool recv_all(xsock s, void *b, size_t n) {
    for (char *p = b; n;) {
        int k = recv(s, p, (int)n, 0);
        if (k <= 0) return false;
        p += k, n -= (size_t)k;
    }
    return true;
}
static bool frame_send(xsock s, uint8_t type, const void *a, uint32_t alen, const void *b, uint32_t blen) {
    uint8_t h[5];
    uint32_t size = 1 + alen + blen;
    memcpy(h, &size, 4);
    h[4] = type;
    uint8_t buf[2048];
    if (5 + alen + blen <= sizeof buf) {  // (one send: no small writes on the wire)
        memcpy(buf, h, 5);
        if (alen) memcpy(buf + 5, a, alen);
        if (blen) memcpy(buf + 5 + alen, b, blen);
        return send_all(s, buf, 5 + alen + blen);
    }
    return send_all(s, h, 5) && (!alen || send_all(s, a, alen)) && (!blen || send_all(s, b, blen));
}
static int frame_recv(xsock s, uint8_t *type, uint8_t *buf, uint32_t cap) {  // -1 closed / error
    uint32_t size;
    if (!recv_all(s, &size, 4) || size < 1 || size > cap + 1 || !recv_all(s, type, 1)) return -1;
    return recv_all(s, buf, size - 1) ? (int)size - 1 : -1;
}
static bool resolve(const char *text, struct sockaddr_in *out) {
    char host[128];
    int port = 39510;
    snprintf(host, sizeof host, "%s", text);
    char *c = strrchr(host, ':');
    if (c) *c = 0, port = atoi(c + 1);
    memset(out, 0, sizeof *out);
    out->sin_family = AF_INET;
    out->sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &out->sin_addr) == 1) return true;
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    if (getaddrinfo(host, NULL, &hints, &res) || !res) return false;
    out->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return true;
}
static xsock connect_server(int timeout_ms) {
    net_init();
    struct sockaddr_in a;
    if (!resolve(g_server, &a)) return XBAD;
    xsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == XBAD) return XBAD;
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
#endif
    connect(s, (const struct sockaddr *)&a, sizeof a);
    fd_set w;
    FD_ZERO(&w);
    FD_SET(s, &w);
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    int err = 1;
    socklen_t el = sizeof err;
    if (select((int)s + 1, NULL, &w, NULL, &tv) <= 0 || getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &el) || err) {
        xclose(s);
        return XBAD;
    }
#ifdef _WIN32
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) & ~O_NONBLOCK);
#endif
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    return s;
}
static void header(uint8_t *h) {
    memcpy(h, "MHGS", 4);
    uint16_t sp = 1, lp = XPL_LINK_PROTO;
    memcpy(h + 4, &sp, 2);
    memcpy(h + 6, &lp, 2);
    memcpy(h + 8, g_room, 16);
}

void xpl_config(const char *server, const char *key, void (*log)(const char *fmt, ...)) {
    if (log) g_log = log;
    if (server && (!*server || ((server[0] | 0x20) == 'o' && (server[1] | 0x20) == 'f' && (server[2] | 0x20) == 'f' && !server[3])))
        g_server[0] = 0;  // ("" or "off": no hub server, the local network only)
    else if (server) snprintf(g_server, sizeof g_server, "%s", server);
    memset(g_room, 0, sizeof g_room);
    while (key && *key == ' ') key++;
    if (key && *key) {
        static const char salt[] = "MH crossplay matchmaking key:";
        size_t n = strlen(key);
        while (n && key[n - 1] == ' ') n--;
        Sha s;
        uint8_t d[32];
        sha_init(&s);
        sha_update(&s, salt, sizeof salt - 1);
        sha_update(&s, key, n);
        sha_final(&s, d);
        memcpy(g_room, d, 16);
    }
}
const char *xpl_server(void) { return g_server; }

// ---- the listing
#define LI_MAGIC 0x280
void xpl_listing_encode(const XplListing *l, uint8_t *i) {
    memset(i, 0, XPL_INFO_SIZE);
    i[0x4B] = 2;
    i[0x66] = l->max ? l->max : 4;
    i[0x67] = l->count ? l->count : 1;
    uint8_t *p = i + LI_MAGIC;
    memcpy(p, "XPL1", 4);
    p[4] = l->game, p[5] = l->max, p[6] = l->count, p[7] = l->flags;
    memcpy(p + 8, &l->uid, 8);
    memcpy(p + 0x10, l->name, 63);
    memcpy(p + 0x50, l->nick, 63);
    memcpy(p + 0x90, l->a50, 0x50);
    memcpy(p + 0xe0, l->app, 0x104);  // (to 0x464)
}
bool xpl_listing_decode(const uint8_t *i, XplListing *l) {
    const uint8_t *p = i + LI_MAGIC;
    if (memcmp(p, "XPL1", 4)) return false;
    memset(l, 0, sizeof *l);
    l->game = p[4], l->max = p[5], l->count = p[6], l->flags = p[7];
    memcpy(&l->uid, p + 8, 8);
    memcpy(l->name, p + 0x10, 63);
    memcpy(l->nick, p + 0x50, 63);
    memcpy(l->a50, p + 0x90, 0x50);
    memcpy(l->app, p + 0xe0, 0x104);
    return true;
}

void xpl_app_convert(int from, int to, const uint8_t *src, uint8_t *dst) {
    if (from == to) {
        memcpy(dst, src, 0x104);
        return;
    }
    const int msg_from = from == XPL_GAME_XX ? 0x1c : 0x24, msg_to = to == XPL_GAME_XX ? 0x1c : 0x24;
    memset(dst, 0, 0x104);
    memcpy(dst, src, 0x18);
    for (int i = 0; i + 2 < msg_to && i + 2 <= msg_from; i += 2) {  // (the last character of the field: 0)
        dst[0x18 + i] = src[0x18 + i], dst[0x18 + i + 1] = src[0x18 + i + 1];
        if (!src[0x18 + i] && !src[0x18 + i + 1]) break;
    }
    const int rest_from = 0x18 + msg_from, rest_to = 0x18 + msg_to;
    const int n = 0x100 - (rest_from > rest_to ? rest_from : rest_to);
    memcpy(dst + rest_to, src + rest_from, (size_t)n);
    memcpy(dst + 0x100, src + 0x100, 4);  // (the data's size: 0xac in both)
}

// ---- the local network (LAN direct mode): on the same Wi-Fi the games meet with no hub server. A host listens on TCP
// (LAN_TCP, or the next free of 8: several hosts on one machine) and answers a search's UDP broadcast on LAN_UDP with
// its listing; a search sends the probe to every network's broadcast address and to this machine, takes the answers for
// LAN_WAIT_MS while it asks the server, and lists them with the server's (one hub found both ways: the LAN's, direct);
// a join of a hub found on the LAN connects to the address its answer came from, and both ends speak the link frames
// above as after a splice. Only the probe's link protocol and matchmaking key are answered: the port's other games,
// older versions and the port's own LAN search use other ports and magic, so they never see these packets.
//   probe  (UDP)  "XPLQ", u16 LAN_VERSION, u16 link protocol, room[16], u64 nonce
//   answer (UDP)  "XPLA", u16 LAN_VERSION, u16 link protocol, room[16], u16 TCP port, u16 0, u64 hub id, the listing
#define LAN_UDP 39519
#define LAN_TCP 39520
#define LAN_VERSION 1
#define LAN_PROBE 32
#define LAN_ANSWER (40 + XPL_INFO_SIZE)
#define LAN_WAIT_MS 900
static struct { uint64_t id; struct sockaddr_in a; } lan_found[XPL_MAX_HUBS];  // (the last search's LAN hubs)
static int lan_n;
static pthread_mutex_t lan_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int lan_searching;  // (searches running now: xpl_lan_wanted)
// (tests) XPL_LAN=0: no LAN hub and no LAN search, the hub server's path alone on one machine
static bool lan_off(void) {
    const char *e = getenv("XPL_LAN");
    return e && *e == '0';
}

static void lan_head(uint8_t *p, const char *magic) {
    uint16_t v = LAN_VERSION, lp = XPL_LINK_PROTO;
    memcpy(p, magic, 4);
    memcpy(p + 4, &v, 2);
    memcpy(p + 6, &lp, 2);
    memcpy(p + 8, g_room, 16);
}
static bool lan_head_ok(const uint8_t *p, const char *magic) {
    uint16_t v, lp;
    memcpy(&v, p + 4, 2);
    memcpy(&lp, p + 6, 2);
    return !memcmp(p, magic, 4) && v == LAN_VERSION && lp == XPL_LINK_PROTO && !memcmp(p + 8, g_room, 16);
}
static void nonblocking(xsock s, bool on) {
#ifdef _WIN32
    u_long nb = on;
    ioctlsocket(s, FIONBIO, &nb);
#else
    fcntl(s, F_SETFL, on ? fcntl(s, F_GETFL) | O_NONBLOCK : fcntl(s, F_GETFL) & ~O_NONBLOCK);
#endif
}
// The probe to 255.255.255.255 (the default route's network), to each network's own broadcast address (beside a VPN's
// or a virtual machine's adapter 255.255.255.255 can leave by the wrong one; on a phone it can be mobile data) and to
// this machine (127.0.0.1: a host on the same PC whatever the networks)
static int lan_probe(xsock u, const uint8_t *probe) {
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(LAN_UDP);
    int sent = 0;
    to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sent += sendto(u, (const char *)probe, LAN_PROBE, 0, (struct sockaddr *)&to, sizeof to) == LAN_PROBE;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sent += sendto(u, (const char *)probe, LAN_PROBE, 0, (struct sockaddr *)&to, sizeof to) == LAN_PROBE;
#ifdef _WIN32
    INTERFACE_INFO list[32];
    DWORD bytes = 0;
    if (WSAIoctl(u, SIO_GET_INTERFACE_LIST, NULL, 0, list, sizeof list, &bytes, NULL, NULL) != SOCKET_ERROR)
        for (DWORD i = 0; i < bytes / sizeof list[0]; i++) {
            const INTERFACE_INFO *f = &list[i];
            if (!(f->iiFlags & IFF_UP) || !(f->iiFlags & IFF_BROADCAST) || (f->iiFlags & IFF_LOOPBACK) ||
                f->iiAddress.Address.sa_family != AF_INET)
                continue;
            to.sin_addr.s_addr = f->iiAddress.AddressIn.sin_addr.s_addr | ~f->iiNetmask.AddressIn.sin_addr.s_addr;
            sent += sendto(u, (const char *)probe, LAN_PROBE, 0, (struct sockaddr *)&to, sizeof to) == LAN_PROBE;
        }
#else
    struct ifaddrs *all = NULL;
    if (!getifaddrs(&all)) {
        for (struct ifaddrs *i = all; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_BROADCAST) ||
                !(i->ifa_flags & IFF_UP) || !i->ifa_broadaddr)
                continue;
            to.sin_addr = ((struct sockaddr_in *)(void *)i->ifa_broadaddr)->sin_addr;
            sent += sendto(u, (const char *)probe, LAN_PROBE, 0, (struct sockaddr *)&to, sizeof to) == LAN_PROBE;
        }
        freeifaddrs(all);
    }
#endif
    return sent;
}
static xsock lan_search_open(void) {
    net_init();
    xsock u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u == XBAD) return XBAD;
    int one = 1;
    setsockopt(u, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);
    struct sockaddr_in me;
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
    if (bind(u, (struct sockaddr *)&me, sizeof me)) {  // (any port: the answers come back to it)
        xclose(u);
        return XBAD;
    }
    return u;
}
// The answers to the probe until `until` (ms), as hubs after the k already in out (the server's): a host the server
// listed too is kept once, its LAN entry (direct). Returns the new count.
static int lan_collect(xsock u, const uint8_t *probe, uint64_t until, XplHub *out, int k, int max) {
    static uint8_t a[LAN_ANSWER + 16];
    uint64_t again = now_ms() + 300;
    for (;;) {
        uint64_t now = now_ms();
        if (now >= until) break;
        if (again && now >= again) {  // (a second probe: a sleeping phone's Wi-Fi takes a broadcast late)
            lan_probe(u, probe);
            again = 0;
        }
        uint64_t to_ms = (again && again < until ? again : until) - now;
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(u, &rd);
        struct timeval tv = {(long)(to_ms / 1000), (long)(to_ms % 1000) * 1000};
        if (select((int)u + 1, &rd, NULL, NULL, &tv) <= 0) continue;
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int n = recvfrom(u, (char *)a, sizeof a, 0, (struct sockaddr *)&from, &fl);
        if (n != LAN_ANSWER || !lan_head_ok(a, "XPLA")) continue;
        uint16_t port;
        uint64_t id;
        memcpy(&port, a + 24, 2);
        memcpy(&id, a + 28, 8);
        XplListing l;
        if (!port || !xpl_listing_decode(a + 40, &l)) continue;
        int at = -1;
        for (int i = 0; i < k; i++)
            if (out[i].l.uid == l.uid) at = i;  // (the same host: on the server too, or a second answer)
        pthread_mutex_lock(&lan_mu);
        bool known = false;
        for (int i = 0; i < lan_n; i++)
            if (lan_found[i].id == id) {
                known = true;  // (one host answers each probe it got: a network's address over this machine's loopback)
                if ((ntohl(lan_found[i].a.sin_addr.s_addr) >> 24) == 127 && (ntohl(from.sin_addr.s_addr) >> 24) != 127) {
                    lan_found[i].a = from;
                    lan_found[i].a.sin_port = htons(port);
                }
            }
        if (!known && lan_n < XPL_MAX_HUBS) {
            lan_found[lan_n].id = id;
            lan_found[lan_n].a = from;
            lan_found[lan_n].a.sin_port = htons(port);
            lan_n++;
        }
        pthread_mutex_unlock(&lan_mu);
        if (at < 0 && k < max) at = k++;
        if (at < 0) continue;
        if (out[at].id != id && !known)
            XLOG("[xplay] found on the local network: %s's hub at %s:%u\n", l.name, inet_ntoa(from.sin_addr), port);
        out[at].id = id, out[at].l = l;
    }
    return k;
}

int xpl_list(XplHub *out, int max) {
    static uint8_t buf[4 + XPL_MAX_HUBS * (8 + XPL_INFO_SIZE) + 64];
    // the LAN's probe first: its answers come while the server is asked
    pthread_mutex_lock(&lan_mu);
    lan_n = 0;
    pthread_mutex_unlock(&lan_mu);
    uint8_t probe[LAN_PROBE];
    memset(probe, 0, sizeof probe);
    lan_head(probe, "XPLQ");
    uint64_t nonce = now_ms() * 0x9e3779b97f4a7c15ull;
    memcpy(probe + 24, &nonce, 8);
    lan_searching++;
    xsock u = lan_off() ? XBAD : lan_search_open();
    uint64_t until = now_ms() + LAN_WAIT_MS;
    if (u != XBAD) lan_probe(u, probe);
    int k = 0;
    bool server_ok = false;
    if (!g_server[0]) {
        g_srv_err = 0;  // (no hub server: the local network only)
    } else {
        xsock s = connect_server(2500);
        if (s == XBAD) {
            g_srv_err = -1;
            XLOG("[xplay] can't reach the hub server %s\n", g_server);
        } else {
            uint8_t h[HDR], type = 0;
            header(h);
            set_timeout(s, 3000);
            int n = frame_send(s, S_LIST, h, HDR, NULL, 0) ? frame_recv(s, &type, buf, sizeof buf) : -1;
            xclose(s);
            server_answer(n, type, buf, S_HUBS);
            if (n < 4 || type != S_HUBS) {
                XLOG("[xplay] the hub server gave no list (%d, type %u%s)\n", n, n >= 0 ? type : 0,
                     g_srv_err == XPL_ERR_VERSION ? ": it doesn't take the crossplay link" : "");
            } else {
                server_ok = true;
                uint32_t count;
                memcpy(&count, buf, 4);
                for (uint32_t i = 0; i < count && k < max && 4 + (i + 1) * (8 + XPL_INFO_SIZE) <= (uint32_t)n; i++) {
                    const uint8_t *e = buf + 4 + i * (8 + XPL_INFO_SIZE);
                    memcpy(&out[k].id, e, 8);
                    if (xpl_listing_decode(e + 8, &out[k].l)) k++;
                }
            }
        }
    }
    if (u != XBAD) {
        k = lan_collect(u, probe, until, out, k, max);
        xclose(u);
    }
    lan_searching--;
    return k || server_ok || !g_server[0] ? k : -1;
}

// ---- the session
typedef struct {
    bool used;
    XplPeer p;
    xsock s;               // (host) the link to this player; (player) the host's, at station 0
    pthread_mutex_t wmu;   // writes on s
} Slot;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int st = XPL_OFF, role;  // role 1 host, 2 player
static uint32_t gen;            // changes when a session ends: threads of an older one stop
static int me = -1;
static Slot slots[XPL_MAX_PEERS];
static XplPeer self;
static XplListing listing;
static xsock ctl = XBAD;        // (host) the hub's connection to the server; (player) the link
static uint64_t join_hub;
static int lan_port;            // (host) the LAN listener's TCP port, 0 none
static uint64_t lan_id;         // (host) the hub's id in the LAN's answers
static struct sockaddr_in join_addr;  // (player) a hub found on the LAN: the host's address
static bool join_lan;
static struct { int kind, station; } evq[EVQ];
static int ev_r, ev_w;
typedef struct { uint8_t from; uint16_t len; uint8_t data[XPL_MAX_DATA]; } Rx;
static Rx rxq[RXQ];
static int rx_r, rx_w;

static void push_event(int kind, int station) {  // (mu held)
    if (ev_w - ev_r >= EVQ) ev_r++;
    evq[ev_w % EVQ].kind = kind, evq[ev_w % EVQ].station = station;
    ev_w++;
}
static void push_rx(int from, const uint8_t *d, uint32_t n) {  // (mu held)
    if (n > XPL_MAX_DATA) return;
    if (rx_w - rx_r >= RXQ) rx_r++;  // (full: the oldest dropped)
    Rx *r = &rxq[rx_w % RXQ];
    r->from = (uint8_t)from, r->len = (uint16_t)n;
    memcpy(r->data, d, n);
    rx_w++;
}
static void put_peer(uint8_t *b, const XplPeer *p) {
    memset(b, 0, PEER_REC);
    b[0] = p->station, b[1] = p->game;
    memcpy(b + 4, &p->uid, 8);
    memcpy(b + 12, p->name, 63);
    memcpy(b + 76, p->nick, 63);
}
static void get_peer(const uint8_t *b, XplPeer *p) {
    memset(p, 0, sizeof *p);
    p->station = b[0], p->game = b[1];
    memcpy(&p->uid, b + 4, 8);
    memcpy(p->name, b + 12, 63);
    memcpy(p->nick, b + 76, 63);
}
static bool slot_send(Slot *sl, uint8_t type, const void *a, uint32_t alen, const void *b, uint32_t blen) {
    pthread_mutex_lock(&sl->wmu);
    bool ok = sl->s != XBAD && frame_send(sl->s, type, a, alen, b, blen);
    pthread_mutex_unlock(&sl->wmu);
    return ok;
}
static void slot_close(Slot *sl) {  // (mu held)
    pthread_mutex_lock(&sl->wmu);
    if (sl->s != XBAD) {
        shutdown(sl->s, 2);
        xclose(sl->s);
        sl->s = XBAD;
    }
    pthread_mutex_unlock(&sl->wmu);
}
static void reset_locked(void) {
    for (int i = 0; i < XPL_MAX_PEERS; i++) {
        slot_close(&slots[i]);
        slots[i].used = false;
    }
    if (ctl != XBAD) {
        shutdown(ctl, 2);
        xclose(ctl);
        ctl = XBAD;
    }
    me = -1;
    role = 0;
    lan_port = 0;  // (the LAN thread closes its sockets when it sees the generation change)
    join_lan = false;
    gen++;
}
static void init_slots(void) {
    static bool done;
    if (done) return;
    for (int i = 0; i < XPL_MAX_PEERS; i++) {
        pthread_mutex_init(&slots[i].wmu, NULL);
        slots[i].s = XBAD;
    }
    done = true;
}
static int count_locked(void) {
    int n = 0;
    for (int i = 0; i < XPL_MAX_PEERS; i++) n += slots[i].used;
    return n;
}
static void relist_locked(void) {  // (host) the players' count in the listing
    if (ctl == XBAD) return;
    listing.count = (uint8_t)count_locked();
    uint8_t info[XPL_INFO_SIZE];
    xpl_listing_encode(&listing, info);
    frame_send(ctl, S_UPDATE, info, XPL_INFO_SIZE, NULL, 0);  // (the host thread only reads ctl)
}

// (host) a player's link: HELLO, then DATA / BYE until it closes
typedef struct { xsock s; uint32_t gen; } Attach;
static void *guest_thread(void *arg) {
    Attach a = *(Attach *)arg;
    free(arg);
    static __thread uint8_t buf[MAX_FRAME];
    uint8_t type;
    set_timeout(a.s, 15000);
    int n = frame_recv(a.s, &type, buf, MAX_FRAME);
    if (n < 4 + PEER_REC - 1 || type != L_HELLO) {
        XLOG("[xplay] a player's link gave no hello (%d)\n", n);
        xclose(a.s);
        return NULL;
    }
    XplPeer p;
    get_peer(buf + 4, &p);
    p.game = buf[0];
    pthread_mutex_lock(&mu);
    int sta = -1;
    if (a.gen == gen && role == 1)
        for (int i = 1; i < listing.max && i < XPL_MAX_PEERS; i++)
            if (!slots[i].used) { sta = i; break; }
    if (sta < 0) {
        pthread_mutex_unlock(&mu);
        frame_send(a.s, L_FULL, NULL, 0, NULL, 0);
        xclose(a.s);
        return NULL;
    }
    p.station = (uint8_t)sta;
    Slot *sl = &slots[sta];
    sl->used = true, sl->p = p, sl->s = a.s;
    // WELCOME: everyone (the player too); JOIN to the others
    uint8_t w[2 + XPL_MAX_PEERS * PEER_REC];
    int k = 0;
    for (int i = 0; i < XPL_MAX_PEERS; i++)
        if (slots[i].used) put_peer(w + 2 + k++ * PEER_REC, &slots[i].p);
    w[0] = (uint8_t)sta, w[1] = (uint8_t)k;
    uint8_t rec[PEER_REC];
    put_peer(rec, &p);
    for (int i = 1; i < XPL_MAX_PEERS; i++)
        if (slots[i].used && i != sta) slot_send(&slots[i], L_JOIN, rec, PEER_REC, NULL, 0);
    push_event(XPL_EV_JOIN, sta);
    relist_locked();
    pthread_mutex_unlock(&mu);
    slot_send(sl, L_WELCOME, w, 2 + k * PEER_REC, NULL, 0);
    XLOG("[xplay] %s (%s, %s) joined as station %d\n", p.name, p.game == XPL_GAME_XX ? "XX" : "GU", p.nick, sta);
    set_timeout(a.s, 0);
    for (;;) {
        n = frame_recv(a.s, &type, buf, MAX_FRAME);
        if (n < 0 || type == L_BYE) break;
        if (type != L_DATA || n < 4) continue;
        int to = buf[1];
        pthread_mutex_lock(&mu);
        bool live = a.gen == gen;
        if (live && to == 0) push_rx(sta, buf + 4, (uint32_t)n - 4);
        Slot *dst = live && to > 0 && to < XPL_MAX_PEERS && slots[to].used ? &slots[to] : NULL;
        pthread_mutex_unlock(&mu);
        if (dst) {
            buf[0] = (uint8_t)sta;
            slot_send(dst, L_DATA, buf, (uint32_t)n, NULL, 0);
        }
    }
    pthread_mutex_lock(&mu);
    if (a.gen == gen && sl->used && sl->p.station == sta) {
        slot_close(sl);
        sl->used = false;
        uint8_t b = (uint8_t)sta;
        for (int i = 1; i < XPL_MAX_PEERS; i++)
            if (slots[i].used) slot_send(&slots[i], L_LEAVE, &b, 1, NULL, 0);
        push_event(XPL_EV_LEAVE, sta);
        relist_locked();
        XLOG("[xplay] station %d left\n", sta);
    }
    pthread_mutex_unlock(&mu);
    return NULL;
}

static void *host_thread(void *arg) {
    uint32_t g = (uint32_t)(uintptr_t)arg;
    static __thread uint8_t buf[MAX_FRAME];
    uint8_t req[HDR + XPL_INFO_SIZE], type;
    xsock s = connect_server(3000);
    pthread_mutex_lock(&mu);
    if (g != gen) {
        pthread_mutex_unlock(&mu);
        if (s != XBAD) xclose(s);
        return NULL;
    }
    if (s == XBAD) {
        if (!lan_port) st = XPL_FAILED;  // (open on the LAN all the same)
        g_srv_err = -1;
        pthread_mutex_unlock(&mu);
        XLOG("[xplay] can't reach the hub server %s to host%s\n", g_server, lan_port ? ": the hub is on the local network only" : "");
        return NULL;
    }
    header(req);
    xpl_listing_encode(&listing, req + HDR);
    pthread_mutex_unlock(&mu);
    set_timeout(s, 5000);
    type = 0;
    int n = frame_send(s, S_HOST, req, sizeof req, NULL, 0) ? frame_recv(s, &type, buf, MAX_FRAME) : -1;
    pthread_mutex_lock(&mu);
    server_answer(n, type, buf, S_HOSTED);
    if (n < 8 || type != S_HOSTED || g != gen) {
        bool lan = lan_port != 0;
        if (g == gen && !lan) st = XPL_FAILED;
        pthread_mutex_unlock(&mu);
        xclose(s);
        XLOG("[xplay] the hub server did not list the hub (%d%s)%s\n", n,
             g_srv_err == XPL_ERR_VERSION ? ": it doesn't take the crossplay link" : "",
             lan ? ": the hub is on the local network only" : "");
        return NULL;
    }
    uint64_t id;
    memcpy(&id, buf, 8);
    ctl = s;
    st = XPL_UP;
    pthread_mutex_unlock(&mu);
    XLOG("[xplay] hub listed on %s as %llx (link 0x%x)\n", g_server, (unsigned long long)id, XPL_LINK_PROTO);
    set_timeout(s, 0);
    uint64_t pinged = now_ms();
    for (;;) {
        pthread_mutex_lock(&mu);
        bool live = g == gen;
        if (live && now_ms() - pinged > 10000) {
            pinged = now_ms();
            if (ctl != XBAD) frame_send(ctl, S_PING, NULL, 0, NULL, 0);
        }
        pthread_mutex_unlock(&mu);
        if (!live) break;
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s, &rd);
        struct timeval tv = {1, 0};
        int k = select((int)s + 1, &rd, NULL, NULL, &tv);
        if (k == 0) continue;
        n = k > 0 ? frame_recv(s, &type, buf, MAX_FRAME) : -1;
        if (n < 0) {
            pthread_mutex_lock(&mu);
            live = g == gen;
            pthread_mutex_unlock(&mu);
            if (live) XLOG("[xplay] the hub server's connection closed: the hub is not listed any more\n");
            break;
        }
        if (type != S_INCOMING || n < 8) continue;
        uint8_t att[HDR + 8];
        header(att);
        memcpy(att + HDR, buf, 8);
        xsock a = connect_server(3000);
        if (a == XBAD) continue;
        set_timeout(a, 5000);
        uint8_t t2;
        uint8_t ans[64];
        int m = frame_send(a, S_ATTACH, att, sizeof att, NULL, 0) ? frame_recv(a, &t2, ans, sizeof ans) : -1;
        if (m < 12 || t2 != S_SPLICED) {
            xclose(a);
            continue;
        }
        Attach *at = malloc(sizeof *at);
        at->s = a, at->gen = g;
        pthread_t th;
        if (pthread_create(&th, NULL, guest_thread, at)) {
            xclose(a);
            free(at);
            continue;
        }
        pthread_detach(th);
    }
    return NULL;
}

// (host) The hub on the LAN: its players' TCP connections (each one a link, as a splice gives the host) and the
// answers to the searches' probes, until the session ends (the generation changes)
typedef struct { xsock t, u; uint32_t gen; } LanHost;
static void *lan_thread(void *arg) {
    LanHost h = *(LanHost *)arg;
    free(arg);
    static __thread uint8_t a[LAN_ANSWER + 16];
    for (;;) {
        pthread_mutex_lock(&mu);
        bool live = h.gen == gen;
        pthread_mutex_unlock(&mu);
        if (!live) break;
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(h.t, &rd);
        if (h.u != XBAD) FD_SET(h.u, &rd);
        struct timeval tv = {0, 500000};
        int mx = (int)(h.u != XBAD && h.u > h.t ? h.u : h.t);
        if (select(mx + 1, &rd, NULL, NULL, &tv) <= 0) continue;
        if (FD_ISSET(h.t, &rd)) {
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            xsock c = accept(h.t, (struct sockaddr *)&from, &fl);
            if (c != XBAD) {
                nonblocking(c, false);
                int one = 1;
                setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
                XLOG("[xplay] a player comes from the local network (%s)\n", inet_ntoa(from.sin_addr));
                Attach *at = malloc(sizeof *at);
                pthread_t th;
                if (!at) {
                    xclose(c);
                } else {
                    at->s = c, at->gen = h.gen;
                    if (pthread_create(&th, NULL, guest_thread, at)) {
                        xclose(c);
                        free(at);
                    } else {
                        pthread_detach(th);
                    }
                }
            }
        }
        if (h.u != XBAD && FD_ISSET(h.u, &rd)) {
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            int n = recvfrom(h.u, (char *)a, sizeof a, 0, (struct sockaddr *)&from, &fl);
            if (n != LAN_PROBE || !lan_head_ok(a, "XPLQ")) continue;
            pthread_mutex_lock(&mu);
            bool ok = h.gen == gen && lan_port;
            uint16_t port = (uint16_t)lan_port, zero = 0;
            listing.count = (uint8_t)count_locked();
            lan_head(a, "XPLA");
            memcpy(a + 24, &port, 2);
            memcpy(a + 26, &zero, 2);
            memcpy(a + 28, &lan_id, 8);
            memset(a + 36, 0, 4);
            xpl_listing_encode(&listing, a + 40);
            pthread_mutex_unlock(&mu);
            if (ok) sendto(h.u, (const char *)a, LAN_ANSWER, 0, (struct sockaddr *)&from, fl);
        }
    }
    xclose(h.t);
    if (h.u != XBAD) xclose(h.u);
    return NULL;
}
// (host) The LAN's listener (the first free TCP port of LAN_TCP..+7) and the probes' socket (LAN_UDP, shared by the
// hosts of one machine); the thread that serves them. False: no TCP port (no LAN hub); a probes' socket that can't be
// had only means no search finds it (logged). (mu held)
static bool lan_open_locked(void) {
    net_init();
    xsock t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (t == XBAD) return false;
    struct sockaddr_in me;
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
    int port = 0;
    for (int p = LAN_TCP; p < LAN_TCP + 8 && !port; p++) {
        me.sin_port = htons((uint16_t)p);
        if (!bind(t, (struct sockaddr *)&me, sizeof me) && !listen(t, 8)) port = p;
    }
    if (!port) {
        xclose(t);
        XLOG("[xplay] no TCP port of %d-%d free for a hub on the local network\n", LAN_TCP, LAN_TCP + 7);
        return false;
    }
    xsock u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u != XBAD) {
        int one = 1;
        setsockopt(u, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
#ifdef SO_REUSEPORT
        setsockopt(u, SOL_SOCKET, SO_REUSEPORT, (const char *)&one, sizeof one);
#endif
        setsockopt(u, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);
        me.sin_port = htons(LAN_UDP);
        if (bind(u, (struct sockaddr *)&me, sizeof me)) {
            xclose(u);
            u = XBAD;
            XLOG("[xplay] UDP port %d is taken: searches on the local network won't find this hub\n", LAN_UDP);
        }
    }
    LanHost *h = malloc(sizeof *h);
    pthread_t th;
    if (!h) {
        xclose(t);
        if (u != XBAD) xclose(u);
        return false;
    }
    h->t = t, h->u = u, h->gen = gen;
    if (pthread_create(&th, NULL, lan_thread, h)) {
        xclose(t);
        if (u != XBAD) xclose(u);
        free(h);
        return false;
    }
    pthread_detach(th);
    lan_port = port;
    lan_id = (now_ms() * 0x9e3779b97f4a7c15ull ^ (uint64_t)(uintptr_t)h * 0xbf58476d1ce4e5b9ull ^ self.uid) | 1;
    XLOG("[xplay] hub open on the local network: TCP port %d, searches on UDP %d\n", port, LAN_UDP);
    return true;
}
static xsock connect_addr(const struct sockaddr_in *a, int timeout_ms) {
    net_init();
    xsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == XBAD) return XBAD;
    nonblocking(s, true);
    connect(s, (const struct sockaddr *)a, sizeof *a);
    fd_set w;
    FD_ZERO(&w);
    FD_SET(s, &w);
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    int err = 1;
    socklen_t el = sizeof err;
    if (select((int)s + 1, NULL, &w, NULL, &tv) <= 0 || getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &el) || err) {
        xclose(s);
        return XBAD;
    }
    nonblocking(s, false);
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    return s;
}

static void *join_thread(void *arg) {
    uint32_t g = (uint32_t)(uintptr_t)arg;
    static __thread uint8_t buf[MAX_FRAME];
    uint8_t req[HDR + 8], type;
    pthread_mutex_lock(&mu);
    bool lan = join_lan;
    struct sockaddr_in where = join_addr;
    pthread_mutex_unlock(&mu);
    xsock s = lan ? connect_addr(&where, 3000) : connect_server(3000);
    if (s == XBAD) {
        pthread_mutex_lock(&mu);
        if (g == gen) st = XPL_FAILED;
        pthread_mutex_unlock(&mu);
        if (lan) XLOG("[xplay] can't reach the hub's host at %s:%u on the local network\n", inet_ntoa(where.sin_addr), ntohs(where.sin_port));
        else XLOG("[xplay] can't reach the hub server %s to join\n", g_server);
        return NULL;
    }
    pthread_mutex_lock(&mu);
    XplPeer mine = self;
    pthread_mutex_unlock(&mu);
    int n;
    if (!lan) {  // (through the server: the splice first; on the LAN the connection is the link at once)
        header(req);
        pthread_mutex_lock(&mu);
        memcpy(req + HDR, &join_hub, 8);
        pthread_mutex_unlock(&mu);
        set_timeout(s, 12000);
        type = 0;
        n = frame_send(s, S_JOIN, req, sizeof req, NULL, 0) ? frame_recv(s, &type, buf, MAX_FRAME) : -1;
        server_answer(n, type, buf, S_SPLICED);
        if (n < 12 || type != S_SPLICED) {
            xclose(s);
            pthread_mutex_lock(&mu);
            if (g == gen) st = XPL_FAILED;
            pthread_mutex_unlock(&mu);
            XLOG("[xplay] joining through the hub server failed (%d, type %u)\n", n, n >= 0 ? type : 0);
            return NULL;
        }
    } else {
        set_timeout(s, 12000);
    }
    uint8_t hello[4 + PEER_REC];
    hello[0] = mine.game, hello[1] = LINK_VERSION, hello[2] = hello[3] = 0;
    put_peer(hello + 4, &mine);
    type = 0;
    n = frame_send(s, L_HELLO, hello, sizeof hello, NULL, 0) ? frame_recv(s, &type, buf, MAX_FRAME) : -1;
    pthread_mutex_lock(&mu);
    if (g != gen || n < 2 || type != L_WELCOME) {
        if (g == gen) st = XPL_FAILED;
        pthread_mutex_unlock(&mu);
        xclose(s);
        XLOG("[xplay] the host did not welcome us (%d, type %u)\n", n, n >= 0 ? type : 0);
        return NULL;
    }
    me = buf[0];
    int k = buf[1];
    push_event(XPL_EV_JOIN, me);  // (as the library does: myself first, then the others)
    for (int i = 0; i < k && 2 + (i + 1) * PEER_REC <= n; i++) {
        XplPeer p;
        get_peer(buf + 2 + i * PEER_REC, &p);
        if (p.station >= XPL_MAX_PEERS) continue;
        slots[p.station].used = true;
        slots[p.station].p = p;
        if (p.station != me) push_event(XPL_EV_JOIN, p.station);
    }
    slots[0].s = s;  // (the host's link: all data goes through it)
    ctl = XBAD;
    st = XPL_UP;
    pthread_mutex_unlock(&mu);
    XLOG("[xplay] joined hub %llx as station %d (%d in it)%s\n", (unsigned long long)join_hub, me, k,
         lan ? ", on the local network" : "");
    set_timeout(s, 0);
    for (;;) {
        n = frame_recv(s, &type, buf, MAX_FRAME);
        if (n < 0 || type == L_BYE) break;
        pthread_mutex_lock(&mu);
        if (g != gen) {
            pthread_mutex_unlock(&mu);
            return NULL;
        }
        if (type == L_DATA && n >= 4) push_rx(buf[0], buf + 4, (uint32_t)n - 4);
        else if (type == L_JOIN && n >= PEER_REC) {
            XplPeer p;
            get_peer(buf, &p);
            if (p.station < XPL_MAX_PEERS) {
                slots[p.station].used = true, slots[p.station].p = p;
                push_event(XPL_EV_JOIN, p.station);
            }
        } else if (type == L_LEAVE && n >= 1 && buf[0] < XPL_MAX_PEERS && slots[buf[0]].used) {
            slots[buf[0]].used = false;
            push_event(XPL_EV_LEAVE, buf[0]);
        }
        pthread_mutex_unlock(&mu);
    }
    pthread_mutex_lock(&mu);
    if (g == gen) {  // the host is gone: everyone leaves, then the session ends
        XLOG("[xplay] the host's link closed\n");
        for (int i = 0; i < XPL_MAX_PEERS; i++)
            if (slots[i].used && i != me) {
                slots[i].used = false;
                push_event(XPL_EV_LEAVE, i);
            }
        push_event(XPL_EV_ENDED, -1);
        st = XPL_FAILED;
    }
    pthread_mutex_unlock(&mu);
    return NULL;
}

bool xpl_host(const XplListing *l, const XplPeer *mine) {
    init_slots();
    pthread_mutex_lock(&mu);
    reset_locked();
    listing = *l;
    if (!listing.max || listing.max > XPL_MAX_PEERS) listing.max = 4;
    listing.count = 1;
    self = *mine;
    self.station = 0;
    me = 0, role = 1;
    slots[0].used = true, slots[0].p = self;
    ev_r = ev_w = rx_r = rx_w = 0;
    push_event(XPL_EV_JOIN, 0);
    st = XPL_CONNECTING;
    if (!lan_off() && lan_open_locked()) st = XPL_UP;  // (the hub is up on the LAN at once; the server's listing follows)
    bool ok = true;
    if (g_server[0]) {
        pthread_t th;
        ok = !pthread_create(&th, NULL, host_thread, (void *)(uintptr_t)gen);
        if (ok) pthread_detach(th);
        else if (st != XPL_UP) st = XPL_FAILED;
    } else if (st != XPL_UP) {
        st = XPL_FAILED;
        ok = false;
    }
    pthread_mutex_unlock(&mu);
    return ok;
}
bool xpl_join(uint64_t hub, const XplPeer *mine) {
    init_slots();
    pthread_mutex_lock(&mu);
    reset_locked();
    self = *mine;
    join_hub = hub;
    pthread_mutex_lock(&lan_mu);
    for (int i = 0; i < lan_n; i++)
        if (lan_found[i].id == hub) join_lan = true, join_addr = lan_found[i].a;  // (found on the LAN: straight to it)
    pthread_mutex_unlock(&lan_mu);
    role = 2;
    ev_r = ev_w = rx_r = rx_w = 0;
    st = XPL_CONNECTING;
    pthread_t th;
    bool ok = !pthread_create(&th, NULL, join_thread, (void *)(uintptr_t)gen);
    if (ok) pthread_detach(th);
    else st = XPL_FAILED;
    pthread_mutex_unlock(&mu);
    return ok;
}
void xpl_update(const XplListing *l) {
    pthread_mutex_lock(&mu);
    if (role == 1) {
        uint8_t keep = listing.count;
        listing = *l;
        listing.count = keep;
        relist_locked();
    }
    pthread_mutex_unlock(&mu);
}
void xpl_leave(void) {
    init_slots();
    pthread_mutex_lock(&mu);
    if (role) {
        for (int i = 0; i < XPL_MAX_PEERS; i++)
            if (slots[i].used && slots[i].s != XBAD) slot_send(&slots[i], L_BYE, NULL, 0, NULL, 0);
        XLOG("[xplay] left the hub\n");
    }
    reset_locked();
    ev_r = ev_w = rx_r = rx_w = 0;
    st = XPL_OFF;
    pthread_mutex_unlock(&mu);
}
int xpl_state(void) { return st; }
bool xpl_lan_wanted(void) { return lan_port != 0 || lan_searching > 0; }
int xpl_station(void) { return me; }
int xpl_peers(XplPeer *out, int max) {
    pthread_mutex_lock(&mu);
    int k = 0;
    for (int i = 0; i < XPL_MAX_PEERS && k < max; i++)
        if (slots[i].used) out[k++] = slots[i].p;
    pthread_mutex_unlock(&mu);
    return k;
}
bool xpl_peer(int station, XplPeer *out) {
    if (station < 0 || station >= XPL_MAX_PEERS) return false;
    pthread_mutex_lock(&mu);
    bool ok = slots[station].used;
    if (ok) *out = slots[station].p;
    pthread_mutex_unlock(&mu);
    return ok;
}
bool xpl_event(int *kind, int *station) {
    pthread_mutex_lock(&mu);
    bool ok = ev_r < ev_w;
    if (ok) *kind = evq[ev_r % EVQ].kind, *station = evq[ev_r % EVQ].station, ev_r++;
    pthread_mutex_unlock(&mu);
    return ok;
}
bool xpl_send(int to, const void *data, uint32_t len) {
    if (len > XPL_MAX_DATA || to < 0 || to >= XPL_MAX_PEERS) return false;
    uint8_t h[4] = {0, (uint8_t)to, 0, 0};
    pthread_mutex_lock(&mu);
    h[0] = (uint8_t)me;
    Slot *sl = NULL;
    if (role == 1 && to != 0 && slots[to].used) sl = &slots[to];
    else if (role == 2 && slots[0].s != XBAD) sl = &slots[0];
    pthread_mutex_unlock(&mu);
    return sl && slot_send(sl, L_DATA, h, 4, data, len);
}
int xpl_recv(int *from, void *buf, uint32_t cap) {
    pthread_mutex_lock(&mu);
    int n = -1;
    if (rx_r < rx_w) {
        Rx *r = &rxq[rx_r % RXQ];
        n = r->len <= cap ? r->len : (int)cap;
        memcpy(buf, r->data, (size_t)n);
        *from = r->from;
        rx_r++;
    }
    pthread_mutex_unlock(&mu);
    return n;
}
