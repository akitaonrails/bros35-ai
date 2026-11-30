// Local match bot lifecycle & Eagle RPC senders (Milestone 2 baseline; Milestone 3 plugs runtime/ai/ directly here).
#include "match_internal.h"

#define BOT_FRAME 0

static void put_name(Bw *w, const char *name) {
    size_t l = strlen(name);
    for (size_t i = 0; i < 33; i++) bw_put(w, i < l ? (uint8_t)name[i] : 0, 8);
}

static void say_join(LocalMatch *m, const MatchPlayer *p) {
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
    local_match_send(m, p->node, RPC_JOIN, &w);
    bw_free(&w);
}

static void say_accept(LocalMatch *m, int host_node, const MatchPlayer *p) {
    Bw w = {0};
    bw_put(&w, (uint64_t)p->id, 7);
    bw_put(&w, (uint64_t)p->level, 8);
    bw_put(&w, p->coins, 32);
    bw_put(&w, (uint64_t)p->luigi, 1);
    local_match_send(m, host_node, RPC_ACCEPT, &w);
    bw_free(&w);
}

static void say_add(LocalMatch *m, int host_node, const MatchPlayer *p) {
    Bw w = {0};
    bw_put(&w, (uint64_t)p->id, 7);
    bw_put(&w, (uint64_t)p->node, 16);
    bw_put(&w, p->pid, 64);
    put_name(&w, p->name);
    bw_put(&w, (uint64_t)p->coin_level, 16);
    bw_put(&w, (uint64_t)p->unk16, 16);
    bw_put(&w, (uint64_t)p->item, 2);
    bw_put(&w, (uint64_t)p->unk1, 1);
    local_match_send(m, host_node, RPC_ADD, &w);
    bw_free(&w);
}

static void say_start(LocalMatch *m, int host_node) {
    Bw w = {0};
    bw_put(&w, 0, 32);
    for (int i = 0; i < 35; i++) bw_put(&w, (uint64_t)m->p[i].level, 8);
    for (int i = 0; i < 35; i++) bw_put(&w, 0, 1);
    local_match_send(m, host_node, RPC_START, &w);
    bw_free(&w);
}

static void say_dead(LocalMatch *m, int i, int killer) {
    Bw w = {0};
    bw_put(&w, (uint64_t)i, 7);
    bw_put(&w, (uint64_t)killer, 7);
    bw_put(&w, 0, 32);
    bw_put(&w, 0, 16);
    bw_put(&w, BOT_FRAME, 5);
    local_match_send(m, m->p[i].node, RPC_DEAD, &w);
    bw_free(&w);
}

void bots_say_dead(LocalMatch *m, int id, int killer) {
    if (id >= 0 && id < 35) say_dead(m, id, killer);
}

static void assign_bots(LocalMatch *m) {
    int node = 1, slot = 0;
    m->bots_left = 0;
    for (int id = 0; id < 35; id++) {
        if (m->taken[id]) continue;
        while (node <= 35 && node == m->human_node) node++;
        MatchPlayer *p = &m->p[id];
        memset(p, 0, sizeof *p);
        p->id = id;
        p->node = node++;
        p->pid = m->bot_pid[slot++];
        snprintf(p->name, sizeof p->name, "AI %02d", id + 1);
        p->level = rnd_in(0, 11);  // Amateur votes bias toward Worlds 1-3
        p->coin_level = rnd_in(1, 45);
        m->taken[id] = m->alive[id] = true;
        m->bots_left++;
    }
    if (g_mcfg.course0 >= 0 && !m->is_human[0]) m->p[0].level = g_mcfg.course0 & 31;
}

static void *handshake_thread(void *arg) {
    LocalMatch *m = arg;
    pthread_mutex_lock(&m->lk);
    assign_bots(m);
    pthread_mutex_unlock(&m->lk);

    sleep_ms(250);
    pthread_mutex_lock(&m->lk);
    for (int id = 0; id < 35; id++)
        if (!m->is_human[id]) say_join(m, &m->p[id]);
    pthread_mutex_unlock(&m->lk);

    sleep_ms(250);
    pthread_mutex_lock(&m->lk);
    int host = m->p[0].node;
    if (m->human_id >= 0 && !m->human_left) say_accept(m, host, &m->p[m->human_id]);
    for (int id = 0; id < 35; id++) say_add(m, host, &m->p[id]);
    pthread_mutex_unlock(&m->lk);

    sleep_ms(1200);
    pthread_mutex_lock(&m->lk);
    say_start(m, host);
    if (m->state == M_HANDSHAKE) m->state = M_STARTED;
    pthread_mutex_unlock(&m->lk);
    match_log("[match %u] host started match with %d local AI players\n", m->gid, m->bots_left);
    local_match_unref(m);
    return NULL;
}

void bots_handshake(LocalMatch *m) {
    local_match_ref(m);
    pthread_t t;
    if (pthread_create(&t, NULL, handshake_thread, m) == 0) pthread_detach(t);
    else local_match_unref(m);
}

static bool in_match(const LocalMatch *m, int id) {
    return id >= 0 && id < 35 && (m->is_human[id] ? (!m->human_out && !m->human_left) : m->alive[id]);
}

static void check_winner(LocalMatch *m) {
    if (m->decided || m->state != M_PLAYING) return;
    int in = 0;
    for (int i = 0; i < 35; i++)
        if (in_match(m, i)) in++;
    if (in <= 1) m->decided = true;
}

void bots_go(LocalMatch *m) { (void)m; }
void bots_attack_from(LocalMatch *m, int from_id, uint64_t mask, uint32_t kind) {
    (void)m, (void)from_id, (void)mask, (void)kind;
}
void bots_player_target(LocalMatch *m, int from_id, int mode, uint64_t mask) {
    (void)m, (void)from_id, (void)mode, (void)mask;
}
void bots_player_out(LocalMatch *m, int id) {
    (void)id;
    check_winner(m);
}
void bots_tile_death(LocalMatch *m, int bot_id) {
    if (bot_id < 0 || bot_id >= 35 || m->is_human[bot_id] || !m->alive[bot_id]) return;
    m->alive[bot_id] = false;
    m->bots_left--;
    say_dead(m, bot_id, 127);
    check_winner(m);
}
void bots_watched(LocalMatch *m, int bot_id) { (void)m, (void)bot_id; }
void bots_cleanup(LocalMatch *m) { (void)m; }
