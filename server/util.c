// bros35-server: the log, time, dice and the little cryptography the protocols need (see srv.h).
#include "srv.h"

#include <ctype.h>

#include <dirent.h>
#include <math.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <bcrypt.h>
#include <direct.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <limits.h>
#endif

// ---------------------------------------------------------------- time
uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
void sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

// ---------------------------------------------------------------- the log
static pthread_mutex_t g_log_lk = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_log;
static uint64_t g_t0;
static size_t g_log_bytes;
#define LOG_FILE_MAX (64u << 20)  // (a long-running server starts a new file past this)
#define LOGS_KEPT 10

const char *exe_dir(void) {
    static char dir[1024];
    if (dir[0]) return dir;
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, dir, sizeof dir - 1);
    dir[n] = 0;
#else
    ssize_t n = readlink("/proc/self/exe", dir, sizeof dir - 1);
    dir[n > 0 ? n : 0] = 0;
#endif
    char *slash = strrchr(dir, '/');
#ifdef _WIN32
    char *bs = strrchr(dir, '\\');
    if (!slash || (bs && bs > slash)) slash = bs;
#endif
    if (slash) *slash = 0;
    else snprintf(dir, sizeof dir, ".");
    return dir;
}

void make_dir(const char *path) {
#ifdef _WIN32
    _mkdir(path);
#else
    mkdir(path, 0755);
#endif
}

static void local_tm(time_t t, struct tm *out) {
#ifdef _WIN32
    localtime_s(out, &t);
#else
    localtime_r(&t, out);
#endif
}

// a new log file in logs/ (keeping the newest LOGS_KEPT, this one included); the lock held
static void log_new_file(void) {
    char dir[1100];
    snprintf(dir, sizeof dir, "%s/logs", exe_dir());
    make_dir(dir);
    for (;;) {  // (the oldest go: names sort by date)
        DIR *d = opendir(dir);
        if (!d) break;
        int count = 0;
        char oldest[256] = "";
        struct dirent *e;
        while ((e = readdir(d))) {
            if (strncmp(e->d_name, "bros35-server-", 14) || !strstr(e->d_name, ".log")) continue;
            count++;
            if (!oldest[0] || strcmp(e->d_name, oldest) < 0) snprintf(oldest, sizeof oldest, "%s", e->d_name);
        }
        closedir(d);
        if (count < LOGS_KEPT || !oldest[0]) break;
        char path[1400];
        snprintf(path, sizeof path, "%s/%s", dir, oldest);
        if (remove(path)) break;
    }
    struct tm lt;
    local_tm(time(NULL), &lt);
    char path[1400];
    snprintf(path, sizeof path, "%s/bros35-server-%04d%02d%02d-%02d%02d%02d.log", dir, lt.tm_year + 1900, lt.tm_mon + 1,
             lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
    if (g_log) fclose(g_log);
    g_log = fopen(path, "w");
    g_log_bytes = 0;
}

void log_open(void) {
    pthread_mutex_lock(&g_log_lk);
    if (!g_t0) g_t0 = mono_ms();
    log_new_file();
    bool ok = g_log != NULL;
    pthread_mutex_unlock(&g_log_lk);
    if (!ok) LOG("[server] couldn't open a log file in %s/logs: the console only\n", exe_dir());
}

void srv_log(const char *fmt, ...) {
    char msg[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t len = strlen(msg);
    if (!len || msg[len - 1] != '\n') {
        if (len + 1 >= sizeof msg) len = sizeof msg - 2;
        msg[len++] = '\n', msg[len] = 0;
    }
    if (g_cfg.log_line) {  // (inside the game: its log, which has the times)
        g_cfg.log_line(msg);
        return;
    }
    pthread_mutex_lock(&g_log_lk);
    if (!g_t0) g_t0 = mono_ms();
    uint64_t up = mono_ms() - g_t0;
    struct tm lt;
    local_tm(time(NULL), &lt);
    char pre[48];
    int pl = snprintf(pre, sizeof pre, "%02d:%02d:%02d %7llu.%03llu ", lt.tm_hour, lt.tm_min, lt.tm_sec,
                      (unsigned long long)(up / 1000), (unsigned long long)(up % 1000));
    fputs(pre, stdout);
    fputs(msg, stdout);
    fflush(stdout);
    if (g_log) {
        fputs(pre, g_log);
        fputs(msg, g_log);
        fflush(g_log);
        g_log_bytes += (size_t)pl + len;
        if (g_log_bytes > LOG_FILE_MAX) {
            fputs("(this log is full: the server goes on in a new file)\n", g_log);
            log_new_file();
        }
    }
    pthread_mutex_unlock(&g_log_lk);
}

// ---------------------------------------------------------------- randomness
void rand_bytes(void *out, size_t n) {
#ifdef _WIN32
    if (BCryptGenRandom(NULL, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) return;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < n) {
            ssize_t k = read(fd, (uint8_t *)out + got, n - got);
            if (k <= 0) break;
            got += (size_t)k;
        }
        close(fd);
        if (got == n) return;
    }
#endif
    LOG("[server] the system's random numbers aren't available\n");
    abort();
}

// The dice (splitmix64): one state for every thread, seeded from the system once
static _Atomic uint64_t g_rng;
static pthread_once_t g_rng_once = PTHREAD_ONCE_INIT;
static void rng_seed(void) {
    uint64_t s;
    rand_bytes(&s, sizeof s);
    g_rng = s;
}
void rnd_seed(uint64_t seed) {
    pthread_once(&g_rng_once, rng_seed);
    g_rng = seed;
}
uint32_t rnd(void) {
    pthread_once(&g_rng_once, rng_seed);
    uint64_t z = atomic_fetch_add(&g_rng, 0x9E3779B97F4A7C15ull) + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return (uint32_t)((z ^ (z >> 31)) >> 32);
}
int rnd_in(int lo, int hi) { return hi > lo ? lo + (int)(rnd() % (uint32_t)(hi - lo + 1)) : lo; }
bool chance(int percent) { return (int)(rnd() % 100) < percent; }

// ---------------------------------------------------------------- SHA-1 (the WebSocket handshake)
static uint32_t rol(uint32_t x, int n) { return x << n | x >> (32 - n); }
void sha1(const void *data, size_t n, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    const uint8_t *p = data;
    uint64_t bits = (uint64_t)n * 8;
    size_t total = ((n + 8) / 64 + 1) * 64;  // (the message, 0x80, zeros, the 64-bit length)
    for (size_t off = 0; off < total; off += 64) {
        uint8_t blk[64];
        for (int i = 0; i < 64; i++) {
            size_t k = off + (size_t)i;
            blk[i] = k < n ? p[k] : k == n ? 0x80 : 0;
        }
        if (off + 64 == total)
            for (int i = 0; i < 8; i++) blk[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)blk[4 * i] << 24 | (uint32_t)blk[4 * i + 1] << 16 | (uint32_t)blk[4 * i + 2] << 8 | blk[4 * i + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
            else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
            else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
            else f = b ^ c ^ d, k = 0xCA62C1D6;
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d, d = c, c = rol(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    for (int i = 0; i < 20; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}

// ---------------------------------------------------------------- MD5, HMAC-MD5, RC4 (the login ticket: Kerberos)
static uint32_t g_md5_k[64];
static pthread_once_t g_md5_once = PTHREAD_ONCE_INIT;
static void md5_init(void) {  // (RFC 1321: K[i] = floor(2^32 * |sin(i + 1)|))
    for (int i = 0; i < 64; i++) g_md5_k[i] = (uint32_t)(fabs(sin((double)(i + 1))) * 4294967296.0);
}
static void md5(const uint8_t *p, size_t n, uint8_t out[16]) {
    static const int s[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                              14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                              4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    pthread_once(&g_md5_once, md5_init);
    uint32_t h[4] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476};
    uint64_t bits = (uint64_t)n * 8;
    size_t total = ((n + 8) / 64 + 1) * 64;
    for (size_t off = 0; off < total; off += 64) {
        uint8_t blk[64];
        for (int i = 0; i < 64; i++) {
            size_t k = off + (size_t)i;
            blk[i] = k < n ? p[k] : k == n ? 0x80 : 0;
        }
        if (off + 64 == total)
            for (int i = 0; i < 8; i++) blk[56 + i] = (uint8_t)(bits >> (8 * i));
        uint32_t m[16];
        for (int i = 0; i < 16; i++) m[i] = rd32(blk + 4 * i);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 64; i++) {
            uint32_t f;
            int g;
            if (i < 16) f = (b & c) | (~b & d), g = i;
            else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
            else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) % 16;
            else f = c ^ (b | ~d), g = (7 * i) % 16;
            f += a + g_md5_k[i] + m[g];
            a = d, d = c, c = b, b += rol(f, s[i]);
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d;
    }
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)(h[i / 4] >> (8 * (i % 4)));
}
void hmac_md5(const uint8_t *key, size_t kl, const uint8_t *d, size_t n, uint8_t out[16]) {
    uint8_t k[64] = {0};
    if (kl > 64) md5(key, kl, k);
    else memcpy(k, key, kl);
    uint8_t *buf = malloc(64 + (n > 16 ? n : 16));
    for (int i = 0; i < 64; i++) buf[i] = k[i] ^ 0x36;
    memcpy(buf + 64, d, n);
    uint8_t inner[16];
    md5(buf, 64 + n, inner);
    for (int i = 0; i < 64; i++) buf[i] = k[i] ^ 0x5C;
    memcpy(buf + 64, inner, 16);
    md5(buf, 64 + 16, out);
    free(buf);
}
void rc4(const uint8_t *key, size_t kl, uint8_t *d, size_t n) {
    uint8_t s[256];
    for (int i = 0; i < 256; i++) s[i] = (uint8_t)i;
    for (int i = 0, j = 0; i < 256; i++) {
        j = (j + s[i] + key[i % kl]) & 255;
        uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
    }
    for (size_t k = 0, i = 0, j = 0; k < n; k++) {
        i = (i + 1) & 255, j = (j + s[i]) & 255;
        uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
        d[k] ^= s[(s[i] + s[j]) & 255];
    }
}

// ---------------------------------------------------------------- base64 (url: the URL-safe alphabet, no padding)
size_t base64(const uint8_t *in, size_t n, char *out, size_t outn, bool url) {
    const char *t = url ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
                        : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t k = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        int chars = i + 2 < n ? 4 : i + 1 < n ? 3 : 2;
        for (int c = 0; c < 4; c++) {
            if (k + 1 >= outn) break;
            if (c < chars) out[k++] = t[v >> (18 - 6 * c) & 63];
            else if (!url) out[k++] = '=';
        }
    }
    if (outn) out[k < outn ? k : outn - 1] = 0;
    return k;
}

// ---------------------------------------------------------------- (--selftest: the published test vectors)
static bool hex_is(const uint8_t *b, size_t n, const char *hex) {
    char s[129];
    for (size_t i = 0; i < n; i++) snprintf(s + 2 * i, 3, "%02x", b[i]);
    return !strcmp(s, hex);
}
bool crypto_selftest(void) {
    uint8_t h[20];
    bool ok = true;
    sha1("abc", 3, h);
    ok &= hex_is(h, 20, "a9993e364706816aba3e25717850c26c9cd0d89d");
    md5((const uint8_t *)"", 0, h);
    ok &= hex_is(h, 16, "d41d8cd98f00b204e9800998ecf8427e");
    md5((const uint8_t *)"The quick brown fox jumps over the lazy dog", 43, h);
    ok &= hex_is(h, 16, "9e107d9d372bb6826bd81d3542a419d6");
    uint8_t key[16];
    memset(key, 0x0b, sizeof key);
    hmac_md5(key, sizeof key, (const uint8_t *)"Hi There", 8, h);  // (RFC 2104)
    ok &= hex_is(h, 16, "9294727a3638bb1c13f48ef8158bfc9d");
    char acc[64];  // (RFC 6455's example handshake)
    const char *cat = "dGhlIHNhbXBsZSBub25jZQ==258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    sha1(cat, strlen(cat), h);
    base64(h, 20, acc, sizeof acc, false);
    ok &= !strcmp(acc, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    uint8_t r[5] = {'P', 'l', 'a', 'i', 'n'};  // (RC4: key "Key", "Plaintext" -> bbf316e8d940af0ad3)
    rc4((const uint8_t *)"Key", 3, r, 5);
    ok &= hex_is(r, 5, "bbf316e8d9");
    return ok;
}

// (server.h) 0xB2 followed by 32 bits of the id's SHA-1: apart from the numbers logins without an id get (0xB1...) and
// the bots' (0xB0535...). The id stays secret: the number doesn't give it away, so nobody plays as someone else.
uint64_t pid_of_id(const char *id) {
    if (!id) return 0;
    for (int i = 0; i < 32; i++)
        if (!isxdigit((unsigned char)id[i])) return 0;
    if (isxdigit((unsigned char)id[32])) return 0;
    uint8_t h[20];
    sha1(id, 32, h);
    return 0xB200000000ull | (uint64_t)h[0] << 24 | (uint64_t)h[1] << 16 | (uint64_t)h[2] << 8 | h[3];
}
