// bros35-server: Coin Ranking - NEX Ranking2 (protocol 122, the "Eagle" variant Super Mario Bros. 35 uses: methods
// 1-11; layouts from kinnay's NintendoClients wiki, "Ranking Protocol 2" and "Ranking Protocol 2 (Eagle)"). The game
// sends each player's coins after a battle (PutScore) and its name card (PutCommonData), and its Coin Ranking screen
// asks for the category's settings, the top players, the player's own place and a chart of everyone's results.
// Scores are kept per category and season (a week, from Monday 00:00 UTC, as the game counts them), the
// best of each player; a season's results stay for the seasons the game can look back on. Kept in
// <ghost_dir>/ranking.txt (one line per change; written again whole when it grows).
//
// A game's own server (its bot matches) has no players of its own to rank: it hands every call to the bros35 server
// set (g_cfg.ranking_call, runtime/net/localnex.c -> POST /ranking), so the ranking is one for everyone, and only
// answers itself when that can't be reached.
#include "match.h"

#include <time.h>

#define SEASONS_BACK 3          // (the weeks Change Week goes back)
#define SEASONS_KEPT 10         // (the weeks kept: the Results Graph shows this one and the 9 before)
#define MAX_SCORE 99999         // (more coins than a battle can give: refused)
#define LOWEST_RANK 10000
// The game's weeks: season N runs from Monday SEASON_EPOCH + N weeks, 00:00 UTC (seen 2026-11-28: season 320 showed
// as "08/30, 17:00 - 09/06, 16:59" Pacific time, the week from Monday 2026-08-31 00:00 UTC) - a season number from
// another start shows another week's dates
#define SEASON_EPOCH 1594598400 // Monday 2020-07-13 00:00 UTC
#define WEEK (7 * 24 * 3600)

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
static bool g_loaded;
static int g_lines;  // (lines in ranking.txt: written again whole past twice the entries)

int32_t ranking_season(void) { return (int32_t)((time(NULL) - SEASON_EPOCH) / WEEK); }

bool ranking_http_allowed(const char *ip) {
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    static struct { char ip[64]; uint64_t since; int n; } t[128];
    pthread_mutex_lock(&lk);
    uint64_t now = mono_ms();
    int slot = -1, old = 0;
    for (int i = 0; i < 128 && slot < 0; i++)
        if (!strcmp(t[i].ip, ip)) slot = i;
    if (slot < 0) {
        for (int i = 1; i < 128; i++)
            if (t[i].since < t[old].since) old = i;
        slot = old;
        snprintf(t[slot].ip, sizeof t[slot].ip, "%s", ip);
        t[slot].since = now, t[slot].n = 0;
    }
    if (now - t[slot].since > 60000) t[slot].since = now, t[slot].n = 0;
    bool ok = ++t[slot].n <= 120;
    pthread_mutex_unlock(&lk);
    return ok;
}

// ---------------------------------------------------------------- the store
static Card *card_of(uint64_t pid, bool make) {
    for (int i = 0; i < g_ncards; i++)
        if (g_cards[i].pid == pid) return &g_cards[i];
    if (!make) return NULL;
    if (g_ncards == g_capcards) {
        Card *more = realloc(g_cards, sizeof *g_cards * (size_t)(g_capcards = g_capcards ? g_capcards * 2 : 64));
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
        Score *more = realloc(g_scores, sizeof *g_scores * (size_t)(g_capscores = g_capscores ? g_capscores * 2 : 256));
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
static void file_path(char *out, size_t n) { snprintf(out, n, "%s/ranking.txt", g_cfg.ghost_dir); }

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

static void drop_old(void) {  // (seasons past the ones a game can look back on)
    int32_t keep = ranking_season() - (SEASONS_KEPT - 1);
    int k = 0;
    for (int i = 0; i < g_nscores; i++)
        if (g_scores[i].season >= keep) g_scores[k++] = g_scores[i];
    g_nscores = k;
}

static void save_all(void) {  // (the lock held)
    if (!g_cfg.ghost_dir[0]) return;
    char path[800], tmp[820];
    file_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "# bros35 ranking 1: Coin Ranking's scores (s) and name cards (c) - server/ranking.c\n");
    for (int i = 0; i < g_ncards; i++) line_card(f, &g_cards[i]);
    for (int i = 0; i < g_nscores; i++) line_score(f, &g_scores[i]);
    fclose(f);
    remove(path);
    rename(tmp, path);
    g_lines = g_ncards + g_nscores;
}
static void append(const Score *s, const Card *c) {  // (the lock held)
    if (!g_cfg.ghost_dir[0]) return;
    if (++g_lines > 2 * (g_ncards + g_nscores) + 64) { save_all(); return; }
    char path[800];
    file_path(path, sizeof path);
    make_dir(g_cfg.ghost_dir);
    FILE *f = fopen(path, "a");
    if (!f) return;
    if (s) line_score(f, s);
    if (c) line_card(f, c);
    fclose(f);
}

static void load(void) {  // (the lock held)
    if (g_loaded) return;
    g_loaded = true;
    if (!g_cfg.ghost_dir[0]) return;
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
    LOG("[ranking] %d scores of %d players kept (season %d)\n", g_nscores, g_ncards, ranking_season());
}

// ---------------------------------------------------------------- reading a call's arguments
typedef struct { const uint8_t *p; size_t n, at; bool bad; } Rd;
static const uint8_t *take(Rd *r, size_t k) {
    if (r->bad || r->at + k > r->n) { r->bad = true; return NULL; }
    const uint8_t *p = r->p + r->at;
    r->at += k;
    return p;
}
static uint8_t r8(Rd *r) { const uint8_t *p = take(r, 1); return p ? p[0] : 0; }
static uint16_t r16(Rd *r) { const uint8_t *p = take(r, 2); return p ? (uint16_t)(p[0] | p[1] << 8) : 0; }
static uint32_t r32(Rd *r) { const uint8_t *p = take(r, 4); return p ? rd32(p) : 0; }
static uint64_t r64(Rd *r) { uint64_t lo = r32(r); return lo | (uint64_t)r32(r) << 32; }
static void rstruct(Rd *r) { r8(r), r32(r); }  // (a structure's header: version, length)

// ---------------------------------------------------------------- answers
static int cmp_score(const void *a, const void *b) {
    const Score *x = *(const Score *const *)a, *y = *(const Score *const *)b;
    if (x->score != y->score) return x->score > y->score ? -1 : 1;  // (more coins first)
    return x->when < y->when ? -1 : x->when > y->when;             // (then whoever got there first)
}
// the season's scores of a category, best first (malloc'd; *n)
static Score **ranked(uint32_t category, int32_t season, int *n) {
    Score **v = malloc(sizeof *v * (size_t)(g_nscores + 1));
    int k = 0;
    for (int i = 0; v && i < g_nscores; i++)
        if (g_scores[i].category == category && g_scores[i].season == season) v[k++] = &g_scores[i];
    if (v) qsort(v, (size_t)k, sizeof *v, cmp_score);
    *n = v ? k : 0;
    return v;
}
static uint32_t rank_at(Score **v, int i) {  // (a tie shares the place of the first with that score)
    while (i > 0 && v[i - 1]->score == v[i]->score) i--;
    return (uint32_t)i + 1;
}

static void w_card(Wr *w, uint64_t pid) {  // Ranking2CommonData
    const Card *c = card_of(pid, false);
    size_t at = w_struct_begin(w, 0);
    w_string(w, c ? c->name : "");
    w_u16(w, c ? c->mii_n : 0);
    if (c && c->mii_n) w_bytes(w, c->mii, c->mii_n);
    w_u16(w, c ? c->bin_n : 0);
    if (c && c->bin_n) w_bytes(w, c->bin, c->bin_n);
    w_struct_end(w, at);
}
static void w_rank(Wr *w, const Score *s, uint32_t rank) {  // Ranking2RankData
    size_t at = w_struct_begin(w, 0);
    w_u64(w, s->misc);
    w_u64(w, s->uid);
    w_u64(w, s->pid);
    w_u32(w, rank);
    w_u32(w, s->score);
    w_card(w, s->pid);
    w_struct_end(w, at);
}
// Ranking2Info: entries [from, from + count) of v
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

static uint64_t datetime(time_t t) {  // NEX DateTime: year 63-26, month 25-22, day 21-17, hour 16-12, min 11-6, sec 5-0
    struct tm tm;
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    return (uint64_t)(tm.tm_year + 1900) << 26 | (uint64_t)(tm.tm_mon + 1) << 22 | (uint64_t)tm.tm_mday << 17 |
           (uint64_t)tm.tm_hour << 12 | (uint64_t)tm.tm_min << 6 | (uint64_t)tm.tm_sec;
}

// Ranking2ChartInfo: the season's results in 20 bins from 0 to its best score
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
    w_u8(w, 1);  // (sampling rate: every score)
    w_u8(w, 1);  // (score order: more is better)
    w_u32(w, (uint32_t)n);
    w_u32(w, hi);
    w_u32(w, lo);
    w_u32(w, med);
    double avg = n ? sum / n : 0;
    uint64_t bits;
    memcpy(&bits, &avg, 8);
    w_u64(w, bits);
    w_u32(w, width * (bins - 1));  // (highest bin's score)
    w_u32(w, 0);                   // (lowest bin's score)
    w_u32(w, width);
    w_u32(w, 0);
    w_u32(w, 0);
    w_u32(w, bins);
    for (int i = 0; i < bins; i++) w_u32(w, q[i]);
    w_struct_end(w, at);
    free(v);
}

// Ranking2EstimateScoreRankOutput: where score would rank this season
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

// A Ranking2 call by player pid (its NexUniqueId: the same): its answer in out. 0 answered, else a NEX error code.
uint32_t ranking_call(uint64_t pid, uint32_t method, const uint8_t *body, size_t n, Wr *out, const char *who) {
    Rd r = {body, n, 0, false};
    int32_t now = ranking_season();
    // Only a player whose game sends its id is ranked (its account is 0xB2...: server.h pid_of_id). A game without one
    // (bros35 from before 2026-11-28) gets a new account each time it goes online, so each of its battles would be
    // someone new in Top Players: its scores and name card aren't kept. It still sees the ranking.
    if ((method == 1 || method == 3) && pid >> 32 != 0xB2) {
        if (method == 1)
            LOG("[ranking] %s: player %llx's game sends no id (an older bros35): its score isn't ranked\n", who,
                (unsigned long long)pid);
        return 0;
    }
    pthread_mutex_lock(&g_lk);
    load();
    uint32_t err = 0;
    switch (method) {
    case 1: {  // PutScore(List<Ranking2ScoreData>, nexUniqueId) - from a match's report (nex.c round_report)
        static struct { uint64_t pid, since; int n; } recent[256];  // (at most 40 scores an hour from one player)
        int slot = (int)(pid % 256);
        uint64_t t = mono_ms();
        if (recent[slot].pid != pid || t - recent[slot].since > 3600000) recent[slot].pid = pid, recent[slot].since = t, recent[slot].n = 0;
        if (++recent[slot].n > 40) { err = 0x80010006; break; }  // (Core::AccessDenied)
        uint32_t k = r32(&r);
        for (uint32_t i = 0; i < k && i < 8 && !r.bad; i++) {
            rstruct(&r);
            uint64_t misc = r64(&r);
            uint32_t cat = r32(&r), score = r32(&r);
            if (r.bad) break;
            if (score > MAX_SCORE) {
                LOG("[ranking] %s: player %llx's score %u (category %u) is more than a battle gives: refused\n", who,
                    (unsigned long long)pid, score, cat);
                continue;
            }
            Score *s = score_of(cat, now, pid, true);
            bool better = s && (!s->when || score > s->score);
            LOG("[ranking] %s: player %llx scores %u in category %u (misc %llx)%s\n", who, (unsigned long long)pid, score,
                cat, (unsigned long long)misc, better ? ", its best this season" : "");
            if (better) s->score = score, s->misc = misc, s->uid = pid, s->when = time(NULL), append(s, NULL);
        }
        break;
    }
    case 2: {  // GetCommonData(optionFlags, principalId, nexUniqueId) -> Ranking2CommonData
        r32(&r);
        uint64_t of = r64(&r);
        w_card(out, of ? of : pid);
        break;
    }
    case 3: {  // PutCommonData(Ranking2CommonData, nexUniqueId)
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
        for (size_t i = 0; i < nl; i++)  // (a name: no control characters)
            if ((unsigned char)c->name[i] < 32) c->name[i] = ' ';
        c->mii_n = ml <= sizeof c->mii ? ml : 0;
        if (c->mii_n) memcpy(c->mii, mii, c->mii_n);
        c->bin_n = bl <= sizeof c->bin ? bl : 0;
        if (c->bin_n) memcpy(c->bin, bin, c->bin_n);
        append(NULL, c);
        LOG("[ranking] %s: player %llx's name card (%u bytes of data)\n", who, (unsigned long long)pid, bl);
        break;
    }
    case 4: break;  // DeleteCommonData
    case 5: case 6: {  // GetRanking(Ranking2GetParam) / GetRankingByPrincipalId(Ranking2GetByListParam, List<PID>)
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
        int32_t season = now - back;  // (an older week than is kept: none ranked)
        int total;
        Score **v = ranked(cat, season, &total);
        if (nl >= 0) {  // (only the players named)
            int k = 0;
            for (int i = 0; i < total; i++)
                for (int j = 0; j < nl; j++)
                    if (v[i]->pid == list[j]) { v[k++] = v[i]; break; }
            w_info(out, v, k, (int)offset, (int)length, season);
        } else if (mode == 1) {  // (around the player: it in the middle; without a score, the top)
            int at = -1;
            for (int i = 0; i < total && at < 0; i++)
                if (v[i]->pid == me) at = i;
            w_info(out, v, total, at < 0 ? 0 : at - (int)length / 2, (int)length, season);
        } else w_info(out, v, total, (int)offset, (int)length, season);
        LOG("[ranking] %s: player %llx asks for category %u's %s (season %d%s, %u from %u: %d ranked)\n", who,
            (unsigned long long)pid, cat, method == 6 ? "players it names" : mode == 1 ? "ranking around it"
            : "top players", season, back ? ", earlier" : "", length, offset, total);
        free(v);
        break;
    }
    case 7: {  // GetCategorySetting(category) -> Ranking2CategorySetting
        uint32_t cat = r32(&r);
        size_t at = w_struct_begin(out, 0);
        w_u32(out, 0);
        w_u32(out, MAX_SCORE);
        w_u32(out, LOWEST_RANK);
        w_u16(out, 0x0FFF);  // (every month)
        w_u8(out, 0);        // (the week's first day: Monday, as the game shows it)
        w_u8(out, 0);        // (00:00)
        w_u8(out, 2);        // (weekly)
        w_u8(out, SEASONS_BACK);
        w_u8(out, 1);        // (more is better)
        w_struct_end(out, at);
        LOG("[ranking] %s: player %llx asks for category %u's settings\n", who, (unsigned long long)pid, cat);
        break;
    }
    case 8: case 9: {  // GetRankingChart(Ranking2ChartInfoInput) / GetRankingCharts(List<...>)
        uint32_t k = method == 9 ? r32(&r) : 1;
        if (method == 9) w_u32(out, k > 16 ? 16 : k);
        for (uint32_t i = 0; i < k && i < 16; i++) {
            rstruct(&r);
            uint32_t index = r32(&r);
            uint8_t back = r8(&r);
            if (r.bad) break;
            int32_t season = now - back;  // (an older week than is kept: none ranked)
            w_chart(out, index, index, season);  // (a chart's index: the category it shows - see the log)
            LOG("[ranking] %s: player %llx asks for chart %u (season %d)\n", who, (unsigned long long)pid, index, season);
        }
        if (r.bad) err = 0x8001000A;
        break;
    }
    case 10: case 11: {  // GetEstimateScoreRank(input) / GetEstimateMyScoreRank(input) -> output
        rstruct(&r);
        uint32_t cat = r32(&r);
        uint8_t back = r8(&r);
        uint32_t score = method == 10 ? r32(&r) : 0;
        if (r.bad) { err = 0x8001000A; break; }
        int32_t season = now - back;  // (an older week than is kept: none ranked)
        bool have = method == 10;
        if (method == 11) {
            Score *s = score_of(cat, season, pid, false);
            if (s) score = s->score, have = true;
        }
        w_estimate(out, cat, season, score, have);
        LOG("[ranking] %s: player %llx asks where %s %u ranks in category %u (season %d, %u back)\n", who,
            (unsigned long long)pid, method == 11 ? "its best," : "a score of", score, cat, season, back);
        break;
    }
    default: err = 0x80010002;  // (Core::NotImplemented)
    }
    pthread_mutex_unlock(&g_lk);
    if (err) LOG("[ranking] %s: call 122/%u from player %llx (%zu bytes) isn't answered\n", who, method,
                 (unsigned long long)pid, n);
    return err;
}
