/*
 * s1agent - 盒子侧哑管道 agent
 *
 * 握手（新协议，优先）：
 *   盒子 -> 云端:  HELLO <magic> <token>\n
 *   云端 -> 盒子:  OK\n  （进待命池） | NO\n（关闭，退避 5 秒重连）
 * 握手（旧协议，过渡兜底）：
 *   盒子 -> 云端:  S1A1 <token>\n     无应答，直接待命
 *
 * 待命期指令：
 *   P\n               -> PONG\n
 *   T <host> <port>\n -> OK\n    随后双向裸字节（不再封装）
 *                     -> ERR 1\n 域名解析失败
 *                        ERR 2\n 连接失败
 *                        ERR 3\n 连接超时
 *
 * 不做任何加密/哈希/签名；token 只用于让云端认出本条连接。
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>

#ifndef TOKEN
#define TOKEN "changeme"
#endif
#ifndef MAGIC
#define MAGIC "00000000"
#endif
#ifndef CLOUD_HOST
#define CLOUD_HOST "relay.example.com"
#endif
#ifndef CLOUD_PORT
#define CLOUD_PORT 443
#endif
#ifndef WORKERS
#define WORKERS 16
#endif

#define LOGBUF   "/tmp/agent.log"
#define CONFFILE "/etc/s1agent.conf"
#define UPDIR    "/tmp/agent.d"

static char g_token[64] = TOKEN;
static char g_magic[32] = MAGIC;
static int  g_workers  = WORKERS;
static int  g_legacy   = 0;     /* 1 = 已确认云端只认旧 S1A1 */

static void alog(const char *fmt, ...)
{
    FILE *f = fopen(LOGBUF, "a");
    va_list ap;
    if (!f) return;
    fprintf(f, "[%d] t=%u ", (int)getpid(), (unsigned)time(NULL));
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

/* ---- /etc/s1agent.conf: KEY=VALUE 每行一条 ---- */
static void trim(char *s)
{
    int n = (int)strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = 0;
}

static void load_config(void)
{
    FILE *f = fopen(CONFFILE, "r");
    char line[256];
    if (!f) {
        alog("config %s missing, using built-in defaults", CONFFILE);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        char *eq;
        trim(line);
        if (line[0] == '#' || line[0] == 0) continue;
        eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        trim(line);
        trim(eq + 1);
        if (!strcmp(line, "TOKEN"))        snprintf(g_token, sizeof(g_token), "%s", eq + 1);
        else if (!strcmp(line, "MAGIC"))   snprintf(g_magic, sizeof(g_magic), "%s", eq + 1);
        else if (!strcmp(line, "WORKERS")) {
            int v = atoi(eq + 1);
            if (v >= 1 && v <= 64) g_workers = v;
        }
    }
    fclose(f);
    alog("config %s: magic=%s workers=%d (token hidden)", CONFFILE, g_magic, g_workers);
}

/* ---- 待命标记: 目录里有几个文件就是几个 worker 在待命 ---- */
static void mark_up(void)
{
    char p[64];
    mkdir(UPDIR, 0777);
    snprintf(p, sizeof(p), UPDIR "/%d", (int)getpid());
    close(open(p, O_CREAT | O_WRONLY, 0644));
}

static void mark_down(void)
{
    char p[64];
    snprintf(p, sizeof(p), UPDIR "/%d", (int)getpid());
    unlink(p);
}

/* ---- 连接: 返回 fd，负数表示失败（-2 连接失败 / -3 超时） ---- */
static int tcp_connect_addr(struct in_addr a, int port, int timeout)
{
    int fd, rc, fl;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr = a;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -2;
    fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc < 0) {
        fd_set ws;
        struct timeval tv;
        int soerr = 0;
        size_t sl = sizeof(soerr);
        if (errno != EINPROGRESS) { close(fd); return -2; }
        FD_ZERO(&ws);
        FD_SET(fd, &ws);
        tv.tv_sec = timeout;
        tv.tv_usec = 0;
        rc = select(fd + 1, NULL, &ws, NULL, &tv);
        if (rc == 0) { close(fd); return -3; }
        if (rc < 0)  { close(fd); return -2; }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0 || soerr != 0) {
            close(fd);
            return -2;
        }
    }
    fcntl(fd, F_SETFL, fl);
    return fd;
}

static int resolve_host(const char *host, struct in_addr *out)
{
    struct hostent *h;
    if (inet_aton(host, out)) return 0;
    h = gethostbyname(host);
    if (h && h->h_addrtype == AF_INET && h->h_addr_list[0]) {
        memcpy(out, h->h_addr_list[0], 4);
        return 0;
    }
    return -1;
}

static void set_keepalive(int fd)
{
    int on = 1;
    int idle = 55, intv = 20, cnt = 4;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intv, sizeof(intv));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
}

static int read_line(int fd, char *buf, int max, int timeout)
{
    int n = 0;
    while (n < max - 1) {
        fd_set rs;
        struct timeval tv;
        int r;
        FD_ZERO(&rs);
        FD_SET(fd, &rs);
        tv.tv_sec = timeout;
        tv.tv_usec = 0;
        r = select(fd + 1, &rs, NULL, NULL, &tv);
        if (r <= 0) return -1;
        r = (int)read(fd, buf + n, 1);
        if (r <= 0) return -1;
        if (buf[n] == '\n') { buf[n] = 0; return n; }
        n++;
    }
    buf[max - 1] = 0;
    return n;
}

static int write_all(int fd, const char *p, int len)
{
    int off = 0;
    while (off < len) {
        int w = (int)write(fd, p + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return -1;
        }
        off += w;
    }
    return 0;
}

static void relay_io(int a, int b)
{
    char buf[4096];
    int a_open = 1, b_open = 1;

    for (;;) {
        fd_set rs;
        int maxfd = -1, r;
        FD_ZERO(&rs);
        if (a_open) { FD_SET(a, &rs); if (a > maxfd) maxfd = a; }
        if (b_open) { FD_SET(b, &rs); if (b > maxfd) maxfd = b; }
        if (maxfd < 0) break;
        r = select(maxfd + 1, &rs, NULL, NULL, NULL);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (a_open && FD_ISSET(a, &rs)) {
            int n = (int)read(a, buf, sizeof(buf));
            if (n <= 0) { a_open = 0; if (b_open) shutdown(b, SHUT_WR); }
            else if (write_all(b, buf, n) < 0) break;
        }
        if (b_open && FD_ISSET(b, &rs)) {
            int n = (int)read(b, buf, sizeof(buf));
            if (n <= 0) { b_open = 0; if (a_open) shutdown(a, SHUT_WR); }
            else if (write_all(a, buf, n) < 0) break;
        }
    }
}

/* ---- 建连 + 握手。成功返回 fd，失败返回 -1 ---- */
static int link_open(void)
{
    struct in_addr ca;
    char line[160], hello[220];
    int fd, hs;

    if (resolve_host(CLOUD_HOST, &ca) < 0) {
        alog("cloud host resolve failed: %s", CLOUD_HOST);
        return -1;
    }

    if (g_legacy) {
        fd = tcp_connect_addr(ca, CLOUD_PORT, 6);
        if (fd < 0) return -1;
        set_keepalive(fd);
        snprintf(hello, sizeof(hello), "S1A1 %s\n", g_token);
        if (write_all(fd, hello, (int)strlen(hello)) < 0) { close(fd); return -1; }
        return fd;
    }

    fd = tcp_connect_addr(ca, CLOUD_PORT, 6);
    if (fd < 0) return -1;
    set_keepalive(fd);
    snprintf(hello, sizeof(hello), "HELLO %s %s\n", g_magic, g_token);
    if (write_all(fd, hello, (int)strlen(hello)) < 0) { close(fd); return -1; }

    hs = read_line(fd, line, sizeof(line), 6);
    if (hs >= 0 && !strncmp(line, "OK", 2)) return fd;

    if (hs >= 0 && !strncmp(line, "NO", 2)) {
        alog("HELLO rejected by cloud (NO)");
        close(fd);
        return -1;
    }

    /* 无应答 / 被断开：云端还是旧版，切旧协议 */
    alog("HELLO unanswered, switching to legacy S1A1");
    close(fd);
    g_legacy = 1;
    fd = tcp_connect_addr(ca, CLOUD_PORT, 6);
    if (fd < 0) return -1;
    set_keepalive(fd);
    snprintf(hello, sizeof(hello), "S1A1 %s\n", g_token);
    if (write_all(fd, hello, (int)strlen(hello)) < 0) { close(fd); return -1; }
    return fd;
}

static void worker(void)
{
    int fd, tfd, fail = 0;
    char line[160], host[128];
    struct in_addr ta;
    int port;

    signal(SIGPIPE, SIG_IGN);

    for (;;) {
        fd = link_open();
        if (fd < 0) {
            fail++;
            if (fail == 1 || (fail % 12) == 0) alog("link fail #%d", fail);
            sleep(5);
            continue;
        }
        fail = 0;
        mark_up();
        alog("standing by (%s)", g_legacy ? "legacy" : "hello");

        for (;;) {
            if (read_line(fd, line, sizeof(line), 7200) <= 0) {
                alog("link closed by cloud");
                break;
            }
            if (line[0] == 'P') {
                if (write_all(fd, "PONG\n", 5) < 0) break;
                continue;
            }
            if (line[0] == 'T') {
                if (sscanf(line + 1, "%127s %d", host, &port) != 2) continue;
                if (resolve_host(host, &ta) < 0) {
                    alog("T %s:%d resolve failed", host, port);
                    if (write_all(fd, "ERR 1\n", 6) < 0) break;
                    continue;
                }
                tfd = tcp_connect_addr(ta, port, 6);
                if (tfd == -3) {
                    alog("T %s:%d timeout", host, port);
                    if (write_all(fd, "ERR 3\n", 6) < 0) break;
                    continue;
                }
                if (tfd < 0) {
                    alog("T %s:%d connect failed", host, port);
                    if (write_all(fd, "ERR 2\n", 6) < 0) break;
                    continue;
                }
                alog("session %s:%d", host, port);
                if (write_all(fd, "OK\n", 3) < 0) { close(tfd); break; }
                relay_io(fd, tfd);
                close(tfd);
                alog("session end");
                break;      /* 一条待命连接只服务一条会话 */
            }
        }
        mark_down();
        close(fd);
    }
}

int main(int argc, char **argv)
{
    int i;

    signal(SIGPIPE, SIG_IGN);

    if (argc >= 3 && !strcmp(argv[1], "resolve")) {
        struct in_addr a;
        if (resolve_host(argv[2], &a) < 0) { printf("ERR\n"); return 1; }
        printf("%s\n", inet_ntoa(a));
        return 0;
    }

    load_config();
    alog("agent start, workers=%d magic=%s", g_workers, g_magic);
    mkdir(UPDIR, 0777);

    for (i = 0; i < g_workers; i++) {
        pid_t p = fork();
        if (p == 0) { worker(); _exit(0); }
        usleep(150000);
    }
    for (;;) {
        int st;
        pid_t w = waitpid(-1, &st, 0);
        if (w > 0) {
            pid_t c = fork();
            if (c == 0) { worker(); _exit(0); }
        }
    }
    return 0;
}
