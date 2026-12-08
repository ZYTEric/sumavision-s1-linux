/*
 * s1dhcpd —— 极简 DHCP 服务器，专为 S1 盒子的 8188eu AP 做的替代品。
 *
 * 为什么不用 busybox udhcpd：
 *   现场实测 udhcpd 会连发 OFFER 但租约表始终为空、客户端只能拿到 APIPA。
 *   根因是它把 OFFER 单播到"还没拿到 IP 的客户端"——内核要先 ARP 解析
 *   一个当前不存在的邻居，ARP 请求在客户端 DHCP 状态下没人应答，
 *   于是报文卡在邻居子系统里发不出去。
 *   本程序一律把 OFFER/ACK 发到 255.255.255.255 受限广播地址，
 *   走二层广播，不需要 ARP，客户端一定会收到。
 *
 * 另外这里刻意不用 gettimeofday / select / poll —— 本机 uClibc 的这些
 * 时间函数全部失效（见 archive/trial-and-error.md），阻塞 recvfrom 是安全的。
 *
 * 用法： s1dhcpd [-i wlan0] [-a 192.168.4.1] [-n 20] [-l 7200]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>

#define DHCPDISCOVER 1
#define DHCPOFFER    2
#define DHCPREQUEST  3
#define DHCPDECLINE  4
#define DHCPACK      5
#define DHCPNAK      7
#define DHCPRELEASE  8

#define BOOTP_FIXED 236
#define POOL_MAX_SLOTS 32

struct dhcp_pkt {
    unsigned char op, htype, hlen, hops;
    unsigned int xid;
    unsigned short secs, flags;
    unsigned char ciaddr[4], yiaddr[4], siaddr[4], giaddr[4];
    unsigned char chaddr[16];
    unsigned char sname[64], file[128];
    unsigned char cookie[4];
    unsigned char opt[312];
} __attribute__((packed));

struct lease {
    unsigned char mac[6];
    unsigned int ip;
    int used;
};

static struct lease pool[POOL_MAX_SLOTS];
static unsigned int base_ip;       /* 192.168.4.50 */
static unsigned int srv_ip;        /* 192.168.4.1  */
static unsigned int mask_ip;       /* 255.255.255.0 */
static unsigned int dns1, dns2;
static int pool_count = 20;
static unsigned int lease_secs = 7200;
static const char *ifname = "wlan0";
static int listen_port = 67, client_port = 68;
static unsigned int reply_ip = 0xFFFFFFFFu;   /* 默认受限广播，正是本程序存在的理由 */

static unsigned short opt_put(unsigned char *o, int *n, int code, int len, const void *data)
{
    o[(*n)++] = (unsigned char)code;
    o[(*n)++] = (unsigned char)len;
    memcpy(o + *n, data, len);
    *n += len;
    return 0;
}

static unsigned int ip4(unsigned int a, unsigned int b, unsigned int c, unsigned int d)
{
    return (a << 24) | (b << 16) | (c << 8) | d;
}

/* DHCP 选项里的数值一律大端落字节，不能直接把主机序 int 塞进去 */
static void be4(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);  p[3] = (unsigned char)v;
}

static int slot_for(const unsigned char *mac, int alloc)
{
    int i, free_i = -1;
    for (i = 0; i < pool_count; i++) {
        if (pool[i].used && !memcmp(pool[i].mac, mac, 6)) return i;
        if (!pool[i].used && free_i < 0) free_i = i;
    }
    if (!alloc || free_i < 0) return -1;
    memcpy(pool[free_i].mac, mac, 6);
    pool[free_i].ip = base_ip + (unsigned int)free_i;
    pool[free_i].used = 1;
    return free_i;
}

/* 客户端在一堆未绑定 socket 上同时监听，reply 一律走 255.255.255.255 */
static void send_reply(int sd, struct dhcp_pkt *p, unsigned int yiaddr, int msgtype, int nack)
{
    struct dhcp_pkt r;
    unsigned char o[312];
    int n = 0;
    unsigned char mt = (unsigned char)msgtype;
    unsigned char b4[4];
    struct sockaddr_in to;

    memset(&r, 0, sizeof(r));
    r.op = 2;
    r.htype = 1;
    r.hlen = 6;
    r.xid = p->xid;
    r.flags = p->flags;
    be4(r.yiaddr, yiaddr);
    be4(r.siaddr, srv_ip);
    memcpy(r.chaddr, p->chaddr, 16);
    r.cookie[0] = 0x63; r.cookie[1] = 0x82; r.cookie[2] = 0x53; r.cookie[3] = 0x63;

    opt_put(o, &n, 53, 1, &mt);
    be4(b4, srv_ip);
    opt_put(o, &n, 54, 4, b4);
    if (!nack) {
        be4(b4, lease_secs);
        opt_put(o, &n, 51, 4, b4);
        be4(b4, mask_ip);
        opt_put(o, &n, 1, 4, b4);
        be4(b4, srv_ip);
        opt_put(o, &n, 3, 4, b4);
        if (dns1) {
            unsigned char d[8];
            be4(d, dns1);
            if (dns2) {
                be4(d + 4, dns2);
                opt_put(o, &n, 6, 8, d);
            } else opt_put(o, &n, 6, 4, d);
        }
    }
    o[n++] = 255;                        /* end */
    memcpy(r.opt, o, (size_t)n);

    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons((unsigned short)client_port);
    to.sin_addr.s_addr = htonl(reply_ip);
    sendto(sd, &r, (size_t)(BOOTP_FIXED + 4 + n), 0, (struct sockaddr *)&to, sizeof(to));
}

static int bind_device(int sd)
{
    if (setsockopt(sd, SOL_SOCKET, SO_BINDTODEVICE, ifname, (int)strlen(ifname)) < 0)
        return -1;
    return 0;
}

int main(int argc, char **argv)
{
    int sd, i;
    int dbg = getenv("S1DHCPD_DEBUG") != NULL;
    unsigned int a, b, c, d;
    struct sockaddr_in me;
    struct dhcp_pkt p;
    unsigned char mtype = 0;

    base_ip = ip4(192, 168, 4, 50);
    srv_ip  = ip4(192, 168, 4, 1);
    mask_ip = ip4(255, 255, 255, 0);
    dns1 = ip4(10, 11, 8, 5);
    dns2 = ip4(10, 11, 8, 2);
    memset(pool, 0, sizeof(pool));

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-i") && i + 1 < argc) ifname = argv[++i];
        else if (!strcmp(argv[i], "-a") && i + 1 < argc) {
            if (sscanf(argv[++i], "%u.%u.%u.%u", &a, &b, &c, &d) == 4) srv_ip = ip4(a, b, c, d);
        } else if (!strcmp(argv[i], "-n") && i + 1 < argc) {
            pool_count = atoi(argv[++i]);
            if (pool_count < 1) pool_count = 1;
            if (pool_count > POOL_MAX_SLOTS) pool_count = POOL_MAX_SLOTS;
        } else if (!strcmp(argv[i], "-l") && i + 1 < argc) lease_secs = (unsigned int)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) listen_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-P") && i + 1 < argc) client_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-B") && i + 1 < argc) {
            if (sscanf(argv[++i], "%u.%u.%u.%u", &a, &b, &c, &d) == 4) reply_ip = ip4(a, b, c, d);
        }
        else { fprintf(stderr, "bad arg %s\n", argv[i]); return 2; }
    }
    base_ip = (srv_ip & 0xFFFFFF00u) | 50u;   /* 网关 .1，池从 .50 起 */

    sd = socket(AF_INET, SOCK_DGRAM, 0);
    if (sd < 0) { perror("socket"); return 1; }
    {
        int on = 1;
        setsockopt(sd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
        setsockopt(sd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    }
    bind_device(sd);
    memset(&me, 0, sizeof(me));
    me.sin_family = AF_INET;
    me.sin_port = htons((unsigned short)listen_port);
    me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sd, (struct sockaddr *)&me, sizeof(me)) < 0) {
        perror("bind :67");
        return 1;
    }
    fprintf(stderr, "s1dhcpd: if=%s srv=%08x pool=%d from=%08x\n",
            ifname, srv_ip, pool_count, base_ip);

    for (;;) {
        struct sockaddr_in from;
        socklen_t flen = (socklen_t)sizeof(from);
        int n = (int)recvfrom(sd, &p, sizeof(p), 0, (struct sockaddr *)&from, &flen);
        int slot;
        if (dbg) fprintf(stderr, "rx n=%d op=%d\n", n, n > 0 ? p.op : -1);
        if (n < BOOTP_FIXED + 4) continue;
        if (p.op != 1) continue;
        if (p.cookie[0] != 0x63 || p.cookie[1] != 0x82 ||
            p.cookie[2] != 0x53 || p.cookie[3] != 0x63) continue;

        mtype = 0;
        {
            unsigned char *o = p.opt;
            int left = n - (BOOTP_FIXED + 4);
            while (left > 0) {
                int code = o[0];
                if (code == 255) break;
                if (code == 0) { o++; left--; continue; }
                if (left < 2) break;
                if (code == 53 && o[2]) mtype = o[2];
                if (o[1] == 0) { o += 2; left -= 2; continue; }
                o += 2 + o[1];
                left -= 2 + o[1];
            }
        }
        if (mtype != DHCPDISCOVER && mtype != DHCPREQUEST) continue;

        slot = slot_for(p.chaddr, 1);
        if (slot < 0) {
            /* 池满：给个 NAK，避免客户端一直等 */
            send_reply(sd, &p, 0, DHCPNAK, 1);
            continue;
        }
        if (mtype == DHCPDISCOVER)
            send_reply(sd, &p, pool[slot].ip, DHCPOFFER, 0);
        else
            send_reply(sd, &p, pool[slot].ip, DHCPACK, 0);
    }
    return 0;
}
