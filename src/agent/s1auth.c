/*
 * s1auth — SRun V1 门户认证客户端（无 curl、无 openssl，纯 socket + 自实现哈希）
 *
 * 算法取自本校门户 Portal.js（SRunCGIAuthIntfSvr V1.18 B20220725）：
 *   type=1, n=200, enc_ver=srun_bx1
 *   hmd5    = md5(password + token)
 *   info    = {"username":u,"password":p,"ip":ip,"acid":ac,"enc_ver":"srun_bx1"}
 *   i       = "{SRBX1}" + base64_custom(xxtea(info, sha1(token)))
 *   chksum  = sha1(token+u+token+hmd5+token+ac+token+ip+token+n+token+type+token+i)
 *   GET /cgi-bin/srun_portal?callback=cb&action=login&username=u&password={MD5}hmd5
 *       &ac_id=ac&ip=ip&n=200&type=1&info=i&chksum=chksum
 *
 * 用法:
 *   s1auth -u USER -p PASS [-i IP] [-a AC] [-H HOST] [-m md5|hmac] [-D]
 *   s1auth --selftest
 *
 * 退出码: 0 认证成功（或本机已在线）, 1 失败, 2 参数/网络错误
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>

/* ---------------- MD5 (RFC 1321 精简实现) ---------------- */

typedef struct { uint32_t s[4]; uint64_t n; unsigned char b[64]; } md5_ctx;

static const uint32_t MD5_K[64] = {
 0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
 0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
 0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
 0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
 0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
 0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
 0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
 0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
};
static const int MD5_R[64] = {
 7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
 4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
};

#define ROTL32(x,c) (((x) << (c)) | ((x) >> (32 - (c))))

static void md5_block(md5_ctx *c, const unsigned char *p)
{
    uint32_t a = c->s[0], b = c->s[1], cc = c->s[2], d = c->s[3];
    uint32_t m[16];
    int i;
    for (i = 0; i < 16; i++)
        m[i] = (uint32_t)p[i*4] | ((uint32_t)p[i*4+1] << 8) |
               ((uint32_t)p[i*4+2] << 16) | ((uint32_t)p[i*4+3] << 24);
    for (i = 0; i < 64; i++) {
        uint32_t f; int g;
        if (i < 16)      { f = (b & cc) | (~b & d);      g = i; }
        else if (i < 32) { f = (d & b) | (~d & cc);      g = (5*i + 1) & 15; }
        else if (i < 48) { f = b ^ cc ^ d;               g = (3*i + 5) & 15; }
        else             { f = cc ^ (b | ~d);            g = (7*i) & 15; }
        f = f + a + MD5_K[i] + m[g];
        a = d; d = cc; cc = b;
        b = b + ROTL32(f, MD5_R[i]);
    }
    c->s[0] += a; c->s[1] += b; c->s[2] += cc; c->s[3] += d;
}

static void md5_init(md5_ctx *c)
{
    c->s[0] = 0x67452301; c->s[1] = 0xefcdab89;
    c->s[2] = 0x98badcfe; c->s[3] = 0x10325476;
    c->n = 0;
}

static void md5_update(md5_ctx *c, const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    size_t i = (size_t)(c->n & 63);
    c->n += len;
    if (i) {
        size_t need = 64 - i;
        if (len < need) { memcpy(c->b + i, p, len); return; }
        memcpy(c->b + i, p, need);
        md5_block(c, c->b);
        p += need; len -= need;
    }
    while (len >= 64) { md5_block(c, p); p += 64; len -= 64; }
    if (len) memcpy(c->b, p, len);
}

static void md5_final(md5_ctx *c, unsigned char out[16])
{
    uint64_t bits = c->n * 8;
    unsigned char pad[72];
    size_t i = (size_t)(c->n & 63), pl;
    int k;
    pad[0] = 0x80;
    pl = (i < 56) ? (56 - i) : (120 - i);
    memset(pad + 1, 0, pl - 1);
    for (k = 0; k < 8; k++) pad[pl + k] = (unsigned char)(bits >> (8*k));
    md5_update(c, pad, pl + 8);
    for (k = 0; k < 4; k++) {
        out[k*4]   = (unsigned char)(c->s[k]);
        out[k*4+1] = (unsigned char)(c->s[k] >> 8);
        out[k*4+2] = (unsigned char)(c->s[k] >> 16);
        out[k*4+3] = (unsigned char)(c->s[k] >> 24);
    }
}

static void hex32(const unsigned char *d, int n, char *out)
{
    static const char H[] = "0123456789abcdef";
    int i;
    for (i = 0; i < n; i++) { out[i*2] = H[d[i] >> 4]; out[i*2+1] = H[d[i] & 15]; }
    out[n*2] = 0;
}

static void md5_hex(const void *data, size_t len, char out[33])
{
    md5_ctx c; unsigned char d[16];
    md5_init(&c); md5_update(&c, data, len); md5_final(&c, d);
    hex32(d, 16, out);
}

/* ---------------- SHA1 ---------------- */

typedef struct { uint32_t s[5]; uint64_t n; unsigned char b[64]; } sha1_ctx;

static void sha1_block(sha1_ctx *c, const unsigned char *p)
{
    uint32_t w[80], a, b, cc, d, e, f, k, t;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
               ((uint32_t)p[i*4+2] << 8) | (uint32_t)p[i*4+3];
    for (i = 16; i < 80; i++)
        w[i] = ROTL32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    a = c->s[0]; b = c->s[1]; cc = c->s[2]; d = c->s[3]; e = c->s[4];
    for (i = 0; i < 80; i++) {
        if (i < 20)      { f = (b & cc) | (~b & d);          k = 0x5a827999; }
        else if (i < 40) { f = b ^ cc ^ d;                   k = 0x6ed9eba1; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8f1bbcdc; }
        else             { f = b ^ cc ^ d;                   k = 0xca62c1d6; }
        t = ROTL32(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = ROTL32(b, 30); b = a; a = t;
    }
    c->s[0] += a; c->s[1] += b; c->s[2] += cc; c->s[3] += d; c->s[4] += e;
}

static void sha1_init(sha1_ctx *c)
{
    c->s[0] = 0x67452301; c->s[1] = 0xefcdab89; c->s[2] = 0x98badcfe;
    c->s[3] = 0x10325476; c->s[4] = 0xc3d2e1f0; c->n = 0;
}

static void sha1_update(sha1_ctx *c, const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    size_t i = (size_t)(c->n & 63);
    c->n += len;
    if (i) {
        size_t need = 64 - i;
        if (len < need) { memcpy(c->b + i, p, len); return; }
        memcpy(c->b + i, p, need);
        sha1_block(c, c->b);
        p += need; len -= need;
    }
    while (len >= 64) { sha1_block(c, p); p += 64; len -= 64; }
    if (len) memcpy(c->b, p, len);
}

static void sha1_final(sha1_ctx *c, unsigned char out[20])
{
    uint64_t bits = c->n * 8;
    unsigned char pad[72];
    size_t i = (size_t)(c->n & 63), pl;
    int k;
    pad[0] = 0x80;
    pl = (i < 56) ? (56 - i) : (120 - i);
    memset(pad + 1, 0, pl - 1);
    for (k = 0; k < 8; k++) pad[pl + k] = (unsigned char)(bits >> (56 - 8*k));
    sha1_update(c, pad, pl + 8);
    for (k = 0; k < 20; k++)
        out[k] = (unsigned char)(c->s[k/4] >> (24 - 8*(k%4)));
}

static void sha1_hex(const void *data, size_t len, char out[41])
{
    sha1_ctx c; unsigned char d[20];
    sha1_init(&c); sha1_update(&c, data, len); sha1_final(&c, d);
    hex32(d, 20, out);
}

/* ---------------- 自定义 base64 ---------------- */

static const char B64_ALPHA[] =
    "LVoJPiCN2R8G90yg+hmFHuacZ1OWMnrsSTXkYpUq/3dlbfKwv6xztjI7DeBE45QA";

static char *b64_encode(const unsigned char *in, int len)
{
    int n = (len + 2) / 3 * 4;
    char *out = (char *)malloc((size_t)n + 1);
    int i, o = 0;
    if (!out) return NULL;
    for (i = 0; i < len; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16);
        if (i + 1 < len) v |= ((uint32_t)in[i+1] << 8);
        if (i + 2 < len) v |= (uint32_t)in[i+2];
        out[o++] = B64_ALPHA[(v >> 18) & 63];
        out[o++] = B64_ALPHA[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? B64_ALPHA[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < len) ? B64_ALPHA[v & 63] : '=';
    }
    out[o] = 0;
    return out;
}

/* ---------------- XXTEA（与 Portal.js 完全一致） ----------------
 * s(str, true) 会额外追加原文字节长度为最后一个 word；
 * l(v, false) 不做截断，全部 word 按小端输出。
 */

static uint32_t *s2w(const char *str, int len, int append_len, int *nw)
{
    int words = (len + 3) / 4;
    int total = words + (append_len ? 1 : 0);
    uint32_t *v = (uint32_t *)calloc((size_t)total, sizeof(uint32_t));
    int i;
    if (!v) return NULL;
    for (i = 0; i < len; i++)
        v[i >> 2] |= ((uint32_t)(unsigned char)str[i]) << (8 * (i & 3));
    if (append_len) v[words] = (uint32_t)len;
    *nw = total;
    return v;
}

static unsigned char *w2s(const uint32_t *v, int nw, int *outlen)
{
    unsigned char *out = (unsigned char *)malloc((size_t)nw * 4);
    int i;
    if (!out) return NULL;
    for (i = 0; i < nw; i++) {
        out[i*4]   = (unsigned char)(v[i]);
        out[i*4+1] = (unsigned char)(v[i] >> 8);
        out[i*4+2] = (unsigned char)(v[i] >> 16);
        out[i*4+3] = (unsigned char)(v[i] >> 24);
    }
    *outlen = nw * 4;
    return out;
}

static unsigned char *xxtea_encrypt(const char *str, int len,
                                    const char *key, int *outlen)
{
    int nw, kn, i, q, p, n;
    uint32_t *v, *k, z, y, sum = 0, delta = 0x9E3779B9u, e, m;

    v = s2w(str, len, 1, &nw);
    k = s2w(key, (int)strlen(key), 0, &kn);
    if (!v || !k) { free(v); free(k); return NULL; }
    if (kn < 4) {                       /* JS: if (k.length < 4) k.length = 4 */
        uint32_t *nk = (uint32_t *)calloc(4, sizeof(uint32_t));
        memcpy(nk, k, (size_t)kn * sizeof(uint32_t));
        free(k); k = nk; kn = 4;
    }

    n = nw - 1;
    z = v[n]; y = v[0];
    q = 6 + 52 / (n + 1);
    while (q-- > 0) {
        sum += delta;
        e = (sum >> 2) & 3;
        for (p = 0; p < n; p++) {
            y = v[p + 1];
            m  = (z >> 5 ^ y << 2);
            m += ((y >> 3 ^ z << 4) ^ (sum ^ y));
            m += (k[(p & 3) ^ e] ^ z);
            z = v[p] = v[p] + m;
        }
        y = v[0];
        m  = (z >> 5 ^ y << 2);
        m += ((y >> 3 ^ z << 4) ^ (sum ^ y));
        m += (k[(n & 3) ^ e] ^ z);
        z = v[n] = v[n] + m;
    }

    {
        unsigned char *out = w2s(v, nw, outlen);
        free(v); free(k);
        return out;
    }
}

/* ---------------- URL 编码 ---------------- */

static char *urlenc(const char *s)
{
    size_t i, n = strlen(s);
    char *out = (char *)malloc(n * 3 + 1);
    char *o = out;
    if (!out) return NULL;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            *o++ = (char)c;
        } else if (c == ' ') {
            *o++ = '+';
        } else {
            static const char H[] = "0123456789ABCDEF";
            *o++ = '%'; *o++ = H[c >> 4]; *o++ = H[c & 15];
        }
    }
    *o = 0;
    return out;
}

/* ---------------- HTTP ---------------- */

static char *http_get(const char *host, int port, const char *path, int *rc)
{
    int fd, n, cap = 8192, len = 0;
    struct sockaddr_in sa;
    char req[4096];
    char *buf;

    *rc = -1;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NULL;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    if (inet_aton(host, &sa.sin_addr) == 0) { close(fd); return NULL; }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(fd); return NULL; }

    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: s1auth/1.0\r\n"
             "Accept: */*\r\nConnection: close\r\n\r\n", path, host);
    if (write(fd, req, strlen(req)) < 0) { close(fd); return NULL; }

    buf = (char *)malloc((size_t)cap);
    if (!buf) { close(fd); return NULL; }
    while ((n = (int)read(fd, buf + len, (size_t)(cap - len - 1))) > 0) {
        len += n;
        if (cap - len - 1 < 1024) {
            char *nb = (char *)realloc(buf, (size_t)(cap * 2));
            if (!nb) break;
            buf = nb; cap *= 2;
        }
    }
    close(fd);
    buf[len] = 0;
    *rc = 0;
    return buf;
}

/* 从 JSON/JSONP 里取字符串或整数，够用即可（不引第三方库）。 */
static int json_int(const char *js, const char *key, int *out)
{
    char pat[64];
    const char *p;
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    p = strstr(js, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ') p++;
    *out = atoi(p);
    return 0;
}

static int json_str(const char *js, const char *key, char *out, int max)
{
    char pat[64];
    const char *p, *q;
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    p = strstr(js, pat);
    if (!p) return -1;
    p += strlen(pat);
    q = strchr(p, '"');
    if (!q) return -1;
    if ((int)(q - p) >= max) return -1;
    memcpy(out, p, (size_t)(q - p));
    out[q - p] = 0;
    return 0;
}

/* ---------------- 取 eth0 的 IPv4 ---------------- */

static int iface_ip(const char *name, char *out, int max)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr;
    if (fd < 0) return -1;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", name);
    if (ioctl(fd, SIOCGIFADDR, &ifr) < 0) { close(fd); return -1; }
    {
        struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
        snprintf(out, (size_t)max, "%s", inet_ntoa(sin->sin_addr));
    }
    close(fd);
    return 0;
}

/* ---------------- 主流程 ---------------- */

static void print_hex(const char *tag, const unsigned char *d, int n)
{
    int i;
    printf("%s", tag);
    for (i = 0; i < n; i++) printf("%02x", d[i]);
    printf("\n");
}

static int selftest(void)
{
    char h[64];
    int len, i;
    unsigned char *ct;
    char *b64;

    md5_hex("abc", 3, h);
    printf("md5(abc)           = %s\n", h);
    printf("  expect           = 900150983cd24fb0d6963f7d28e17f72\n");
    sha1_hex("abc", 3, h);
    printf("sha1(abc)          = %s\n", h);
    printf("  expect           = a9993e364706816aba3e25717850c26c9cd0d89d\n");
    md5_hex("", 0, h);
    printf("md5(\"\")            = %s\n", h);
    printf("  expect           = d41d8cd98f00b204e9800998ecf8427e\n");

    ct = xxtea_encrypt("{\"a\":1}", 7, "0123456789abcdef0123456789abcdef01234567", &len);
    if (ct) {
        print_hex("xxtea(len=7)       = ", ct, len);
        b64 = b64_encode(ct, len);
        printf("b64                = %s\n", b64 ? b64 : "(null)");
        free(b64); free(ct);
    } else {
        printf("xxtea failed\n");
    }
    (void)i;
    return 0;
}

/* 读 KEY=VALUE 形式的配置文件（忽略注释/空行/引号/export 前缀） */
static int load_cfg(const char *path, char *user, size_t us, char *pass, size_t ps,
                    char *ip, size_t is, char *host, size_t hs, int *ac)
{
    FILE *f = fopen(path, "r");
    char line[256];
    int got = 0;
    if (!f) return -1;
    while (fgets(line, sizeof(line), f)) {
        char *p = line, *eq, *key, *val, *q;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || !*p) continue;
        if (!strncmp(p, "export ", 7)) p += 7;
        eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        key = p;
        val = eq + 1;
        for (q = key + strlen(key); q > key && (q[-1] == ' ' || q[-1] == '\t'); q--) q[-1] = 0;
        while (*val == ' ' || *val == '\t') val++;
        if (*val == '\'' || *val == '"') {
            char qc = *val++;
            q = strchr(val, qc);
            if (q) *q = 0;
        }
        q = val + strlen(val);
        while (q > val && (q[-1] == '\n' || q[-1] == '\r' || q[-1] == ' ')) q[-1] = 0;
        if (!strcmp(key, "CAMPUS_USER") || !strcmp(key, "USERNAME") || !strcmp(key, "user")) {
            snprintf(user, us, "%s", val); got++;
        } else if (!strcmp(key, "CAMPUS_PASS") || !strcmp(key, "PASSWORD") || !strcmp(key, "pass")) {
            snprintf(pass, ps, "%s", val); got++;
        } else if (!strcmp(key, "CAMPUS_IP") || !strcmp(key, "ip")) {
            snprintf(ip, is, "%s", val);
        } else if (!strcmp(key, "CAMPUS_PORTAL") || !strcmp(key, "CAMPUS_HOST") || !strcmp(key, "HOST") || !strcmp(key, "host")) {
            snprintf(host, hs, "%s", val);
        } else if (!strcmp(key, "CAMPUS_AC") || !strcmp(key, "ac_id")) {
            *ac = atoi(val);
        }
    }
    fclose(f);
    return got;
}

int main(int argc, char **argv)
{
    /* host 的默认值只是占位；真实门户地址用 -H 或配置里的 CAMPUS_PORTAL 传入 */
    char user[64] = "", pass[64] = "", ip[32] = "", host[32] = "10.0.0.1";
    char given_token[256] = "";
    const char *cfg = NULL;
    int ac = 2, n = 200, type = 1, verbose = 0, dry = 0, i;
    /* 默认 hmac：本门户的 md5(password, token) 实为 HMAC-MD5(key=token, msg=password) */
    const char *mode = "hmac";
    char *challenge = NULL, *path = NULL, *info = NULL, *url = NULL;
    char hmd5[40], chksum[48], token_sha[48];
    char *ip_param = NULL;
    int rc = 0, ecode = 0, len = 0;
    unsigned char *ct = NULL;
    char *info_b64 = NULL;
    char joinbuf[1024];

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--selftest")) return selftest();
        else if (!strcmp(argv[i], "-u") && i+1 < argc) snprintf(user, sizeof(user), "%s", argv[++i]);
        else if (!strcmp(argv[i], "-p") && i+1 < argc) snprintf(pass, sizeof(pass), "%s", argv[++i]);
        else if (!strcmp(argv[i], "-i") && i+1 < argc) snprintf(ip, sizeof(ip), "%s", argv[++i]);
        else if (!strcmp(argv[i], "-a") && i+1 < argc) ac = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-H") && i+1 < argc) snprintf(host, sizeof(host), "%s", argv[++i]);
        else if (!strcmp(argv[i], "-m") && i+1 < argc) mode = argv[++i];
        else if (!strcmp(argv[i], "-c") && i+1 < argc) cfg = argv[++i];
        else if (!strcmp(argv[i], "-t") && i+1 < argc) snprintf(given_token, sizeof(given_token), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--dump")) dry = 1;
        else if (!strcmp(argv[i], "-D")) verbose = 1;
        else { fprintf(stderr, "unknown arg %s\n", argv[i]); return 2; }
    }
    if (cfg && load_cfg(cfg, user, sizeof(user), pass, sizeof(pass), ip, sizeof(ip), host, sizeof(host), &ac) < 0) {
        fprintf(stderr, "cannot read %s\n", cfg); return 2;
    }
    if (!user[0] || !pass[0]) { fprintf(stderr, "-u/-p or -c file required\n"); return 2; }
    if (!ip[0] && iface_ip("eth0", ip, sizeof(ip)) < 0) {
        fprintf(stderr, "no ip: pass -i\n"); return 2;
    }

    /* 1) token */
    if (given_token[0]) {
        challenge = strdup(given_token);
    } else {
        char *ep, *eu;
        ep = urlenc(ip);
        eu = urlenc(user);
        path = (char *)malloc(strlen(ep) + strlen(eu) + 128);
        sprintf(path, "/cgi-bin/get_challenge?callback=cb&username=%s&ip=%s", eu, ep);
        free(ep); free(eu);
        if (verbose) printf("GET %s\n", path);
        url = http_get(host, 80, path, &rc);
        free(path);
        if (!url) { fprintf(stderr, "get_challenge unreachable (%s)\n", host); return 2; }
        {
            char tok[200];
            if (json_str(url, "challenge", tok, sizeof(tok)) < 0) {
                fprintf(stderr, "no challenge in response:\n%.300s\n", url);
                free(url); return 1;
            }
            challenge = strdup(tok);
            if (verbose) printf("challenge = %s\n", challenge);
        }
        free(url);
    }

    /* 2) hmd5 = md5(pass + token) */
    if (!strcmp(mode, "hmac")) {
        /* 备用：若服务端要求 HMAC-MD5(pass, token)。ipad/opad 手工拼。 */
        unsigned char key[64], ipad[64], opad[64], dig[16];
        int kl = (int)strlen(challenge), j;
        unsigned char inner[64 + 64];
        char tmp[512];
        md5_ctx c;
        memset(key, 0, 64);
        memcpy(key, challenge, (size_t)kl);
        for (j = 0; j < 64; j++) { ipad[j] = key[j] ^ 0x36; opad[j] = key[j] ^ 0x5c; }
        memcpy(inner, ipad, 64);
        memcpy(inner + 64, pass, strlen(pass));
        md5_init(&c); md5_update(&c, inner, 64 + strlen(pass)); md5_final(&c, dig);
        memcpy(inner, opad, 64);
        memcpy(inner + 64, dig, 16);
        md5_init(&c); md5_update(&c, inner, 64 + 16); md5_final(&c, dig);
        hex32(dig, 16, hmd5);
        (void)tmp;
    } else {
        snprintf(joinbuf, sizeof(joinbuf), "%s%s", pass, challenge);
        md5_hex(joinbuf, strlen(joinbuf), hmd5);
    }
    if (verbose) printf("hmd5 = %s\n", hmd5);

    /* 3) info = {SRBX1} base64_custom(xxtea(json, token))
     *    key 是 token 原文（Portal.js: encode(info, token)），不是 sha1(token)
     *    info 里的 password 是明文密码（Portal.js 直接把 userInfo.password 塞进 info），
     *    {MD5}+hmd5 只用于登录 GET 的 password 参数 */
    sha1_hex(challenge, strlen(challenge), token_sha);
    if (verbose) printf("sha1(token) = %s\n", token_sha);
    info = (char *)malloc(strlen(user) + strlen(pass) + strlen(ip) + 272);
    sprintf(info, "{\"username\":\"%s\",\"password\":\"%s\",\"ip\":\"%s\","
                  "\"acid\":\"%d\",\"enc_ver\":\"srun_bx1\"}", user, pass, ip, ac);
    if (verbose) printf("info json = %s\n", info);
    ct = xxtea_encrypt(info, (int)strlen(info), challenge, &len);
    if (!ct) { fprintf(stderr, "xxtea failed\n"); return 2; }
    info_b64 = b64_encode(ct, len);
    if (!info_b64) { fprintf(stderr, "b64 failed\n"); return 2; }
    free(ct);
    {
        char *wrapped = (char *)malloc(strlen(info_b64) + 10);
        sprintf(wrapped, "{SRBX1}%s", info_b64);
        free(info_b64);
        info_b64 = wrapped;
    }
    if (verbose) printf("info param = %.120s...\n", info_b64);

    /* 4) chksum = sha1(token+u+token+hmd5+token+ac+token+ip+token+n+token+type+token+i) */
    {
        char *big = (char *)malloc(strlen(challenge) * 7 + strlen(info_b64) + 256);
        sprintf(big, "%s%s%s%s%s%d%s%s%s%d%s%d%s%s",
                challenge, user, challenge, hmd5, challenge, ac, challenge, ip,
                challenge, n, challenge, type, challenge, info_b64);
        sha1_hex(big, strlen(big), chksum);
        free(big);
    }
    if (verbose) printf("chksum = %s\n", chksum);

    if (dry) {
        printf("hmd5=%s\nsha1token=%s\ninfo=%s\ninfo_param=%s\nchksum=%s\n",
               hmd5, token_sha, info, info_b64, chksum);
        return 0;
    }

    /* 5) login */
    {
        char *eu = urlenc(user), *ei = urlenc(info_b64), *ep = urlenc(ip);
        char *ec = urlenc(chksum);
        path = (char *)malloc(strlen(ei) + strlen(eu) + strlen(ep) + 512);
        sprintf(path,
                "/cgi-bin/srun_portal?callback=cb&action=login&username=%s"
                "&password={MD5}%s&ac_id=%d&ip=%s&n=%d&type=%d&chksum=%s&info=%s",
                eu, hmd5, ac, ep, n, type, ec, ei);
        free(eu); free(ei); free(ep); free(ec);
    }
    if (verbose) printf("\nGET %s\n\n", path);
    url = http_get(host, 80, path, &rc);
    free(path);
    if (!url) { fprintf(stderr, "login unreachable\n"); return 2; }

    if (verbose) printf("response: %.400s\n", url);
    {
        char err[128] = "", suc[128] = "";
        int e = -1;
        json_int(url, "ecode", &e);
        json_str(url, "error", err, sizeof(err));
        json_str(url, "suc_msg", suc, sizeof(suc));
        ecode = e;
        /* ecode==0 不等于成功：auth_info_error 时 ecode 也是 0，必须同时看 error */
        if ((e == 0 && (!err[0] || !strcmp(err, "ok"))) ||
            strstr(url, "ip_already_online_error") || strstr(suc, "success")) {
            printf("AUTH ok ecode=%d suc_msg=%s\n", e, suc);
            rc = 0;
        } else {
            printf("AUTH fail ecode=%d error=%s res=%s\n", e,
                   err[0] ? err : "(none)",
                   strstr(url, "auth_info_error") ? "auth_info_error" : "-");
            rc = 1;
        }
    }
    free(url);
    return rc;
}
