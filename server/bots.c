// bros35-server: the server's own players in a match (see match.h) - player 0, the match's host, which accepts and
// announces everyone and starts the match, and the bots in the places nobody took. They speak Super Mario Bros. 35's
// match messages as players' games would. Their play follows bros35's bots for local matches (runtime/net/bots.c), for
// any number of real players: over the match the bots are knocked out - the ones the players' enemies reach sooner,
// credited to that player - and meanwhile they target players and each other and send them enemies. Once every real
// player is out the rest goes faster, until one bot is left.
//
// The bots send no input: their tiles wait at the start like a lagging player's. The game applies their other
// messages anyway (bros35's remote-player waiting override, runtime/net/bots.c rt_remote_waiting), so every message
// they send happens at frame 0 of the input chunk that never comes.
#include "match.h"

#define BOT_FRAME 0

static void put_name(Bw *w, const char *name) {
    size_t l = strlen(name);
    for (size_t i = 0; i < 33; i++) bw_put(w, i < l ? (uint8_t)name[i] : 0, 8);
}

// ---------------------------------------------------------------- the handshake (the host's part)
static void say_join(Match *m, const Player *p) {
    Bw w = {0};
    bw_put(&w, (uint64_t)p->id, 7);
    bw_put(&w, (uint64_t)p->level, 8);
    bw_put(&w, p->coins, 32);
    bw_put(&w, (uint64_t)p->luigi, 1);
    bw_put(&w, p->pid, 64);
    put_name(&w, p->name);
    bw_put(&w, (uint64_t)p->coin_level, 16);
    bw_put(&w, (uint64_t)p->unk16, 16);
    bw_put(&w, (uint64_t)p->item, 2);
    bw_put(&w, (uint64_t)p->unk1, 1);
    match_send(m, -1, p->node, RPC_JOIN, &w);
    bw_free(&w);
}
static void say_accept(Match *m, int to, int host_node, const Player *p) {
    Bw w = {0};
    bw_put(&w, (uint64_t)p->id, 7);
    bw_put(&w, (uint64_t)p->level, 8);
    bw_put(&w, p->coins, 32);
    bw_put(&w, (uint64_t)p->luigi, 1);
    match_send(m, to, host_node, RPC_ACCEPT, &w);
    bw_free(&w);
}
static void say_add(Match *m, int host_node, const Player *p) {
    Bw w = {0};
    bw_put(&w, (uint64_t)p->id, 7);
    bw_put(&w, (uint64_t)p->node, 16);
    bw_put(&w, p->pid, 64);
    put_name(&w, p->name);
    bw_put(&w, (uint64_t)p->coin_level, 16);
    bw_put(&w, (uint64_t)p->unk16, 16);
    bw_put(&w, (uint64_t)p->item, 2);
    bw_put(&w, (uint64_t)p->unk1, 1);
    match_send(m, -1, host_node, RPC_ADD, &w);
    bw_free(&w);
}
static void say_start(Match *m, int host_node) {  // StartMatch: the courses everyone asked for (the match's courses)
    Bw w = {0};
    bw_put(&w, 0, 32);
    for (int i = 0; i < 35; i++) bw_put(&w, (uint64_t)m->p[i].level, 8);
    for (int i = 0; i < 35; i++) bw_put(&w, 0, 1);
    match_send(m, -1, host_node, RPC_START, &w);
    bw_free(&w);
}

// The bots take the ids nobody took (0 - the host - first) and the nodes no player is on
static void assign_bots(Match *m) {
    bool human_node[36] = {0};
    for (int k = 0; k < m->n; k++)
        if (m->h[k].id >= 0 && m->h[k].node > 0 && m->h[k].node < 36) human_node[m->h[k].node] = true;
    int node = 1, slot = 0;
    m->bots_left = 0;
    for (int id = 0; id < 35; id++) {
        if (m->taken[id]) continue;
        while (node <= 35 && human_node[node]) node++;
        Player *p = &m->p[id];
        memset(p, 0, sizeof *p);
        p->id = id;
        p->node = node++;
        p->pid = m->bot_pid[slot++];
        snprintf(p->name, sizeof p->name, "Bot %02d", id + 1);
        p->level = rnd_in(0, 31);
        p->coin_level = 1;
        m->taken[id] = m->alive[id] = true;
        m->bots_left++;
    }
    if (g_cfg.course0 >= 0 && !m->is_human[0]) m->p[0].level = g_cfg.course0 & 31;  // (test: the match's first course)
}

static void *handshake_thread(void *arg) {
    Match *m = arg;
    pthread_mutex_lock(&m->lk);
    int bots = 0;
    for (int id = 0; id < 35; id++) bots += !m->is_human[id];
    pthread_mutex_unlock(&m->lk);
    // (the runs on disk: read without the match's lock; real players only - nothing replayed)
    GhostPlan *gp = g_cfg.bots_idle || m->no_bots ? NULL : ghosts_prepare(bots);
    pthread_mutex_lock(&m->lk);
    assign_bots(m);
    ghosts_apply(m, gp);
    char list[35 * 5 + 1] = "";
    for (int i = 0; i < 35; i++)
        snprintf(list + strlen(list), sizeof list - strlen(list), "%s%d-%d", i ? " " : "", m->p[i].level / 4 + 1,
                 m->p[i].level % 4 + 1);
    LOG("[match %u] %d bots; the courses asked for (players 0-34): %s\n", m->gid, m->bots_left, list);
    pthread_mutex_unlock(&m->lk);
    sleep_ms(300);
    pthread_mutex_lock(&m->lk);
    for (int id = 0; id < 35; id++)  // the bots' own JoinMatch
        if (!m->is_human[id]) say_join(m, &m->p[id]);
    pthread_mutex_unlock(&m->lk);
    sleep_ms(300);
    pthread_mutex_lock(&m->lk);
    int host = m->p[0].node;
    for (int k = 0; k < m->n; k++)  // the host accepts each player, and announces all 35
        if (m->h[k].id >= 0 && !m->h[k].left) say_accept(m, k, host, &m->p[m->h[k].id]);
    for (int id = 0; id < 35; id++) say_add(m, host, &m->p[id]);
    pthread_mutex_unlock(&m->lk);
    sleep_ms(1500);
    pthread_mutex_lock(&m->lk);
    say_start(m, host);
    if (m->state == M_HANDSHAKE) m->state = M_STARTED;  // (its "GO!": the first player's first input)
    pthread_mutex_unlock(&m->lk);
    LOG("[match %u] the host started the match\n", m->gid);
    match_unref(m);
    return NULL;
}

void bots_handshake(Match *m) {
    match_ref(m);
    pthread_t t;
    if (pthread_create(&t, NULL, handshake_thread, m) == 0) pthread_detach(t);
    else match_unref(m);
}

// ---------------------------------------------------------------- the bots' messages
// Dead: player id, who knocked it out (a player id; 127: nobody - a fall, the clock), two values the game passes on,
// the frame. A knockout by a player gives that player one more KO and the knocked-out player's coins + 50.
static void say_dead(Match *m, int i, int killer) {
    Bw w = {0};
    bw_put(&w, (uint64_t)i, 7);
    bw_put(&w, (uint64_t)killer, 7);
    bw_put(&w, 0, 32);
    bw_put(&w, 0, 16);
    bw_put(&w, BOT_FRAME, 5);
    match_send(m, -1, m->p[i].node, RPC_DEAD, &w);
    bw_free(&w);
}
void bots_say_dead(Match *m, int id, int killer) {
    if (id >= 0 && id < 35) say_dead(m, id, killer);
}
// ChangeTarget: whom a player sends its enemies to (bit i: player i); the 8 bits before it are 0 in the game's own
static void say_target(Match *m, int i, uint64_t mask) {
    Bw w = {0};
    bw_put(&w, (uint64_t)i, 7);
    bw_put(&w, 0, 8);
    bw_put(&w, mask, 35);
    bw_put(&w, BOT_FRAME, 5);
    match_send(m, -1, m->p[i].node, RPC_TARGET, &w);
    bw_free(&w);
}
// Attack: a defeated enemy sent on to the players in the mask; one sent to a player goes into that player's course
static void say_attack(Match *m, int i, uint64_t mask, uint32_t kind) {
    Bw w = {0};
    bw_put(&w, (uint64_t)i, 7);
    bw_put(&w, mask, 35);
    bw_put(&w, kind, 32);
    bw_put(&w, BOT_FRAME, 5);
    match_send(m, -1, m->p[i].node, RPC_ATTACK, &w);
    bw_free(&w);
}

// The enemies the bots send: the game's enemy kinds (3 Goomba, 4-6 Koopa Troopa, 7-10 Paratroopa, 11 Spiny, 12
// Piranha Plant, 13 Buzzy Beetle, 14 Bullet Bill, 15 Blooper, 16 Lakitu, 17 Hammer Bro, 18 Podoboo, 19-23 Cheep Cheep,
// 24-26 Bowser), weighted as players meet them: mostly Goombas and Koopas
static uint32_t pick_enemy(uint64_t since_go_ms) {
    static const struct { uint8_t kind, weight; } k[] = {
        {3, 34}, {4, 16}, {5, 8}, {7, 8}, {13, 6}, {11, 5}, {14, 5}, {19, 4}, {17, 4}, {15, 3}, {16, 2}, {24, 1},
    };
    int total = 0;
    for (size_t i = 0; i < sizeof k / sizeof *k; i++) total += k[i].weight;
    for (;;) {
        int r = (int)(rnd() % (uint32_t)total);
        for (size_t i = 0; i < sizeof k / sizeof *k; i++) {
            if (r < k[i].weight) {
                if (k[i].kind == 24 && since_go_ms < 90000) break;  // (Bowser comes from a castle: not in the first minutes)
                return k[i].kind;
            }
            r -= k[i].weight;
        }
    }
}

// ---------------------------------------------------------------- the bots' play
bool bots_player_in(const Match *m, int id) {
    for (int k = 0; k < m->n; k++)
        if (m->h[k].id == id) return !m->h[k].out && !m->h[k].left;
    return false;
}
#define player_in bots_player_in
static bool in_match(const Match *m, int id) {
    return id >= 0 && id < 35 && (m->is_human[id] ? player_in(m, id) : m->alive[id]);
}

// a bot's knockout now: the player whose enemies reached it in the last 15 s, if still in
int bots_credit(const Match *m, int b, uint64_t now) {
    if (m->hit_ms[b] && now - m->hit_ms[b] < 15000 && player_in(m, m->hit_by[b])) return m->hit_by[b];
    if (g_cfg.credit_all)  // (test: any player's)
        for (int k = 0; k < m->n; k++)
            if (m->h[k].id >= 0 && player_in(m, m->h[k].id)) return m->h[k].id;
    return 127;
}
static int players_in(const Match *m) {
    int n = 0;
    for (int k = 0; k < m->n; k++) n += m->h[k].id >= 0 && !m->h[k].out && !m->h[k].left;
    return n;
}

static int pace(const Match *m, int players) {  // the wait before the match's next knockout: short while the field is big
    int field = m->bots_left + players;
    int base = g_cfg.bots_fast ? 50 : !players ? 2000 : field > 25 ? 6000 : field > 11 ? 12000 : 22000;
    return base / 2 + rnd_in(0, base - 1);
}

// whom bot b sends its enemies to: another bot, or a real player - each as likely as 1.5 bots (alone with 34 bots,
// about one or two of them on that player at a time)
static void choose_target(Match *m, int b, uint64_t now) {
    int cand[35], weight[35], n = 0, total = 0;
    for (int i = 0; i < 35; i++) {
        if (i == b || !in_match(m, i)) continue;
        cand[n] = i, weight[n] = m->is_human[i] ? 3 : 2;
        total += weight[n++];
    }
    m->next_retarget[b] = now + (uint64_t)rnd_in(15000, 40000);
    int t = -1;
    if (total) {
        int r = (int)(rnd() % (uint32_t)total);
        for (int i = 0; i < n && t < 0; i++)
            if ((r -= weight[i]) < 0) t = cand[i];
    }
    if (t == m->target[b]) return;
    m->target[b] = t;
    if (t >= 0) say_target(m, b, 1ull << t);
}

void bots_knocked_out(Match *m, int b, int killer, uint64_t now, bool said) {
    if (!m->alive[b]) return;
    m->alive[b] = false;
    m->bots_left--;
    m->due_ko[b] = 0;
    m->scripted[b] = false;
    if (!said) say_dead(m, b, killer);
    for (int i = 0; i < 35; i++)
        if (m->target[i] == b) m->next_retarget[i] = now;  // (their target is gone: a new one next tick)
    LOG("[match %u] bot %d is out%s (%d bots left)\n", m->gid, b,
        killer < 35 && m->is_human[killer] ? ", knocked out by a player" : "", m->bots_left);
    bots_check_winner(m);
}

// The match, from "GO!": the bots go out over its length - many early, the last few holding on; meanwhile each bot
// targets a player now and then and sends it enemies, and the ones replaying a recorded run play it (ghosts.c), the
// enemies they send being the ones their run stomped. (g_cfg.enemies: the enemy rate, in percent; 0 none)
static void *play_thread(void *arg) {
    Match *m = arg;
    uint64_t go = mono_ms(), rate = (uint64_t)(g_cfg.enemies > 0 ? g_cfg.enemies : 100);
    pthread_mutex_lock(&m->lk);
    for (int i = 0; i < 35; i++) {
        m->target[i] = -1;
        m->next_retarget[i] = go + (uint64_t)rnd_in(1000, 6000);
        m->next_attack[i] = go + (uint64_t)rnd_in(8000, 20000) * 100 / rate;  // (a player's first defeated enemies take a while)
        m->hit_ms[i] = 0, m->hits[i] = 0, m->due_ko[i] = 0;
    }
    uint64_t next_ko = go + (uint64_t)(g_cfg.bots_fast ? 1500 : 3000) + (uint64_t)pace(m, players_in(m));
    pthread_mutex_unlock(&m->lk);
    bool were_in = true;
    for (;;) {
        sleep_ms(50);  // (a replay's input goes out every half second: on time to within this)
        uint64_t now = mono_ms();
        pthread_mutex_lock(&m->lk);
        int players = players_in(m), keep = players ? 0 : 1;  // (once every player is out, one bot wins)
        bool anyone = false;
        for (int k = 0; k < m->n; k++) anyone |= !m->h[k].left;
        if (m->state == M_OVER || !anyone || m->bots_left <= keep) {
            pthread_mutex_unlock(&m->lk);
            break;
        }
        // (every player out: faster - unless one of them is watching a bot: then half a match's own pace)
        bool watched = false;
        for (int k = 0; k < m->n; k++) watched |= !m->h[k].left && m->h[k].watching >= 0;
#define PACE() (uint64_t)(players ? pace(m, players) : watched ? pace(m, 1) / 2 : pace(m, 0))
        if (!players && were_in) next_ko = now + PACE();  // (the faster pace starts now)
        were_in = players > 0;
        // the knockouts the players' enemies caused
        for (int b = 0; b < 35 && m->bots_left > keep; b++)
            if (m->due_ko[b] && now >= m->due_ko[b] && m->alive[b] && !m->scripted[b])
                bots_knocked_out(m, b, player_in(m, m->due_killer[b]) ? m->due_killer[b] : 127, now, false);
        // the match's pace: a bot goes out - more likely one a player's enemies reached lately (that player's
        // knockout), otherwise by a fall or the clock, or another bot's enemies. (Not one replaying a run: its run
        // decides.)
        if (now >= next_ko && m->bots_left > keep) {
            int pick = -1, total = 0;
            for (int i = 0; i < 35; i++) {
                if (m->is_human[i] || !m->alive[i] || m->scripted[i]) continue;
                int w = m->hit_ms[i] && now - m->hit_ms[i] < 15000 ? 4 : 1;
                total += w;
                if ((int)(rnd() % (uint32_t)total) < w) pick = i;
            }
            if (pick >= 0) {
                int killer = bots_credit(m, pick, now);
                if (killer == 127 && chance(40))  // (another bot's enemies: one that had it targeted)
                    for (int i = 0; i < 35; i++)
                        if (!m->is_human[i] && m->alive[i] && m->target[i] == pick) { killer = i; break; }
                bots_knocked_out(m, pick, killer, now, false);
            }
            next_ko = now + PACE();
        }
        // targets and enemies
        for (int b = 0; b < 35; b++) {
            if (m->is_human[b] || !m->alive[b]) continue;
            if (now >= m->next_retarget[b] || (m->target[b] >= 0 && !in_match(m, m->target[b]))) choose_target(m, b, now);
            if (m->scripted[b] || now < m->next_attack[b]) continue;  // (a replaying bot: the enemies its run stomps)
            int field = m->bots_left + players;  // (a defeated enemy every 6-14 s; in the last ten, every 4-10 s)
            int lo = field > 10 ? 6000 : 4000, hi = field > 10 ? 14000 : 10000;
            m->next_attack[b] = now + (uint64_t)rnd_in(lo, hi) * 100 / rate;
            if (m->target[b] >= 0 && g_cfg.enemies > 0) say_attack(m, b, 1ull << m->target[b], pick_enemy(now - go));
        }
        ghosts_tick(m, now, keep);
        pthread_mutex_unlock(&m->lk);
    }
    pthread_mutex_lock(&m->lk);
    m->bots_thread = false;
    int left = m->bots_left;
    pthread_mutex_unlock(&m->lk);
    LOG("[match %u] the bots are done: %d left\n", m->gid, left);
    match_unref(m);
    return NULL;
}

void bots_go(Match *m) {
    if (m->no_bots) {  // real players only (lobby.c): the places nobody took - the host's too - are out at GO
        uint64_t now = mono_ms();
        int out = 0;
        for (int b = 0; b < 35; b++)
            if (!m->is_human[b] && m->alive[b]) bots_knocked_out(m, b, 127, now, false), out++;
        LOG("[match %u] real players only: the %d empty places are out at GO\n", m->gid, out);
        return;
    }
    if (g_cfg.bots_idle || m->bots_thread) return;
    m->bots_thread = true;
    match_ref(m);
    pthread_t t;
    if (pthread_create(&t, NULL, play_thread, m) == 0) pthread_detach(t);
    else m->bots_thread = false, match_unref(m);
}

// a player's enemies reaching bots: each may knock its bot out a few seconds later (more likely the more of them it
// got lately), credited to that player; a bot they reached is likelier to go out at the match's pace
void bots_attack_from(Match *m, int id, uint64_t mask) {
    uint64_t now = mono_ms();
    for (int b = 0; b < 35; b++) {
        if (!(mask >> b & 1) || m->is_human[b] || !m->alive[b]) continue;
        m->hits[b] = m->hit_ms[b] && now - m->hit_ms[b] < 20000 ? m->hits[b] + 1 : 1;
        m->hit_ms[b] = now;
        m->hit_by[b] = id;
        int p = 12 + 6 * (m->hits[b] - 1);
        if (!m->due_ko[b] && chance(p > 60 ? 60 : p)) {
            m->due_ko[b] = now + (uint64_t)rnd_in(2000, 6000);
            m->due_killer[b] = id;
        }
    }
}

void bots_player_out(Match *m, int id) {
    for (int i = 0; i < 35; i++)
        if (m->target[i] == id) m->next_retarget[i] = 0;  // (its enemies go elsewhere)
    bots_check_winner(m);
}

void bots_check_winner(Match *m) {
    if (m->decided || m->state != M_PLAYING) return;
    int in = 0, last = -1;
    for (int i = 0; i < 35; i++)
        if (in_match(m, i)) in++, last = i;
    if (in > 1) return;
    m->decided = true;
    LOG("[match %u] %s wins (%.0f s after GO)\n", m->gid, last < 0 ? "nobody" : m->is_human[last] ? "a player" : "a bot",
        (double)(mono_ms() - m->go_ms) / 1000.0);
    if (last >= 0 && m->is_human[last])
        for (int k = 0; k < m->n; k++)
            if (m->h[k].id == last) LOG("[match %u] the winner: player %d (%llx)\n", m->gid, last, (unsigned long long)m->h[k].pid);
}
