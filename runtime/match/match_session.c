// Local Eagle match session: connects the single local player (id 34) with the 34 local AI players (ids 0..33).
#include "match_internal.h"

static pthread_mutex_t g_matches_lk = PTHREAD_MUTEX_INITIALIZER;
static LocalMatch *g_matches;

void local_match_ref(LocalMatch *m) { atomic_fetch_add(&m->refs, 1); }
void local_match_unref(LocalMatch *m) {
    if (!m || atomic_fetch_sub(&m->refs, 1) != 1) return;
    bots_cleanup(m);
    ws_conn_unref(m->human_relay);
    pthread_mutex_destroy(&m->lk);
    free(m);
}

int local_match_create(uint32_t gid, uint64_t human_pid, const char *token, uint64_t bot_pids[34]) {
    LocalMatch *m = calloc(1, sizeof *m);
    m->gid = gid;
    pthread_mutex_init(&m->lk, NULL);
    m->refs = 1;
    m->created_ms = mono_ms();
    m->state = M_GATHER;
    m->human_pid = human_pid;
    snprintf(m->human_token, sizeof m->human_token, "%s", token);
    m->human_id = m->human_counter_id = m->human_watching = -1;
    m->counters[0] = 34;  // The single human player receives id 34; AI bots take 0..33 (0 = match host).
    for (int j = 0; j < 35; j++) m->bot_pid[j] = BOT_PID_BASE + 1 + (uint64_t)j;
    memcpy(bot_pids, m->bot_pid, 34 * sizeof *bot_pids);

    pthread_mutex_lock(&g_matches_lk);
    m->next = g_matches;
    g_matches = m;
    pthread_mutex_unlock(&g_matches_lk);
    return 34;
}

static LocalMatch *match_get(uint32_t gid) {
    pthread_mutex_lock(&g_matches_lk);
    LocalMatch *m = g_matches;
    while (m && m->gid != gid) m = m->next;
    if (m) local_match_ref(m);
    pthread_mutex_unlock(&g_matches_lk);
    return m;
}

int local_match_pids(uint32_t gid, uint64_t out[35]) {
    LocalMatch *m = match_get(gid);
    if (!m) return 0;
    int k = 0;
    out[k++] = m->bot_pid[0];
    out[k++] = m->human_pid;
    for (int j = 1; k < 35; j++) out[k++] = m->bot_pid[j];
    local_match_unref(m);
    return 35;
}

bool local_match_is_active(uint32_t gid) {
    LocalMatch *m = match_get(gid);
    if (!m) return false;
    pthread_mutex_lock(&m->lk);
    bool active = m->state != M_OVER && !m->human_left;
    pthread_mutex_unlock(&m->lk);
    local_match_unref(m);
    return active;
}

void local_match_cancel(uint32_t gid) {
    LocalMatch *m = match_get(gid);
    if (!m) return;
    WsConn *relay = NULL;
    pthread_mutex_lock(&m->lk);
    m->human_left = true;
    m->human_ready = false;
    m->state = M_OVER;
    if (m->human_relay) {
        relay = m->human_relay;
        ws_conn_ref(relay);
    }
    pthread_mutex_unlock(&m->lk);
    if (relay) {
        ws_conn_end(relay);
        ws_conn_unref(relay);
    }
    local_match_unref(m);
}

void local_match_cancel_if_unjoined(uint32_t gid) {
    LocalMatch *m = match_get(gid);
    if (!m) return;
    pthread_mutex_lock(&m->lk);
    if (m->state == M_GATHER && !m->human_relay) {
        m->human_left = true;
        m->state = M_OVER;
    }
    pthread_mutex_unlock(&m->lk);
    local_match_unref(m);
}

void local_match_cancel_all(void) {
    pthread_mutex_lock(&g_matches_lk);
    for (LocalMatch *m = g_matches; m; m = m->next) {
        WsConn *relay = NULL;
        pthread_mutex_lock(&m->lk);
        m->human_left = true;
        m->human_ready = false;
        m->state = M_OVER;
        if (m->human_relay) {
            relay = m->human_relay;
            ws_conn_ref(relay);
        }
        pthread_mutex_unlock(&m->lk);
        if (relay) {
            ws_conn_end(relay);
            ws_conn_unref(relay);
        }
    }
    pthread_mutex_unlock(&g_matches_lk);
}

int local_match_count(void) {
    int n = 0;
    pthread_mutex_lock(&g_matches_lk);
    for (LocalMatch *m = g_matches; m; m = m->next) n++;
    pthread_mutex_unlock(&g_matches_lk);
    return n;
}

static void eg_send(WsConn *c, int type, int source, const uint8_t *payload, size_t n) {
    Bw w = {0};
    bw_put(&w, 0, 2);
    bw_put(&w, (uint64_t)type, 8);
    bw_put(&w, (uint64_t)source, EG_N);
    bw_align(&w);
    for (size_t i = 0; i < n; i++) bw_put(&w, payload[i], 8);
    ws_conn_send(c, w.b, bw_len(&w));
    bw_free(&w);
}

static void send_rpc(WsConn *c, int from_node, int rpc, const uint8_t *p, size_t n) {
    uint8_t stack[512];
    uint8_t *b = n + 8 <= sizeof stack ? stack : malloc(n + 8);
    uint64_t t = mono_ms();
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(t >> (56 - 8 * i));
    memcpy(b + 8, p, n);
    eg_send(c, rpc, from_node, b, n + 8);
    if (b != stack) free(b);
}

void local_match_send_raw(LocalMatch *m, int from_node, int rpc, const uint8_t *p, size_t n) {
    if (m->human_relay && m->human_ready) send_rpc(m->human_relay, from_node, rpc, p, n);
}

void local_match_send(LocalMatch *m, int from_node, int rpc, const Bw *w) {
    local_match_send_raw(m, from_node, rpc, w->b, bw_len(w));
}

static void on_rpc(LocalMatch *m, int rpc, const int *targets, int nt, const uint8_t *p, size_t n) {
    if (rpc == RPC_JOIN && n >= 52) {
        Br r = {p, n, 0};
        MatchPlayer me = {0};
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
        me.node = m->human_node;
        if (m->state != M_GATHER || m->human_id >= 0 || me.id < 1 || me.id >= 35 || m->taken[me.id]) return;
        m->human_id = me.id;
        m->p[me.id] = me;
        m->taken[me.id] = m->is_human[me.id] = true;
        match_log("[match %u] local player joins as player %d (course %d-%d)\n", m->gid, me.id, me.level / 4 + 1,
                  me.level % 4 + 1);
    }
    if (m->human_id < 0) return;
    if (rpc == RPC_TILE_DEATH) {
        if (n >= 1 && m->state == M_PLAYING) bots_tile_death(m, p[0] >> 1);
        return;
    }
    if (rpc == RPC_ACCEPT || rpc == RPC_START || rpc == RPC_ADD || n > 64) return;
    if (rpc >= RPC_INPUT && rpc <= RPC_WATCH && (n < 1 || (p[0] >> 1) != m->human_id)) return;

    if (rpc == RPC_WATCH && n >= 2) {
        int watched = ((p[0] & 1) << 6) | p[1] >> 2;
        m->human_watching = watched < 35 ? watched : -1;
        if (watched < 35 && m->state == M_PLAYING) bots_watched(m, watched);
    }

    // Echo broadcast messages (1025 = everyone including sender, or explicit self node) back to the local player,
    // just as Nintendo's Eagle relay did.
    for (int i = 0; i < nt; i++) {
        if (targets[i] == EG_M + 1 || targets[i] == m->human_node) {
            if (m->human_relay && m->human_ready) send_rpc(m->human_relay, m->human_node, rpc, p, n);
            break;
        }
    }

    if (rpc == RPC_JOIN && m->state == M_GATHER) {
        m->state = M_HANDSHAKE;
        m->counters[0] = 35;
        bots_handshake(m);
    }
    if (rpc == RPC_INPUT && m->state == M_STARTED) {
        m->state = M_PLAYING;
        m->go_ms = mono_ms();
        match_log("[match %u] GO: local AI match starts\n", m->gid);
        bots_go(m);
    }
    if (rpc == RPC_ATTACK && n >= 6 && m->state == M_PLAYING) {
        uint64_t now = mono_ms();
        if (now - m->human_attack_window_ms >= 1000) m->human_attack_window_ms = now, m->human_attacks = 0;
        if (++m->human_attacks <= 8) {
            Br r = {p, n, 0};
            br_get(&r, 7);
            uint64_t mask = br_get(&r, 35);
            uint32_t kind = n >= 10 ? (uint32_t)br_get(&r, 32) : 3;
            bots_attack_from(m, m->human_id, mask, kind);
        }
    }
    if (rpc == RPC_TARGET && n >= 7) {
        Br r = {p, n, 0};
        br_get(&r, 7);
        int mode = (int)br_get(&r, 8);
        uint64_t mask = br_get(&r, 35);
        m->target_mask[m->human_id] = mask;
        bots_player_target(m, m->human_id, mode, mask);
    }
    if (rpc == RPC_DEAD && n >= 2 && !m->human_out) {
        m->human_out = true;
        match_log("[match %u] local player knocked out\n", m->gid);
        bots_player_out(m, m->human_id);
    }
}

void *relay_conn_thread(void *arg) {
    AcceptedLocal *a = arg;
    WsConn *c = ws_conn_start(a->s);
    free(a);
    char path[256] = "";
    if (!ws_conn_accept(c, path, sizeof path)) {
        ws_conn_end(c);
        ws_conn_unref(c);
        return NULL;
    }
    const char *g = strrchr(path, '/');
    uint32_t gid = (uint32_t)strtoul(g ? g + 1 : path, NULL, 10);
    LocalMatch *m = match_get(gid);
    int node = 0;
    if (m) {
        pthread_mutex_lock(&m->lk);
        if (m->state == M_GATHER && !m->human_relay) node = 1;
        pthread_mutex_unlock(&m->lk);
    }
    if (!node) {
        ws_conn_send_close(c);
        ws_conn_end(c);
        ws_conn_unref(c);
        local_match_unref(m);
        return NULL;
    }
    {
        Bw w = {0};
        bw_put(&w, (uint64_t)node, 16);
        bw_put(&w, mono_ms(), 64);
        eg_send(c, EG_ACCEPTED, 0, w.b, bw_len(&w));
        bw_free(&w);
    }
    bool bound = false, leaving = false;
    char token[256];
    size_t tl = 0;
    const uint8_t *msg;
    size_t len;
    while (!leaving && ws_conn_recv(c, &msg, &len)) {
        Br b = {msg, len, 0};
        int relay = (int)br_get(&b, 2), type = (int)br_get(&b, 8);
        br_get(&b, EG_N);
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
        case EG_LOGIN: {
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
            if (!bound && !m->human_relay && !strcmp(m->human_token, token)) {
                ws_conn_ref(c);
                m->human_relay = c;
                m->human_node = node;
                bound = true;
            }
            uint64_t pid = bound ? m->human_pid : 0;
            pthread_mutex_unlock(&m->lk);
            char uid[40];
            snprintf(uid, sizeof uid, "%016llx", (unsigned long long)pid);
            Bw w = {0};
            bw_put(&w, bound ? 1 : 0, 32);
            bw_put(&w, 0, 8);
            bw_put(&w, strlen(uid) + 1, 16);
            for (size_t i = 0; i <= strlen(uid); i++) bw_put(&w, (uint8_t)uid[i], 8);
            eg_send(c, EG_LOGIN_RESULT, 0, w.b, bw_len(&w));
            bw_free(&w);
            if (!bound) { ws_conn_send_close(c); leaving = true; }
            break;
        }
        case EG_READY: {
            if (!bound) break;
            Bw w = {0};
            bw_put(&w, 4, 8);
            for (int i = 0; i < EG_M; i++) bw_put(&w, i >= 1 && i <= 35, 1);
            bw_put(&w, mono_ms(), 64);
            eg_send(c, EG_NODE, 0, w.b, bw_len(&w));
            bw_free(&w);
            pthread_mutex_lock(&m->lk);
            m->human_ready = true;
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
        case EG_DISCONNECTED:
            ws_conn_send_close(c);
            leaving = true;
            break;
        default:
            if (type < EG_RPC || pn < 8 || !bound) break;
            if (type >= 17 && type <= 19 && nt && targets[0] == 0 && pn >= 9) {
                Br cb = {pl + 8, pn - 8, 0};
                int index = (int)br_get(&cb, 8);
                uint64_t value = type == 18 ? 0 : br_get(&cb, 64);
                if (index < 0 || index >= 32) break;
                pthread_mutex_lock(&m->lk);
                uint64_t now;
                if (index == 0) {
                    if (type == 19 && m->human_counter_id < 0 && m->counters[0] < 35)
                        m->human_counter_id = (int)m->counters[0]++;
                    now = type == 19 && m->human_counter_id >= 0 ? (uint64_t)m->human_counter_id + 1 : m->counters[0];
                } else {
                    if (type == 17) m->counters[index] = value;
                    else if (type == 19) m->counters[index] += value;
                    now = m->counters[index];
                }
                pthread_mutex_unlock(&m->lk);
                Bw w = {0};
                bw_put(&w, (uint64_t)index, 8);
                bw_put(&w, now, 64);
                bw_put(&w, 0, 16);
                send_rpc(c, 0, RPC_COUNTER, w.b, bw_len(&w));
                bw_free(&w);
                break;
            }
            pthread_mutex_lock(&m->lk);
            if (m->state != M_OVER) on_rpc(m, type, targets, nt, pl + 8, pn - 8);
            pthread_mutex_unlock(&m->lk);
        }
    }
    pthread_mutex_lock(&m->lk);
    if (bound) {
        m->human_left = true;
        m->human_ready = false;
        m->state = M_OVER;
    }
    pthread_mutex_unlock(&m->lk);
    ws_conn_end(c);
    ws_conn_unref(c);
    local_match_unref(m);
    return NULL;
}

void local_match_tick_all(void) {
    uint64_t now = mono_ms();
    pthread_mutex_lock(&g_matches_lk);
    for (LocalMatch **pp = &g_matches; *pp;) {
        LocalMatch *m = *pp;
        pthread_mutex_lock(&m->lk);
        uint64_t age = now - m->created_ms;
        if (m->state == M_GATHER && !m->human_relay && age > 30000) m->state = M_OVER;
        bool done = m->state == M_OVER && !m->bots_thread && !m->handshake_busy;
        pthread_mutex_unlock(&m->lk);
        if (done) {
            *pp = m->next;
            local_match_unref(m);
            continue;
        }
        pp = &m->next;
    }
    pthread_mutex_unlock(&g_matches_lk);
}
