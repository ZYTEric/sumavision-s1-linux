/*
 * s1logd - S1 盒子日志回传守护 (协议 S1LOG v1)
 *
 *  握手   盒子 -> 云端:  S1LOG 1 <magic> <token> <bootid>\n
 *         云端 -> 盒子:  OK <sid>\n | NO\n
 *  数据   盒子 -> 云端:  L <seq> <本地日志行>\n         (<=384 字节)
 *  心跳   盒子 -> 云端:  H <up_s> <alive> <eth_mac> <wlan> <restarts> <down_s>\n  (7 段)
 *  确认   云端 -> 盒子:  A <seq>\n                       (收下即丢，不推进游标)
 *  限速   云端 -> 盒子:  Q <bps>\n
 *
 * 关键约束（服务端已实现，不能改）：
 *  - H 帧第 3 字段必须是 eth0 的 MAC(带冒号)，服务端用它命名落盘文件
 *  - seq 在“同一次启动”内必须严格递增且不重置；s1logd 被看护重启时
 *    从 /tmp/s1logd.state 恢复 bootid/seq/offset，否则服务端会把
 *    重放的帧全部当成重复丢掉（服务端判据 seq <= last_seq）
 *  - 每帧就是 /tmp/s1.log 的一行，前面加 "L <seq> "
 *
 * 本地日志行格式（init 写）：<uptime_ms> <lv> <tag> <msg>
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <dirent.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/select.h>
#include <poll.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>

#ifndef CLOUD_HOST
#define CLOUD_HOST "203.0.113.10"   /* 改成你的 relay 公网 IP */
#endif
#ifndef CLOUD_PORT
#define CLOUD_PORT 9443   /* v43: relay 已让出 443 给 nginx，盒子改连 9443 */
#endif
#ifndef TOKEN
#define TOKEN "changeme"
#endif
#ifndef MAGIC
#define MAGIC "00000000"
#endif

#define CONFFILE  "/etc/s1agent.conf"
#define LOGFILE   "/tmp/s1.log"
#define STATEFILE "/tmp/s1logd.state"
#define PIDFILE   "/tmp/s1logd.pid"
#define UPDIR     "/tmp/agent.d"
#define DOWNFILE  "/tmp/agent.down"
#define RESTFILE  "/tmp/agent.restarts"

#define HB_IDLE_S       120      /* 常态心跳间隔（秒） */
#define HB_MIN_S         10      /* 状态变化时的心跳防抖（秒） */
#define HB_MAX_PER_MIN    7      /* 每分钟心跳绝对上限 */
#define MAX_FRAME       384
#define MAX_MSG         320
#define BUCKET_CAP     2048.0
#define BUCKET_RATE     256.0    /* B/s，可被 Q 指令覆盖 */
#define SOFT_BYTES  (128*1024)   /* 越过只发 E/W */
#define HARD_BYTES  (512*1024)   /* 越过只发 E */
#define BACKLOG_MAX    8192      /* 重连时积压超过此值只发尾部 */
#define SND_TIMEO         3

static char g_token[64] = TOKEN;
static char g_magic[32] = MAGIC;
static char g_mac[32] = "-";
static char g_boothex[16];
static unsigned int g_seq = 1;
static long g_off = 0;
static FILE *g_lf = NULL;
static unsigned long g_ino = 0;   /* v46: 当前打开文件的 inode，用于发现 /tmp/s1.log 被裁剪替换 */
static long g_bytes = 0;
static double g_rate = BUCKET_RATE;
static double g_tokens = BUCKET_CAP;
static long long g_tick_ms = 0;
static int  g_fd = -1;

static long long now_ms(void)
{
    /* 本机 libc 的 clock_gettime / gettimeofday 实测都返回野值（v28 心跳洪流、
     * v30 自观测洪流的共同根因），改从 /proc/uptime 取，秒级小数转毫秒。 */
    FILE *f = fopen("/proc/uptime", "r");
    double d = 0;
    if (!f) return 0;
    if (fscanf(f, "%lf", &d) != 1) d = 0;
    fclose(f);
    return (long long)(d * 1000.0);
}

#if defined(__arm__)
/* 直接发 ARM EABI 系统调用，完全绕开静态 uClibc 的封装层。
 * 依据：同一块板上 busybox 的 sleep 2 真睡了 2 秒 → 内核 nanosleep 正常，
 * 坏的是我们链接的这层 libc（nanosleep / select / poll / SO_RCVTIMEO 全部失效）。
 * r7 = 系统调用号，ARM 上 __NR_nanosleep = 162。 */
static long s1_raw_nanosleep(long sec, long nsec)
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

static void s1_sleep_ms(int ms)
{
    /* 内核接受 nanosleep，但实测每次只给一个 tick（HZ=100 → 10 ms）就返回，
     * 200 ms 的请求只睡 10 ms。所以这里不做"一次睡够"，改成
     * "拿 /proc/uptime 当截止钟，每次最多补 50 ms，睡够为止"。 */
    long long t0 = now_ms();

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
        if (s1_raw_nanosleep(ts.tv_sec, ts.tv_nsec) < 0 &&
            s1_raw_nanosleep(ts.tv_sec, ts.tv_nsec) < 0) {
            return;      /* 连续两次失败：放弃本轮，交给外层硬上限兜住 */
        }
#else
        nanosleep(&ts, NULL);
#endif
    }
}

static long up_sec(void)
{
    FILE *f = fopen("/proc/uptime", "r");
    double d = 0;
    if (!f) return 0;
    if (fscanf(f, "%lf", &d) != 1) d = 0;
    fclose(f);
    return (long)d;
}

static int read_int(const char *p)
{
    FILE *f = fopen(p, "r");
    int v = -1;
    if (!f) return -1;
    if (fscanf(f, "%d", &v) != 1) v = -1;
    fclose(f);
    return v;
}

static int count_alive(void)
{
    DIR *d = opendir(UPDIR);
    struct dirent *e;
    int n = 0;
    if (!d) return 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] >= '0' && e->d_name[0] <= '9') n++;
    }
    closedir(d);
    return n;
}

static void load_config(void)
{
    FILE *f = fopen(CONFFILE, "r");
    char line[256];
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        char *nl;
        if (!eq) continue;
        *eq = 0;
        nl = strchr(eq + 1, '\n');
        if (nl) *nl = 0;
        if (!strcmp(line, "TOKEN"))      snprintf(g_token, sizeof(g_token), "%s", eq + 1);
        else if (!strcmp(line, "MAGIC")) snprintf(g_magic, sizeof(g_magic), "%s", eq + 1);
    }
    fclose(f);
}

static void read_mac(void)
{
    FILE *f = fopen("/sys/class/net/eth0/address", "r");
    char b[32];
    if (!f) return;
    if (fgets(b, sizeof(b), f)) {
        char *nl = strchr(b, '\n');
        if (nl) *nl = 0;
        if (strlen(b) >= 11) snprintf(g_mac, sizeof(g_mac), "%s", b);
    }
    fclose(f);
}

static int wlan_ok(void)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr;
    int ok = 0;
    if (s < 0) return 0;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
    if (ioctl(s, SIOCGIFADDR, &ifr) == 0) {
        struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
        ok = (sin->sin_addr.s_addr == inet_addr("192.168.4.1"));
    }
    close(s);
    return ok;
}

/* ---- 状态持久化（s1logd 被看护重启时保持 bootid/seq/off 连续） ---- */
static void state_load(void)
{
    FILE *f = fopen(STATEFILE, "r");
    char b[16];
    unsigned int s;
    long o;
    if (!f) return;
    if (fscanf(f, "%15s %u %ld", b, &s, &o) == 3) {
        snprintf(g_boothex, sizeof(g_boothex), "%s", b);
        g_seq = s;
        g_off = o;
    }
    fclose(f);
}

static void state_save(void)
{
    FILE *f = fopen(STATEFILE ".tmp", "w");
    if (!f) return;
    fprintf(f, "%s %u %ld\n", g_boothex, g_seq, g_off);
    fclose(f);
    rename(STATEFILE ".tmp", STATEFILE);
}

static void gen_bootid(void)
{
    unsigned char r[4];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, r, 4) != 4) {
        unsigned int t = (unsigned int)time(NULL);
        memcpy(r, &t, 4);
    }
    if (fd >= 0) close(fd);
    snprintf(g_boothex, sizeof(g_boothex), "%02x%02x%02x%02x", r[0], r[1], r[2], r[3]);
}

/* ---- 发送 ---- */
static int send_all(const char *p, int n)
{
    int sent = 0;
    while (sent < n) {
        int r = (int)send(g_fd, p + sent, n - sent, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
        sent += r;
    }
    g_bytes += n;
    return 0;
}

static void bucket_refill(void)
{
    long long now = now_ms();
    double add;
    if (g_tick_ms == 0) { g_tick_ms = now; return; }
    add = (double)(now - g_tick_ms) * g_rate / 1000.0;
    g_tick_ms = now;
    g_tokens += add;
    if (g_tokens > BUCKET_CAP) g_tokens = BUCKET_CAP;
}

static void drain_rx(void)
{
    char tmp[1024];
    for (;;) {
        int r = (int)recv(g_fd, tmp, sizeof(tmp), MSG_DONTWAIT);
        int i;
        if (r < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (r == 0) { close(g_fd); g_fd = -1; return; }
        for (i = 0; i + 1 < r; i++) {
            if (tmp[i] == 'Q' && tmp[i + 1] == ' ') {
                char b[16];
                int j = 0;
                i += 2;
                while (i < r && j < 15 && tmp[i] != '\n') b[j++] = tmp[i++];
                b[j] = 0;
                {
                    double v = atof(b);
                    if (v >= 128 && v <= 2048) g_rate = v;
                }
            }
        }
    }
}

static void do_close(void)
{
    if (g_lf) { fclose(g_lf); g_lf = NULL; }
    if (g_fd >= 0) { close(g_fd); g_fd = -1; }
    state_save();
}

static void open_logfile(void)
{
    struct stat st;
    if (g_lf) { fclose(g_lf); g_lf = NULL; }
    if (g_off > 0 && stat(LOGFILE, &st) == 0 && st.st_size < g_off) g_off = 0;
    if (stat(LOGFILE, &st) == 0 && st.st_size - g_off > BACKLOG_MAX) {
        g_off = st.st_size - BACKLOG_MAX;
        g_lf = fopen(LOGFILE, "r");
        if (g_lf) {
            int c;
            fseek(g_lf, g_off, SEEK_SET);
            while ((c = fgetc(g_lf)) != EOF && c != '\n') g_off++;
            if (c == '\n') g_off++;
            fclose(g_lf); g_lf = NULL;
        }
    }
    g_lf = fopen(LOGFILE, "r");
    if (g_lf) {
        /* v46: 记住 inode，泵日志时据此发现"文件被 mv 换成了新 inode"。
         * 注意：本机 uClibc 的 stat(按路径) 在 /tmp(tmpfs) 上返回 st_ino=0（实测），
         * 只有 fstat(已打开的 fd) 才给真 inode，所以这里必须用 fstat。 */
        struct stat fs;
        if (fstat(fileno(g_lf), &fs) == 0) g_ino = (unsigned long)fs.st_ino;
        fseek(g_lf, g_off, SEEK_SET);
    }
}

static int do_connect(void)
{
    struct sockaddr_in sa;
    struct timeval tv;
    char hs[200];
    char rb[64];
    int n, i;

    g_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_fd < 0) return 0;

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(CLOUD_PORT);
    sa.sin_addr.s_addr = inet_addr(CLOUD_HOST);
    if (sa.sin_addr.s_addr == 0xFFFFFFFFUL) { close(g_fd); g_fd = -1; return 0; }

    tv.tv_sec = 8; tv.tv_usec = 0;
    setsockopt(g_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(g_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (connect(g_fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(g_fd); g_fd = -1; return 0;
    }

    n = snprintf(hs, sizeof(hs), "S1LOG 1 %s %s %s\n", g_magic, g_token, g_boothex);
    if (send_all(hs, n) < 0) { close(g_fd); g_fd = -1; return 0; }

    memset(rb, 0, sizeof(rb));
    i = 0;
    for (;;) {
        int r = (int)recv(g_fd, rb + i, sizeof(rb) - 1 - i, 0);
        if (r <= 0) { close(g_fd); g_fd = -1; return 0; }
        i += r;
        rb[i] = 0;
        if (strchr(rb, '\n')) break;
        if (i >= (int)sizeof(rb) - 2) { close(g_fd); g_fd = -1; return 0; }
    }
    if (strncmp(rb, "OK", 2) != 0) {
        close(g_fd); g_fd = -1;
        return -1;   /* 认证失败 -> 长退避 */
    }

    tv.tv_sec = SND_TIMEO; tv.tv_usec = 0;
    setsockopt(g_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    open_logfile();
    return 1;
}

int main(void)
{
    int backoff = 5;
    long last_hb_s = -1;          /* 心跳调度改用 uptime 整秒，不用墙钟 */
    long hb_mark_s = -1;          /* 当前分钟窗口起点 */
    int  hb_in_min = 0;           /* 本分钟已发心跳数（硬上限 7） */
    long long last_poll = 0;
    long last_dbg_s = -1;
    long loops = 0, hbs = 0;
    int prev_state = -1;
    FILE *pf;

    signal(SIGPIPE, SIG_IGN);

    pf = fopen(PIDFILE, "w");
    if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }

    load_config();
    read_mac();
    state_load();
    if (strlen(g_boothex) != 8) { gen_bootid(); g_seq = 1; g_off = 0; }
    if (g_seq < 1) g_seq = 1;

    /* 启动自检：把"时间源能不能用、睡不睡得着"写进回传日志，
     * 以后不用拔卡也能看出这版的时间基座是否正常 */
    {
        long long a = now_ms();
        s1_sleep_ms(200);
        long long b = now_ms();
        long long c = now_ms();
        s1_sleep_ms(500);
        long long d = now_ms();
        FILE *lf = fopen(LOGFILE, "a");
        if (lf) {
            fprintf(lf, "%lld I logd selftest sleep200=%lld sleep500=%lld\n",
                    a, b - a, d - c);
            fclose(lf);
        }
    }

    for (;;) {
        if (g_fd < 0) {
            int r = do_connect();
            if (r == 0) { s1_sleep_ms(backoff * 1000); if (backoff < 60) backoff *= 2; continue; }
            if (r < 0) { s1_sleep_ms(60000); continue; }
            backoff = 5;
            last_hb_s = -1;
            prev_state = -1;
            state_save();
        }

        drain_rx();
        if (g_fd < 0) continue;
        if (!g_lf) open_logfile();   /* /tmp/s1.log 可能比本进程晚出现 */

        bucket_refill();

        {
            long ns = up_sec();
            int alive = count_alive();
            int wl = wlan_ok();
            int rs = read_int(RESTFILE);
            int dn = read_int(DOWNFILE);
            int st, want = 0;

            loops++;
            if (rs < 0) rs = 0;
            if (dn < 0) dn = 0;
            st = (alive > 0) | (wl ? 2 : 0) | (dn > 0 ? 4 : 0) | (rs > 0 ? 8 : 0);

            /* 一分钟窗口，给心跳一个绝对上限：无论逻辑怎么错，都到不了洪流 */
            if (hb_mark_s < 0 || ns - hb_mark_s >= 60) { hb_mark_s = ns; hb_in_min = 0; }

            if (last_hb_s < 0) want = 1;                                   /* 刚连上先报一次 */
            else if (ns - last_hb_s >= HB_IDLE_S) want = 1;                /* 常态 120s */
            else if (st != prev_state && ns - last_hb_s >= HB_MIN_S) want = 1;  /* 状态变化，≥10s */

            if (want && hb_in_min < HB_MAX_PER_MIN) {
                char b[220];
                int n;
                /* eth0 的 MAC 由 init 在上行阶段才设，本进程可能先起：
                 * 每次心跳重读一次，避免把厂商默认 MAC 当成本机身份 */
                read_mac();
                /* 7 段: H up_s alive mac wlan restarts down_s（服务端要求恰好 7 段） */
                n = snprintf(b, sizeof(b), "H %ld %d %s %d %d %d\n",
                             ns, alive, g_mac, wl, rs, dn);
                if (send_all(b, n) < 0) { do_close(); continue; }
                last_hb_s = ns;
                prev_state = st;
                hb_in_min++;
                hbs++;
            }
        }

        /* 泵日志：每轮最多一帧，按令牌桶节流 */
        if (g_lf) {
            long long now = now_ms();
            if (now - last_poll >= 100) {
                char ln[512];
                long pos, size;
                last_poll = now;

                /* v46: init 的裁剪循环是 "tail -c 32768 > cut && mv cut /tmp/s1.log",
                 * 会把 /tmp/s1.log 换成新 inode。旧 FILE* 指着的旧 inode 不再增长，
                 * v45 之前会永远等不到新行 (2026-12-19 06:47 实测冻结 9.5 小时，心跳照常)。
                 * 这里每次轮询 stat 路径：inode 变了就重开新文件，并把偏移对齐到
                 * "旧文件大小 - 新文件大小"（新文件 = 旧文件尾部拷贝），已发过的尾巴不重发。 */
                {
                    struct stat nst, ost;
                    /* 旧文件被 mv 换掉后 nlink 变 0（uClibc stat(路径) 的 st_ino 不可信，
                     * 见 open_logfile 注释），用 fstat 旧 fd 的 nlink 判断最可靠 */
                    if (fstat(fileno(g_lf), &ost) == 0 && ost.st_nlink == 0) {
                        long keep = 0;
                        fclose(g_lf);
                        g_lf = fopen(LOGFILE, "r");
                        if (!g_lf) goto skip;
                        if (fstat(fileno(g_lf), &nst) == 0 && g_off <= ost.st_size) {
                            keep = g_off - (ost.st_size - (long)nst.st_size);
                            if (keep < 0) keep = 0;
                            if (keep > (long)nst.st_size) keep = (long)nst.st_size;
                            g_ino = (unsigned long)nst.st_ino;
                        }
                        g_off = keep;
                        fseek(g_lf, g_off, SEEK_SET);
                    }
                }

                fseek(g_lf, 0, SEEK_END);
                size = ftell(g_lf);
                if (g_off > size) g_off = 0;      /* 被裁剪过，回到开头 */
                pos = g_off;
                fseek(g_lf, pos, SEEK_SET);

                if (pos < size) {
                    int L, lvl = 'I';
                    clearerr(g_lf);
                    if (fgets(ln, sizeof(ln), g_lf) == NULL) goto skip;
                    L = (int)strlen(ln);

                    if (L > 0 && ln[L - 1] != '\n') {
                        int c;
                        while ((c = fgetc(g_lf)) != EOF && c != '\n') ;
                    }
                    {
                        char *p1 = strchr(ln, ' ');
                        char *p2 = p1 ? strchr(p1 + 1, ' ') : NULL;
                        if (p2 && p2[1]) lvl = p2[1];
                    }
                    if (L > MAX_MSG) {
                        ln[MAX_MSG] = '\n';
                        ln[MAX_MSG + 1] = 0;
                        L = MAX_MSG + 1;
                    }
                    if (ln[L - 1] != '\n') { ln[L] = '\n'; ln[L + 1] = 0; L++; }

                    if (g_bytes > HARD_BYTES && lvl != 'E') goto skip;
                    if (g_bytes > SOFT_BYTES && lvl == 'I') goto skip;
                    if (lvl != 'E' && g_tokens < (double)L + 16.0) goto skip;

                    {
                        char fr[MAX_FRAME + 64];
                        int n = snprintf(fr, sizeof(fr), "L %u %s", g_seq, ln);
                        if (send_all(fr, n) < 0) { do_close(); continue; }
                        if (lvl != 'E') g_tokens -= (double)n;
                        g_seq++;
                    }
                    g_off = ftell(g_lf);
                    state_save();
                }
            }
        }
skip:
        /* 每 60 秒往环形日志里写一行自观测：会随正常日志一起回传，
         * 用于下次复盘 "loop 跑多快 / 发了多少心跳"。
         * 用 /proc/uptime 整秒判间隔，不依赖 gettimeofday/clock_gettime
         * （本机 libc 的两个时间接口都不可靠，实测取到野值）。 */
        if (last_dbg_s < 0) last_dbg_s = up_sec();
        else if (up_sec() - last_dbg_s >= 60) {
            FILE *lf = fopen(LOGFILE, "a");
            if (lf) {
                fprintf(lf, "%lld I logd up=%ld loops=%ld hb=%ld sent=%ld seq=%u rate=%.0f\n",
                        now_ms(), up_sec(), loops, hbs, g_bytes, g_seq, g_rate);
                fclose(lf);
            }
            last_dbg_s = up_sec();
        }
        s1_sleep_ms(120);
    }
    return 0;
}
