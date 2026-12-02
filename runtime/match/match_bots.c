// Parallel 34-bot local AI match driver & Eagle RPC emitter for offline 35-Player Battle.
#include "../ai/ai_pool.h"
#include "match_internal.h"

#define BOT_FRAME       0
#define MAX_PENDING_ATK 16

typedef struct {
    uint64_t match_seed;
    int difficulty;
    int8_t slot_for_id[35];
    uint8_t course_order[35];
    AiBotSlot slots[AI_MAX_BOTS];
    int nslots;

    // Staging queues protected by LocalMatch.lk (drained into AiSim right before each parallel step batch)
    AiQueuedEnemy pending_in[35][MAX_PENDING_ATK];
    uint8_t pending_n[35];
    uint8_t prev_target_mode[35];
    uint64_t last_send_ms[35];
} BotMatchCtx;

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
    BotMatchCtx *ctx = m->ai_ctx;
    bw_put(&w, 0, 32);
    for (int i = 0; i < 35; i++) {
        uint8_t lv = ctx ? ctx->course_order[i] : (uint8_t)(m->p[i].level & 31);
        bw_put(&w, (uint64_t)lv, 8);
    }
    for (int i = 0; i < 35; i++) bw_put(&w, 0, 1);
    local_match_send(m, host_node, RPC_START, &w);
    bw_free(&w);
}

#ifdef MATCH_STANDALONE_TEST
bool bots_guest_read(int id, AiGuestSyncState *out, int32_t *out_queued_packets, uint64_t now_ms) {
    (void)id, (void)out, (void)out_queued_packets, (void)now_ms;
    return false;
}
#endif

static inline uint8_t ai_buttons_to_rpc_keys(uint8_t b) {
    uint8_t k = 0;
    if (b & AI_BTN_DOWN)  k |= 0x02;
    if (b & AI_BTN_LEFT)  k |= 0x04;
    if (b & AI_BTN_RIGHT) k |= 0x08;
    if (b & AI_BTN_JUMP)  k |= 0x10;
    if (b & AI_BTN_RUN)   k |= 0x20;
    return k;
}

static void say_input(LocalMatch *m, int id, int count, const uint8_t keys[30]) {
    if (count < 1) return;
    if (count > 30) count = 30;
    Bw w = {0};
    bw_put(&w, (uint64_t)(id & 0x7F), 7);
    bw_put(&w, (uint64_t)(count & 0x1F), 5);
    for (int i = 0; i < 30; i++) bw_put(&w, (uint64_t)(keys[i] & 0x3F), 6);
    local_match_send(m, m->p[id].node, RPC_INPUT, &w);
    bw_free(&w);
}

static void emit_bot_inputs(LocalMatch *m, int id, const uint8_t *btns, int nframes) {
    int off = 0;
    while (off < nframes) {
        int chunk = nframes - off;
        if (chunk > 30) chunk = 30;
        uint8_t keys[30] = {0};
        for (int i = 0; i < chunk; i++) keys[i] = ai_buttons_to_rpc_keys(btns[off + i]);
        say_input(m, id, chunk, keys);
        off += chunk;
    }
}

static void say_target(LocalMatch *m, int id, int mode, uint64_t mask) {
    Bw w = {0};
    bw_put(&w, (uint64_t)id, 7);
    bw_put(&w, (uint64_t)(mode & 0xFF), 8);
    bw_put(&w, mask & ((1ull << 35) - 1), 35);
    bw_put(&w, BOT_FRAME, 5);
    local_match_send(m, m->p[id].node, RPC_TARGET, &w);
    bw_free(&w);
}

static void say_attack(LocalMatch *m, int id, uint64_t mask, uint8_t kind) {
    Bw w = {0};
    bw_put(&w, (uint64_t)id, 7);
    bw_put(&w, mask & ((1ull << 35) - 1), 35);
    bw_put(&w, (uint64_t)kind, 32);
    bw_put(&w, BOT_FRAME, 5);
    local_match_send(m, m->p[id].node, RPC_ATTACK, &w);
    bw_free(&w);
}

static void say_pop(LocalMatch *m, int id, int from_id, uint8_t kind) {
    Bw w = {0};
    bw_put(&w, (uint64_t)id, 7);
    bw_put(&w, (uint64_t)(from_id & 0x7F), 7);
    bw_put(&w, (uint64_t)kind, 32);
    bw_put(&w, BOT_FRAME, 5);
    local_match_send(m, m->p[id].node, RPC_POP, &w);
    bw_free(&w);
}

static void say_roulette_or_item(LocalMatch *m, int id, int rpc, uint8_t item) {
    Bw w = {0};
    bw_put(&w, (uint64_t)id, 7);
    bw_put(&w, (uint64_t)item, 8);
    bw_put(&w, BOT_FRAME, 5);
    local_match_send(m, m->p[id].node, RPC_ROULETTE == rpc ? RPC_ROULETTE : RPC_ITEM, &w);
    bw_free(&w);
}

static void say_dead(LocalMatch *m, int i, int killer) {
    Bw w = {0};
    bw_put(&w, (uint64_t)i, 7);
    bw_put(&w, (uint64_t)(killer >= 0 && killer < 35 ? killer : 127), 7);
    bw_put(&w, 0, 32);
    bw_put(&w, 0, 16);
    bw_put(&w, BOT_FRAME, 5);
    local_match_send(m, m->p[i].node, RPC_DEAD, &w);
    bw_free(&w);
}

void bots_say_dead(LocalMatch *m, int id, int killer) {
    if (id >= 0 && id < 35) say_dead(m, id, killer);
}

static bool in_match(const LocalMatch *m, int id) {
    return id >= 0 && id < 35 && (m->is_human[id] ? (!m->human_out && !m->human_left) : m->alive[id]);
}

static int count_in_match(const LocalMatch *m) {
    int n = 0;
    for (int i = 0; i < 35; i++)
        if (in_match(m, i)) n++;
    return n;
}

static void check_winner(LocalMatch *m) {
    if (m->decided || m->state != M_PLAYING) return;
    if (count_in_match(m) <= 1) m->decided = true;
}

static int pick_course_vote(uint8_t tier) {
    switch (tier) {
    case AI_TIER_ROOKIE:  return rnd_in(0, 5);    // 1-1 .. 2-2
    case AI_TIER_CASUAL:  return rnd_in(0, 11);   // Worlds 1..3
    case AI_TIER_REGULAR: return rnd_in(0, 19);   // Worlds 1..5
    default:              return rnd_in(0, 31);   // Any unlocked course 1-1 .. 8-4
    }
}

static int pick_coin_rank_icon(uint8_t tier) {
    switch (tier) {
    case AI_TIER_ROOKIE:  return rnd_in(1, 18);
    case AI_TIER_CASUAL:  return rnd_in(12, 48);
    case AI_TIER_REGULAR: return rnd_in(32, 88);
    default:              return rnd_in(65, 120);
    }
}

static void assign_bots(LocalMatch *m) {
    BotMatchCtx *ctx = calloc(1, sizeof *ctx);
    ctx->match_seed = g_mcfg.seed ? (g_mcfg.seed ^ ((uint64_t)m->gid * 0x9E3779B97F4A7C15ull))
                                  : (((uint64_t)rnd() << 32) | rnd());
    ctx->difficulty = g_mcfg.get_ai_difficulty ? g_mcfg.get_ai_difficulty() : g_mcfg.ai_difficulty;
    for (int i = 0; i < 35; i++) ctx->slot_for_id[i] = -1;
    m->ai_ctx = ctx;

    int node = 1, slot = 0;
    m->bots_left = 0;
    for (int id = 0; id < 35; id++) {
        if (m->taken[id]) continue;
        while (node <= 35 && node == m->human_node) node++;

        AiBotSlot *bs = &ctx->slots[slot];
        bs->active = true;
        bs->player_id = id;
        bs->rng = ctx->match_seed ^ ((uint64_t)(slot + 1) * 0xBF58476D1CE4E5B9ull);
        ai_persona_init(&bs->persona, slot, ctx->difficulty, ctx->match_seed);
        bs->target_mode = bs->persona.base_target_mode;
        ctx->prev_target_mode[id] = 255;
        ctx->slot_for_id[id] = (int8_t)slot;

        MatchPlayer *p = &m->p[id];
        memset(p, 0, sizeof *p);
        p->id = id;
        p->node = node++;
        p->pid = m->bot_pid[slot];
        ai_persona_name(slot, bs->persona.tier, ctx->match_seed, p->name);
        p->level = pick_course_vote(bs->persona.tier);
        p->coin_level = pick_coin_rank_icon(bs->persona.tier);
        p->luigi = (bs->persona.tier == AI_TIER_STRONG && chance(20)) ? 1 : 0;
        p->item = (bs->persona.tier >= AI_TIER_CASUAL && chance(25)) ? 1 : 0;  // occasional start Mushroom

        m->taken[id] = m->alive[id] = true;
        m->bots_left++;
        slot++;
    }
    ctx->nslots = slot;

    // Build the 35-course match playlist so the player's chosen course ALWAYS starts first (course_order[0]),
    // followed by a shuffled rotation of the 34 AI bots' voted courses.
    int ord = 0;
    if (g_mcfg.course0 >= 0) {
        ctx->course_order[ord++] = (uint8_t)(g_mcfg.course0 & 31);
    } else if (m->human_id >= 0 && m->human_id < 35) {
        ctx->course_order[ord++] = (uint8_t)(m->p[m->human_id].level & 31);
    }
    uint8_t bot_courses[35];
    int nbc = 0;
    for (int i = 0; i < 35; i++) {
        if (i == m->human_id && g_mcfg.course0 < 0) continue;
        bot_courses[nbc++] = (uint8_t)(m->p[i].level & 31);
    }
    for (int i = nbc - 1; i > 0; i--) {
        int j = rnd_in(0, i);
        uint8_t tmp = bot_courses[i];
        bot_courses[i] = bot_courses[j];
        bot_courses[j] = tmp;
    }
    for (int i = 0; i < nbc && ord < 35; i++) ctx->course_order[ord++] = bot_courses[i];
    while (ord < 35) ctx->course_order[ord++] = 0;

    if (g_mcfg.solo_test && ctx->nslots > 0) {
        int want_tier = (g_mcfg.solo_tier >= AI_TIER_ROOKIE && g_mcfg.solo_tier <= AI_TIER_STRONG)
                      ? g_mcfg.solo_tier
                      : AI_TIER_REGULAR;
        int tier_diff = (want_tier <= AI_TIER_CASUAL) ? AI_DIFF_CASUAL : AI_DIFF_CHALLENGING;
        for (int try_slot = 0; try_slot < 64; try_slot++) {
            ai_persona_init(&ctx->slots[0].persona, try_slot, tier_diff, ctx->match_seed);
            if (ctx->slots[0].persona.tier == (uint8_t)want_tier) break;
        }
        if (g_mcfg.course0 >= 0) {
            for (int i = 0; i < 35; i++) ctx->course_order[i] = (uint8_t)(g_mcfg.course0 & 31);
        }
    }

    // Initialize every bot's closed-loop 60 Hz course simulator with the exact match course playlist
    for (int s = 0; s < ctx->nslots; s++) {
        AiBotSlot *bs = &ctx->slots[s];
        int start_pow = m->p[bs->player_id].item ? AI_POWER_SUPER : AI_POWER_SMALL;
        ai_sim_init(&bs->sim, ctx->course_order, start_pow, bs->rng ^ 0x517CC1B727220A95ull);
        if (g_mcfg.solo_test && s == 0) bs->sim.timer_s = 350.0f;
    }
}

static uint64_t choose_target_mask(LocalMatch *m, BotMatchCtx *ctx, int self_id, int mode) {
    int live[35], nlive = 0;
    for (int j = 0; j < 35; j++) {
        if (j != self_id && in_match(m, j)) live[nlive++] = j;
    }
    if (nlive == 0) return 0;

    if (mode == AI_TARGET_ATTACKERS) {
        uint64_t mask = 0;
        for (int k = 0; k < nlive; k++) {
            int j = live[k];
            if (m->target_mask[j] & (1ull << self_id)) mask |= (1ull << j);
        }
        if (mask != 0) return mask;
    } else if (mode == AI_TARGET_LOW_TIME) {
        int best_j = live[0];
        float best_t = 1e9f;
        for (int k = 0; k < nlive; k++) {
            int j = live[k];
            int8_t s = ctx->slot_for_id[j];
            float t = (s >= 0) ? ctx->slots[s].sim.timer_s : (float)rnd_in(30, 95);
            if (t < best_t) best_t = t, best_j = j;
        }
        return 1ull << best_j;
    } else if (mode == AI_TARGET_MOST_COIN) {
        int best_j = live[0];
        int best_c = -1;
        for (int k = 0; k < nlive; k++) {
            int j = live[k];
            int8_t s = ctx->slot_for_id[j];
            int c = (s >= 0) ? ctx->slots[s].sim.coins : rnd_in(5, 45);
            if (c > best_c) best_c = c, best_j = j;
        }
        return 1ull << best_j;
    }

    int pick = live[rnd_in(0, nlive - 1)];
    return 1ull << pick;
}

static void queue_incoming_enemy(BotMatchCtx *ctx, int dst_id, uint8_t kind, uint8_t from_id) {
    if (dst_id < 0 || dst_id >= 35 || ctx->slot_for_id[dst_id] < 0) return;
    uint8_t n = ctx->pending_n[dst_id];
    if (n < MAX_PENDING_ATK) {
        ctx->pending_in[dst_id][n].kind = kind;
        ctx->pending_in[dst_id][n].from_player = from_id;
        ctx->pending_n[dst_id] = (uint8_t)(n + 1);
    }
}

static bool sleep_abortable_ms(LocalMatch *m, int total_ms, int expected_state) {
    for (int rem = total_ms; rem > 0;) {
        int step = rem > 15 ? 15 : rem;
        sleep_ms(step);
        rem -= step;
        pthread_mutex_lock(&m->lk);
        bool stop = m->state != expected_state || m->decided || m->human_left;
        pthread_mutex_unlock(&m->lk);
        if (stop) return false;
    }
    return true;
}

static void *handshake_thread(void *arg) {
    LocalMatch *m = arg;
    pthread_mutex_lock(&m->lk);
    if (m->state == M_HANDSHAKE && !m->human_left) assign_bots(m);
    pthread_mutex_unlock(&m->lk);

    if (!sleep_abortable_ms(m, 100, M_HANDSHAKE)) goto done;
    pthread_mutex_lock(&m->lk);
    if (m->state == M_HANDSHAKE && !m->human_left) {
        for (int id = 0; id < 35; id++)
            if (!m->is_human[id]) say_join(m, &m->p[id]);
    }
    pthread_mutex_unlock(&m->lk);

    if (!sleep_abortable_ms(m, 100, M_HANDSHAKE)) goto done;
    pthread_mutex_lock(&m->lk);
    if (m->state == M_HANDSHAKE && !m->human_left) {
        int host = m->p[0].node;
        if (m->human_id >= 0) say_accept(m, host, &m->p[m->human_id]);
        for (int id = 0; id < 35; id++) say_add(m, host, &m->p[id]);
    }
    pthread_mutex_unlock(&m->lk);

    if (!sleep_abortable_ms(m, 300, M_HANDSHAKE)) goto done;
    pthread_mutex_lock(&m->lk);
    if (m->state == M_HANDSHAKE && !m->human_left) {
        int host = m->p[0].node;
        say_start(m, host);
        m->state = M_STARTED;
        int bots = m->bots_left;
        uint32_t gid = m->gid;
        pthread_mutex_unlock(&m->lk);
        match_log("[match %u] host started match with %d local AI players\n", gid, bots);
    } else {
        pthread_mutex_unlock(&m->lk);
    }

done:
    pthread_mutex_lock(&m->lk);
    m->handshake_busy = false;
    pthread_mutex_unlock(&m->lk);
    local_match_unref(m);
    return NULL;
}

void bots_handshake(LocalMatch *m) {
    if (m->handshake_busy) return;
    m->handshake_busy = true;
    local_match_ref(m);
    pthread_t t;
    if (pthread_create(&t, NULL, handshake_thread, m) == 0) {
        pthread_detach(t);
    } else {
        m->handshake_busy = false;
        local_match_unref(m);
    }
}

static void *bots_sim_thread(void *arg) {
    LocalMatch *m = arg;
    AiMatchPool *pool = ai_pool_acquire();
    AiGuestSyncState *gs = calloc(1, sizeof *gs);

    pthread_mutex_lock(&m->lk);
    BotMatchCtx *ctx = m->ai_ctx;
    if (ctx && m->state == M_PLAYING) {
        uint8_t init_keys[3];
        for (int i = 0; i < 3; i++) init_keys[i] = ai_buttons_to_rpc_keys(AI_BTN_RIGHT | AI_BTN_RUN);
        for (int s = 0; s < ctx->nslots; s++) {
            int id = ctx->slots[s].player_id;
            int mode = ctx->slots[s].target_mode;
            uint64_t mask = choose_target_mask(m, ctx, id, mode);
            m->target_mask[id] = mask;
            m->target_mode[id] = mode;
            ctx->prev_target_mode[id] = (uint8_t)mode;
            say_target(m, id, mode, mask);
            // Pre-prime 1 compact 3-frame packet at GO! so bots start smoothly without deep queue lag
            if (!g_mcfg.bots_idle && (!g_mcfg.solo_test || s == 0)) say_input(m, id, 3, init_keys);
        }
    }
    pthread_mutex_unlock(&m->lk);

    bool any_guest_live = false;
    for (;;) {
        int sleep_dur = g_mcfg.bots_fast ? 60 : any_guest_live ? 15 : 180;
        if (!sleep_abortable_ms(m, sleep_dur, M_PLAYING)) {
            pthread_mutex_lock(&m->lk);
            m->bots_thread = false;
            pthread_mutex_unlock(&m->lk);
            break;
        }

        pthread_mutex_lock(&m->lk);
        ctx = m->ai_ctx;
        if (!ctx || m->state != M_PLAYING || m->decided || m->human_left || m->bots_left <= 0) {
            m->bots_thread = false;
            pthread_mutex_unlock(&m->lk);
            break;
        }

        if (g_mcfg.bots_idle) {
            pthread_mutex_unlock(&m->lk);
            continue;
        }

        int players_left = count_in_match(m);
        uint8_t attackers[35] = {0};
        for (int i = 0; i < 35; i++) {
            if (!in_match(m, i)) continue;
            uint64_t mask = m->target_mask[i];
            for (int j = 0; j < 35; j++) {
                if ((mask >> j) & 1ull) attackers[j]++;
            }
        }

        // Sync live guest CRemotePlayer state & demand-step only bots whose RPC_INPUT queue needs replenishing
        uint64_t now = mono_ms();
        int32_t queued_pkts[35] = {0};
        bool guest_synced_bot[35] = {0};
        any_guest_live = false;
        for (int s = 0; s < ctx->nslots; s++) {
            AiBotSlot *bs = &ctx->slots[s];
            int id = bs->player_id;
            bs->frame_buttons_count = 0;
            memset(&bs->tick_ev, 0, sizeof bs->tick_ev);
            bs->tick_ev.killer_id = 127;

            if (m->alive[id] && gs && bots_guest_read(id, gs, &queued_pkts[id], now)) {
                any_guest_live = true;
                guest_synced_bot[id] = true;
                ai_sim_sync_guest(&bs->sim, gs);
            }
            for (uint8_t k = 0; k < ctx->pending_n[id]; k++) {
                ai_sim_enqueue_enemy(&bs->sim, ctx->pending_in[id][k].kind, ctx->pending_in[id][k].from_player);
            }
            ctx->pending_n[id] = 0;

            bool need_step = m->alive[id] && !bs->sim.dead && (!g_mcfg.solo_test || s == 0) &&
                             (!guest_synced_bot[id] ||
                              (queued_pkts[id] <= 2 && now - ctx->last_send_ms[id] >= 36));
            bs->active = need_step;
            if (g_mcfg.bots_fast && bs->active) {
                bs->sim.timer_s = bs->sim.timer_s > 6.0f ? 6.0f : bs->sim.timer_s;
            }
        }

        // Step 1 compact 3-frame RPC_INPUT packet (50 ms) when synced to guest tiles so reaction latency stays <= 4 frames
        int frames = any_guest_live ? 3 : 12;
        if (g_mcfg.bots_fast) frames = 48;
        else if (!any_guest_live && m->human_out && m->human_watching < 0) frames = 36;
        pthread_mutex_unlock(&m->lk);

        // Execute all ready AI course simulations + tactical planners + micro-MLPs in parallel
        ai_pool_step_bots(pool, ctx->slots, ctx->nslots, frames, players_left, attackers);

        pthread_mutex_lock(&m->lk);
        if (m->state != M_PLAYING || m->decided) {
            m->bots_thread = false;
            pthread_mutex_unlock(&m->lk);
            break;
        }

        int human_atk_budget = 6;  // cap burst attacks hitting the human in a single window
        for (int s = 0; s < ctx->nslots; s++) {
            AiBotSlot *bs = &ctx->slots[s];
            int id = bs->player_id;
            if (!m->alive[id]) continue;

            const AiSimStepEvents *ev = &bs->tick_ev;

            // Refresh target mask when target mode changed or current target was knocked out
            bool target_dead = (m->target_mask[id] == 0);
            if (!target_dead) {
                uint64_t live_targets = 0;
                for (int j = 0; j < 35; j++) {
                    if (((m->target_mask[id] >> j) & 1ull) && in_match(m, j)) live_targets |= (1ull << j);
                }
                if (live_targets == 0) target_dead = true;
                else m->target_mask[id] = live_targets;
            }
            if (bs->target_mode != ctx->prev_target_mode[id] || target_dead) {
                uint64_t mask = choose_target_mask(m, ctx, id, bs->target_mode);
                m->target_mask[id] = mask;
                m->target_mode[id] = bs->target_mode;
                ctx->prev_target_mode[id] = bs->target_mode;
                if (mask) say_target(m, id, bs->target_mode, mask);
            }

            if (ev->used_roulette) say_roulette_or_item(m, id, RPC_ROULETTE, 1);
            if (ev->item_gained) say_roulette_or_item(m, id, RPC_ITEM, ev->item_gained);

            for (int p = 0; p < ev->popped_count; p++) {
                say_pop(m, id, ev->popped[p].from_player, ev->popped[p].kind);
            }

            // Emit every stepped frame 1-for-1 (demand gating above keeps CRemotePlayer queue at <= 3 frames!)
            if (bs->frame_buttons_count > 0) {
                emit_bot_inputs(m, id, bs->frame_buttons, bs->frame_buttons_count);
                ctx->last_send_ms[id] = now;
            }

            // Route defeated enemies to targeted opponents (both AI bots and the local human player)
            uint64_t tmask = m->target_mask[id];
            if (tmask && g_mcfg.enemies > 0) {
                for (int d = 0; d < ev->defeated_count; d++) {
                    if (g_mcfg.enemies < 100 && !chance(g_mcfg.enemies)) continue;
                    uint8_t kind = ev->defeated_kinds[d];
                    uint64_t send_mask = tmask;
                    if (m->human_id >= 0 && ((send_mask >> m->human_id) & 1ull)) {
                        if (human_atk_budget > 0) {
                            human_atk_budget--;
                            m->sent_players++;
                        } else {
                            send_mask &= ~(1ull << m->human_id);
                        }
                    }
                    if (!send_mask) continue;
                    for (int j = 0; j < 35; j++) {
                        if (((send_mask >> j) & 1ull) && j != id && !m->is_human[j] && m->alive[j]) {
                            queue_incoming_enemy(ctx, j, kind, (uint8_t)id);
                        }
                    }
                    m->sent++;
                    say_attack(m, id, send_mask, kind);
                }
            }

            bool real_death = ev->died && (!guest_synced_bot[id] || bs->sim.timer_s <= 0.0f);
            if (guest_synced_bot[id] && ev->died && !real_death) {
                bs->sim.dead = false;
            }
            if (real_death) {
                m->alive[id] = false;
                m->bots_left--;
                int killer = ev->killer_id;
                if (g_mcfg.credit_all && in_match(m, m->human_id)) killer = m->human_id;
                else if (killer < 0 || killer >= 35 || killer == id || !in_match(m, killer)) killer = 127;

                if (killer >= 0 && killer < 35 && !m->is_human[killer]) {
                    int8_t ks = ctx->slot_for_id[killer];
                    if (ks >= 0) ai_sim_grant_ko_bonus(&ctx->slots[ks].sim, bs->sim.timer_s, bs->sim.coins);
                }
                say_dead(m, id, killer);
                check_winner(m);
                if (m->decided) break;
            }
        }
        pthread_mutex_unlock(&m->lk);
    }

    free(gs);
    local_match_unref(m);
    return NULL;
}

void bots_go(LocalMatch *m) {
    if (m->bots_thread || !m->ai_ctx) return;
    m->bots_thread = true;
    local_match_ref(m);
    pthread_t t;
    if (pthread_create(&t, NULL, bots_sim_thread, m) == 0) {
        pthread_detach(t);
    } else {
        m->bots_thread = false;
        local_match_unref(m);
    }
}

void bots_attack_from(LocalMatch *m, int from_id, uint64_t mask, uint32_t kind) {
    BotMatchCtx *ctx = m->ai_ctx;
    if (!ctx || g_mcfg.enemies <= 0) return;
    uint8_t ek = (kind >= 1 && kind <= 30) ? (uint8_t)kind : AI_ENEMY_GOOMBA;
    for (int j = 0; j < 35; j++) {
        if (((mask >> j) & 1ull) && j != from_id && !m->is_human[j] && m->alive[j]) {
            queue_incoming_enemy(ctx, j, ek, (uint8_t)from_id);
        }
    }
}

void bots_player_target(LocalMatch *m, int from_id, int mode, uint64_t mask) {
    if (from_id >= 0 && from_id < 35) {
        m->target_mode[from_id] = mode;
        m->target_mask[from_id] = mask;
    }
}

void bots_player_out(LocalMatch *m, int id) {
    (void)id;
    check_winner(m);
}

void bots_tile_death(LocalMatch *m, int bot_id) {
    if (bot_id < 0 || bot_id >= 35 || m->is_human[bot_id] || !m->alive[bot_id]) return;
    m->alive[bot_id] = false;
    m->bots_left--;
    int killer = 127;
    BotMatchCtx *ctx = m->ai_ctx;
    if (ctx && ctx->slot_for_id[bot_id] >= 0) {
        AiSim *sim = &ctx->slots[ctx->slot_for_id[bot_id]].sim;
        if (sim->last_hit_from < 35 && in_match(m, sim->last_hit_from)) killer = sim->last_hit_from;
    }
    if (g_mcfg.credit_all && in_match(m, m->human_id)) killer = m->human_id;
    say_dead(m, bot_id, killer);
    check_winner(m);
}

void bots_watched(LocalMatch *m, int bot_id) {
    (void)m, (void)bot_id;
}

void bots_cleanup(LocalMatch *m) {
    free(m->ai_ctx);
    m->ai_ctx = NULL;
}
