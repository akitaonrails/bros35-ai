// Local-only weekly Coin Ranking store (NEX Ranking2, protocol 122, methods 1-11).
// Persists the player's own weekly best coin scores and name card in <data_dir>/ranking.txt so the in-game Coin
// Ranking screen and 10-week Results Graph work completely offline.
#include "match_internal.h"

#include <time.h>

#define SEASONS_BACK 3
#define SEASONS_KEPT 10
#define MAX_SCORE    99999
#define LOWEST_RANK  10000
#define SEASON_EPOCH 1594598400  // Monday 2020-07-13 00:00 UTC
#define WEEK         (7 * 24 * 3600)

typedef struct {
    uint32_t category;
    int32_t season;
    uint64_t pid, uid, misc;
    uint32_t score;
    int64_t when;
} Score;

typedef struct {
    uint64_t pid;
    char name[64];
    uint8_t mii[512], bin[1024];
    uint16_t mii_n, bin_n;
} Card;

static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static Score *g_scores;
static int g_nscores, g_capscores;
static Card *g_cards;
static int g_ncards, g_capcards;
static char g_loaded_dir[700];
static int g_lines;

int32_t ranking_season(void) { return (int32_t)((time(NULL) - SEASON_EPOCH) / WEEK); }

static Card *card_of(uint64_t pid, bool make) {
    for (int i = 0; i < g_ncards; i++)
        if (g_cards[i].pid == pid) return &g_cards[i];
    if (!make) return NULL;
    if (g_ncards == g_capcards) {
        Card *more = realloc(g_cards, sizeof *g_cards * (size_t)(g_capcards = g_capcards ? g_capcards * 2 : 16));
        if (!more) return NULL;
        g_cards = more;
    }
    Card *c = &g_cards[g_ncards++];
    memset(c, 0, sizeof *c);
    c->pid = pid;
    return c;
}

static Score *score_of(uint32_t category, int32_t season, uint64_t pid, bool make) {
    for (int i = 0; i < g_nscores; i++)
        if (g_scores[i].pid == pid && g_scores[i].category == category && g_scores[i].season == season) return &g_scores[i];
    if (!make) return NULL;
    if (g_nscores == g_capscores) {
        Score *more = realloc(g_scores, sizeof *g_scores * (size_t)(g_capscores = g_capscores ? g_capscores * 2 : 64));
        if (!more) return NULL;
        g_scores = more;
    }
    Score *s = &g_scores[g_nscores++];
    memset(s, 0, sizeof *s);
    s->category = category, s->season = season, s->pid = pid;
    return s;
}

static void hex_of(char *out, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", p[i]);
    if (!n) strcpy(out, "-");
}

static size_t unhex(const char *h, uint8_t *out, size_t cap) {
    size_t n = 0;
    if (!strcmp(h, "-")) return 0;
    for (; h[0] && h[1] && n < cap; h += 2) {
        unsigned v;
        if (sscanf(h, "%2x", &v) != 1) break;
        out[n++] = (uint8_t)v;
    }
    return n;
}

static void file_path(char *out, size_t n) { snprintf(out, n, "%s/ranking.txt", g_mcfg.data_dir); }

static void line_score(FILE *f, const Score *s) {
    fprintf(f, "s %u %d %llx %llx %llx %u %lld\n", s->category, s->season, (unsigned long long)s->pid,
            (unsigned long long)s->uid, (unsigned long long)s->misc, s->score, (long long)s->when);
}

static void line_card(FILE *f, const Card *c) {
    static char name[200], mii[1100], bin[2100];
    hex_of(name, (const uint8_t *)c->name, strlen(c->name));
    hex_of(mii, c->mii, c->mii_n);
    hex_of(bin, c->bin, c->bin_n);
    fprintf(f, "c %llx %s %s %s\n", (unsigned long long)c->pid, name, mii, bin);
}

static void drop_old(void) {
    int32_t keep = ranking_season() - (SEASONS_KEPT - 1);
    int k = 0;
    for (int i = 0; i < g_nscores; i++)
        if (g_scores[i].season >= keep) g_scores[k++] = g_scores[i];
    g_nscores = k;
}

static void save_all(void) {
    if (!g_mcfg.data_dir[0]) return;
    char path[800], tmp[820];
    file_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    make_dir(g_mcfg.data_dir);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "# bros35 local ranking 1\n");
    for (int i = 0; i < g_ncards; i++) line_card(f, &g_cards[i]);
    for (int i = 0; i < g_nscores; i++) line_score(f, &g_scores[i]);
    fclose(f);
    remove(path);
    rename(tmp, path);
    g_lines = g_ncards + g_nscores;
}

static void append(const Score *s, const Card *c) {
    if (!g_mcfg.data_dir[0]) return;
    if (++g_lines > 2 * (g_ncards + g_nscores) + 64) { save_all(); return; }
    char path[800];
    file_path(path, sizeof path);
    make_dir(g_mcfg.data_dir);
    FILE *f = fopen(path, "a");
    if (!f) return;
    if (s) line_score(f, s);
    if (c) line_card(f, c);
    fclose(f);
}

static void load(void) {
    if (!strcmp(g_loaded_dir, g_mcfg.data_dir)) return;
    snprintf(g_loaded_dir, sizeof g_loaded_dir, "%s", g_mcfg.data_dir);
    g_nscores = 0, g_ncards = 0, g_lines = 0;
    if (!g_mcfg.data_dir[0]) return;
    char path[800];
    file_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    static char line[5000];
    while (fgets(line, sizeof line, f)) {
        unsigned long long pid, uid, misc;
        long long when;
        unsigned cat, score;
        int season;
        static char a[200], b[1100], c[2100];
        if (sscanf(line, "s %u %d %llx %llx %llx %u %lld", &cat, &season, &pid, &uid, &misc, &score, &when) == 7) {
            Score *s = score_of(cat, season, pid, true);
            if (s) s->uid = uid, s->misc = misc, s->score = score, s->when = when;
        } else if (sscanf(line, "c %llx %199s %1099s %2099s", &pid, a, b, c) == 4) {
            Card *k = card_of(pid, true);
            if (!k) continue;
            size_t nl = unhex(a, (uint8_t *)k->name, sizeof k->name - 1);
            k->name[nl] = 0;
            k->mii_n = (uint16_t)unhex(b, k->mii, sizeof k->mii);
            k->bin_n = (uint16_t)unhex(c, k->bin, sizeof k->bin);
        }
        g_lines++;
    }
    fclose(f);
    drop_old();
}

typedef struct { const uint8_t *p; size_t n, at; bool bad; } Rd;
static const uint8_t *take(Rd *r, size_t k) {
    if (r->bad || r->at + k > r->n) { r->bad = true; return NULL; }
    const uint8_t *p = r->p + r->at;
    r->at += k;
    return p;
}
static uint8_t r8(Rd *r) { const uint8_t *p = take(r, 1); return p ? p[0] : 0; }
static uint16_t r16(Rd *r) { const uint8_t *p = take(r, 2); return p ? (uint16_t)(p[0] | p[1] << 8) : 0; }
static uint32_t r32(Rd *r) { const uint8_t *p = take(r, 4); return p ? rd32_le(p) : 0; }
static uint64_t r64(Rd *r) { uint64_t lo = r32(r); return lo | (uint64_t)r32(r) << 32; }
static void rstruct(Rd *r) { r8(r), r32(r); }

static int cmp_score(const void *a, const void *b) {
    const Score *x = *(const Score *const *)a, *y = *(const Score *const *)b;
    if (x->score != y->score) return x->score > y->score ? -1 : 1;
    return x->when < y->when ? -1 : x->when > y->when;
}

static Score **ranked(uint32_t category, int32_t season, int *n) {
    Score **v = malloc(sizeof *v * (size_t)(g_nscores + 1));
    int k = 0;
    for (int i = 0; v && i < g_nscores; i++)
        if (g_scores[i].category == category && g_scores[i].season == season) v[k++] = &g_scores[i];
    if (v) qsort(v, (size_t)k, sizeof *v, cmp_score);
    *n = v ? k : 0;
    return v;
}

static uint32_t rank_at(Score **v, int i) {
    while (i > 0 && v[i - 1]->score == v[i]->score) i--;
    return (uint32_t)i + 1;
}

static void w_card(Wr *w, uint64_t pid) {
    const Card *c = card_of(pid, false);
    size_t at = w_struct_begin(w, 0);
    w_string(w, c ? c->name : "");
    w_u16(w, c ? c->mii_n : 0);
    if (c && c->mii_n) w_bytes(w, c->mii, c->mii_n);
    w_u16(w, c ? c->bin_n : 0);
    if (c && c->bin_n) w_bytes(w, c->bin, c->bin_n);
    w_struct_end(w, at);
}

static void w_rank(Wr *w, const Score *s, uint32_t rank) {
    size_t at = w_struct_begin(w, 0);
    w_u64(w, s->misc);
    w_u64(w, s->uid);
    w_u64(w, s->pid);
    w_u32(w, rank);
    w_u32(w, s->score);
    w_card(w, s->pid);
    w_struct_end(w, at);
}

static void w_info(Wr *w, Score **v, int n, int from, int count, int32_t season) {
    size_t at = w_struct_begin(w, 0);
    if (from < 0) from = 0;
    int to = from + count < n ? from + count : n;
    w_u32(w, (uint32_t)(to > from ? to - from : 0));
    for (int i = from; i < to; i++) w_rank(w, v[i], rank_at(v, i));
    w_u32(w, LOWEST_RANK);
    w_u32(w, (uint32_t)n);
    w_u32(w, (uint32_t)season);
    w_struct_end(w, at);
}

static uint64_t datetime(time_t t) {
    struct tm tm;
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    return (uint64_t)(tm.tm_year + 1900) << 26 | (uint64_t)(tm.tm_mon + 1) << 22 | (uint64_t)tm.tm_mday << 17 |
           (uint64_t)tm.tm_hour << 12 | (uint64_t)tm.tm_min << 6 | (uint64_t)tm.tm_sec;
}

static void w_chart(Wr *w, uint32_t index, uint32_t category, int32_t season) {
    int n;
    Score **v = ranked(category, season, &n);
    uint32_t hi = n ? v[0]->score : 0, lo = n ? v[n - 1]->score : 0, med = n ? v[n / 2]->score : 0;
    double sum = 0;
    for (int i = 0; i < n; i++) sum += v[i]->score;
    const int bins = 20;
    uint32_t width = hi / bins + 1, q[20] = {0};
    for (int i = 0; i < n; i++) q[v[i]->score / width < (uint32_t)bins ? v[i]->score / width : bins - 1]++;
    size_t at = w_struct_begin(w, 0);
    w_u64(w, datetime(time(NULL)));
    w_u32(w, index);
    w_u32(w, category);
    w_u32(w, (uint32_t)season);
    w_u8(w, bins);
    w_u8(w, 1);
    w_u8(w, 1);
    w_u32(w, (uint32_t)n);
    w_u32(w, hi);
    w_u32(w, lo);
    w_u32(w, med);
    double avg = n ? sum / n : 0;
    uint64_t bits;
    memcpy(&bits, &avg, 8);
    w_u64(w, bits);
    w_u32(w, width * (bins - 1));
    w_u32(w, 0);
    w_u32(w, width);
    w_u32(w, 0);
    w_u32(w, 0);
    w_u32(w, bins);
    for (int i = 0; i < bins; i++) w_u32(w, q[i]);
    w_struct_end(w, at);
    free(v);
}

static void w_estimate(Wr *w, uint32_t category, int32_t season, uint32_t score, bool have) {
    int n;
    Score **v = ranked(category, season, &n);
    uint32_t rank = 1;
    for (int i = 0; i < n && v[i]->score > score; i++) rank++;
    size_t at = w_struct_begin(w, 0);
    w_u32(w, have ? rank : 0);
    w_u32(w, (uint32_t)n);
    w_u32(w, have ? score : 0);
    w_u32(w, category);
    w_u32(w, (uint32_t)season);
    w_u8(w, 1);
    w_struct_end(w, at);
    free(v);
}

uint32_t ranking_call(uint64_t pid, uint32_t method, const uint8_t *body, size_t n, Wr *out) {
    Rd r = {body, n, 0, false};
    int32_t now = ranking_season();
    pthread_mutex_lock(&g_lk);
    load();
    uint32_t err = 0;
    switch (method) {
    case 1: {  // PutScore
        uint32_t k = r32(&r);
        for (uint32_t i = 0; i < k && i < 8 && !r.bad; i++) {
            rstruct(&r);
            uint64_t misc = r64(&r);
            uint32_t cat = r32(&r), score = r32(&r);
            if (r.bad) break;
            if (score > MAX_SCORE) continue;
            Score *s = score_of(cat, now, pid, true);
            bool better = s && (!s->when || score > s->score);
            if (better) s->score = score, s->misc = misc, s->uid = pid, s->when = time(NULL), append(s, NULL);
        }
        break;
    }
    case 2: {  // GetCommonData
        r32(&r);
        uint64_t of = r64(&r);
        w_card(out, of ? of : pid);
        break;
    }
    case 3: {  // PutCommonData
        rstruct(&r);
        uint16_t sl = r16(&r);
        const uint8_t *s = take(&r, sl);
        uint16_t ml = r16(&r);
        const uint8_t *mii = take(&r, ml);
        uint16_t bl = r16(&r);
        const uint8_t *bin = take(&r, bl);
        if (r.bad) { err = 0x8001000A; break; }
        Card *c = card_of(pid, true);
        if (!c) break;
        size_t nl = sl && (size_t)sl - 1 < sizeof c->name ? (size_t)sl - 1 : 0;
        memcpy(c->name, s, nl), c->name[nl] = 0;
        for (size_t i = 0; i < nl; i++)
            if ((unsigned char)c->name[i] < 32) c->name[i] = ' ';
        c->mii_n = ml <= sizeof c->mii ? ml : 0;
        if (c->mii_n) memcpy(c->mii, mii, c->mii_n);
        c->bin_n = bl <= sizeof c->bin ? bl : 0;
        if (c->bin_n) memcpy(c->bin, bin, c->bin_n);
        append(NULL, c);
        break;
    }
    case 4: break;
    case 5: case 6: {  // GetRanking / GetRankingByPrincipalId
        uint32_t cat, offset, length;
        uint8_t mode = 2, back;
        uint64_t me = pid, list[64];
        int nl = -1;
        rstruct(&r);
        if (method == 5) {
            r64(&r);
            uint64_t p = r64(&r);
            if (p) me = p;
            cat = r32(&r), offset = r32(&r), length = r32(&r);
            r32(&r), r32(&r);
            mode = r8(&r), back = r8(&r);
        } else {
            cat = r32(&r), offset = r32(&r), length = r32(&r);
            r32(&r), r32(&r);
            back = r8(&r);
            uint32_t k = r32(&r);
            nl = 0;
            for (uint32_t i = 0; i < k && !r.bad; i++) {
                uint64_t p = r64(&r);
                if (nl < 64) list[nl++] = p;
            }
        }
        if (r.bad) { err = 0x8001000A; break; }
        if (length > 100) length = 100;
        int32_t season = now - back;
        int total;
        Score **v = ranked(cat, season, &total);
        if (nl >= 0) {
            int k = 0;
            for (int i = 0; i < total; i++)
                for (int j = 0; j < nl; j++)
                    if (v[i]->pid == list[j]) { v[k++] = v[i]; break; }
            w_info(out, v, k, (int)offset, (int)length, season);
        } else if (mode == 1) {
            int at = -1;
            for (int i = 0; i < total && at < 0; i++)
                if (v[i]->pid == me) at = i;
            w_info(out, v, total, at < 0 ? 0 : at - (int)length / 2, (int)length, season);
        } else w_info(out, v, total, (int)offset, (int)length, season);
        free(v);
        break;
    }
    case 7: {  // GetCategorySetting
        r32(&r);
        size_t at = w_struct_begin(out, 0);
        w_u32(out, 0);
        w_u32(out, MAX_SCORE);
        w_u32(out, LOWEST_RANK);
        w_u16(out, 0x0FFF);
        w_u8(out, 0);
        w_u8(out, 0);
        w_u8(out, 2);
        w_u8(out, SEASONS_BACK);
        w_u8(out, 1);
        w_struct_end(out, at);
        break;
    }
    case 8: case 9: {  // GetRankingChart(s)
        uint32_t k = method == 9 ? r32(&r) : 1;
        if (method == 9) w_u32(out, k > 16 ? 16 : k);
        for (uint32_t i = 0; i < k && i < 16; i++) {
            rstruct(&r);
            uint32_t index = r32(&r);
            uint8_t back = r8(&r);
            if (r.bad) break;
            w_chart(out, index, index, now - back);
        }
        if (r.bad) err = 0x8001000A;
        break;
    }
    case 10: case 11: {  // GetEstimate(My)ScoreRank
        rstruct(&r);
        uint32_t cat = r32(&r);
        uint8_t back = r8(&r);
        uint32_t score = method == 10 ? r32(&r) : 0;
        if (r.bad) { err = 0x8001000A; break; }
        int32_t season = now - back;
        bool have = method == 10;
        if (method == 11) {
            Score *s = score_of(cat, season, pid, false);
            if (s) score = s->score, have = true;
        }
        w_estimate(out, cat, season, score, have);
        break;
    }
    default: err = 0x80010002;
    }
    pthread_mutex_unlock(&g_lk);
    return err;
}
