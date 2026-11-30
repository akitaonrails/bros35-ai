// .nup game packages (nup.h). Written from the format's SPEC.md (v1.0-draft): little-endian, a 0x80-byte superblock,
// the table of contents (TOC) after it - packages, directories, files, the children array, the string pool - and the
// blob region with each file's extent (raw, or one zstd frame holding the whole file).
//
// As the spec's reader rules say: the TOC is trusted only after its SHA-256 matches, every offset and size is checked
// against the file, unknown codecs / package kinds / superblock flags are refused, and file names are labels, never
// paths: each must be a plain name (no separators, no "." or "..", nothing Windows can't name), so nothing is written
// outside the folders Setup gives. Each file's content is checked against its SHA-256 as it's written.
#include "nup.h"

#include "platform.h"  // (Windows: POSIX mkdir)

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef HAVE_ZSTD  // (Makefile: zstd linked in; without it only unpacked files are read)
#include <zstd.h>
#endif

#ifdef _WIN32
#define fseek64 _fseeki64
#define ftell64 _ftelli64
#else
#define fseek64 fseeko
#define ftell64 ftello
#endif

// ------------------------------------------------------------------ SHA-256 (FIPS 180-4)
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t n; } Sha256;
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
static void sha_block(Sha256 *s, const uint8_t *p) {
    uint32_t w[64], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e, s->h[5] += f, s->h[6] += g, s->h[7] += h;
}
static void sha_init(Sha256 *s) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof iv);
    s->len = 0, s->n = 0;
}
static void sha_add(Sha256 *s, const void *data, size_t n) {
    const uint8_t *p = data;
    s->len += n;
    if (s->n) {
        size_t k = 64 - s->n < n ? 64 - s->n : n;
        memcpy(s->buf + s->n, p, k);
        s->n += k, p += k, n -= k;
        if (s->n == 64) sha_block(s, s->buf), s->n = 0;
    }
    for (; n >= 64; p += 64, n -= 64) sha_block(s, p);
    if (n) memcpy(s->buf, p, n), s->n = n;
}
static void sha_end(Sha256 *s, uint8_t out[32]) {
    uint64_t bits = s->len * 8;
    uint8_t pad[72] = {0x80};
    size_t k = (s->n < 56 ? 56 : 120) - s->n;
    for (int i = 0; i < 8; i++) pad[k + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_add(s, pad, k + 8);
    for (int i = 0; i < 8; i++)
        out[i * 4] = (uint8_t)(s->h[i] >> 24), out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16), out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8),
        out[i * 4 + 3] = (uint8_t)s->h[i];
}

// ------------------------------------------------------------------ the package
enum { KIND_BASE = 0, KIND_UPDATE = 1, KIND_ADDON = 2, KIND_MAX_KNOWN = 4 };
enum { TREE_EXEFS = 0, TREE_ROMFS = 1 };
#define NONE 0xFFFFFFFFu

typedef struct { uint64_t title_id; uint32_t root, exefs, romfs, version; uint8_t kind, flags; } Package;
typedef struct { uint32_t name_off, name_len, first, count; } DirRec;
typedef struct { uint32_t name_off, name_len; uint64_t size, off, stored; uint8_t sha[32]; uint8_t codec; } FileRec;
typedef struct { int tree, layer; uint32_t file; char *path; } Entry;  // (path: relative, '/'-separated)

struct NupGame {
    FILE *f;
    uint64_t file_size, blob_off;
    uint8_t *toc;
    uint64_t toc_size, pool_off, pool_size;
    uint32_t ndirs, nfiles, npk, nchild;
    uint64_t child_off;
    DirRec *dirs;
    FileRec *files;
    Package *pk;
    Entry *e;
    int ne, nexefs, nromfs;
    uint64_t romfs_bytes;
    char summary[200];
};

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

#define FAIL(...) do { snprintf(why, why_size, __VA_ARGS__); goto fail; } while (0)

// A name as a file or folder may have it: never a path (SPEC.md 6.1.5), nothing Windows refuses
static bool name_ok(const char *s, uint32_t n) {
    if (!n || n > 255 || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.')) return false;
    for (uint32_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < 0x20 || strchr("/\\:*?\"<>|", ch)) return false;
    }
    if (s[n - 1] == ' ' || s[n - 1] == '.') return false;
    static const char *const dev[] = {"CON", "PRN", "AUX", "NUL", "COM", "LPT"};
    for (int i = 0; i < 6; i++) {
        size_t dl = strlen(dev[i]), stem = dl + (i >= 4);
        if (n < stem) continue;
        bool same = true;
        for (size_t k = 0; k < dl; k++) same &= (s[k] & ~0x20) == dev[i][k];
        if (same && i >= 4) same = s[dl] >= '1' && s[dl] <= '9';
        if (same && (n == stem || s[stem] == '.')) return false;
    }
    return true;
}

static int add_entry(NupGame *g, int *cap, int tree, int layer, uint32_t file, const char *path) {
    if (g->ne == *cap) {
        *cap = *cap ? *cap * 2 : 1024;
        Entry *n = realloc(g->e, (size_t)*cap * sizeof *n);
        if (!n) return -1;
        g->e = n;
    }
    char *p = strdup(path);
    if (!p) return -1;
    g->e[g->ne++] = (Entry){tree, layer, file, p};
    return 0;
}

// A package's tree below dir: its files, by path. -1: a broken tree (a loop, too deep, a bad name).
static int walk(NupGame *g, int *cap, uint32_t dir, int tree, int layer, char *path, size_t len, int depth, uint64_t *budget) {
    if (depth > 64 || dir >= g->ndirs) return -1;
    const DirRec *d = &g->dirs[dir];
    if ((uint64_t)d->first + d->count > g->nchild) return -1;
    for (uint32_t i = 0; i < d->count; i++) {
        if (!(*budget)--) return -1;  // (more nodes than the TOC has: a loop)
        uint32_t node = rd32(g->toc + g->child_off + 4 * ((uint64_t)d->first + i));
        bool is_dir = node < g->ndirs;
        if (!is_dir && node - g->ndirs >= g->nfiles) return -1;
        uint32_t no = is_dir ? g->dirs[node].name_off : g->files[node - g->ndirs].name_off;
        uint32_t nl = is_dir ? g->dirs[node].name_len : g->files[node - g->ndirs].name_len;
        const char *name = (const char *)g->toc + g->pool_off + no;
        if (!name_ok(name, nl) || len + 1 + nl >= 1024) return -1;
        size_t at = len;
        if (len) path[at++] = '/';
        memcpy(path + at, name, nl);
        path[at + nl] = 0;
        int r = is_dir ? walk(g, cap, node, tree, layer, path, at + nl, depth + 1, budget)
                       : add_entry(g, cap, tree, layer, node - g->ndirs, path);
        path[len] = 0;
        if (r < 0) return -1;
    }
    return 0;
}

static int by_place(const void *a, const void *b) {  // tree, path, then layer (the topmost last)
    const Entry *x = a, *y = b;
    if (x->tree != y->tree) return x->tree - y->tree;
    int c = strcmp(x->path, y->path);
    return c ? c : x->layer - y->layer;
}
static int by_version(const void *a, const void *b) {
    const Package *x = *(Package *const *)a, *y = *(Package *const *)b;
    return x->kind != y->kind ? x->kind - y->kind : x->version < y->version ? -1 : x->version > y->version;
}

static void version_text(uint32_t v, char *out, size_t n) {
    snprintf(out, n, "%u.%u.%u", v >> 16, (v >> 8) & 0xff, v & 0xff);
}

NupGame *nup_open_game(const char *path, char *why, size_t why_size) {
    NupGame *g = calloc(1, sizeof *g);
    uint8_t sb[0x80];
    Package **layer = NULL;
    if (!g) FAIL("out of memory");
    g->f = fopen(path, "rb");
    if (!g->f) FAIL("it can't be opened");
    if (fread(sb, 1, sizeof sb, g->f) != sizeof sb || memcmp(sb, "NUP", 3)) FAIL("it isn't a .nup package");
    if (sb[3] != 1) FAIL("it's a .nup of format version %u (this reads version 1)", sb[3]);
    uint16_t hsize = rd16(sb + 4);
    uint64_t toc_off = rd64(sb + 8), toc_size = rd64(sb + 0x10);
    g->blob_off = rd64(sb + 0x38), g->file_size = rd64(sb + 0x40);
    uint32_t npk = rd32(sb + 0x48), flags = rd32(sb + 0x4c);
    fseek64(g->f, 0, SEEK_END);
    uint64_t have = (uint64_t)ftell64(g->f);
    if (have < g->file_size)
        FAIL("the .nup is incomplete: %llu MB of %llu MB (copy or download it again)", (unsigned long long)(have >> 20),
             (unsigned long long)(g->file_size >> 20));
    if (hsize < 0x80 || toc_off != hsize || (g->blob_off & 15) || toc_size < 0x30 || toc_size > (512ull << 20) ||
        g->blob_off < toc_off + toc_size || g->file_size != have || !npk || flags)
        FAIL("its header isn't valid");
    g->toc_size = toc_size;
    g->toc = malloc(toc_size);
    if (!g->toc) FAIL("out of memory");
    fseek64(g->f, (int64_t)toc_off, SEEK_SET);
    if (fread(g->toc, 1, toc_size, g->f) != toc_size) FAIL("it couldn't be read");
    {
        Sha256 s;
        uint8_t h[32];
        sha_init(&s), sha_add(&s, g->toc, toc_size), sha_end(&s, h);
        if (memcmp(h, sb + 0x18, 32)) FAIL("its table of contents is damaged (its SHA-256 doesn't match)");
    }
    const uint8_t *t = g->toc;
    if (memcmp(t, "TOC\x01", 4) || rd32(t + 4) != npk) FAIL("its table of contents isn't valid");
    uint64_t nd = rd64(t + 8), nf = rd64(t + 0x10);
    g->pool_off = rd64(t + 0x18), g->pool_size = rd64(t + 0x20);
    if (nd > 0xFFFFFFF0u || nf > 0xFFFFFFF0u || npk > 4096) FAIL("its table of contents isn't valid");
    uint64_t pk_off = 0x30, dir_off = pk_off + (uint64_t)npk * 0x40, file_off = dir_off + nd * 0x18;
    g->child_off = file_off + nf * 0x50;
    if (g->child_off > toc_size || g->pool_off > toc_size || g->pool_size > toc_size - g->pool_off)
        FAIL("its table of contents isn't valid");
    g->ndirs = (uint32_t)nd, g->nfiles = (uint32_t)nf, g->npk = npk;
    g->dirs = calloc(nd ? nd : 1, sizeof *g->dirs);
    g->files = calloc(nf ? nf : 1, sizeof *g->files);
    g->pk = calloc(npk, sizeof *g->pk);
    if (!g->dirs || !g->files || !g->pk) FAIL("out of memory");
    uint64_t slots = 0;
    for (uint64_t i = 0; i < nd; i++) {
        const uint8_t *r = t + dir_off + i * 0x18;
        DirRec *d = &g->dirs[i];
        d->name_off = rd32(r), d->name_len = rd32(r + 4), d->first = rd32(r + 8), d->count = rd32(r + 12);
        slots += d->count;
        if ((uint64_t)d->name_off + d->name_len > g->pool_size) FAIL("its table of contents isn't valid");
    }
    if (g->child_off + slots * 4 > toc_size) FAIL("its table of contents isn't valid");
    g->nchild = (uint32_t)slots;
    for (uint64_t i = 0; i < nf; i++) {
        const uint8_t *r = t + file_off + i * 0x50;
        FileRec *f = &g->files[i];
        f->name_off = rd32(r), f->name_len = rd32(r + 4), f->size = rd64(r + 8), f->off = rd64(r + 0x10),
        f->stored = rd64(r + 0x18), f->codec = r[0x40];
        memcpy(f->sha, r + 0x20, 32);
        if ((uint64_t)f->name_off + f->name_len > g->pool_size) FAIL("its table of contents isn't valid");
        if (f->codec > 1) FAIL("a file in it is packed in a way this doesn't read (codec %u)", f->codec);
        if (f->codec == 0 && f->stored != f->size) FAIL("its table of contents isn't valid");
        if (f->stored && (f->off < g->blob_off || (f->off & 15) || f->off > g->file_size || f->stored > g->file_size - f->off))
            FAIL("its table of contents points outside the file");
    }
    int nbase = 0;
    for (uint32_t i = 0; i < npk; i++) {
        const uint8_t *r = t + pk_off + (uint64_t)i * 0x40;
        Package *p = &g->pk[i];
        p->title_id = rd64(r), p->root = rd32(r + 8), p->exefs = rd32(r + 12), p->romfs = rd32(r + 16), p->version = rd32(r + 20);
        p->kind = r[24], p->flags = r[25];
        if (p->kind > KIND_MAX_KNOWN) FAIL("it holds a kind of package this doesn't know (%u)", p->kind);
        if ((p->exefs != NONE && p->exefs >= nd) || (p->romfs != NONE && p->romfs >= nd)) FAIL("its table of contents isn't valid");
        nbase += p->kind == KIND_BASE;
    }
    if (nbase > 1) FAIL("it holds %d base games (a .nup has one)", nbase);
    // the layers: the base, then the updates from the oldest (add-ons and the reserved kinds aren't used)
    layer = calloc(npk, sizeof *layer);
    if (!layer) FAIL("out of memory");
    int nl = 0;
    for (uint32_t i = 0; i < npk; i++)
        if (g->pk[i].kind == KIND_BASE || g->pk[i].kind == KIND_UPDATE) layer[nl++] = &g->pk[i];
    if (!nl) FAIL("it holds no game (only add-ons)");
    qsort(layer, (size_t)nl, sizeof *layer, by_version);
    int cap = 0;
    char p[1024];
    size_t at = 0;
    for (int l = 0; l < nl; l++) {
        char v[24];
        version_text(layer[l]->version, v, sizeof v);
        at += (size_t)snprintf(g->summary + at, at < sizeof g->summary ? sizeof g->summary - at : 0, "%s%s %s",
                               l ? " + " : "", layer[l]->kind == KIND_BASE ? "base" : "update", v);
        if (at >= sizeof g->summary) at = sizeof g->summary - 1;
        for (int tr = 0; tr < 2; tr++) {
            uint32_t root = tr == TREE_EXEFS ? layer[l]->exefs : layer[l]->romfs;
            if (root == NONE) continue;
            uint64_t budget = (uint64_t)nd + nf;
            p[0] = 0;
            if (walk(g, &cap, root, tr, l, p, 0, 0, &budget) < 0) FAIL("its file tree isn't valid (a name that isn't a plain file name, or a loop)");
        }
    }
    if (nbase == 0) snprintf(g->summary + at, at < sizeof g->summary ? sizeof g->summary - at : 0, " (no base game)");
    // each path from its topmost layer
    qsort(g->e, (size_t)g->ne, sizeof *g->e, by_place);
    int k = 0;
    for (int i = 0; i < g->ne; i++) {
        if (i + 1 < g->ne && g->e[i + 1].tree == g->e[i].tree && !strcmp(g->e[i + 1].path, g->e[i].path)) {
            free(g->e[i].path);
            continue;
        }
        g->e[k++] = g->e[i];
    }
    g->ne = k;
    for (int i = 0; i < g->ne; i++) {
        if (g->e[i].tree == TREE_EXEFS) g->nexefs++;
        else g->nromfs++, g->romfs_bytes += g->files[g->e[i].file].size;
    }
    free(layer);
    return g;
fail:
    free(layer);
    nup_close(g);
    return NULL;
}

void nup_close(NupGame *g) {
    if (!g) return;
    if (g->f) fclose(g->f);
    for (int i = 0; i < g->ne; i++) free(g->e[i].path);
    free(g->e), free(g->toc), free(g->dirs), free(g->files), free(g->pk), free(g);
}

int nup_exefs_files(const NupGame *g) { return g ? g->nexefs : 0; }
int nup_romfs_files(const NupGame *g) { return g ? g->nromfs : 0; }
uint64_t nup_romfs_bytes(const NupGame *g) { return g ? g->romfs_bytes : 0; }
const char *nup_summary(const NupGame *g) { return g ? g->summary : ""; }

// A file's content, in pieces, to sink (stopping once sink says so: false). want: how much of it (the whole: size).
// 0 read, -1 a read error or damaged data, 1 stopped early.
typedef bool (*Sink)(void *ctx, const uint8_t *p, size_t n);
static int read_file(NupGame *g, const FileRec *f, Sink sink, void *ctx) {
    static uint8_t in[1 << 17];  // (Setup's one thread)
    if (!f->size) return 0;
    if (fseek64(g->f, (int64_t)f->off, SEEK_SET)) return -1;
    uint64_t left = f->stored;
    if (f->codec == 0) {
        while (left) {
            size_t n = left < sizeof in ? (size_t)left : sizeof in;
            if (fread(in, 1, n, g->f) != n) return -1;
            left -= n;
            if (!sink(ctx, in, n)) return 1;
        }
        return 0;
    }
#ifndef HAVE_ZSTD
    return -2;  // (packed: this build can't unpack it)
#else
    static uint8_t out[1 << 17];
    uint64_t made = 0;
    ZSTD_DStream *z = ZSTD_createDStream();
    if (!z) return -1;
    ZSTD_initDStream(z);
    ZSTD_inBuffer ib = {in, 0, 0};
    int rc = 0;
    bool finished = false;
    for (;;) {
        if (ib.pos == ib.size && left) {
            size_t n = left < sizeof in ? (size_t)left : sizeof in;
            if (fread(in, 1, n, g->f) != n) { rc = -1; break; }
            left -= n;
            ib = (ZSTD_inBuffer){in, n, 0};
        }
        ZSTD_outBuffer ob = {out, sizeof out, 0};
        size_t r = ZSTD_decompressStream(z, &ob, &ib);
        if (ZSTD_isError(r)) { rc = -1; break; }
        made += ob.pos;
        if (made > f->size) { rc = -1; break; }
        if (ob.pos && !sink(ctx, out, ob.pos)) { rc = 1; break; }
        if (r == 0) {  // (the frame's end: one frame per file, nothing after it)
            finished = true;
            if (ib.pos < ib.size || left) rc = -1;
            break;
        }
        if (ib.pos == ib.size && !left && ob.pos < ob.size) { rc = -1; break; }  // (the frame cut short)
    }
    if (rc == 0 && (!finished || made != f->size)) rc = -1;
    ZSTD_freeDStream(z);
    return rc;
#endif
}

typedef struct { uint8_t *buf; size_t want, got; } Head;
static bool head_sink(void *ctx, const uint8_t *p, size_t n) {
    Head *h = ctx;
    size_t k = h->want - h->got < n ? h->want - h->got : n;
    memcpy(h->buf + h->got, p, k);
    h->got += k;
    return h->got < h->want;
}

long nup_read_exefs_head(NupGame *g, const char *name, uint8_t *buf, size_t n) {
    if (!g) return -1;
    for (int i = 0; i < g->ne; i++) {
        if (g->e[i].tree != TREE_EXEFS || strcmp(g->e[i].path, name)) continue;
        Head h = {buf, n, 0};
        return read_file(g, &g->files[g->e[i].file], head_sink, &h) < 0 ? -1 : (long)h.got;
    }
    return -1;
}

// ------------------------------------------------------------------ extracting
typedef struct {
    FILE *out;
    Sha256 sha;
    uint64_t *done, total;
    void (*progress)(uint64_t, uint64_t);
    bool count;
} Writer;
static bool write_sink(void *ctx, const uint8_t *p, size_t n) {
    Writer *w = ctx;
    if (fwrite(p, 1, n, w->out) != n) return false;
    sha_add(&w->sha, p, n);
    if (w->count) {
        *w->done += n;
        if (w->progress) w->progress(*w->done, w->total);
    }
    return true;
}

static bool make_parents(char *path) {  // the folders a file path needs (path's own '/'s, from the root given)
    for (char *s = path + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        bool ok = mkdir(path, 0755) == 0 || errno == EEXIST;
        *s = '/';
        if (!ok) return false;
    }
    return true;
}

bool nup_extract(NupGame *g, const char *exefs_dst, const char *romfs_dst, void (*progress)(uint64_t, uint64_t),
                 char *why, size_t why_size) {
    uint64_t done = 0;
    char *path = malloc(4096);
    if (!g || !path) { snprintf(why, why_size, "out of memory"); free(path); return false; }
    mkdir(exefs_dst, 0755);
    mkdir(romfs_dst, 0755);
    for (int i = 0; i < g->ne; i++) {
        const Entry *e = &g->e[i];
        const FileRec *f = &g->files[e->file];
        snprintf(path, 4096, "%s/%s", e->tree == TREE_EXEFS ? exefs_dst : romfs_dst, e->path);
        if (!make_parents(path)) { snprintf(why, why_size, "a folder couldn't be made for %s", e->path); goto fail; }
        Writer w = {fopen(path, "wb"), {{0}}, &done, g->romfs_bytes, progress, e->tree == TREE_ROMFS};
        if (!w.out) { snprintf(why, why_size, "%s couldn't be written (is there room?)", e->path); goto fail; }
        sha_init(&w.sha);
        int r = read_file(g, f, write_sink, &w);
        bool closed = fclose(w.out) == 0;
        uint8_t h[32];
        sha_end(&w.sha, h);
        if (r != 0 || !closed) {
            snprintf(why, why_size, r == -2 ? "its files are packed with zstd, which this build of bros35 can't unpack" :
                                    r < 0 ? "%s couldn't be read from the .nup (damaged?)" : "%s couldn't be written (is there room?)",
                     e->path);
            goto fail;
        }
        if (memcmp(h, f->sha, 32)) { snprintf(why, why_size, "%s in the .nup is damaged (its SHA-256 doesn't match)", e->path); goto fail; }
    }
    free(path);
    return true;
fail:
    free(path);
    return false;
}
