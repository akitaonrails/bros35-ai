// bros35-server: lobbies - players waiting for their match (see srv.h). A lobby opens for the first player who asks
// for a match and takes everyone who asks after, until it is full or has waited long enough; then bots fill it to 35
// and its players go to the relay together (match.c). Long enough: each player's own wait for others, from when they
// joined (their game's Wait for players setting, in its login: nex.c login_wait; g_cfg.lobby_wait_s for a game that
// doesn't say) - the lobby closes when the first of them runs out, so nobody waits longer than they chose.
// Real players only (a member's game on Bot matches: Players only): the whole lobby - its match gets no bots playing,
// the places nobody took are out at GO (bots.c bots_go) - and it waits for a second player however long it takes.
//
// Each player's game is told it owns its lobby (nex.c auto_matchmake): it hears of every player joining (notification
// 3001 - the other players as they come, then the bots when the lobby closes), and once it counts 35 it closes the
// lobby itself, starts the round and connects to the relay, as a game owning a lobby did on Nintendo's servers. The
// relay's address comes a second after the game's matchmaking answer: a game drops it before it has taken that in
// (runtime/net/localnex.c handoff_thread).
#include "srv.h"

#define RELAY_IP_TEXT "10.53.53.2"  // (the relay's address in the hand-off: the game's setting sends it here)

typedef struct {
    NexConn *c;
    uint64_t pid, joined_ms, until_ms;  // (until: its wait for others runs out)
    bool handed_off;  // (told the relay's address and who is in)
    bool announced;   // (the others have heard of it: once, even when it is handed off again)
    char token[48];   // (its relay login: match.c tells the players apart by it)
} Member;

typedef struct Lobby {
    struct Lobby *next;
    uint32_t gid;
    uint64_t created_ms;
    bool taking;  // (still taking players)
    bool players;  // (real players only: a member asked)
    int n;
    Member m[MAX_PLAYERS];
} Lobby;

static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static Lobby *g_lobbies;
static uint32_t g_next_gid;

uint32_t lobby_join(NexConn *c) {
    uint64_t now = mono_ms();
    pthread_mutex_lock(&g_lk);
    // (a game already in a lobby that asks again keeps its one place there: two places for one game made every game in
    // it wait for a 35th player that never came, until the match had given up on them - 2026-11-28. Its answer is
    // new, so its hand-off is again a second after it; the others don't hear of it a second time.)
    for (Lobby *L = g_lobbies; L; L = L->next)
        for (int i = 0; i < L->n; i++) {
            Member *mb = &L->m[i];
            if (mb->c != c) continue;
            mb->handed_off = false, mb->joined_ms = now;
            uint32_t gid = L->gid;
            LOG("[lobby] player %llx asks again: it keeps its place in lobby %u\n", (unsigned long long)mb->pid, gid);
            pthread_mutex_unlock(&g_lk);
            return gid;
        }
    Lobby *L = g_lobbies;
    while (L && !L->taking) L = L->next;
    if (!L) {
        L = calloc(1, sizeof *L);
        if (!g_next_gid) g_next_gid = 1000 + rnd() % 100000;
        L->gid = g_next_gid++;
        L->created_ms = now;
        L->taking = true;
        L->next = g_lobbies;
        g_lobbies = L;
        LOG("[lobby] lobby %u opens\n", L->gid);
    }
    Member *mb = &L->m[L->n++];
    memset(mb, 0, sizeof *mb);
    nex_ref(c);
    int wait_s = nex_wait_s(c) > 0 ? nex_wait_s(c) : g_cfg.lobby_wait_s;
    if (nex_players_only(c) && !L->players) L->players = true, LOG("[lobby] lobby %u: real players only\n", L->gid);
    mb->c = c, mb->pid = nex_pid(c), mb->joined_ms = now, mb->until_ms = now + (uint64_t)wait_s * 1000;
    uint8_t raw[24];
    rand_bytes(raw, sizeof raw);
    base64(raw, sizeof raw, mb->token, sizeof mb->token, true);
    uint32_t gid = L->gid;
    LOG("[lobby] player %llx joins lobby %u (%d of %d players; waits %d s for others%s)\n", (unsigned long long)mb->pid,
        gid, L->n, g_cfg.max_players, wait_s, nex_wait_s(c) > 0 ? ", its own" : "");
    if (L->n >= g_cfg.max_players) L->taking = false;  // (full: the next player gets a new lobby)
    pthread_mutex_unlock(&g_lk);
    return gid;
}

void lobby_leave(NexConn *c, bool disconnected) {
    pthread_mutex_lock(&g_lk);
    for (Lobby *L = g_lobbies; L; L = L->next)
        for (int i = 0; i < L->n; i++) {
            if (L->m[i].c != c) continue;
            Member gone = L->m[i];
            memmove(&L->m[i], &L->m[i + 1], (size_t)(L->n - i - 1) * sizeof *L->m);
            L->n--;
            if (gone.handed_off)  // (the others hear of it: 3007 disconnected, 3002 cancelled)
                for (int k = 0; k < L->n; k++)
                    if (L->m[k].handed_off)
                        nex_notify(L->m[k].c, gone.pid, disconnected ? 3007 : 3002, L->gid, gone.pid, "", 0, NULL, 0);
            LOG("[lobby] player %llx leaves lobby %u%s (%d left)\n", (unsigned long long)gone.pid, L->gid,
                disconnected ? " (disconnected)" : "", L->n);
            nex_unref(gone.c);
            i--;
        }
    pthread_mutex_unlock(&g_lk);
}

int lobby_waiting(void) {
    int n = 0;
    pthread_mutex_lock(&g_lk);
    for (Lobby *L = g_lobbies; L; L = L->next)
        if (L->taking) n += L->n;
    pthread_mutex_unlock(&g_lk);
    return n;
}

int gathering_pids(uint32_t gid, uint64_t out[35]) {
    pthread_mutex_lock(&g_lk);
    for (Lobby *L = g_lobbies; L; L = L->next)
        if (L->gid == gid) {
            int n = L->n;
            for (int i = 0; i < n; i++) out[i] = L->m[i].pid;
            pthread_mutex_unlock(&g_lk);
            return n;
        }
    pthread_mutex_unlock(&g_lk);
    return match_pids(gid, out);
}

// (the lock held) the relay's address and the players in so far, a second after the player's answer
static void hand_off(Lobby *L, Member *mb) {
    char url[100];
    snprintf(url, sizeof url, "wss://%s:443/%u", RELAY_IP_TEXT, L->gid);
    const char *kv[] = {"url", url, "token", mb->token};
    nex_notify(mb->c, RENDEZVOUS_PID, 200000, L->gid, 0, "", 0, kv, 2);
    nex_notify(mb->c, mb->pid, 3001, L->gid, mb->pid, "", 1, NULL, 0);
    for (int i = 0; i < L->n; i++) {
        Member *o = &L->m[i];
        if (o == mb || !o->handed_off) continue;
        nex_notify(mb->c, o->pid, 3001, L->gid, o->pid, "", 1, NULL, 0);
        if (!mb->announced) nex_notify(o->c, mb->pid, 3001, L->gid, mb->pid, "", 1, NULL, 0);
    }
    mb->handed_off = mb->announced = true;
}

// (the lock held) the lobby's match: bots fill it, and each player hears of them - at 35 its game goes on
static void close_lobby(Lobby *L) {
    uint64_t pids[MAX_PLAYERS], bots[35];
    char tokens[MAX_PLAYERS][48];
    for (int i = 0; i < L->n; i++) pids[i] = L->m[i].pid, memcpy(tokens[i], L->m[i].token, 48);
    int nb = match_create(L->gid, L->n, pids, (const char (*)[48])tokens, bots, L->players);
    for (int i = 0; i < L->n; i++)
        for (int b = 0; b < nb; b++) nex_notify(L->m[i].c, bots[b], 3001, L->gid, bots[b], "", 1, NULL, 0);
    LOG("[lobby] lobby %u closes after %.1f s: %d player(s) and %d %s\n", L->gid,
        (double)(mono_ms() - L->created_ms) / 1000.0, L->n, nb, L->players ? "empty places (real players only)" : "bots");
    for (int i = 0; i < L->n; i++) nex_unref(L->m[i].c);
    L->n = 0;
}

static void tick(void) {
    uint64_t now = mono_ms();
    pthread_mutex_lock(&g_lk);
    for (Lobby **pp = &g_lobbies; *pp;) {
        Lobby *L = *pp;
        bool all = true;
        uint64_t until = UINT64_MAX;  // (the first of its players' waits to run out)
        for (int i = 0; i < L->n; i++) {
            Member *mb = &L->m[i];
            if (!mb->handed_off && now >= mb->joined_ms + 1000) hand_off(L, mb);
            all &= mb->handed_off;
            if (mb->until_ms < until) until = mb->until_ms;
        }
        // (real players only: not before a second player is in)
        if (L->taking && L->n && now >= until && !(L->players && L->n < 2)) L->taking = false;
        if (!L->n || (!L->taking && all)) {
            if (L->n) close_lobby(L);
            else LOG("[lobby] lobby %u closes: everyone left\n", L->gid);
            *pp = L->next;
            free(L);
            continue;
        }
        pp = &L->next;
    }
    pthread_mutex_unlock(&g_lk);
    match_tick_all();
}

static void *lobby_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep_ms(100);
        tick();
    }
    return NULL;
}

void lobby_start(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, lobby_thread, NULL) == 0) pthread_detach(t);
}
