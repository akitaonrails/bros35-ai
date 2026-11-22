// bros35-server: recorded runs ("ghosts", see match.h) - tiles that move. A game plays another player back from that
// player's input and other messages alone, frame for frame, so a recorded run sent again as a bot's shows that run
// again in the bot's tile, down to the frame its Mario died (tested on 7-1: a replay without its Dead message still
// died at the recorded frame, in a match with other courses and another seed). So the server keeps every real
// player's run (g_cfg.ghost_dir/*.ghost: the match's courses, then the player's messages from "GO!" on, "<ms> <rpc>
// <hex>" a line), and a match mostly starts on a course there are runs of: bots replay them. A run holds for the
// first course, the same start for everyone; past it, a run made with other courses goes another way and its Mario
// soon dies - the players' games see that in its tile and say so (RPC_TILE_DEATH), and the bot is out there, as a
// player would be. A run used by more than one bot starts a moment later in the others (idle frames first), so the
// enemies and platforms meet it at other times and the copies part ways.
#include "match.h"

#include <dirent.h>
#include <time.h>

#define GHOST_MAX_FRAMES (60 * 60 * 15)  // (15 minutes)
#define GHOST_KEEP 300                   // (the newest runs kept)
#define GHOST_MIN_FRAMES 600             // (shorter runs aren't worth replaying)

typedef struct { uint32_t frame; uint8_t rpc, n; uint8_t p[32]; } GhostEv;
struct Ghost {
    uint8_t courses[35];
    uint8_t *in;   // the run's input: a 6-bit value a frame
    int nin;
    GhostEv *ev;   // its other messages, at the frames they happened
    int nev;
};
struct GhostRec { FILE *f; char path[720]; int frames, tail; };
struct GhostPlan {
    int first, copies;  // the course; how many bots replay each run
    uint8_t lead[4];    // the first courses of one of its runs: the match's
    Ghost *g[34];
    int n;
};

static uint32_t getb(const uint8_t *p, size_t n, int off, int width) {
    Br r = {p, n, (size_t)off};
    return (uint32_t)br_get(&r, width);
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
    default: return 0;  // (ChangeTarget, ChangeWatch: they named that match's players)
    }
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
    return g;
}

// the courses a run was made with (its file's first lines); false: not a run
static bool ghost_courses(const char *path, uint8_t courses[35]) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[400];
    bool ok = false;
    for (int i = 0; i < 3 && !ok && fgets(line, sizeof line, f); i++)
        if (!strncmp(line, "# courses", 9)) {
            char *s = line + 9;
            for (int k = 0; k < 35; k++) courses[k] = (uint8_t)(strtol(s, &s, 10) & 31);
            ok = true;
        }
    fclose(f);
    return ok;
}

static bool is_run(const char *name) {
    size_t len = strlen(name);
    return len >= 7 && len < 128 && !strcmp(name + len - 6, ".ghost");
}

typedef struct { char name[128]; uint8_t courses[35]; } GhostEntry;

static int list_runs(GhostEntry **out) {
    int n = 0, cap = 0;
    *out = NULL;
    DIR *d = opendir(g_cfg.ghost_dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!is_run(de->d_name)) continue;
        char path[800];
        snprintf(path, sizeof path, "%s/%s", g_cfg.ghost_dir, de->d_name);
        uint8_t c[35];
        if (!ghost_courses(path, c)) continue;
        if (n == cap) {
            GhostEntry *more = realloc(*out, sizeof **out * (size_t)(cap = cap ? cap * 2 : 64));
            if (!more) break;
            *out = more;
        }
        snprintf((*out)[n].name, sizeof (*out)[n].name, "%s", de->d_name);
        memcpy((*out)[n].courses, c, 35);
        n++;
    }
    closedir(d);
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
    if (!g_cfg.ghost_dir[0] || bots <= 0) return NULL;
    GhostEntry *all;
    int n = list_runs(&all);
    // (how often: more, the more courses there are runs of - with one or two, most matches would start on the same
    // course - and now and then a course without runs, for new runs)
    bool seen[32] = {0};
    int courses = 0;
    for (int i = 0; i < n; i++)
        if (!seen[all[i].courses[0]]) seen[all[i].courses[0]] = true, courses++;
    int percent = g_cfg.ghost_percent >= 0 ? g_cfg.ghost_percent : 25 + 10 * courses > 80 ? 80 : 25 + 10 * courses;
    if (n == 0 || !chance(percent)) {
        LOG("[ghosts] %d recorded runs of %d courses; this match's bots wait at the start\n", n, courses);
        free(all);
        return NULL;
    }
    GhostPlan *gp = calloc(1, sizeof *gp);
    int nth = (int)(rnd() % (uint32_t)courses);  // (a course with runs, each as likely)
    for (int c = 0; c < 32; c++)
        if (seen[c] && nth-- == 0) { gp->first = c; break; }
    int pick[34], np = 0, of_course = 0;  // (up to 34 of the runs made on it, in a random order)
    for (int i = 0; i < n; i++) {
        if (all[i].courses[0] != gp->first) continue;
        of_course++;
        if (np < 34) pick[np++] = i;
        else if (rnd() % (uint32_t)of_course < 34) pick[rnd() % 34] = i;
    }
    for (int i = np - 1; i > 0; i--) {
        int j = (int)(rnd() % (uint32_t)(i + 1)), t = pick[i];
        pick[i] = pick[j], pick[j] = t;
    }
    if (!np) {  // (can't be: the course was picked from the runs)
        free(gp), free(all);
        return NULL;
    }
    memcpy(gp->lead, all[pick[0]].courses, 4);
    gp->copies = of_course >= 12 ? 1 : of_course >= 6 ? 2 : 3;
    for (int k = 0; k < np && gp->n * gp->copies < bots; k++) {
        char path[800];
        snprintf(path, sizeof path, "%s/%s", g_cfg.ghost_dir, all[pick[k]].name);
        Ghost *g = ghost_load(path);
        if (g) gp->g[gp->n++] = g;
    }
    LOG("[ghosts] %d recorded runs of %d courses; this match starts on %d-%d, which has %d\n", n, courses,
        gp->first / 4 + 1, gp->first % 4 + 1, of_course);
    free(all);
    if (!gp->n) free(gp), gp = NULL;
    return gp;
}

void ghosts_apply(Match *m, GhostPlan *gp) {
    for (int i = 0; i < 35; i++) m->run[i] = (GhostRun){0}, m->scripted[i] = m->tile_dead[i] = false;
    if (!gp) return;
    for (int i = 0; i < 4; i++)  // (the match's first courses: the run's - course 1 is player 0's, course 2 player 1's...)
        if (!m->is_human[i]) m->p[i].level = gp->lead[i];
    int bots[35], nb = 0;
    for (int i = 0; i < 35; i++)
        if (!m->is_human[i]) bots[nb++] = i;
    for (int i = nb - 1; i > 0; i--) {
        int j = (int)(rnd() % (uint32_t)(i + 1)), t = bots[i];
        bots[i] = bots[j], bots[j] = t;
    }
    int used = 0;
    for (int k = 0; k < gp->n; k++) {
        m->ghosts[m->nghosts++] = gp->g[k];
        for (int c = 0; c < gp->copies && used < nb; c++) {
            int b = bots[used++];
            m->run[b] = (GhostRun){.g = gp->g[k], .offset = c == 0 ? 0 : rnd_in(c * 20, c * 60), .active = true};
            m->scripted[b] = true;
        }
    }
    LOG("[match %u] %d bots replay %d recorded runs of %d-%d\n", m->gid, used, gp->n, gp->first / 4 + 1,
        gp->first % 4 + 1);
    free(gp);
}

// one input chunk of bot b's run (and the messages in its frames before it), as that bot's
static void send_chunk(Match *m, int b, uint64_t now, int keep) {
    GhostRun *r = &m->run[b];
    const Ghost *g = r->g;
    int total = r->offset + g->nin, from = r->chunk * 30;
    if (from >= total) {
        r->active = false;
        m->scripted[b] = false;  // (the run is over with the bot still in: it waits there; the match's pace takes it)
        LOG("[match %u] bot %d's run is over (%d frames); it waits there\n", m->gid, b, g->nin);
        for (int k = 0; k < m->n; k++)  // (someone watching it: out soon, so their game moves on to a course that moves)
            if (!m->h[k].left && m->h[k].watching == b) m->due_ko[b] = now + 2500, m->due_killer[b] = 127;
        return;
    }
    int count = total - from < 30 ? total - from : 30;
    bool last = from + count >= total;
    int out_killer = -1;
    for (int i = 0; i < g->nev; i++) {
        const GhostEv *e = &g->ev[i];
        int at = (int)e->frame + r->offset;
        if (at < from || (at >= from + 30 && !last)) continue;
        uint8_t p[32];
        memcpy(p, e->p, e->n);
        int bits = msg_bits(e->rpc);
        setb(p, 0, 7, (uint64_t)b);
        setb(p, bits - 5, 5, (uint64_t)(at - from < 30 ? at - from : 29));
        if (e->rpc == RPC_ATTACK) {  // (the enemy it stomped goes to its target now)
            if (m->target[b] < 0) continue;
            setb(p, 7, 35, 1ull << m->target[b]);
        }
        if (e->rpc == RPC_POP) {  // (who sent it: a player of that match - here anyone but the bot itself)
            int from_id = (int)getb(p, e->n, 7, 7);
            if (from_id == b || from_id >= 35) setb(p, 7, 7, (uint64_t)((b + 1) % 35));
        }
        if (e->rpc == RPC_DEAD) {
            // (only the run as it was, and not the match's last one: in a copy that started later the game decides -
            // its Mario may die elsewhere or not at all - and the players' games say where it does)
            if (r->offset || r->dead_sent || !m->alive[b] || m->bots_left <= keep) continue;
            out_killer = bots_credit(m, b, now);
            setb(p, 7, 7, (uint64_t)out_killer);
            r->dead_sent = true;
        }
        match_send_raw(m, -1, m->p[b].node, e->rpc, p, e->n);
    }
    Bw w = {0};
    bw_put(&w, (uint64_t)b, 7);
    bw_put(&w, (uint64_t)count, 5);
    for (int f = from; f < from + count; f++) bw_put(&w, f < r->offset ? 0 : g->in[f - r->offset], 6);
    match_send(m, -1, m->p[b].node, RPC_INPUT, &w);
    bw_free(&w);
    r->chunk++;
    if (out_killer >= 0) {
        r->active = false;  // (the rest after its knockout isn't played)
        LOG("[match %u] bot %d is out where its run ended\n", m->gid, b);
        bots_knocked_out(m, b, out_killer, now, true);
    }
}

void ghosts_go(Match *m, uint64_t go) {
    for (int b = 0; b < 35; b++)
        if (m->run[b].active) m->run[b].start = go + (uint64_t)rnd_in(0, 300), m->tile_dead[b] = false;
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
        fprintf(r->f, "# bros35 ghost 1: a player's run (server/ghosts.c)\n# courses");
        for (int i = 0; i < 35; i++) fprintf(r->f, " %d", m->p[i].level);
        fprintf(r->f, "\n");
        m->rec[k] = r;
    }
}

void ghosts_tick(Match *m, uint64_t now, int keep) {
    for (int b = 0; b < 35; b++) {
        GhostRun *r = &m->run[b];
        // (a bot that had a run - over or not - and is still in: its Mario may yet die in its tile, e.g. over a pit
        // as its input ran out)
        if (!r->g || r->dead_sent || m->is_human[b] || !m->alive[b]) { r->active = false; continue; }
        if (m->tile_dead[b] && m->bots_left > keep) {
            r->active = false;
            r->dead_sent = true;
            m->scripted[b] = false;
            LOG("[match %u] bot %d's Mario died in its tile, %d frames into its run\n", m->gid, b,
                r->chunk * 30 - r->offset);
            bots_knocked_out(m, b, bots_credit(m, b, now), now, false);
            continue;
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

void ghosts_record(Match *m, int hk, int rpc, const uint8_t *p, size_t n) {
    GhostRec *r = m->rec[hk];
    if (!r || !r->f || rpc < RPC_INPUT || rpc > RPC_WATCH || n > 32 || !m->go_ms) return;
    char hex[72];
    hex_line(hex, sizeof hex, p, n);
    fprintf(r->f, "%llu %d %s\n", (unsigned long long)(mono_ms() - m->go_ms), rpc, hex);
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
    } else remove(r->path);
    free(r);
}

void ghosts_free(Match *m) {
    for (int k = 0; k < m->n; k++) ghosts_record_end(m, k);
    for (int i = 0; i < m->nghosts; i++) ghost_free(m->ghosts[i]);
    m->nghosts = 0;
}
