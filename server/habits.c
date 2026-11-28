// bros35-server: players' habits (see match.h). Every real player's run, however short, leaves one line in
// <ghost_dir>/habits.txt - how long it lasted, how often and which enemies it sent, how it changed targets, how it
// went out - and the bots play by them: a bot without a recorded run to replay takes one real player's line and sends
// enemies and changes targets as that player did; the enemies any bot sends are the kinds players send. With fewer
// than MIN_RUNS lines known, bros35's own guesses stand in (the values bots.c had before 2026-11-28). A game's own
// server also reads the habits a bros35 server gave it (g_cfg.shared_dir/habits.txt), so its bots play like the
// players online. Only numbers: no names, no accounts, no input.
#include "match.h"

#include <sys/stat.h>

#define KEEP 2000     // lines kept (the newest)
#define MIN_RUNS 5    // (runs of 20 s or more) before the bots play by them
#define MIN_SECS 20.0 // (shorter runs say how players go out early, not how they play)

static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static HabitRun *g_own, *g_shared;  // (this server's own runs; a bros35 server's, for a game's own server)
static int g_nown, g_nshared;

static void line_of(const HabitRun *h, char *out, size_t n) {
    size_t at = (size_t)snprintf(out, n, "h1 s=%.1f f=%d a=%d fa=%.1f r=%d p=%d i=%d pl=%d c=%d o=%c k=", h->secs,
                                 h->frames, h->attacks, h->first_attack, h->retargets, h->pops, h->items, h->place,
                                 h->course, h->out ? h->out : 'n');
    bool any = false;
    for (int k = 0; k < 32 && at < n; k++)
        if (h->kinds[k]) at += (size_t)snprintf(out + at, n - at, "%s%d:%d", any ? "," : "", k, h->kinds[k]), any = true;
    if (!any && at < n) at += (size_t)snprintf(out + at, n - at, "-");
    if (at < n) at += (size_t)snprintf(out + at, n - at, " m=");
    any = false;
    for (int k = 0; k < 8 && at < n; k++)
        if (h->modes[k]) at += (size_t)snprintf(out + at, n - at, "%s%d:%d", any ? "," : "", k, h->modes[k]), any = true;
    if (!any && at < n) snprintf(out + at, n - at, "-");
}

static bool parse(const char *line, HabitRun *h) {
    memset(h, 0, sizeof *h);
    if (strncmp(line, "h1 ", 3)) return false;
    h->first_attack = -1;
    for (const char *p = line + 3; *p;) {
        while (*p == ' ') p++;
        const char *eq = strchr(p, '=');
        if (!eq) break;
        size_t kl = (size_t)(eq - p);
        const char *v = eq + 1;
#define KEY(s) (kl == sizeof s - 1 && !strncmp(p, s, kl))
        if (KEY("s")) h->secs = atof(v);
        else if (KEY("f")) h->frames = atoi(v);
        else if (KEY("a")) h->attacks = atoi(v);
        else if (KEY("fa")) h->first_attack = atof(v);
        else if (KEY("r")) h->retargets = atoi(v);
        else if (KEY("p")) h->pops = atoi(v);
        else if (KEY("i")) h->items = atoi(v);
        else if (KEY("pl")) h->place = atoi(v);
        else if (KEY("c")) h->course = atoi(v) & 31;
        else if (KEY("o")) h->out = *v;
        else if (KEY("k") || KEY("m")) {
            int *arr = KEY("k") ? h->kinds : h->modes, lim = KEY("k") ? 32 : 8;
            for (const char *q = v; *q && *q != ' ' && *q != '\n' && *q != '\r';) {
                char *e;
                long k = strtol(q, &e, 10);
                if (e == q || *e != ':') break;
                long c = strtol(e + 1, &e, 10);
                if (k >= 0 && k < lim && c > 0) arr[k] += (int)c;
                q = *e == ',' ? e + 1 : e;
            }
        }
#undef KEY
        p = v;
        while (*p && *p != ' ') p++;
    }
    return h->secs > 0 && h->secs < 3600;
}

static int load(const char *dir, HabitRun **out) {
    *out = NULL;
    if (!dir || !dir[0]) return 0;
    char path[800];
    snprintf(path, sizeof path, "%s/habits.txt", dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    HabitRun *all = malloc(sizeof *all * KEEP);
    int n = 0, total = 0;
    char line[512];
    while (all && fgets(line, sizeof line, f)) {
        HabitRun h;
        if (!parse(line, &h)) continue;
        all[n % KEEP] = h;  // (the newest KEEP: a ring)
        n++, total++;
    }
    fclose(f);
    if (n > KEEP) {  // (in order again, oldest first)
        HabitRun *ord = malloc(sizeof *ord * KEEP);
        for (int i = 0; ord && i < KEEP; i++) ord[i] = all[(n + i) % KEEP];
        free(all);
        all = ord, n = KEEP;
    }
    *out = all;
    return all ? n : 0;
}

void habits_init(void) {  // (srv_start, and each match's plan: a game's server may have fetched new ones)
    HabitRun *own, *shared;
    int no = load(g_cfg.ghost_dir, &own), ns = load(g_cfg.shared_dir, &shared);
    pthread_mutex_lock(&g_lk);
    free(g_own), free(g_shared);
    g_own = own, g_nown = no, g_shared = shared, g_nshared = ns;
    pthread_mutex_unlock(&g_lk);
}

int habits_count(void) {
    pthread_mutex_lock(&g_lk);
    int n = g_nown + g_nshared;
    pthread_mutex_unlock(&g_lk);
    return n;
}

void habits_add(const HabitRun *h) {
    if (!g_cfg.ghost_dir[0]) return;
    char line[512], path[800];
    line_of(h, line, sizeof line);
    snprintf(path, sizeof path, "%s/habits.txt", g_cfg.ghost_dir);
    make_dir(g_cfg.ghost_dir);
    pthread_mutex_lock(&g_lk);
    FILE *f = fopen(path, "a");
    if (f) fprintf(f, "%s\n", line), fclose(f);
    if (g_own && g_nown == KEEP) memmove(g_own, g_own + 1, sizeof *g_own * (KEEP - 1)), g_nown--;
    if (!g_own) g_own = malloc(sizeof *g_own * KEEP), g_nown = 0;
    if (g_own) g_own[g_nown++] = *h;
    // (the file: cut back to the newest KEEP lines once it holds twice that)
    struct stat st;
    bool trim = !stat(path, &st) && st.st_size > (off_t)KEEP * 2 * 90;
    if (trim && g_own) {
        char tmp[820];
        snprintf(tmp, sizeof tmp, "%s.new", path);
        FILE *t = fopen(tmp, "w");
        for (int i = 0; t && i < g_nown; i++) {
            char l[512];
            line_of(&g_own[i], l, sizeof l);
            fprintf(t, "%s\n", l);
        }
        if (t) {
            fclose(t);
            remove(path);
            rename(tmp, path);
        }
    }
    pthread_mutex_unlock(&g_lk);
}

// (the lock held) the i-th run of both lists
static const HabitRun *at(int i) { return i < g_nown ? &g_own[i] : &g_shared[i - g_nown]; }

int habits_pick(void) {
    pthread_mutex_lock(&g_lk);
    int n = g_nown + g_nshared, ok = 0;
    for (int i = 0; i < n; i++) ok += at(i)->secs >= MIN_SECS;
    int pick = -1;
    if (ok >= MIN_RUNS) {
        int k = (int)(rnd() % (uint32_t)ok);
        for (int i = 0; i < n && pick < 0; i++)
            if (at(i)->secs >= MIN_SECS && k-- == 0) pick = i;
    }
    pthread_mutex_unlock(&g_lk);
    return pick;
}

void habits_style(int pick, BotStyle *s) {
    // bros35's guesses: the first enemy after 8-20 s, then one every 6-14 s; a new target every 15-40 s, at random
    *s = (BotStyle){.first_attack_ms = rnd_in(8000, 20000), .attack_gap_ms = 10000, .retarget_ms = rnd_in(15000, 40000)};
    pthread_mutex_lock(&g_lk);
    if (pick >= 0 && pick < g_nown + g_nshared) {
        const HabitRun *h = at(pick);
        s->attack_gap_ms = h->attacks ? (int)(h->secs * 1000.0 / h->attacks) : 0;
        if (s->attack_gap_ms && s->attack_gap_ms < 1500) s->attack_gap_ms = 1500;  // (a stomp combo isn't a pace)
        s->first_attack_ms = h->first_attack >= 0 ? (int)(h->first_attack * 1000.0) : s->first_attack_ms;
        s->retarget_ms = h->retargets ? (int)(h->secs * 1000.0 / h->retargets) : 60000;
        if (s->retarget_ms < 3000) s->retarget_ms = 3000;
        if (s->retarget_ms > 60000) s->retarget_ms = 60000;
        int best = 0;
        for (int k = 1; k < 8; k++)
            if (h->modes[k] > h->modes[best]) best = k;
        s->mode = h->modes[best] ? best : 0;
    }
    pthread_mutex_unlock(&g_lk);
}

// bros35's guesses (the game's enemy kinds: 3 Goomba, 4-6 Koopa Troopa, 7-10 Paratroopa, 11 Spiny, 12 Piranha
// Plant, 13 Buzzy Beetle, 14 Bullet Bill, 15 Blooper, 16 Lakitu, 17 Hammer Bro, 18 Podoboo, 19-23 Cheep Cheep, 24-26
// Bowser): mostly Goombas and Koopas
static const struct { uint8_t kind, weight; } GUESS[] = {
    {3, 34}, {4, 16}, {5, 8}, {7, 8}, {13, 6}, {11, 5}, {14, 5}, {19, 4}, {17, 4}, {15, 3}, {16, 2}, {24, 1},
};

uint32_t habits_enemy(uint64_t since_go_ms) {
    int w[32] = {0}, total = 0;
    pthread_mutex_lock(&g_lk);
    for (int i = 0; i < g_nown + g_nshared; i++)
        for (int k = 3; k < 27; k++) w[k] += at(i)->kinds[k];
    pthread_mutex_unlock(&g_lk);
    for (int k = 0; k < 32; k++) total += w[k];
    if (total < 30) {  // (too few sent yet to go by)
        memset(w, 0, sizeof w), total = 0;
        for (size_t i = 0; i < sizeof GUESS / sizeof *GUESS; i++) w[GUESS[i].kind] = GUESS[i].weight, total += GUESS[i].weight;
    }
    for (int tries = 0; tries < 16; tries++) {
        int r = (int)(rnd() % (uint32_t)total);
        for (int k = 0; k < 32; k++) {
            if (r < w[k]) {
                if (k >= 24 && since_go_ms < 90000) break;  // (Bowser comes from a castle: not in the first minutes)
                return (uint32_t)k;
            }
            r -= w[k];
        }
    }
    return 3;
}

char *habits_text(size_t *n) {
    pthread_mutex_lock(&g_lk);
    size_t cap = (size_t)g_nown * 160 + 64, len = 0;
    char *t = malloc(cap);
    if (t) len = (size_t)snprintf(t, cap, "# bros35 habits 1: %d runs\n", g_nown);
    for (int i = 0; t && i < g_nown && len + 160 < cap; i++) {
        char l[512];
        line_of(&g_own[i], l, sizeof l);
        len += (size_t)snprintf(t + len, cap - len, "%s\n", l);
    }
    pthread_mutex_unlock(&g_lk);
    *n = len;
    return t;
}
