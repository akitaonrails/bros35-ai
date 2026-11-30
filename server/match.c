// bros35-server: the relay and the matches on it (see match.h). A closed lobby's players connect here; each gets a
// node and, by the relay counter the games raise as they arrive, a player id - the last ones (35 - players .. 34),
// the bots taking the rest, player 0 the match's host (the server). Every message a player sends goes to the players
// it names; the bots (bots.c) read what concerns them.
#include "match.h"

static pthread_mutex_t g_matches_lk = PTHREAD_MUTEX_INITIALIZER;
static Match *g_matches;

void match_ref(Match *m) { atomic_fetch_add(&m->refs, 1); }
void match_unref(Match *m) {
    if (!m || atomic_fetch_sub(&m->refs, 1) != 1) return;
    ghosts_free(m);
    for (int i = 0; i < m->n; i++) conn_unref(m->h[i].relay);
    pthread_mutex_destroy(&m->lk);
    free(m);
}

int match_create(uint32_t gid, int n, const uint64_t *pids, const char (*tokens)[48], uint64_t *bot_pids, bool no_bots) {
    Match *m = calloc(1, sizeof *m);
    m->gid = gid;
    m->no_bots = no_bots;
    pthread_mutex_init(&m->lk, NULL);
    m->refs = 1;  // (the list's)
    m->created_ms = mono_ms();
    m->state = M_GATHER;
    m->n = n;
    for (int i = 0; i < n; i++) {
        m->h[i].pid = pids[i];
        memcpy(m->h[i].token, tokens[i], 48);
        m->h[i].id = m->h[i].counter_id = m->h[i].watching = -1;
    }
    for (int i = 0; i < 36; i++) m->human_at[i] = -1;
    m->counters[0] = (uint64_t)(35 - n);  // (each game raises counter 0 as it arrives: its id is the value before)
    for (int j = 0; j < 35; j++) m->bot_pid[j] = BOT_PID_BASE + 1 + (uint64_t)j;
    pthread_mutex_lock(&g_matches_lk);
    m->next = g_matches;
    g_matches = m;
    pthread_mutex_unlock(&g_matches_lk);
    int nb = 35 - n;
    memcpy(bot_pids, m->bot_pid, (size_t)nb * sizeof *bot_pids);
    return nb;
}

static Match *match_get(uint32_t gid) {
    pthread_mutex_lock(&g_matches_lk);
    Match *m = g_matches;
    while (m && m->gid != gid) m = m->next;
    if (m) match_ref(m);
    pthread_mutex_unlock(&g_matches_lk);
    return m;
}

// the round's players: the host (bot 0) first, then the players, then the other bots
int match_pids(uint32_t gid, uint64_t out[35]) {
    Match *m = match_get(gid);
    if (!m) return 0;
    int k = 0;
    out[k++] = m->bot_pid[0];
    for (int i = 0; i < m->n; i++) out[k++] = m->h[i].pid;
    for (int j = 1; k < 35; j++) out[k++] = m->bot_pid[j];
    match_unref(m);
    return 35;
}

// ---------------------------------------------------------------- sending
static void eg_send(Conn *c, int type, int source, const uint8_t *payload, size_t n) {
    Bw w = {0};
    bw_put(&w, 0, 2);
    bw_put(&w, (uint64_t)type, 8);
    bw_put(&w, (uint64_t)source, EG_N);
    bw_align(&w);
    for (size_t i = 0; i < n; i++) bw_put(&w, payload[i], 8);
    conn_send(c, w.b, bw_len(&w));
    bw_free(&w);
}
static void send_rpc(Conn *c, int from_node, int rpc, const uint8_t *p, size_t n) {
    uint8_t stack[512];
    uint8_t *b = n + 8 <= sizeof stack ? stack : malloc(n + 8);
    uint64_t t = mono_ms();
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(t >> (56 - 8 * i));  // (the server's time)
    memcpy(b + 8, p, n);
    eg_send(c, rpc, from_node, b, n + 8);
    if (b != stack) free(b);
}

void match_send_raw(Match *m, int to, int from_node, int rpc, const uint8_t *p, size_t n) {
    for (int k = 0; k < m->n; k++) {
        Human *h = &m->h[k];
        if ((to < 0 || to == k) && h->relay && h->ready) send_rpc(h->relay, from_node, rpc, p, n);
    }
}
void match_send(Match *m, int to, int from_node, int rpc, const Bw *w) {
    match_send_raw(m, to, from_node, rpc, w->b, bw_len(w));
}

// ---------------------------------------------------------------- the match's course
static void start_handshake(Match *m) {  // (the lock held)
    m->state = M_HANDSHAKE;
    m->counters[0] = 35;  // (everyone who is coming has: as the games count it, with any who didn't come)
    int joined = 0;
    for (int k = 0; k < m->n; k++) joined += m->h[k].id >= 0;
    LOG("[match %u] %d of %d player(s) are in after %.1f s: the match starts\n", m->gid, joined, m->n,
        (double)(mono_ms() - m->created_ms) / 1000.0);
    bots_handshake(m);
}

// a player's match message: to the players it names, and what the server makes of it (the lock held)
static void on_rpc(Match *m, int hk, int rpc, const int *targets, int nt, const uint8_t *p, size_t n) {
    Human *h = &m->h[hk];
    if (rpc == RPC_JOIN && n >= 52) {
        Br r = {p, n, 0};
        Player me = {0};
        me.id = (int)br_get(&r, 7);
        me.level = (int)br_get(&r, 8);
        me.coins = (uint32_t)br_get(&r, 32);
        me.luigi = (int)br_get(&r, 1);
        me.pid = br_get(&r, 64);
        for (int i = 0; i < 33; i++) me.name[i] = (char)br_get(&r, 8);
        me.coin_level = (int)br_get(&r, 16);
        me.unk16 = (int)br_get(&r, 16);
        me.item = (int)br_get(&r, 2);
        me.unk1 = (int)br_get(&r, 1);
        me.node = h->node;
        if (m->state != M_GATHER || h->id >= 0 || me.id < 1 || me.id >= 35 || m->taken[me.id] ||
            (h->counter_id >= 0 && me.id != h->counter_id)) {
            LOG("[match %u] node %d's JoinMatch as %d isn't taken (%s)\n", m->gid, h->node, me.id,
                m->state != M_GATHER ? "the match has started" : h->id >= 0 ? "it joined already"
                : h->counter_id >= 0 && me.id != h->counter_id ? "the relay's counter gave it another id"
                : "that id isn't free");
            return;
        }
        h->id = me.id;
        m->p[me.id] = me;
        m->taken[me.id] = m->is_human[me.id] = true;
        char name[34];
        for (int i = 0; i < 33; i++) name[i] = me.name[i] >= ' ' && me.name[i] < 127 ? me.name[i] : me.name[i] ? '?' : 0;
        name[33] = 0;
        // (its start item, bought with coins: it says so again before "GO!" - an Item message, ghosts.c)
        static const char *const items[4] = {"", ", starts with a Super Mushroom", ", starts with a Fire Flower",
                                             ", starts with a Super Star"};
        LOG("[match %u] player %llx (\"%s\") joins as player %d on node %d: course %d-%d, %s%s\n", m->gid,
            (unsigned long long)h->pid, name, me.id, h->node, me.level / 4 + 1, me.level % 4 + 1,
            me.luigi ? "Luigi" : "Mario", items[me.item & 3]);
    }
    if (h->id < 0) return;  // (nothing else before its JoinMatch)
    if (rpc == RPC_TILE_DEATH) {  // (bros35's own, to the server: not passed on)
        if (n >= 1 && m->state == M_PLAYING) ghosts_tile_death(m, hk, p[0] >> 1);
        return;
    }
    // What a player may say: not the host's messages (the server's), and its own as itself - Super Mario Bros. 35's
    // match messages start with the sender's player id (a Dead for someone else would knock that player out on
    // every screen). (29: its layout isn't known - passed on as it is.)
    if (rpc == RPC_ACCEPT || rpc == RPC_START || rpc == RPC_ADD || n > 64) return;
    if (rpc >= RPC_INPUT && rpc <= RPC_WATCH && (n < 1 || (p[0] >> 1) != h->id)) {
        if (h->spoofed++ % 100 == 0)
            LOG("[match %u] player %d sends a message (%d) as player %d: dropped\n", m->gid, h->id, rpc,
                n ? p[0] >> 1 : -1);
        return;
    }
    if (rpc == RPC_WATCH && n >= 2) {  // (ChangeWatch: the player's id, then the one it now watches - 7 bits each)
        int watched = ((p[0] & 1) << 6) | p[1] >> 2;
        h->watching = watched < 35 ? watched : -1;
        LOG("[match %u] player %d watches %s %d\n", m->gid, h->id, watched < 35 ? "player" : "nobody", watched);
        if (watched < 35 && m->state == M_PLAYING) ghosts_watched(m, watched, mono_ms());
    }
    // to the players it names: everyone (1025), everyone else (1024), or nodes
    bool all = false, others = false;
    for (int i = 0; i < nt; i++) all |= targets[i] == EG_M + 1, others |= targets[i] == EG_M;
    for (int k = 0; k < m->n; k++) {
        Human *o = &m->h[k];
        if (!o->relay || !o->ready) continue;
        bool to = all || (others && k != hk);
        for (int i = 0; i < nt && !to; i++) to = targets[i] == o->node;
        if (to) send_rpc(o->relay, h->node, rpc, p, n);
    }
    if (rpc == RPC_JOIN && m->state == M_GATHER) {  // (everyone here and joined: the handshake)
        bool all_in = true;
        for (int k = 0; k < m->n; k++) all_in &= m->h[k].left || m->h[k].id >= 0;
        if (all_in) start_handshake(m);
    }
    if (rpc == RPC_INPUT && m->state == M_STARTED) {
        m->state = M_PLAYING;
        m->go_ms = mono_ms();
        LOG("[match %u] GO: the first input is in\n", m->gid);
        ghosts_go(m, m->go_ms);
        bots_go(m);
    }
    ghosts_record(m, hk, rpc, p, n);
    if (rpc == RPC_ATTACK && n >= 6 && m->state == M_PLAYING) {
        // (what counts toward the bots' knockouts: at most a few enemies a second - a stomp combo's worth)
        uint64_t now = mono_ms();
        if (now - h->attack_window_ms >= 1000) h->attack_window_ms = now, h->attacks = 0;
        if (++h->attacks <= 6) {
            Br r = {p, n, 0};
            br_get(&r, 7);
            uint64_t mask = br_get(&r, 35);
            uint32_t kind = n >= 10 ? (uint32_t)br_get(&r, 32) : 0;  // (the enemy: it reaches a replaying bot's course)
            bots_attack_from(m, h->id, mask, kind);
        }
    }
    if (rpc == RPC_TARGET && n >= 7) {  // (whom the player targets: a bot targeting its attackers answers it)
        Br r = {p, n, 0};
        br_get(&r, 7);
        br_get(&r, 8);
        m->target_mask[h->id] = br_get(&r, 35);
    }
    if (rpc == RPC_DEAD && n >= 2 && !h->out) {
        Br r = {p, n, 0};
        br_get(&r, 7);
        int killer = (int)br_get(&r, 7);
        h->out = true;
        LOG("[match %u] player %d is out (%s)\n", m->gid, h->id,
            killer == 127 ? "a fall or the clock" : killer < 35 && m->is_human[killer] ? "by a player" : "by a bot");
        bots_player_out(m, h->id);
    }
}

// ---------------------------------------------------------------- a relay connection
static int bind_player(Match *m, int node, Conn *c, const char *token) {  // (the lock held) -> index in h, or -1
    int k = -1;  // (only by the token its hand-off gave it: a stranger who guesses the match takes nobody's place)
    for (int i = 0; i < m->n && k < 0; i++)
        if (!m->h[i].relay && !m->h[i].left && token[0] && !strcmp(m->h[i].token, token)) k = i;
    if (k < 0) return -1;
    conn_ref(c);
    m->h[k].relay = c;
    m->h[k].node = node;
    m->human_at[node] = k;
    return k;
}

static void player_left(Match *m, int k) {  // (the lock held)
    Human *h = &m->h[k];
    if (h->left) return;
    if (m->state == M_GATHER && h->id < 0) {  // (before its JoinMatch: it may connect again)
        LOG("[match %u] player %llx's relay connection closed before it joined: it may come back\n", m->gid,
            (unsigned long long)h->pid);
        if (h->node > 0 && h->node < 36) m->human_at[h->node] = -1;
        conn_unref(h->relay);
        h->relay = NULL, h->node = 0, h->ready = false;
        return;
    }
    h->left = true;
    h->ready = false;
    ghosts_record_end(m, k);
    if (h->node > 0 && h->node < 36) m->human_at[h->node] = -1;
    bool playing = m->state >= M_STARTED && m->state != M_OVER && !m->decided && h->id >= 0 && !h->out;
    LOG("[match %u] player %llx leaves the relay%s\n", m->gid, (unsigned long long)h->pid,
        playing ? " mid-match: out" : "");
    if (playing) {  // (the others see it go out: its Dead, said for it)
        h->out = true;
        bots_say_dead(m, h->id, 127);
        bots_player_out(m, h->id);
    }
}

void *relay_conn_thread(void *arg) {
    Accepted *a = arg;
    Conn *c = conn_start(a->s, a->peer);
    conn_limit(c, 120, 600, 4096);  // (a game's match messages: a few a second, each small)
    free(a);
    char path[256] = "";
    if (!conn_ws_accept(c, path, sizeof path)) {
        conn_end(c);
        conn_unref(c);
        return NULL;
    }
    const char *g = strrchr(path, '/');
    uint32_t gid = (uint32_t)strtoul(g ? g + 1 : path, NULL, 10);
    Match *m = match_get(gid);
    int node = 0;
    if (m) {
        pthread_mutex_lock(&m->lk);
        if (m->state == M_GATHER && m->nodes_given < 35) node = ++m->nodes_given;  // (35: with reconnects)
        pthread_mutex_unlock(&m->lk);
    }
    if (!node) {
        LOG("[relay] %s asks for match %u: %s\n", conn_peer(c), gid, m ? "it has started without it" : "no such match");
        conn_send_close(c);
        conn_end(c);
        conn_unref(c);
        match_unref(m);
        return NULL;
    }
    {   // Accepted: its node and the server's clock
        Bw w = {0};
        bw_put(&w, (uint64_t)node, 16);
        bw_put(&w, mono_ms(), 64);
        eg_send(c, EG_ACCEPTED, 0, w.b, bw_len(&w));
        bw_free(&w);
    }
    int hk = -1;  // (the player, once logged in)
    char token[256];
    size_t tl = 0;
    const uint8_t *msg;
    size_t len;
    bool leaving = false;
    while (!leaving && conn_recv(c, &msg, &len)) {
        Br b = {msg, len, 0};
        int relay = (int)br_get(&b, 2), type = (int)br_get(&b, 8);
        br_get(&b, EG_N);  // (the source: its node)
        int targets[64], nt = 0;
        if (relay == 1) targets[nt++] = (int)br_get(&b, EG_N);
        else if (relay == 2)
            for (int i = 0; i < EG_M; i++)
                if (br_get(&b, 1) && nt < 64) targets[nt++] = i;
        br_align(&b);
        if ((b.bits >> 3) > len) continue;
        const uint8_t *pl = msg + (b.bits >> 3);
        size_t pn = len - (b.bits >> 3);
        switch (type) {
        case EG_LOGIN: {  // phase 0: versions; phase 1: the token (in pieces, the last ending in a 0)
            int phase = (int)br_get(&b, 7), last = (int)br_get(&b, 1);
            if (phase != 1) break;
            size_t size = (size_t)br_get(&b, 8);
            for (size_t i = 0; i < size && (b.bits >> 3) < len; i++) {
                char ch = (char)br_get(&b, 8);
                if (ch && tl + 1 < sizeof token) token[tl++] = ch;
            }
            token[tl] = 0;
            if (!last) break;
            pthread_mutex_lock(&m->lk);
            if (hk < 0) hk = bind_player(m, node, c, token);
            uint64_t pid = hk >= 0 ? m->h[hk].pid : 0;
            pthread_mutex_unlock(&m->lk);
            char uid[40];
            snprintf(uid, sizeof uid, "%016llx", (unsigned long long)pid);
            Bw w = {0};  // -> Login result: 1 logged in (as bros35's local relay and the game's own servers; 0: not), its id
            bw_put(&w, hk >= 0 ? 1 : 0, 32);
            bw_put(&w, 0, 8);
            bw_put(&w, strlen(uid) + 1, 16);
            for (size_t i = 0; i <= strlen(uid); i++) bw_put(&w, (uint8_t)uid[i], 8);
            eg_send(c, EG_LOGIN_RESULT, 0, w.b, bw_len(&w));
            bw_free(&w);
            if (hk < 0) {
                LOG("[match %u] node %d logs in as nobody in the match: closed\n", gid, node);
                conn_send_close(c);
                leaving = true;
            } else LOG("[match %u] player %llx is on the relay (%s, node %d)\n", gid, (unsigned long long)pid,
                       conn_peer(c), node);
            break;
        }
        case EG_READY: {  // -> All nodes: the match's 35 (1 .. 35)
            if (hk < 0) break;
            Bw w = {0};
            bw_put(&w, 4, 8);
            for (int i = 0; i < EG_M; i++) bw_put(&w, i >= 1 && i <= 35, 1);
            bw_put(&w, mono_ms(), 64);
            eg_send(c, EG_NODE, 0, w.b, bw_len(&w));
            bw_free(&w);
            pthread_mutex_lock(&m->lk);
            m->h[hk].ready = true;
            pthread_mutex_unlock(&m->lk);
            break;
        }
        case EG_PING: {
            uint64_t ct = br_get(&b, 64);
            Bw w = {0};
            bw_put(&w, mono_ms(), 64);
            bw_put(&w, ct, 64);
            eg_send(c, EG_PONG, 0, w.b, bw_len(&w));
            bw_free(&w);
            break;
        }
        case EG_DISCONNECTED:  // (the game leaves the match - Main Menu on the ranking: it waits for the close)
            conn_send_close(c);
            leaving = true;
            break;
        default:
            if (type < EG_RPC || pn < 8 || hk < 0) break;
            if (type >= 17 && type <= 19 && nt && targets[0] == 0 && pn >= 9) {  // the relay's counters
                Br cb = {pl + 8, pn - 8, 0};
                int index = (int)br_get(&cb, 8);
                uint64_t value = type == 18 ? 0 : br_get(&cb, 64);
                if (index < 0 || index >= 32) break;
                pthread_mutex_lock(&m->lk);
                uint64_t now;
                if (index == 0) {  // (the player ids: each game raises it by one, once - nobody sets it)
                    Human *h = &m->h[hk];
                    if (type == 19 && h->counter_id < 0 && m->counters[0] < 35) h->counter_id = (int)m->counters[0]++;
                    now = type == 19 && h->counter_id >= 0 ? (uint64_t)h->counter_id + 1 : m->counters[0];
                } else {
                    if (type == 17) m->counters[index] = value;
                    else if (type == 19) m->counters[index] += value;
                    now = m->counters[index];
                }
                pthread_mutex_unlock(&m->lk);
                Bw w = {0};  // -> RPC 16 from the server: index, value, 16 unknown bits
                bw_put(&w, (uint64_t)index, 8);
                bw_put(&w, now, 64);
                bw_put(&w, 0, 16);
                send_rpc(c, 0, RPC_COUNTER, w.b, bw_len(&w));
                bw_free(&w);
                break;
            }
            pthread_mutex_lock(&m->lk);
            if (m->state != M_OVER) on_rpc(m, hk, type, targets, nt, pl + 8, pn - 8);
            pthread_mutex_unlock(&m->lk);
        }
    }
    pthread_mutex_lock(&m->lk);
    if (hk >= 0) player_left(m, hk);
    pthread_mutex_unlock(&m->lk);
    conn_end(c);
    conn_unref(c);
    match_unref(m);
    return NULL;
}

// ---------------------------------------------------------------- every 100 ms (lobby.c)
void match_tick_all(void) {
    uint64_t now = mono_ms();
    pthread_mutex_lock(&g_matches_lk);
    for (Match **pp = &g_matches; *pp;) {
        Match *m = *pp;
        pthread_mutex_lock(&m->lk);
        uint64_t age = now - m->created_ms;
        // (a player that never reached the relay: games come 11-16 s after their lobby closes, but games that heard of
        // one player twice came only after 34 s, past the 30 s this was - 2026-11-28. The ones that came don't wait
        // that long for the others: they start after 20 s.)
        for (int k = 0; k < m->n; k++)
            if (!m->h[k].left && !m->h[k].node && age > 60000) {
                LOG("[match %u] player %llx never reached the relay\n", m->gid, (unsigned long long)m->h[k].pid);
                m->h[k].left = true;
            }
        int joined = 0, here = 0, waiting = 0;
        for (int k = 0; k < m->n; k++)
            joined += m->h[k].id >= 0, here += !m->h[k].left, waiting += !m->h[k].left && m->h[k].id < 0;
        // (the ones that came, once the others have left or are too late)
        if (m->state == M_GATHER && joined && (!waiting || age > 20000)) start_handshake(m);
        if (m->state != M_OVER && !here) {
            m->state = M_OVER;
            LOG("[match %u] over: every player has left (%.0f s)\n", m->gid, (double)age / 1000.0);
        }
        bool done = m->state == M_OVER && !m->bots_thread;
        pthread_mutex_unlock(&m->lk);
        if (done) {
            *pp = m->next;
            match_unref(m);
            continue;
        }
        pp = &m->next;
    }
    pthread_mutex_unlock(&g_matches_lk);
}
