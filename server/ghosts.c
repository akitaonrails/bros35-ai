// bros35-server: recorded runs ("ghosts", see match.h) - tiles that move. A game plays another player back from that
// player's input and other messages alone, frame for frame, so a recorded run sent again as a bot's shows that run
// again in the bot's tile, down to the frame its Mario died (tested on 7-1: a replay without its Dead message still
// died at the recorded frame, in a match with other courses and another seed). So the server keeps every real
// player's run (g_cfg.ghost_dir/*.ghost: the match's courses, then the player's messages from "GO!" on, "<ms> <rpc>
// <hex>" a line), and a match mostly starts on a course there are runs of: bots replay them. A run holds for the
// first course, the same start for everyone; past it, a run made with other courses goes another way and its Mario
// soon dies - the players' games see that in its tile and say so (RPC_TILE_DEATH), and the bot is out there, as a
// player would be. A run used by more than one bot starts a moment later in the others - later in time, frame for
// frame the same run: a game plays another player's course only as that player's input comes in, so the course waits
// for it. (Until 2026-11-29 a copy began with idle frames instead: its Mario stood while the course's enemies came
// on and its Cheep Cheeps and lifts went their way, his recorded jumps then missed them, and nearly every copy died in
// its tile in its first few seconds - most of a match out at once, on any course with enemies near its start.)
// Since 2026-11-28 every bot of a match replays a run whenever there are any (before, a match used runs only now and
// then - 25% + 10% a course, 80% at most - and gave them to a few bots: the other tiles stood still, and a player saw
// the bots move in one match and not in the next). The match starts on a course with runs, likelier one whose runs
// last; its courses are those of the longest run of it, which then holds all the way; each run plays once as it was
// and then in copies, more of the long ones, each copy going out somewhere along its run (so the match thins out
// over its length, not all at once where the runs ended). A player's enemies reach a replaying bot's course
// (bots.c bots_attack_from: its next input carries the enemy's PopEnemy), where they can knock its Mario out as they
// would a player's. A run's target changes happen at the same moments, with the same targeting mode.
// The runs are this server's (g_cfg.ghost_dir) and, for a game's own server, the ones a bros35 server gave it
// (g_cfg.shared_dir: GET /runs, ghosts_bundle).
// A run starts with its player's messages from before "GO!" (at 0 ms): the start item (a Super Mushroom for 20 coins,
// a Fire Flower for 50) is said there, an Item message ~1 s before the first input. A game shows another player as
// starting big only from it. Runs recorded before 2026-11-30 ("ghost 1") don't have it: replayed, a player's Super
// Mario or Fire Mario was a small Mario, who died at the first hit the player took (or the first enemy a fireball got,
// or the first brick a big Mario broke) - in every bot replaying that run at once, often seconds in. Whether such a
// run had a start item isn't known, so it counts only as far as a replay was seen to hold (see "where runs break").
#include "match.h"

#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>

#define GHOST_MAX_FRAMES (60 * 60 * 15)  // (15 minutes)
#define GHOST_KEEP 300                   // (the newest runs kept)
#define GHOST_MIN_FRAMES 600             // (shorter runs aren't worth replaying)
#define RUN_LASTS_BYTES (30 * 130)       // (a run's file of 30 s: ~130 bytes a second - ghosts_prepare's course choice)
#define COPY_FRAMES (60 * 30)            // (copies are of runs that last 30 s or more)
#define GHOST_WITH_START 2               // (a run file's "# bros35 ghost N": from 2 on with its start, 2026-11-30)
#define SEEN_MARGIN 300                  // (a tile death's report can come ~3 s after it: frames not yet seen to hold)

typedef struct { uint32_t frame; uint8_t rpc, n; uint8_t p[32]; } GhostEv;
struct Ghost {
    char name[128];  // its file's
    uint8_t courses[35];
    uint8_t *in;   // the run's input: a 6-bit value a frame
    int nin;
    GhostEv *ev;   // its other messages, at the frames they happened
    int nev;
    int brk_own, brk_other;  // where its replay breaks (see "where runs break"; 0: it holds)
    bool sure;     // its start is known (its messages from before "GO!" are in it: "ghost 2")
    int seen;      // (not sure: how far a replay was seen to hold, in frames)
    bool same;     // (this match: made with the match's courses - it holds past the first)
};
struct GhostRec {
    FILE *f;
    char path[720];
    int frames, tail;
    uint64_t last_ms;  // (its last message, after GO)
    HabitRun h;        // what it shows of the player's habits (habits.c)
};
struct GhostPlan {
    int first;          // the course
    uint8_t lead[35];   // the courses of its longest run: the match's
    Ghost *g[34];
    bool same[34];      // (made with the match's courses: it holds past the first)
    int n, shared;      // (shared: how many are a server's)
};

static uint32_t getb(const uint8_t *p, size_t n, int off, int width) {
    Br r = {p, n, (size_t)off};
    return (uint32_t)br_get(&r, width);
}
// a run file's header line "# bros35 ghost N: ..." -> N (0: not that line)
static int run_version(const char *line) {
    return strncmp(line, "# bros35 ghost ", 15) ? 0 : atoi(line + 15);
}
static void setb(uint8_t *p, int off, int width, uint64_t v) {
    for (int i = 0; i < width; i++) {
        int bit = off + i;
        uint8_t mask = (uint8_t)(0x80 >> (bit & 7));
        if (v >> (width - 1 - i) & 1) p[bit >> 3] |= mask;
        else p[bit >> 3] &= (uint8_t)~mask;
    }
}
// a message's length in bits (the frame it happened in is its last 5), 0: not replayed
static int msg_bits(int rpc) {
    switch (rpc) {
    case RPC_ATTACK: return 7 + 35 + 32 + 5;
    case RPC_POP: return 7 + 7 + 32 + 5;
    case RPC_ROULETTE: case RPC_ITEM: return 7 + 8 + 5;
    case RPC_HURRY: return 7 + 5;
    case RPC_DEAD: return 7 + 7 + 32 + 16 + 5;
    case RPC_FEAT: return 7 + 32 + 16 + 5;
    case RPC_TARGET: return 7 + 8 + 35 + 5;  // (its moment and targeting mode: whom is chosen again, bots.c)
    default: return 0;  // (ChangeWatch: it named that match's players)
    }
}

// ---------------------------------------------------------------- where runs break
// A run replays frame for frame, but for a course's random parts (7-3's flying Cheep Cheeps, 4-1's Lakitu): those go
// by the dice of the game that replays it, not as they went for the player who made it - the same way for every bot
// that replays that run, in every match. Where one went otherwise, the replayed Mario may die in his tile: the run
// breaks there, for every bot replaying it at once. The players' games say so (a tile death of a bot no player's
// enemy reached), and the server keeps that frame (g_cfg.ghost_dir/breaks.txt, "<run's file> <own> <other>"): such a
// run counts only that long - for the course choice, which runs a match uses and which it copies (copies go out
// before it) - and one that breaks within GHOST_MIN_FRAMES isn't replayed. (On 7-3 every long run broke 5 - 8 s in:
// matches there lost nearly every bot at once.) Two kinds: "own", seen with the run on its own courses (or within
// GHOST_MIN_FRAMES: no course is over that soon), and "other", seen with the match's other courses - past its first
// course such a run goes another way, so that one counts only in matches on other courses. A run seen going well past
// its frame is taken off again.
// A run whose start isn't known (from before 2026-11-30: no messages from before "GO!") also counts only as far as a
// replay was seen to hold - every bot replaying it ran its course with no player's enemy in it, while a player's game
// watched, and its Mario didn't die in its tile ("seen", the file's fourth number). Until then it plays only as it
// was (one bot), never in copies: if it had a start item, that costs one bot, not most of a match.
typedef struct { char name[128]; int own, other, seen; } RunBreak;
static RunBreak *g_breaks;
static int g_nbreaks, g_breaks_cap;
static bool g_breaks_read;
static pthread_mutex_t g_breaks_lk = PTHREAD_MUTEX_INITIALIZER;

static const char *base_name(const char *path) {
    const char *s = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') s = p + 1;
    return s;
}
static void copy_name(char *out, size_t n, const char *name) {  // (run names are under 128: is_run)
    size_t l = strlen(name);
    if (l >= n) l = n - 1;
    memcpy(out, name, l);
    out[l] = 0;
}
static void breaks_path(char *out, size_t n) { snprintf(out, n, "%s/breaks.txt", g_cfg.ghost_dir); }

static RunBreak *breaks_add_locked(const char *name) {
    if (g_nbreaks == g_breaks_cap) {
        int cap = g_breaks_cap ? g_breaks_cap * 2 : 64;
        RunBreak *more = realloc(g_breaks, sizeof *g_breaks * (size_t)cap);
        if (!more) return NULL;
        g_breaks = more, g_breaks_cap = cap;
    }
    RunBreak *b = &g_breaks[g_nbreaks++];
    copy_name(b->name, sizeof b->name, name);
    b->own = b->other = b->seen = 0;
    return b;
}
static void breaks_read_locked(void) {
    if (g_breaks_read || !g_cfg.ghost_dir[0]) return;
    g_breaks_read = true;
    char path[800], line[256], name[128];
    breaks_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        int own = 0, other = 0, seen = 0;  // (a line from before 2026-11-30 has no "seen")
        if (sscanf(line, "%127s %d %d %d", name, &own, &other, &seen) < 2 || own < 0 || other < 0 || seen < 0 ||
            (!own && !other && !seen))
            continue;
        RunBreak *b = breaks_add_locked(name);
        if (!b) break;
        b->own = own, b->other = other, b->seen = seen;
    }
    fclose(f);
}
// (the runs still kept only: a run pruned or gone takes its line with it)
static void breaks_save_locked(void) {
    char path[800], tmp[820], run[900];
    breaks_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < g_nbreaks; i++) {
        struct stat st;
        snprintf(run, sizeof run, "%s/%s", g_cfg.ghost_dir, g_breaks[i].name);
        bool kept = !stat(run, &st);
        if (!kept && g_cfg.shared_dir[0]) {
            snprintf(run, sizeof run, "%s/%s", g_cfg.shared_dir, g_breaks[i].name);
            kept = !stat(run, &st);
        }
        if (kept) fprintf(f, "%s %d %d %d\n", g_breaks[i].name, g_breaks[i].own, g_breaks[i].other, g_breaks[i].seen);
    }
    bool ok = !ferror(f);
    if (fclose(f) || !ok) { remove(tmp); return; }
    remove(path);
    rename(tmp, path);
}
static void run_breaks(const char *name, int *own, int *other, int *seen) {
    pthread_mutex_lock(&g_breaks_lk);
    breaks_read_locked();
    *own = *other = *seen = 0;
    for (int i = 0; i < g_nbreaks; i++)
        if (!strcmp(g_breaks[i].name, name)) {
            *own = g_breaks[i].own, *other = g_breaks[i].other, *seen = g_breaks[i].seen;
            break;
        }
    pthread_mutex_unlock(&g_breaks_lk);
}
// frame > 0: the run broke there (the earliest seen is kept); 0: it went on past where it was said to break. own: on
// its own courses
static void run_breaks_at(const char *name, bool own, int frame) {
    if (!g_cfg.ghost_dir[0] || !name[0]) return;
    pthread_mutex_lock(&g_breaks_lk);
    breaks_read_locked();
    int i = 0;
    while (i < g_nbreaks && strcmp(g_breaks[i].name, name)) i++;
    RunBreak *b = i < g_nbreaks ? &g_breaks[i] : frame ? breaks_add_locked(name) : NULL;
    bool changed = false;
    if (b) {
        int *at = own ? &b->own : &b->other;
        if (!frame ? *at != 0 : !*at || frame < *at) *at = frame, changed = true;
        if (!b->own && !b->other && !b->seen) g_breaks[i] = g_breaks[--g_nbreaks];  // (i: it was there - a new one has a frame)
    }
    if (changed) {
        make_dir(g_cfg.ghost_dir);
        breaks_save_locked();
    }
    pthread_mutex_unlock(&g_breaks_lk);
}
// a run whose start isn't known was seen holding this far (it only grows)
static void run_seen_at(const char *name, int frame) {
    if (!g_cfg.ghost_dir[0] || !name[0] || frame <= 0) return;
    pthread_mutex_lock(&g_breaks_lk);
    breaks_read_locked();
    int i = 0;
    while (i < g_nbreaks && strcmp(g_breaks[i].name, name)) i++;
    RunBreak *b = i < g_nbreaks ? &g_breaks[i] : breaks_add_locked(name);
    if (b && frame > b->seen) {
        b->seen = frame;
        make_dir(g_cfg.ghost_dir);
        breaks_save_locked();
    }
    pthread_mutex_unlock(&g_breaks_lk);
}
// where a run breaks when replayed in this match (0: it holds)
static int run_brk(const Ghost *g) {
    int b = g->brk_own;
    if (!g->same && g->brk_other && (!b || g->brk_other < b)) b = g->brk_other;
    return b;
}
// how long a run holds when replayed in this match, in frames (one whose start isn't known: as far as it was seen to)
static int run_holds(const Ghost *g) {
    int b = run_brk(g), h = b && b < g->nin ? b : g->nin;
    return !g->sure && g->seen < h ? g->seen : h;
}

// ---------------------------------------------------------------- the runs kept
static void ghost_free(Ghost *g) {
    if (!g) return;
    free(g->in);
    free(g->ev);
    free(g);
}

static Ghost *ghost_load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    Ghost *g = calloc(1, sizeof *g);
    int cap = 64;
    g->in = malloc(GHOST_MAX_FRAMES);
    g->ev = malloc(sizeof *g->ev * (size_t)cap);
    char line[2048];
    bool courses = false;
    while (g->in && g->ev && fgets(line, sizeof line, f)) {
        if (run_version(line) >= GHOST_WITH_START) g->sure = true;
        if (!strncmp(line, "# courses", 9)) {
            char *s = line + 9;
            for (int i = 0; i < 35; i++) g->courses[i] = (uint8_t)(strtol(s, &s, 10) & 31);
            courses = true;
            continue;
        }
        unsigned long long ms;
        int rpc;
        char hex[200];
        if (line[0] == '#' || sscanf(line, "%llu %d %199s", &ms, &rpc, hex) != 3) continue;
        uint8_t p[32];
        size_t n = 0;
        for (const char *h = hex; h[0] && h[1] && n < sizeof p; h += 2) {
            unsigned v;
            if (sscanf(h, "%2x", &v) != 1) break;
            p[n++] = (uint8_t)v;
        }
        if (rpc == RPC_INPUT) {
            int count = (int)getb(p, n, 7, 5);
            for (int i = 0; i < count && g->nin < GHOST_MAX_FRAMES; i++) g->in[g->nin++] = (uint8_t)getb(p, n, 12 + 6 * i, 6);
            continue;
        }
        int bits = msg_bits(rpc);
        if (!bits || n * 8 < (size_t)bits) continue;
        if (g->nev == cap) {
            GhostEv *more = realloc(g->ev, sizeof *g->ev * (size_t)(cap *= 2));
            if (!more) break;
            g->ev = more;
        }
        GhostEv *e = &g->ev[g->nev++];
        e->frame = (uint32_t)g->nin + getb(p, n, bits - 5, 5);  // (the frame, in the input chunk sent next)
        e->rpc = (uint8_t)rpc;
        e->n = (uint8_t)n;
        memcpy(e->p, p, n);
    }
    fclose(f);
    if (!courses || !g->in || !g->ev || g->nin < 300) {
        ghost_free(g);
        return NULL;
    }
    copy_name(g->name, sizeof g->name, base_name(path));
    run_breaks(g->name, &g->brk_own, &g->brk_other, &g->seen);
    return g;
}

// the courses a run was made with (its file's first lines), and whether its start is known; false: not a run
static bool ghost_courses(const char *path, uint8_t courses[35], bool *sure) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[400];
    bool ok = false;
    if (sure) *sure = false;
    for (int i = 0; i < 3 && !ok && fgets(line, sizeof line, f); i++) {
        if (sure && run_version(line) >= GHOST_WITH_START) *sure = true;
        if (!strncmp(line, "# courses", 9)) {
            char *s = line + 9;
            for (int k = 0; k < 35; k++) courses[k] = (uint8_t)(strtol(s, &s, 10) & 31);
            ok = true;
        }
    }
    fclose(f);
    return ok;
}

static bool is_run(const char *name) {
    size_t len = strlen(name);
    return len >= 7 && len < 128 && !strcmp(name + len - 6, ".ghost");
}

// (lasts: the size of the part that holds when replayed - all of it, unless the run breaks or, its start not known,
// as far as it was seen to hold)
typedef struct { char path[800]; uint8_t courses[35]; long size, lasts; bool shared, sure; } GhostEntry;

// the runs on disk: this server's own, then (shared) a server's (a game's own server); with broken, not those whose
// replay breaks within GHOST_MIN_FRAMES (counted there)
static int list_runs(GhostEntry **out, bool shared, int *broken) {
    int n = 0, cap = 0;
    *out = NULL;
    if (broken) *broken = 0;
    const char *dirs[2] = {g_cfg.ghost_dir, g_cfg.shared_dir};
    for (int k = 0; k < (shared ? 2 : 1); k++) {
        DIR *d = dirs[k][0] ? opendir(dirs[k]) : NULL;
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!is_run(de->d_name)) continue;
            char path[800];
            snprintf(path, sizeof path, "%s/%s", dirs[k], de->d_name);
            uint8_t c[35];
            struct stat st;
            bool sure;
            if (!ghost_courses(path, c, &sure) || stat(path, &st)) continue;
            int brk, other, seen;  // (the course choice: a run holds as long as on its own courses)
            run_breaks(de->d_name, &brk, &other, &seen);
            if (broken && brk && brk < GHOST_MIN_FRAMES) {
                ++*broken;
                continue;
            }
            if (n == cap) {
                GhostEntry *more = realloc(*out, sizeof **out * (size_t)(cap = cap ? cap * 2 : 64));
                if (!more) break;
                *out = more;
            }
            snprintf((*out)[n].path, sizeof (*out)[n].path, "%s", path);
            memcpy((*out)[n].courses, c, 35);
            (*out)[n].size = (long)st.st_size;
            // (~130 bytes a second: RUN_LASTS_BYTES)
            long upto = (long)brk * 130 / 60, held = (long)seen * 130 / 60;
            (*out)[n].lasts = brk && upto < (*out)[n].size ? upto : (*out)[n].size;
            if (!sure && held < (*out)[n].lasts) (*out)[n].lasts = held;
            (*out)[n].shared = k == 1;
            (*out)[n].sure = sure;
            n++;
        }
        closedir(d);
    }
    return n;
}

// (the oldest go past GHOST_KEEP: names sort by date)
static void prune(void) {
    DIR *d = opendir(g_cfg.ghost_dir);
    if (!d) return;
    char (*names)[128] = NULL;
    int n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!is_run(de->d_name)) continue;
        if (n == cap) {
            char (*more)[128] = realloc(names, sizeof *names * (size_t)(cap = cap ? cap * 2 : 512));
            if (!more) break;
            names = more;
        }
        snprintf(names[n++], 128, "%s", de->d_name);
    }
    closedir(d);
    for (int k = 0; k < n - GHOST_KEEP; k++) {
        int old = -1;
        for (int i = 0; i < n; i++)
            if (names[i][0] && (old < 0 || strcmp(names[i], names[old]) < 0)) old = i;
        if (old < 0) break;
        char path[800];
        snprintf(path, sizeof path, "%s/%s", g_cfg.ghost_dir, names[old]);
        remove(path);
        names[old][0] = 0;
    }
    free(names);
}

void ghosts_init(void) {  // (runs left half-written when the server - or the game - stopped mid-match)
    if (!g_cfg.ghost_dir[0]) return;
    DIR *d = opendir(g_cfg.ghost_dir);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        size_t len = strlen(de->d_name);
        if (len > 11 && !strcmp(de->d_name + len - 11, ".ghost.part")) {
            char path[800];
            snprintf(path, sizeof path, "%s/%s", g_cfg.ghost_dir, de->d_name);
            remove(path);
        }
    }
    if (d) closedir(d);
}

// ---------------------------------------------------------------- a match's replays
GhostPlan *ghosts_prepare(int bots) {
    if (g_cfg.before_plan) g_cfg.before_plan();  // (a game's own server: a server's runs on their way may come first)
    habits_init();
    if ((!g_cfg.ghost_dir[0] && !g_cfg.shared_dir[0]) || bots <= 0) return NULL;
    GhostEntry *all;
    int broken, n = list_runs(&all, true, &broken), count[32] = {0}, courses = 0, shared = 0, unsure = 0;
    long longest[32] = {0};
    for (int i = 0; i < n; i++) {
        int c = all[i].courses[0];
        if (!count[c]++) courses++;
        if (all[i].lasts > longest[c]) longest[c] = all[i].lasts;
        shared += all[i].shared;
        unsure += !all[i].sure;
    }
    int percent = g_cfg.ghost_percent >= 0 ? g_cfg.ghost_percent : 100;
    if (n == 0 || !chance(percent)) {
        if (n) LOG("[ghosts] %d recorded runs of %d courses; (test) this match's bots stand at the start\n", n, courses);
        else LOG("[ghosts] no recorded runs yet: this match's bots stand at the start of their courses (a player's run "
                 "of 10 s or more is kept for them)\n");
        free(all);
        return NULL;
    }
    // The course: any with a run that lasts (30 s or more: ghosts_apply copies only those, so every bot has a run to
    // replay), each as likely - else any course with runs. (Until 2026-11-28 much likelier the longer its longest
    // run - by the square of its size in KB: nearly every match started on the same few courses, 7-3 above all; the
    // user: "matches should start at random".)
    int w[32] = {0}, total = 0;
    for (int c = 0; c < 32; c++)
        if (count[c] && longest[c] >= RUN_LASTS_BYTES) w[c] = 1, total++;
    if (!total)
        for (int c = 0; c < 32; c++)
            if (count[c]) w[c] = 1, total++;
    GhostPlan *gp = calloc(1, sizeof *gp);
    int r = (int)(rnd() % (uint32_t)total);
    for (int c = 0; c < 32; c++)
        if (w[c] && (r -= w[c]) < 0) { gp->first = c; break; }
    // its runs, up to 12: the 8 longest, then others at random
    int idx[512], ni = 0;
    for (int i = 0; i < n && ni < 512; i++)
        if (all[i].courses[0] == gp->first) idx[ni++] = i;
    for (int i = 1; i < ni; i++)  // (longest first)
        for (int j = i; j > 0 && all[idx[j]].lasts > all[idx[j - 1]].lasts; j--) { int t = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = t; }
    for (int i = ni - 1; i > 8; i--) {
        int j = 8 + (int)(rnd() % (uint32_t)(i - 7)), t = idx[i];
        idx[i] = idx[j], idx[j] = t;
    }
    if (!ni) {  // (can't be: the course was picked from the runs)
        free(gp), free(all);
        return NULL;
    }
    memcpy(gp->lead, all[idx[0]].courses, 35);
    long lead_size = all[idx[0]].lasts;
    for (int k = 0; k < ni && gp->n < 12 && gp->n < bots; k++) {
        Ghost *g = ghost_load(all[idx[k]].path);
        if (!g) continue;
        gp->same[gp->n] = g->same = !memcmp(all[idx[k]].courses, gp->lead, 35);
        gp->shared += all[idx[k]].shared;
        gp->g[gp->n++] = g;
    }
    LOG("[ghosts] %d recorded runs of %d courses (%d from a bros35 server; %d more break at once when replayed; %d "
        "without their start, counted as far as seen to hold); this match starts on %d-%d, which has %d (the longest "
        "holds ~%ld s)\n", n, courses, shared, broken, unsure, gp->first / 4 + 1, gp->first % 4 + 1, ni,
        lead_size / 130);
    free(all);
    if (!gp->n) free(gp), gp = NULL;
    return gp;
}

void ghosts_apply(Match *m, GhostPlan *gp) {
    for (int i = 0; i < 35; i++) m->run[i] = (GhostRun){0}, m->scripted[i] = m->tile_dead[i] = false;
    if (!gp) return;
    // the match's courses: the longest run's (course N is player N-1's): that run holds past the first course, and so
    // does any made in the same match
    for (int i = 0; i < 35; i++)
        if (!m->is_human[i]) m->p[i].level = gp->lead[i];
    int bots[35], nb = 0;
    for (int i = 0; i < 35; i++)
        if (!m->is_human[i]) bots[nb++] = i;
    for (int i = nb - 1; i > 0; i--) {
        int j = (int)(rnd() % (uint32_t)(i + 1)), t = bots[i];
        bots[i] = bots[j], bots[j] = t;
    }
    for (int k = 0; k < gp->n; k++) m->ghosts[m->nghosts++] = gp->g[k];
    // each run once as it was, then copies for the other bots of the runs that last (30 s or more, and at least 40%
    // of the longest: copies of a run that ends within seconds would empty the match as soon) - likelier the longer
    // the run, twice as likely when it holds past the first course - each starting a moment later (0.25 - 4 s), and
    // going out somewhere along it (a run that breaks: before it does - see "where runs break"; one whose start isn't
    // known: before where it was seen to hold - and none of one not yet seen to hold 30 s, or its copies would all go
    // out within seconds)
    int used = 0, copies = 0, wt[34], total = 0, longest = 0;
    for (int k = 0; k < gp->n; k++)
        if (run_holds(gp->g[k]) > longest) longest = run_holds(gp->g[k]);
    int lasts = longest * 4 / 10 > COPY_FRAMES ? longest * 4 / 10 : COPY_FRAMES;
    if (lasts > longest) lasts = longest;
    for (int k = 0; k < gp->n; k++) {
        int holds = run_holds(gp->g[k]), need = gp->g[k]->sure ? GHOST_MIN_FRAMES : COPY_FRAMES;
        wt[k] = holds >= lasts && holds >= need ? holds / 60 * (gp->same[k] ? 2 : 1) + 1 : 0;
        total += wt[k];
    }
    for (int k = 0; k < gp->n && used < nb; k++) {
        int b = bots[used++];
        m->run[b] = (GhostRun){.g = gp->g[k], .active = true};
        m->scripted[b] = true;
    }
    while (used < nb && total > 0) {
        int r = (int)(rnd() % (uint32_t)total), k = 0;
        while (k < gp->n - 1 && (!wt[k] || (r -= wt[k]) >= 0)) k++;
        int b = bots[used++], len = run_holds(gp->g[k]);
        int lo = len * 35 / 100 > 1500 ? len * 35 / 100 : 1500;  // (not before 25 s, nor in a run's first third)
        // (a short one that holds only partway: in its second half, before it may not)
        int out = len > lo ? rnd_in(lo, len) : len < gp->g[k]->nin ? rnd_in(len / 2, len) : 0;
        m->run[b] = (GhostRun){.g = gp->g[k], .late_ms = rnd_in(250, 4000), .active = true, .out_frame = out};
        m->scripted[b] = true;
        copies++;
    }
    LOG("[match %u] all %d bots replay recorded runs of %d-%d: %d runs as they were (%d of them a server's), %d copies\n",
        m->gid, used, gp->first / 4 + 1, gp->first % 4 + 1, gp->n, gp->shared, copies);
    // (which bot replays which run - "bot:run", a copy's later start "+ms", its own knockout "/frame" - so a tile
    // death in the log says whose run it was)
    char list[1600];
    int at = 0;
    for (int i = 0; i < 35 && at < (int)sizeof list - 24; i++) {
        const GhostRun *r = &m->run[i];
        if (!r->g) continue;
        int k = 0;
        while (k < gp->n - 1 && gp->g[k] != r->g) k++;
        at += snprintf(list + at, sizeof list - (size_t)at, " %d:%d", i, k);
        if (r->late_ms) at += snprintf(list + at, sizeof list - (size_t)at, "+%dms", r->late_ms);
        if (r->out_frame) at += snprintf(list + at, sizeof list - (size_t)at, "/%d", r->out_frame);
    }
    LOG("[match %u] bot:run%s\n", m->gid, list);
    at = 0;
    for (int k = 0; k < gp->n && at < (int)sizeof list - 160; k++) {  // ("start?": seen to hold so far, its start not known)
        at += snprintf(list + at, sizeof list - (size_t)at, " %d=%s", k, gp->g[k]->name);
        if (!gp->g[k]->sure) at += snprintf(list + at, sizeof list - (size_t)at, "(start? %d)", gp->g[k]->seen);
    }
    LOG("[match %u] its runs:%s\n", m->gid, list);
    free(gp);
}

// one input chunk of bot b's run (and the messages in its frames before it), as that bot's
static void send_chunk(Match *m, int b, uint64_t now, int keep) {
    GhostRun *r = &m->run[b];
    const Ghost *g = r->g;
    int total = g->nin, from = r->chunk * 30;
    if (from >= total) {
        // (the run is over with the bot still in - its player won, or left: it stands there, so it goes out in a
        // moment rather than stand still for the match's pace)
        r->active = false;
        m->scripted[b] = false;
        m->due_ko[b] = now + (uint64_t)rnd_in(1500, 4000), m->due_killer[b] = bots_credit(m, b, now);
        LOG("[match %u] bot %d's run is over (%d frames): out in a moment\n", m->gid, b, g->nin);
        return;
    }
    int count = total - from < 30 ? total - from : 30;
    bool last = from + count >= total;
    int out_killer = -1;
    // (a copy's own knockout: in this chunk, as a player's Dead would be)
    bool planned = r->out_frame && from >= r->out_frame && !r->dead_sent && m->alive[b] && m->bots_left > keep;
    for (int i = 0; i < g->nev; i++) {
        const GhostEv *e = &g->ev[i];
        int at = (int)e->frame;
        if (at < from || (at >= from + 30 && !last)) continue;
        uint8_t p[32];
        memcpy(p, e->p, e->n);
        int bits = msg_bits(e->rpc);
        setb(p, 0, 7, (uint64_t)b);
        setb(p, bits - 5, 5, (uint64_t)(at - from < 30 ? at - from : 29));
        if (e->rpc == RPC_TARGET) {  // (a target change here: whom is chosen again, the same way)
            bots_run_target(m, b, (int)getb(p, e->n, 7, 8), now);
            continue;
        }
        if (e->rpc == RPC_ATTACK) {  // (the enemy it stomped goes to its targets now)
            if (!m->target_mask[b]) continue;
            setb(p, 7, 35, m->target_mask[b]);
        }
        if (e->rpc == RPC_POP) {  // (who sent it: a player of that match - here anyone but the bot itself)
            int from_id = (int)getb(p, e->n, 7, 7);
            if (from_id == b || from_id >= 35) setb(p, 7, 7, (uint64_t)((b + 1) % 35));
        }
        if (e->rpc == RPC_DEAD) {
            // (not the match's last one, nor after a copy's own knockout; a copy plays the run frame for frame, so its
            // Mario dies here as the run's did - unless an enemy a player sent it changed that, and then the players'
            // games say where it does)
            if (r->dead_sent || planned || !m->alive[b] || m->bots_left <= keep) continue;
            out_killer = bots_credit(m, b, now);
            setb(p, 7, 7, (uint64_t)out_killer);
            r->dead_sent = true;
        }
        match_send_raw(m, -1, m->p[b].node, e->rpc, p, e->n);
        if (e->rpc == RPC_ATTACK) bots_count_attack(m, m->target_mask[b]);
    }
    if (m->pop_kind[b] && !planned && out_killer < 0) {  // (an enemy a player sent it: into its course, with this input)
        Bw w = {0};
        bw_put(&w, (uint64_t)b, 7);
        bw_put(&w, (uint64_t)m->pop_from[b], 7);
        bw_put(&w, m->pop_kind[b], 32);
        bw_put(&w, (uint64_t)rnd_in(0, 29), 5);
        match_send(m, -1, m->p[b].node, RPC_POP, &w);
        bw_free(&w);
        m->pop_kind[b] = 0;
        m->pops_sent++;
        r->changed = true;
    }
    if (planned) {
        out_killer = bots_killer(m, b, now);
        Bw w = {0};
        bw_put(&w, (uint64_t)b, 7);
        bw_put(&w, (uint64_t)out_killer, 7);
        bw_put(&w, 0, 32);
        bw_put(&w, 0, 16);
        bw_put(&w, (uint64_t)rnd_in(0, count - 1), 5);
        match_send(m, -1, m->p[b].node, RPC_DEAD, &w);
        bw_free(&w);
        r->dead_sent = true;
    }
    Bw w = {0};
    bw_put(&w, (uint64_t)b, 7);
    // (a run's last chunk: a full 30 frames, idle past the run's end. A game takes a player's Dead only once that
    // player's playback has gone past the Dead's frame, and a run ends on the frame of its Dead - its player sent
    // nothing more: in a game whose replay of the run hadn't died there by itself (another seed: 7-3's Cheep Cheeps)
    // the bot stood there alive for good while the server had it out - frozen tiles, no winner; issue #2)
    int sent = last ? 30 : count;
    bw_put(&w, (uint64_t)sent, 5);
    for (int f = from; f < from + sent; f++) bw_put(&w, f >= total ? 0 : g->in[f], 6);
    match_send(m, -1, m->p[b].node, RPC_INPUT, &w);
    bw_free(&w);
    r->chunk++;
    if (out_killer >= 0) {
        r->active = false;  // (the rest after its knockout isn't played)
        LOG("[match %u] bot %d is out %s (%d frames in)\n", m->gid, b, planned ? "partway through its copy of a run"
            : "where its run ended", from + count);
        bots_knocked_out(m, b, out_killer, now, true);
    }
}

static void hex_line(char *out, size_t size, const uint8_t *p, size_t n);

void ghosts_go(Match *m, uint64_t go) {
    for (int b = 0; b < 35; b++)
        if (m->run[b].active)
            m->run[b].start = go + (uint64_t)rnd_in(0, 300) + (uint64_t)m->run[b].late_ms, m->tile_dead[b] = false;
    if (!g_cfg.ghost_dir[0]) return;
    make_dir(g_cfg.ghost_dir);
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    for (int k = 0; k < m->n; k++) {
        Human *h = &m->h[k];
        if (h->id < 0 || h->left || m->rec[k]) continue;
        GhostRec *r = calloc(1, sizeof *r);
        snprintf(r->path, sizeof r->path, "%s/%04d%02d%02d-%02d%02d%02d-%u-%d.ghost.part", g_cfg.ghost_dir,
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, m->gid, h->id);
        r->f = fopen(r->path, "w");
        if (!r->f) {
            free(r);
            continue;
        }
        r->h.first_attack = -1;
        r->h.course = m->p[0].level & 31;
        fprintf(r->f, "# bros35 ghost %d: a player's run (server/ghosts.c), with its start\n# courses", GHOST_WITH_START);
        for (int i = 0; i < 35; i++) fprintf(r->f, " %d", m->p[i].level);
        fprintf(r->f, "\n");
        // (what it said before "GO!" - its start item, if it bought one: at 0 ms, before its first input, as it was)
        for (int i = 0; i < h->npre; i++) {
            char hex[72];
            hex_line(hex, sizeof hex, h->pre[i].p, h->pre[i].n);
            fprintf(r->f, "0 %d %s\n", h->pre[i].rpc, hex);
        }
        m->rec[k] = r;
    }
}

// (a player's game is there to see the bots' tiles: each says when a bot's Mario dies in its tile)
static bool games_watch(const Match *m) {
    for (int k = 0; k < m->n; k++)
        if (m->h[k].id >= 0 && !m->h[k].left) return true;
    return false;
}

void ghosts_tick(Match *m, uint64_t now, int keep) {
    for (int b = 0; b < 35; b++) {
        GhostRun *r = &m->run[b];
        // (a bot that had a run - over or not - and is still in: its Mario may yet die in its tile, e.g. over a pit
        // as its input ran out)
        if (!r->g || r->dead_sent || m->is_human[b] || !m->alive[b]) { r->active = false; continue; }
        // (the frame the server is at is up to ~2 s past the death: the game's report rides on its next message)
        int frame = r->chunk * 30, died = frame - 60 > 1 ? frame - 60 : 1;
        if (m->tile_dead[b] && m->bots_left > keep) {
            r->active = false;
            r->dead_sent = true;
            m->scripted[b] = false;
            if (r->late_ms)
                LOG("[match %u] bot %d's Mario died in its tile, %d frames into its run (a copy, started %.1f s "
                    "later)\n", m->gid, b, frame, r->late_ms / 1000.0);
            else
                LOG("[match %u] bot %d's Mario died in its tile, %d frames into its run\n", m->gid, b, frame);
            // (no player's enemy reached it, and its run went on there: the run breaks about there - on its own
            // courses, or within GHOST_MIN_FRAMES, wherever it's replayed)
            Ghost *g = r->g;
            bool own = g->same || died < GHOST_MIN_FRAMES;
            int *had = own ? &g->brk_own : &g->brk_other;
            if (!r->changed && died < g->nin && (!*had || died < *had)) {
                *had = died;
                run_breaks_at(g->name, own, died);
                LOG("[ghosts] run %s breaks when replayed%s, ~%d frames in: it counts that long from now on%s\n",
                    g->name, own ? "" : " on other courses", died,
                    died < GHOST_MIN_FRAMES ? " (too short: not replayed again)" : "");
            }
            bots_knocked_out(m, b, bots_credit(m, b, now), now, false);
            continue;
        }
        // (one said to break, still going well past there - 7 s: a report from a player who is out comes every 2 s -
        // with a game there to see it: it holds after all. On other courses only an "other" one says so: an own
        // one may be past the first course)
        int *had = r->g->same ? &r->g->brk_own : &r->g->brk_other;
        if (*had && !r->changed && frame > *had + 420 && games_watch(m)) {
            LOG("[ghosts] run %s goes on past ~%d frames%s, where it was said to break\n", r->g->name, *had,
                r->g->same ? "" : " on other courses");
            run_breaks_at(r->g->name, r->g->same, 0);
            *had = 0;
        }
        // (its start not known: it holds as far as its Mario is seen alive in its tile - no player's enemy in its
        // course, a game there to see it, the last few seconds not yet: a report can still come)
        Ghost *g = r->g;
        if (!g->sure && !r->changed && games_watch(m)) {
            int held = frame - SEEN_MARGIN < g->nin ? frame - SEEN_MARGIN : g->nin;
            if (held >= g->seen + 300 || (held == g->nin && g->seen < held)) {  // (breaks.txt: every 5 s at most)
                bool copied = g->seen < COPY_FRAMES && held >= COPY_FRAMES;
                g->seen = held;
                run_seen_at(g->name, held);
                if (copied)
                    LOG("[ghosts] run %s (its start not known) holds 30 s when replayed: it has copies from now on\n",
                        g->name);
            }
        }
        while (r->active && now >= r->start + (uint64_t)(r->chunk + 1) * 500) send_chunk(m, b, now, keep);
    }
}

// A player watches bot id (its ChangeWatch, once out): a bot that never had a run stands at the start of the match's
// first course, and the match's runs are all of that course - one of them starts on it now, so what's watched moves.
void ghosts_watched(Match *m, int id, uint64_t now) {
    if (id < 0 || id >= 35 || m->is_human[id] || !m->alive[id]) return;
    if (m->run[id].g && !m->run[id].active && !m->run[id].dead_sent) {  // (its run is over: it stands still - out soon)
        m->due_ko[id] = now + 2500, m->due_killer[id] = 127;
        return;
    }
    if (m->run[id].g || !m->nghosts) return;
    m->run[id] = (GhostRun){.g = m->ghosts[rnd() % (uint32_t)m->nghosts], .start = now, .active = true};
    m->scripted[id] = true;
    m->tile_dead[id] = false;
    LOG("[match %u] bot %d is watched: it replays a recorded run (%d frames)\n", m->gid, id, m->run[id].g->nin);
}

void ghosts_tile_death(Match *m, int hk, int id) {
    if (id < 0 || id >= 35 || m->is_human[id] || !m->alive[id] || !m->run[id].g || m->run[id].dead_sent ||
        m->tile_dead[id])
        return;
    m->tile_dead[id] = true;
    LOG("[match %u] player %d's game: bot %d's Mario died in its tile\n", m->gid, m->h[hk].id, id);
}

// ---------------------------------------------------------------- recording
static void hex_line(char *out, size_t size, const uint8_t *p, size_t n) {
    size_t at = 0;
    out[0] = 0;
    for (size_t i = 0; i < n && at + 3 < size; i++) at += (size_t)snprintf(out + at, size - at, "%02x", p[i]);
}

// what a player's message shows of its habits (m NULL: a run read back from its file - who knocked it out, a player
// or a bot, and its place aren't known)
static void habit_count(HabitRun *h, const Match *m, int rpc, const uint8_t *p, size_t n, uint64_t t) {
    switch (rpc) {
    case RPC_ATTACK:
        if (n >= 10) {
            uint32_t k = getb(p, n, 42, 32);
            h->attacks++;
            if (k < 32) h->kinds[k]++;
            if (h->first_attack < 0) h->first_attack = (double)t / 1000.0;
        }
        break;
    case RPC_TARGET:
        if (n >= 2) h->retargets++, h->modes[getb(p, n, 7, 8) & 7]++;
        break;
    case RPC_POP: h->pops++; break;
    case RPC_ITEM: h->items++; break;
    case RPC_DEAD:
        if (n >= 2 && !h->out) {
            int killer = (int)getb(p, n, 7, 7);
            h->out = killer >= 35 ? 'f' : !m ? 'b' : m->is_human[killer] ? 'p' : 'b';
            h->place = m ? bots_in_count(m) : 0;
        }
        break;
    }
}

void ghosts_record(Match *m, int hk, int rpc, const uint8_t *p, size_t n) {
    if (rpc < RPC_INPUT || rpc > RPC_WATCH || n > 32) return;
    if (!m->go_ms) {  // (before "GO!": kept for its run's start - ghosts_go)
        Human *h = &m->h[hk];
        if (h->npre < (int)(sizeof h->pre / sizeof h->pre[0])) {
            h->pre[h->npre].rpc = (uint8_t)rpc;
            h->pre[h->npre].n = (uint8_t)n;
            memcpy(h->pre[h->npre].p, p, n);
            h->npre++;
        }
        return;
    }
    GhostRec *r = m->rec[hk];
    if (!r || !r->f) return;
    char hex[72];
    hex_line(hex, sizeof hex, p, n);
    uint64_t t = mono_ms() - m->go_ms;
    fprintf(r->f, "%llu %d %s\n", (unsigned long long)t, rpc, hex);
    r->last_ms = t;
    habit_count(&r->h, m, rpc, p, n, t);
    if (rpc == RPC_INPUT && n >= 2) r->frames += (int)getb(p, n, 7, 5);
    // (the player is out: the run ends with the input chunk its Dead happened in)
    if (rpc == RPC_DEAD) r->tail = 1;
    else if ((rpc == RPC_INPUT && r->tail > 0 && --r->tail == 0) || r->frames >= GHOST_MAX_FRAMES) ghosts_record_end(m, hk);
}

void ghosts_record_end(Match *m, int hk) {
    GhostRec *r = m->rec[hk];
    if (!r) return;
    m->rec[hk] = NULL;
    fclose(r->f);
    if (r->frames >= 120) {  // (its habits: any run of 2 s or more - the short ones say how players go out early)
        r->h.secs = (double)r->last_ms / 1000.0;
        r->h.frames = r->frames;
        if (!r->h.out) r->h.out = 'n', r->h.place = bots_in_count(m);
        habits_add(&r->h);
    }
    size_t len = strlen(r->path);
    if (r->frames < GHOST_MIN_FRAMES) {
        remove(r->path);
        free(r);
        return;
    }
    char done[720];
    snprintf(done, sizeof done, "%.*s", (int)(len - 5), r->path);  // (without ".part")
    remove(done);
    if (rename(r->path, done) == 0) {
        LOG("[match %u] player %d's run is kept for the bots (%d frames)\n", m->gid, m->h[hk].id, r->frames);
        prune();
        if (g_cfg.on_run_kept) g_cfg.on_run_kept(done);  // (a game's own server: the game sends it on)
    } else remove(r->path);
    free(r);
}

void ghosts_free(Match *m) {
    for (int k = 0; k < m->n; k++) ghosts_record_end(m, k);
    for (int i = 0; i < m->nghosts; i++) ghost_free(m->ghosts[i]);
    m->nghosts = 0;
}

// ---------------------------------------------------------------- the runs for games' own bot matches
// GET /runs (conn.c): a bros35 game's own server replays these in its bot matches (runtime/net/localnex.c), so they
// move like the players online even before the game has runs of its own. Of each course, its 3 longest runs and its
// 3 newest; the whole at most 3 MB. Made again at most every 5 minutes.
char *ghosts_bundle(size_t *n) {
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    static char *cached;
    static size_t cached_n;
    static uint64_t made;
    pthread_mutex_lock(&lk);
    uint64_t now = mono_ms();
    if (!cached || now - made > 300000) {
        free(cached), cached = NULL, cached_n = 0;
        GhostEntry *all = NULL;
        int broken, count = g_cfg.ghost_dir[0] ? list_runs(&all, false, &broken) : 0;  // (only this server's own)
        bool *take = calloc((size_t)count + 1, 1);
        for (int c = 0; c < 32 && take; c++) {
            int idx[512], ni = 0;
            for (int i = 0; i < count && ni < 512; i++)
                if (all[i].courses[0] == c) idx[ni++] = i;
            for (int pass = 0; pass < 2; pass++) {  // (the longest, then the newest - names sort by date)
                for (int i = 1; i < ni; i++)
                    for (int j = i; j > 0; j--) {
                        bool before = pass ? strcmp(all[idx[j]].path, all[idx[j - 1]].path) > 0
                                           : all[idx[j]].lasts > all[idx[j - 1]].lasts;
                        if (!before) break;
                        int t = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = t;
                    }
                for (int i = 0; i < ni && i < 3; i++) take[idx[i]] = true;
            }
        }
        size_t cap = 3u << 20, len = 0;
        char *b = take ? malloc(cap) : NULL;
        if (b) len = (size_t)snprintf(b, cap, "# bros35 runs 1\n");
        for (int i = 0; b && i < count; i++) {
            if (!take[i]) continue;
            FILE *f = fopen(all[i].path, "rb");
            if (!f) continue;
            const char *name = strrchr(all[i].path, '/');
            name = name ? name + 1 : all[i].path;
            if (len + (size_t)all[i].size + 200 > cap) { fclose(f); break; }
            len += (size_t)snprintf(b + len, cap - len, "=== %s %ld\n", name, all[i].size);
            len += fread(b + len, 1, (size_t)all[i].size, f);
            fclose(f);
        }
        free(take);
        free(all);
        cached = b, cached_n = len, made = now;
    }
    char *out = cached ? malloc(cached_n + 1) : NULL;
    if (out) memcpy(out, cached, cached_n), out[cached_n] = 0;
    *n = out ? cached_n : 0;
    pthread_mutex_unlock(&lk);
    return out;
}

// A server with runs but no habits yet (one from before 2026-11-28): its runs' habits, read back from them once
// (srv_start), oldest first
void ghosts_habits_backfill(void) {
    if (!g_cfg.ghost_dir[0] || habits_count()) return;
    char hp[800];
    snprintf(hp, sizeof hp, "%s/habits.txt", g_cfg.ghost_dir);
    FILE *had = fopen(hp, "r");
    if (had) { fclose(had); return; }
    GhostEntry *all;
    int n = list_runs(&all, false, NULL), added = 0;
    for (int i = 1; i < n; i++)  // (by name: by date)
        for (int j = i; j > 0 && strcmp(all[j].path, all[j - 1].path) < 0; j--) {
            GhostEntry t = all[j];
            all[j] = all[j - 1], all[j - 1] = t;
        }
    for (int i = 0; i < n; i++) {
        FILE *f = fopen(all[i].path, "r");
        if (!f) continue;
        HabitRun h = {.first_attack = -1, .course = all[i].courses[0]};
        uint64_t last = 0;
        char line[2048];
        while (fgets(line, sizeof line, f)) {
            unsigned long long ms;
            int rpc;
            char hex[200];
            if (line[0] == '#' || sscanf(line, "%llu %d %199s", &ms, &rpc, hex) != 3) continue;
            uint8_t p[32];
            size_t k = 0;
            for (const char *x = hex; x[0] && x[1] && k < sizeof p; x += 2) {
                unsigned v;
                if (sscanf(x, "%2x", &v) != 1) break;
                p[k++] = (uint8_t)v;
            }
            last = ms;
            if (rpc == RPC_INPUT && k >= 2) h.frames += (int)getb(p, k, 7, 5);
            habit_count(&h, NULL, rpc, p, k, ms);
        }
        fclose(f);
        if (h.frames < 120) continue;
        h.secs = (double)last / 1000.0;
        if (!h.out) h.out = 'n';
        habits_add(&h);
        added++;
    }
    free(all);
    if (added) LOG("[ghosts] the players' habits, read from the %d recorded runs kept: habits.txt\n", added);
}

// ---------------------------------------------------------------- runs games send (POST /runs)
// Only what a run is made of gets in: its "# courses" line (35 courses), then "<ms> <rpc> <hex>" lines - the match
// messages a player's game sends (RPC 31-40), 32 bytes at most, in time order, within 15 minutes - with 10 s to 15
// minutes of input. The file is written again from those lines alone, named by when it came and a hash of it (the
// same run sent twice is kept once). At most 12 runs an hour from one address and 240 an hour in all.
int ghosts_upload(const char *body, size_t n, const char *ip, char *why, size_t wn) {
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    static struct { char ip[64]; uint64_t since; int count; } who[64];
    static uint64_t all_since;
    static int all_count;
    if (!g_cfg.ghost_dir[0]) { snprintf(why, wn, "this server keeps no runs"); return 400; }
    if (n > 256 * 1024) { snprintf(why, wn, "too big"); return 400; }
    // (check it all first, into the file's text)
    size_t cap = n + 256, len = 0;
    char *out = malloc(cap);
    if (!out) { snprintf(why, wn, "no memory"); return 400; }
    // (its start - its messages from before "GO!" - is in it only if its game said so: a game whose own server
    // records them, "ghost 2"; older ones' runs don't have it)
    bool with_start = n > 20 && run_version(body) >= GHOST_WITH_START;
    len = (size_t)snprintf(out, cap, "# bros35 ghost %d: a player's run, sent by its game (server/ghosts.c)%s\n",
                           with_start ? GHOST_WITH_START : 1, with_start ? ", with its start" : "");
    bool courses = false;
    int frames = 0, lines = 0, c0 = -1;
    unsigned long long last = 0;
    const char *bad = NULL;
    for (const char *p = body, *end = body + n; p < end && !bad;) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = (size_t)((nl ? nl : end) - p);
        char line[400];
        if (ll >= sizeof line) { bad = "a line too long"; break; }
        memcpy(line, p, ll);
        line[ll] = 0;
        if (ll && line[ll - 1] == '\r') line[--ll] = 0;
        p = nl ? nl + 1 : end;
        if (!ll) continue;
        if (!strncmp(line, "# courses", 9)) {
            if (courses) { bad = "two course lists"; break; }
            int k = 0;
            char *q = line + 9, *e;
            for (; k < 35; k++) {
                long v = strtol(q, &e, 10);
                if (e == q || v < 0 || v > 31) break;
                if (!k) c0 = (int)v;
                q = e;
            }
            while (*q == ' ') q++;
            if (k != 35 || *q) { bad = "a course list that isn't 35 courses"; break; }
            courses = true;
            len += (size_t)snprintf(out + len, cap - len, "%s\n", line);
            continue;
        }
        if (line[0] == '#') continue;  // (its own comments: not kept)
        unsigned long long ms;
        int rpc, used = 0;
        char hex[80];
        if (!courses) { bad = "messages before the course list"; break; }
        if (sscanf(line, "%llu %d %79s%n", &ms, &rpc, hex, &used) != 3 || line[used]) { bad = "a line that isn't a message"; break; }
        size_t hl = strlen(hex);
        if (rpc < RPC_INPUT || rpc > RPC_WATCH || !hl || hl % 2 || hl > 64 || ms < last || ms > 16ull * 60 * 1000) {
            bad = "a message out of order or of another kind";
            break;
        }
        uint8_t b[32];
        for (size_t i = 0; i < hl; i += 2) {
            unsigned v;
            if (!isxdigit((unsigned char)hex[i]) || !isxdigit((unsigned char)hex[i + 1]) || sscanf(hex + i, "%2x", &v) != 1) {
                bad = "a message that isn't hex";
                break;
            }
            b[i / 2] = (uint8_t)v;
        }
        if (bad) break;
        if (rpc == RPC_INPUT) frames += hl >= 4 ? (int)getb(b, hl / 2, 7, 5) : 0;
        last = ms;
        lines++;
        len += (size_t)snprintf(out + len, cap - len, "%llu %d %s\n", ms, rpc, hex);
    }
    if (!bad && !courses) bad = "no course list";
    if (!bad && (frames < GHOST_MIN_FRAMES || frames > GHOST_MAX_FRAMES)) bad = "too short or too long";
    if (bad) {
        free(out);
        snprintf(why, wn, "%s", bad);
        LOG("[ghosts] a run sent by %s is refused: %s\n", ip, bad);
        return 400;
    }
    pthread_mutex_lock(&lk);
    uint64_t now = mono_ms();
    if (!all_since || now - all_since > 3600000) all_since = now, all_count = 0;
    int slot = -1, oldest = 0;
    for (int i = 0; i < 64 && slot < 0; i++)
        if (!strcmp(who[i].ip, ip)) slot = i;
    if (slot < 0) {
        for (int i = 1; i < 64; i++)
            if (who[i].since < who[oldest].since) oldest = i;
        slot = oldest;
        snprintf(who[slot].ip, sizeof who[slot].ip, "%s", ip);
        who[slot].since = now, who[slot].count = 0;
    }
    if (now - who[slot].since > 3600000) who[slot].since = now, who[slot].count = 0;
    if (who[slot].count >= 12 || all_count >= 240) {
        pthread_mutex_unlock(&lk);
        free(out);
        snprintf(why, wn, "too many runs this hour");
        return 429;
    }
    uint8_t h[20];
    sha1(out, len, h);
    char tag[24];
    snprintf(tag, sizeof tag, "-up-%02x%02x%02x%02x.ghost", h[0], h[1], h[2], h[3]);
    bool have = false;
    DIR *d = opendir(g_cfg.ghost_dir);
    struct dirent *de;
    while (d && (de = readdir(d)) && !have) {
        size_t l = strlen(de->d_name), tl = strlen(tag);
        have = l > tl && !strcmp(de->d_name + l - tl, tag);
    }
    if (d) closedir(d);
    if (have) {
        pthread_mutex_unlock(&lk);
        free(out);
        snprintf(why, wn, "already here");
        return 200;
    }
    who[slot].count++, all_count++;
    make_dir(g_cfg.ghost_dir);
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char path[800], part[820];
    snprintf(path, sizeof path, "%s/%04d%02d%02d-%02d%02d%02d%s", g_cfg.ghost_dir, tm.tm_year + 1900, tm.tm_mon + 1,
             tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, tag);
    snprintf(part, sizeof part, "%s.part", path);
    FILE *f = fopen(part, "wb");
    bool ok = f && fwrite(out, 1, len, f) == len;
    if (f) ok &= fclose(f) == 0;
    if (ok) ok = rename(part, path) == 0;
    if (!ok) remove(part);
    pthread_mutex_unlock(&lk);
    if (!ok) {
        free(out);
        snprintf(why, wn, "it couldn't be written");
        return 400;
    }
    // its habits, as a run recorded here would leave them
    HabitRun hr = {.first_attack = -1, .course = c0, .frames = frames, .secs = (double)last / 1000.0};
    for (const char *p = out; (p = strchr(p, '\n')) && *++p;) {
        unsigned long long ms;
        int rpc;
        char hex[80];
        if (*p == '#' || sscanf(p, "%llu %d %79s", &ms, &rpc, hex) != 3) continue;
        uint8_t b[32];
        size_t k = 0;
        for (const char *x = hex; x[0] && x[1] && k < sizeof b; x += 2) {
            unsigned v;
            if (sscanf(x, "%2x", &v) != 1) break;
            b[k++] = (uint8_t)v;
        }
        habit_count(&hr, NULL, rpc, b, k, ms);
    }
    if (!hr.out) hr.out = 'n';
    habits_add(&hr);
    free(out);
    prune();
    LOG("[ghosts] a run sent by %s is kept (%d-%d, %d frames, %d messages)\n", ip, c0 / 4 + 1, c0 % 4 + 1, frames, lines);
    snprintf(why, wn, "kept");
    return 200;
}
