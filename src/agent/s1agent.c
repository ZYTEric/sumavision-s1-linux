/*
 * s1agent - 盒子侧哑管道 agent（v2：修补时间基座 + 进程树收敛）
 *
 * 握手（新协议，优先）：
 *   盒子 -> 云端:  HELLO <magic> <token>\n
 *   云端 -> 盒子:  OK\n  （进待命池） | NO\n（池满，退避后重连）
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
 *
 * ------------------------------------------------------------------
 * v2 改了什么，为什么
 * ------------------------------------------------------------------
 * 1) 时间基座。这块板子静态链接的 uClibc 里 gettimeofday / clock_gettime /
 *    nanosleep / select / poll / SO_RCVTIMEO 全部失效（内核是好的，同板
 *    busybox 的 sleep 真睡）。v1 里 sleep(5) 不睡、usleep(150000) 不睡、
 *    select 超时不生效，于是：
 *      - 云端回 NO 之后 worker 立刻重连，池越满连得越猛（实测 870 次/秒）；
 *      - 16 个 worker 同时起连，没有错峰；
 *      - read_line 的 7200 秒等待形同虚设。
 *    改用 /proc/uptime 做单调钟 + ARM 内联 svc nanosleep（与 s1logd v34 同源），
 *    并把 select/poll 全部换成非阻塞 recv + 定时轮询。
 *
 * 2) 进程树收敛。v1 的 master 只 fork 不管回收之外的任何事，而 init 里的
 *    看护脚本重启时只覆盖 pid 文件、不杀旧进程，于是每次"重启"都多出一整份
 *    worker（16 → 32 → 64）。v2 加了三道闸：
 *      - /tmp/s1agent.lock：已有存活的 master 就拒绝启动；
 *      - master 记录所有子 pid，收到 SIGTERM 时逐个 SIGKILL 再退出；
 *      - master 启动时清空 /tmp/agent.d 里的陈旧标记。
 *    init 侧的看护脚本也改成"先杀干净再起"。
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
#include <sys/stat.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <dirent.h>

#ifndef TOKEN
#define TOKEN "changeme"
#endif
#ifndef MAGIC
#define MAGIC "00000000"
#endif
#ifndef CLOUD_HOST
#define CLOUD_HOST "203.0.113.10"
#endif
#ifndef CLOUD_PORT
#define CLOUD_PORT 9443   /* v43: relay 已让出 443 给 nginx，盒子改连 9443 */
#endif
#ifndef WORKERS
#define WORKERS 16
#endif

#define LOGBUF   "/tmp/agent.log"
#define CONFFILE "/etc/s1agent.conf"
#define UPDIR    "/tmp/agent.d"
#define LOCKFILE "/tmp/s1agent.lock"
#define COUNTF   "/tmp/agent.count"

#define MAX_KIDS 64

static char g_token[64] = TOKEN;
static char g_magic[32] = MAGIC;
static int  g_workers  = WORKERS;
static int  g_legacy   = 0;     /* 1 = 已确认云端只认旧 S1A1 */

static pid_t g_kids[MAX_KIDS];
static int   g_nkids = 0;
static volatile sig_atomic_t g_stop = 0;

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

/* ================= 单调时钟 / 睡眠 ================= */

/* 不用 gettimeofday / clock_gettime：这两个在这块板子的静态 uClibc 上
 * 返回成功但不写结构体，读到的是野值（v28/v30 心跳洪流的根因）。
 * 与 s1logd 同一套做法：只读 /proc/uptime，秒级小数转毫秒。 */
static long long now_ms(void)
{
    FILE *f = fopen("/proc/uptime", "r");
    double d = 0;
    if (!f) return 0;
    if (fscanf(f, "%lf", &d) != 1) d = 0;
    fclose(f);
    return (long long)(d * 1000.0);
}

#if defined(__arm__)
/* 直接发 ARM EABI 系统调用，绕开静态 uClibc 的封装层。
 * __NR_nanosleep = 162（ARM）。 */
static long raw_nanosleep(long sec, long nsec)
{
    struct timespec ts;
    register long r0 __asm__("r0") = (long)&ts;
    register long r1 __asm__("r1") = 0;
    register long r2 __asm__("r2") = 0;
    register long r7 __asm__("r7") = 162;

    ts.tv_sec  = sec;
    ts.tv_nsec = nsec;
    __asm__ __volatile__("svc 0"
                         : "+r"(r0)
                         : "r"(r1), "r"(r2), "r"(r7)
                         : "memory");
    return r0;
}
#endif

/* 内核每次只给一个 tick（HZ=100 → 10ms）就返回，所以不"一次睡够"，
 * 用 /proc/uptime 当截止钟，每次最多补 50ms，睡够为止。 */
static void sleep_ms(int ms)
{
    long long t0;
    if (ms <= 0) return;
    t0 = now_ms();
    for (;;) {
        long long el = now_ms() - t0;
        long long left;
        struct timespec ts;
        if (el >= ms) return;
        left = ms - el;
        if (left > 50) left = 50;
        ts.tv_sec  = (time_t)(left / 1000);
        ts.tv_nsec = (long)(left % 1000) * 1000000L;
#if defined(__arm__)
        if (raw_nanosleep(ts.tv_sec, ts.tv_nsec) < 0 &&
            raw_nanosleep(ts.tv_sec, ts.tv_nsec) < 0) {
            return;
        }
#else
        nanosleep(&ts, NULL);
#endif
    }
}

/* ================= 配置 ================= */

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
            if (v >= 1 && v <= MAX_KIDS) g_workers = v;
        }
    }
    fclose(f);
    alog("config %s: magic=%s workers=%d (token hidden)", CONFFILE, g_magic, g_workers);
}

/* ================= 待命标记 ================= */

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

static int count_marks(void)
{
    int n = 0;
    DIR *d = opendir(UPDIR);
    struct dirent *e;

    if (!d) return 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        n++;
    }
    closedir(d);
    return n;
}

/* ================= 网络 ================= */

static int pid_is_agent(int pid)
{
    char path[40], buf[256];
    int fd, n;
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    n = (int)read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    return strstr(buf, "s1agent") != NULL;
}

/* 非阻塞 connect + getpeername 轮询。不用 select：它在这里的超时不可靠。 */
static int tcp_connect_addr(struct in_addr a, int port, int timeout_ms)
{
    int fd, rc, fl;
    struct sockaddr_in sa;
    long long deadline;

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr = a;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -2;

    fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc < 0 && errno != EINPROGRESS) { close(fd); return -2; }

    if (rc < 0) {
        deadline = now_ms() + timeout_ms;
        for (;;) {
            struct sockaddr_in peer;
            socklen_t pl = sizeof(peer);
            if (getpeername(fd, (struct sockaddr *)&peer, &pl) == 0) break;
            if (now_ms() >= deadline) { close(fd); return -3; }
            sleep_ms(10);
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

static int write_all(int fd, const char *p, int len)
{
    int off = 0;
    long long stall = now_ms();
    while (off < len) {
        int w = (int)send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (w > 0) { off += w; stall = now_ms(); continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (now_ms() - stall > 20000) return -1;
            sleep_ms(5);
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

/* 非阻塞逐字节读一行；timeout_ms <= 0 表示一直等。 */
static int read_line(int fd, char *buf, int max, int timeout_ms)
{
    int n = 0;
    long long deadline = (timeout_ms > 0) ? (now_ms() + timeout_ms) : 0;

    for (;;) {
        int r;
        if (n >= max - 1) { buf[n] = 0; return n; }
        r = (int)recv(fd, buf + n, 1, MSG_DONTWAIT);
        if (r == 1) {
            if (buf[n] == '\n') { buf[n] = 0; return n; }
            n++;
            continue;
        }
        if (r == 0) return -1;
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
        if (deadline && now_ms() >= deadline) return -1;
        sleep_ms(40);
    }
}

/* 双向裸转发。两个 fd 都设为非阻塞，空转时 5ms 轮询。 */
static void relay_io(int a, int b)
{
    char buf[4096];
    int a_open = 1, b_open = 1;
    int fl;

    fl = fcntl(a, F_GETFL, 0); fcntl(a, F_SETFL, fl | O_NONBLOCK);
    fl = fcntl(b, F_GETFL, 0); fcntl(b, F_SETFL, fl | O_NONBLOCK);

    while (a_open || b_open) {
        int moved = 0;

        if (a_open) {
            int n = (int)recv(a, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) {
                if (write_all(b, buf, n) < 0) break;
                moved = 1;
            } else if (n == 0) {
                a_open = 0;
                shutdown(b, SHUT_WR);
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                a_open = 0;
                shutdown(b, SHUT_WR);
            }
        }
        if (b_open) {
            int n = (int)recv(b, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) {
                if (write_all(a, buf, n) < 0) break;
                moved = 1;
            } else if (n == 0) {
                b_open = 0;
                shutdown(a, SHUT_WR);
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                b_open = 0;
                shutdown(a, SHUT_WR);
            }
        }
        if (!moved) sleep_ms(5);
    }
}

/* 建连 + 握手。成功返回 fd；失败 -1。*rejected 置 1 表示云端明确回了 NO。 */
static int link_open(int *rejected)
{
    struct in_addr ca;
    char line[160], hello[220];
    int fd, hs;

    *rejected = 0;
    if (resolve_host(CLOUD_HOST, &ca) < 0) {
        alog("cloud host resolve failed: %s", CLOUD_HOST);
        return -1;
    }

    if (g_legacy) {
        fd = tcp_connect_addr(ca, CLOUD_PORT, 6000);
        if (fd < 0) return -1;
        set_keepalive(fd);
        snprintf(hello, sizeof(hello), "S1A1 %s\n", g_token);
        if (write_all(fd, hello, (int)strlen(hello)) < 0) { close(fd); return -1; }
        return fd;
    }

    fd = tcp_connect_addr(ca, CLOUD_PORT, 6000);
    if (fd < 0) return -1;
    set_keepalive(fd);
    snprintf(hello, sizeof(hello), "HELLO %s %s\n", g_magic, g_token);
    if (write_all(fd, hello, (int)strlen(hello)) < 0) { close(fd); return -1; }

    hs = read_line(fd, line, sizeof(line), 6000);
    if (hs >= 0 && !strncmp(line, "OK", 2)) return fd;

    if (hs >= 0 && !strncmp(line, "NO", 2)) {
        alog("HELLO rejected by cloud (NO, pool full)");
        close(fd);
        *rejected = 1;
        return -1;
    }

    alog("HELLO unanswered, switching to legacy S1A1");
    close(fd);
    g_legacy = 1;
    fd = tcp_connect_addr(ca, CLOUD_PORT, 6000);
    if (fd < 0) return -1;
    set_keepalive(fd);
    snprintf(hello, sizeof(hello), "S1A1 %s\n", g_token);
    if (write_all(fd, hello, (int)strlen(hello)) < 0) { close(fd); return -1; }
    return fd;
}

static void worker(int idx)
{
    int fd, fail = 0, backoff = 5;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, SIG_DFL);      /* 子进程不要继承 master 的"优雅退出"处理 */

    /* 错峰：16 个 worker 不要在同一毫秒一起拨号 */
    sleep_ms(idx * 80);

    for (;;) {
        int rejected = 0;
        int wait;

        if (g_stop) _exit(0);

        fd = link_open(&rejected);
        if (fd < 0) {
            fail++;
            if (rejected) {
                /* 池满：退避翻倍，最长 60 秒，另加按 index 固定偏移的抖动，
                 * 避免 16 个 worker 同步重连。绝不在被拒后立刻重连。 */
                wait = backoff * 1000 + (idx * 137) % 2000;
                if (backoff < 60) backoff *= 2;
            } else {
                wait = 5000 + (idx * 131) % 1000;
            }
            if (fail == 1 || (fail % 12) == 0)
                alog("w%d link fail #%d (rejected=%d), wait %dms", idx, fail, rejected, wait);
            sleep_ms(wait);
            continue;
        }

        fail = 0;
        backoff = 5;
        mark_up();
        alog("w%d standing by (fd=%d, %s)", idx, fd, g_legacy ? "legacy" : "hello");

        for (;;) {
            char line[160];
            int tfd, port;
            char host[128];
            struct in_addr ta;

            if (g_stop) { mark_down(); close(fd); _exit(0); }

            /* 7200 秒空闲等待在 v1 里靠 select，实际等于不等。改成显式超时。 */
            if (read_line(fd, line, sizeof(line), 7200 * 1000) <= 0) {
                alog("w%d link closed by cloud", idx);
                break;
            }
            if (line[0] == 'P') {
                if (write_all(fd, "PONG\n", 5) < 0) break;
                continue;
            }
            if (line[0] == 'T') {
                if (sscanf(line + 1, "%127s %d", host, &port) != 2) continue;
                if (resolve_host(host, &ta) < 0) {
                    alog("w%d T %s:%d resolve failed", idx, host, port);
                    if (write_all(fd, "ERR 1\n", 6) < 0) break;
                    continue;
                }
                tfd = tcp_connect_addr(ta, port, 6000);
                if (tfd == -3) {
                    alog("w%d T %s:%d timeout", idx, host, port);
                    if (write_all(fd, "ERR 3\n", 6) < 0) break;
                    continue;
                }
                if (tfd < 0) {
                    alog("w%d T %s:%d connect failed", idx, host, port);
                    if (write_all(fd, "ERR 2\n", 6) < 0) break;
                    continue;
                }
                alog("w%d session %s:%d", idx, host, port);
                if (write_all(fd, "OK\n", 3) < 0) { close(tfd); break; }
                relay_io(fd, tfd);
                close(tfd);
                alog("w%d session end", idx);
                break;      /* 一条待命连接只服务一条会话 */
            }
        }

        mark_down();
        close(fd);
        sleep_ms(200);
    }
}

/* ================= master ================= */

static int acquire_lock(void)
{
    char buf[32];
    int pid = 0;
    FILE *f = fopen(LOCKFILE, "r");

    if (f) {
        if (fgets(buf, sizeof(buf), f)) pid = atoi(buf);
        fclose(f);
    }
    if (pid > 0 && pid != (int)getpid() && pid_is_agent(pid)) {
        alog("another agent master pid=%d still alive, refuse to start", pid);
        return -1;
    }
    f = fopen(LOCKFILE, "w");
    if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
    return 0;
}

static void write_count(void)
{
    FILE *f = fopen(COUNTF, "w");
    if (f) { fprintf(f, "%d\n", g_nkids); fclose(f); }
}

static void spawn_worker(int idx)
{
    pid_t p = fork();
    if (p == 0) {
        worker(idx);
        _exit(0);
    }
    if (p > 0 && g_nkids < MAX_KIDS) g_kids[g_nkids++] = p;
    sleep_ms(80);        /* 也是错峰，避免 16 个 fork 一起拨号 */
}

static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void kill_children(void)
{
    int i;
    for (i = 0; i < g_nkids; i++) {
        if (g_kids[i] > 0) kill(g_kids[i], SIGKILL);
    }
    for (i = 0; i < g_nkids; i++) {
        int st;
        if (g_kids[i] > 0) waitpid(g_kids[i], &st, WNOHANG);
    }
    g_nkids = 0;
    write_count();
}

int main(int argc, char **argv)
{
    int i;
    long long last_stat = 0;

    signal(SIGPIPE, SIG_IGN);

    if (argc >= 3 && !strcmp(argv[1], "resolve")) {
        struct in_addr a;
        if (resolve_host(argv[2], &a) < 0) { printf("ERR\n"); return 1; }
        printf("%s\n", inet_ntoa(a));
        return 0;
    }

    load_config();

    if (acquire_lock() < 0) {
        alog("agent exit: lock held");
        return 0;
    }

    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);

    /* 清掉上一轮（可能被 SIGKILL 掉的）worker 留下的陈旧标记 */
    {
        DIR *d = opendir(UPDIR);
        struct dirent *e;
        if (d) {
            while ((e = readdir(d))) {
                char p[128];
                if (e->d_name[0] == '.') continue;
                snprintf(p, sizeof(p), UPDIR "/%s", e->d_name);
                unlink(p);
            }
            closedir(d);
        } else {
            mkdir(UPDIR, 0777);
        }
    }

    alog("agent v2 start, workers=%d magic=%s pid=%d", g_workers, g_magic, (int)getpid());

    for (i = 0; i < g_workers; i++) spawn_worker(i);
    write_count();

    while (!g_stop) {
        int st;
        pid_t w = waitpid(-1, &st, WNOHANG);

        if (w > 0) {
            int idx = -1;
            int j;
            for (j = 0; j < g_nkids; j++) {
                if (g_kids[j] == w) { idx = j; g_kids[j] = -1; break; }
            }
            if (idx >= 0) {
                spawn_worker(idx);
                write_count();
            }
            continue;
        }
        if (w < 0 && errno != EINTR) {
            sleep_ms(200);
        }

        if (now_ms() - last_stat >= 300000LL) {
            last_stat = now_ms();
            alog("pool workers=%d kids=%d standing_by=%d", g_workers, g_nkids, count_marks());
        }
        sleep_ms(200);
    }

    alog("agent stop on signal, killing %d children", g_nkids);
    kill_children();
    unlink(LOCKFILE);
    _exit(0);
}
