// bros35-server: the game server - NEX over WebSocket and PRUDP Lite (see srv.h). The game logs in here, opens its
// matchmaking connection here and asks for a match; lobby.c gathers the players, match.c plays the match. What it
// answers follows bros35's own local server for bot matches (runtime/net/localnex.c: a recording of the game against
// Nextendo Network's server, and kinnay's NintendoClients wiki), for many players at once.
#include "srv.h"

#include <time.h>

#define SECURE_PID 2ull  // (the matchmaking server's account, as in the station URL)
#define SERVER_IP_TEXT "10.53.53.1"  // (the address the game's "bros35 server" setting sends here: runtime/net/localnex.h)
#define FRAG_MAX (256u << 10)

struct NexConn {
    Conn *c;
    _Atomic int refs;
    pthread_mutex_t lk;  // (the reliable sequence and the ports)
    uint8_t my_port, their_port, my_type, their_type;
    uint16_t seq;  // (my reliable data packets: 1, 2, ...)
    uint64_t pid;
    uint32_t gid;  // (the gathering it asked to join: 0 none)
    int wait_s;    // (how long the player waits for others before bots fill its lobby: 0 the server's own)
    bool players;  // (real players only: its lobby gets no bots - lobby.c)
    char ip[48];
    // the round it started (StartRound): its personal data category, report summary mode and event - given back as
    // it asked (GetStartRoundParam). Super Mario Bros. 35 asks for mode 1, event 100: its Coin Ranking's category
    uint32_t round_category, round_event;
    uint8_t round_mode;
};

void nex_ref(NexConn *c) { atomic_fetch_add(&c->refs, 1); }
int nex_wait_s(const NexConn *c) { return c->wait_s; }
bool nex_players_only(const NexConn *c) { return c->players; }
void nex_unref(NexConn *c) {
    if (!c || atomic_fetch_sub(&c->refs, 1) != 1) return;
    conn_unref(c->c);
    pthread_mutex_destroy(&c->lk);
    free(c);
}
uint64_t nex_pid(const NexConn *c) { return c->pid; }

// NEX DateTime: year << 26 | month << 22 | day << 17 | hour << 12 | minute << 6 | second
static uint64_t nex_now(void) {
    time_t t = time(NULL);
    struct tm g;
#ifdef _WIN32
    gmtime_s(&g, &t);
#else
    gmtime_r(&t, &g);
#endif
    return (uint64_t)(g.tm_year + 1900) << 26 | (uint64_t)(g.tm_mon + 1) << 22 | (uint64_t)g.tm_mday << 17 |
           (uint64_t)g.tm_hour << 12 | (uint64_t)g.tm_min << 6 | (uint64_t)g.tm_sec;
}

// ---------------------------------------------------------------- accounts
// Nobody signs up: each login is a new player account. Over PRUDP Lite the game's matchmaking connection carries no
// ticket (its CONNECT is empty, its WebSocket upgrade names nobody), so it is told apart by where it comes from: a game
// logs in and opens its matchmaking connection a tenth of a second later, so that connection is the oldest login from
// its address not yet claimed (players behind one router stay apart unless two log in within that tenth of a second).
static pthread_mutex_t g_acct_lk = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_next_pid;
typedef struct { uint64_t pid, ms; char ip[48]; bool claimed, players; int wait_s; } Login;
#define LOGINS 1024
static Login g_logins[LOGINS];
static int g_login_next;

static uint64_t new_pid(void) {
    pthread_mutex_lock(&g_acct_lk);
    if (!g_next_pid) g_next_pid = 0xB100000000ull + ((uint64_t)(rnd() & 0xFFFF) << 12);
    uint64_t pid = ++g_next_pid;
    pthread_mutex_unlock(&g_acct_lk);
    return pid;
}
static void login_keep(uint64_t pid, const char *ip, int wait_s, bool players) {
    pthread_mutex_lock(&g_acct_lk);
    Login *l = &g_logins[g_login_next++ % LOGINS];
    l->pid = pid, l->ms = mono_ms(), l->claimed = false, l->wait_s = wait_s, l->players = players;
    snprintf(l->ip, sizeof l->ip, "%s", ip);
    pthread_mutex_unlock(&g_acct_lk);
}
// (logins from ip in the last minute: a game logs in once a session, a household's few games a few times)
#define LOGINS_PER_MINUTE 20
static int logins_from(const char *ip) {
    uint64_t now = mono_ms();
    int n = 0;
    pthread_mutex_lock(&g_acct_lk);
    for (int i = 0; i < LOGINS; i++)
        n += g_logins[i].pid && now - g_logins[i].ms < 60000 && !strcmp(g_logins[i].ip, ip);
    pthread_mutex_unlock(&g_acct_lk);
    return n;
}
// the account a matchmaking connection from ip belongs to (0: no login from there lately), and its wait
static uint64_t login_claim(const char *ip, int *wait_s, bool *players) {
    uint64_t now = mono_ms();
    Login *best = NULL;
    pthread_mutex_lock(&g_acct_lk);
    for (int i = 0; i < LOGINS; i++) {  // (the oldest unclaimed login from there in the last minute)
        Login *l = &g_logins[i];
        if (l->pid && !l->claimed && now - l->ms < 60000 && !strcmp(l->ip, ip) && (!best || l->ms < best->ms)) best = l;
    }
    if (!best)  // (none: a game connecting again after a while - its newest login)
        for (int i = 0; i < LOGINS; i++) {
            Login *l = &g_logins[i];
            if (l->pid && now - l->ms < 1800000 && !strcmp(l->ip, ip) && (!best || l->ms > best->ms)) best = l;
        }
    uint64_t pid = best ? best->pid : 0;
    if (best) best->claimed = true, *wait_s = best->wait_s, *players = best->players;
    pthread_mutex_unlock(&g_acct_lk);
    return pid;
}

// ---------------------------------------------------------------- PRUDP Lite and RMC
static void prudp_send(NexConn *c, int type, int flags, uint16_t seq, uint8_t frag, const uint8_t *opts, size_t ol,
                       const uint8_t *payload, size_t pl) {
    PrudpPacket p = {0};
    pthread_mutex_lock(&c->lk);
    p.src_type = c->my_type, p.dst_type = c->their_type;
    p.src_port = c->my_port, p.dst_port = c->their_port;
    pthread_mutex_unlock(&c->lk);
    p.type = (uint16_t)type, p.flags = (uint16_t)flags, p.seq = seq, p.fragment = frag;
    p.opts = opts, p.opts_len = ol, p.payload = payload, p.payload_len = pl;
    uint8_t buf[2000];
    size_t n = prudp_build(buf, sizeof buf, &p);
    if (n) conn_send(c->c, buf, n);
}
// reliable data (split into fragments: 1, 2, ..., 0 for the last)
static void prudp_send_data(NexConn *c, const uint8_t *d, size_t n) {
    const size_t max = 1300;
    size_t parts = n ? (n + max - 1) / max : 1;
    pthread_mutex_lock(&c->lk);
    uint16_t first = c->seq;
    c->seq = (uint16_t)(c->seq + parts);
    pthread_mutex_unlock(&c->lk);
    for (size_t i = 0; i < parts; i++) {
        size_t off = i * max, len = n - off < max ? n - off : max;
        uint8_t frag = i + 1 == parts ? 0 : (uint8_t)(i + 1);
        prudp_send(c, PRUDP_DATA, PRUDP_RELIABLE | PRUDP_NEED_ACK | PRUDP_HAS_SIZE, (uint16_t)(first + i), frag, NULL, 0,
                   d + off, len);
    }
}
static void rmc_send(NexConn *c, Wr *w) {  // (w starts with 4 bytes for the size)
    uint32_t sz = (uint32_t)(w->n - 4);
    for (int i = 0; i < 4; i++) w->b[i] = (uint8_t)(sz >> (8 * i));
    prudp_send_data(c, w->b, w->n);
}
static void rmc_reply(NexConn *c, int proto, uint32_t call, uint32_t method, const Wr *body) {
    Wr w = {0};
    w_u32(&w, 0);
    w_u8(&w, (uint8_t)proto);
    w_u8(&w, 1);
    w_u32(&w, call);
    w_u32(&w, method | 0x8000);
    if (body && body->n) w_bytes(&w, body->b, body->n);
    rmc_send(c, &w);
    w_free(&w);
}
static void rmc_error(NexConn *c, int proto, uint32_t call, uint32_t code) {
    Wr w = {0};
    w_u32(&w, 0);
    w_u8(&w, (uint8_t)proto);
    w_u8(&w, 0);
    w_u32(&w, code);
    w_u32(&w, call);
    rmc_send(c, &w);
    w_free(&w);
}
static void rmc_request(NexConn *c, int proto, uint32_t method, const uint8_t *body, size_t n) {
    static _Atomic uint32_t call = 0xFFFF0000;
    Wr w = {0};
    w_u32(&w, 0);
    w_u8(&w, (uint8_t)(proto | 0x80));
    w_u32(&w, atomic_fetch_add(&call, 1) + 1);
    w_u32(&w, method);
    if (n) w_bytes(&w, body, n);
    rmc_send(c, &w);
    w_free(&w);
}

void nex_notify(NexConn *c, uint64_t source, uint32_t type, uint64_t p1, uint64_t p2, const char *str, uint64_t p3,
                const char *const *kv, int kv_n) {
    Wr w = {0};
    size_t at = w_struct_begin(&w, kv_n ? 1 : 0);
    w_u64(&w, source);
    w_u32(&w, type);
    w_u64(&w, p1);
    w_u64(&w, p2);
    w_string(&w, str ? str : "");
    w_u64(&w, p3);
    if (kv_n) {
        w_u32(&w, (uint32_t)kv_n);
        for (int i = 0; i < kv_n; i++) {
            w_string(&w, kv[i * 2]);
            w_u8(&w, 4);  // (Variant: string)
            w_string(&w, kv[i * 2 + 1]);
        }
    }
    w_struct_end(&w, at);
    rmc_request(c, 14, 1, w.b, w.n);
    w_free(&w);
}

// ---------------------------------------------------------------- the calls
// The player's wait for others, in its login: a bros35 game's identity token is "bros35-match;wait=<seconds>" (its
// runtime/services/acc.c; Settings > Gameplay > Online > Wait for players). 0: none there - the server's own wait.
#define WAIT_MARK "bros35-match;wait="
static int login_wait(const uint8_t *body, size_t n) {
    size_t ml = sizeof WAIT_MARK - 1;
    for (size_t i = 0; i + ml < n; i++) {
        if (memcmp(body + i, WAIT_MARK, ml)) continue;
        int w = 0;
        for (size_t k = i + ml; k < n && k < i + ml + 4 && body[k] >= '0' && body[k] <= '9'; k++) w = w * 10 + (body[k] - '0');
        return w < 1 ? 0 : w > MAX_WAIT_S ? MAX_WAIT_S : w;
    }
    return 0;
}
// The player's account: ";id=<32 hex digits>" in the same token, its game's secret id (runtime/net/online.c) - the
// same account every session, which Coin Ranking needs (ranking.c). Without one, a new account each login.
static uint64_t login_id(const uint8_t *body, size_t n) {
    static const char mark[] = ";id=";
    size_t ml = sizeof mark - 1;
    for (size_t i = 0; i + ml + 32 <= n; i++) {
        if (memcmp(body + i, mark, ml)) continue;
        char id[33];
        memcpy(id, body + i + ml, 32), id[32] = 0;
        return pid_of_id(id);
    }
    return 0;
}

// Real players only (Bot matches: Players only): ";players=1" after the wait in the same token
static bool login_players(const uint8_t *body, size_t n) {
    static const char mark[] = ";players=1";
    size_t ml = sizeof mark - 1;
    for (size_t i = 0; i + ml <= n; i++)
        if (!memcmp(body + i, mark, ml)) return true;
    return false;
}

// ValidateAndRequestTicketWithParam: a new account, a ticket for the matchmaking server, and where that is
static void auth_login(NexConn *c, uint32_t call, const uint8_t *body, size_t n) {
    if (!g_cfg.login_pid && logins_from(c->ip) >= LOGINS_PER_MINUTE) {
        static uint64_t said;
        if (mono_ms() - said > 10000) said = mono_ms(), LOG("[nex] %s logs in too often: turned away\n", c->ip);
        rmc_error(c, 10, call, 0x80010006);  // (Core::AccessDenied)
        return;
    }
    uint64_t by_id = g_cfg.login_pid ? 0 : login_id(body, n);
    c->pid = g_cfg.login_pid ? g_cfg.login_pid : by_id ? by_id : new_pid();  // (a game's own server: the player's)
    uint8_t source_key[32], session_key[32], inner[16];
    rand_bytes(source_key, sizeof source_key);
    rand_bytes(session_key, sizeof session_key);
    rand_bytes(inner, sizeof inner);  // (the ticket for the matchmaking server: unread, the game shows it nowhere)
    c->wait_s = login_wait(body, n);
    c->players = login_players(body, n);
    login_keep(c->pid, c->ip, c->wait_s, c->players);
    Wr ticket = {0};  // (Kerberos: RC4, then its HMAC-MD5)
    w_bytes(&ticket, session_key, 32);
    w_u64(&ticket, SECURE_PID);
    w_buffer(&ticket, inner, sizeof inner);
    rc4(source_key, sizeof source_key, ticket.b, ticket.n);
    uint8_t mac[16];
    hmac_md5(source_key, sizeof source_key, ticket.b, ticket.n, mac);
    w_bytes(&ticket, mac, 16);
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", source_key[i]);
    char url[200];
    snprintf(url, sizeof url, "prudp:/address=%s;port=60001;CID=1;PID=%llu;sid=1;stream=10;type=2", SERVER_IP_TEXT,
             (unsigned long long)SECURE_PID);
    Wr w = {0};
    size_t at = w_struct_begin(&w, 1);
    w_u64(&w, c->pid);
    w_buffer(&w, ticket.b, ticket.n);
    w_string(&w, url);
    w_u64(&w, nex_now());
    w_string(&w, "bros35");
    w_string(&w, hex);
    w_struct_end(&w, at);
    rmc_reply(c, 10, call, 6, &w);
    w_free(&w), w_free(&ticket);
    if (c->wait_s)
        LOG("[nex] %s logs in: player %llx (waits %d s for others%s)\n", c->ip, (unsigned long long)c->pid, c->wait_s,
            c->players ? ", real players only" : "");
    else LOG("[nex] %s logs in: player %llx\n", c->ip, (unsigned long long)c->pid);
}

static void secure_register(NexConn *c, uint32_t call) {
    if (!c->pid) c->pid = login_claim(c->ip, &c->wait_s, &c->players);
    if (c->pid) LOG("[nex] player %llx opens its matchmaking connection\n", (unsigned long long)c->pid);
    else {  // (no login from there lately: an account of its own)
        c->pid = new_pid();
        LOG("[nex] %s: a matchmaking connection without a login: player %llx\n", c->ip, (unsigned long long)c->pid);
    }
    Wr w = {0};
    w_u32(&w, 0x00010001);  // (success)
    w_u32(&w, 1);           // connection id
    char url[200];
    snprintf(url, sizeof url, "prudp:/address=127.0.0.1;port=1;Pl=3;Tpt=2;natf=0;natm=0;pmp=0;sid=%u;upnp=0;PID=%llu;RVCID=1;type=3",
             c->their_port, (unsigned long long)c->pid);
    w_string(&w, url);
    rmc_reply(c, 11, call, 1, &w);
    w_free(&w);
}

// the match settings the server hands the game (index 0: Nextendo's and kinnay's values; others: none)
static void utility_integer_settings(NexConn *c, uint32_t call, uint32_t index) {
    static const int32_t s0[17] = {60, 30, 90, 1, 0, 0, 0, 0, 0, 0, 5, 3, 1, 30, 30, 180, 0};
    Wr w = {0};
    if (index == 0) {
        w_u32(&w, 17);
        for (int i = 0; i < 17; i++) w_u16(&w, (uint16_t)i), w_u32(&w, (uint32_t)s0[i]);
    } else w_u32(&w, 0);
    rmc_reply(c, 110, call, 7, &w);
    w_free(&w);
}

// AutoMatchmakeWithParam_Postpone: the player joins the open lobby. Each player's game is told it owns the lobby -
// that is how a game drives its own way to the match (it closes the lobby, starts the round, goes to the relay); the
// players meet on the relay, where the server is the match's host. The reply is the game's own session with the
// lobby's ids; the relay's address follows as a notification (lobby.c).
static void auto_matchmake(NexConn *c, uint32_t call, const uint8_t *body, size_t n) {
    // AutoMatchmakeParam (header 5) { Gathering (header 5 + gid, owner, host, ...), MatchmakeSession (header 5 + ...) }
    if (n < 5 + 5 + 21 + 5) { rmc_error(c, 109, call, 0x8001000A); return; }
    size_t g = 5;                                        // the Gathering's header
    size_t glen = rd32(body + g + 1), m = g + 5 + glen;  // the MatchmakeSession's header
    if (glen < 20 || m + 5 > n) { rmc_error(c, 109, call, 0x8001000A); return; }
    size_t mlen = rd32(body + m + 1);
    if (mlen > n || m + 5 + mlen > n) { rmc_error(c, 109, call, 0x8001000A); return; }
    const uint8_t *s = body + m + 5, *se = s + mlen;
    size_t k = 4;  // game mode
#define NEED(x) do { if ((size_t)(se - s) < (x)) { rmc_error(c, 109, call, 0x8001000A); return; } } while (0)
    NEED(k + 4);
    k += 4 + 4 * (size_t)rd32(s + k);  // attributes
    k += 1 + 4;                        // open participation, matchmake system
    NEED(k + 4);
    k += 4 + (size_t)rd32(s + k);  // application buffer
    size_t pc = k;                 // participation count
    k += 4 + 1;                    // (+ progress score)
    NEED(k + 4);
    k += 4 + (size_t)rd32(s + k);  // session key buffer
    k += 4;                        // option
    size_t mp = k;                 // MatchmakeParam (structure)
    NEED(mp + 5);
    size_t after_mp = mp + 5 + rd32(s + mp + 1);
    size_t after_time = after_mp + 8;  // (started time)
    NEED(after_time);
#undef NEED
    uint32_t gid = c->gid = lobby_join(c);
    Wr w = {0};
    w_bytes(&w, body + g, 5 + glen);  // the Gathering, with the lobby's ids; the player owns it
    uint8_t *gc = w.b + 5;
    memcpy(gc, &gid, 4), memcpy(gc + 4, &c->pid, 8), memcpy(gc + 12, &c->pid, 8);
    // the MatchmakeSession as a server returns it: the game's own fields, the participants counted, a session key,
    // the server's parameters (@SR, @GIR - Nextendo's values) and the time it started
    size_t mh = w_struct_begin(&w, s[-5]);
    w_bytes(&w, s, pc);
    w_u32(&w, 35);
    w_bytes(&w, s + pc + 4, 1);  // progress score
    uint8_t key[32];
    rand_bytes(key, sizeof key);
    w_buffer(&w, key, sizeof key);
    w_bytes(&w, s + mp - 4, 4);  // option
    size_t ph = w_struct_begin(&w, s[mp]);
    w_u32(&w, 2);
    w_string(&w, "@SR"), w_u8(&w, 3), w_u8(&w, 1);
    w_string(&w, "@GIR"), w_u8(&w, 1), w_u64(&w, 3);
    w_struct_end(&w, ph);
    w_u64(&w, nex_now());
    w_bytes(&w, s + after_time, (size_t)(se - (s + after_time)));
    w_struct_end(&w, mh);
    rmc_reply(c, 109, call, 40, &w);
    w_free(&w);
    if (g_cfg.on_lobby) g_cfg.on_lobby();
}

static void pid_list(NexConn *c, int proto, uint32_t call, uint32_t method, uint32_t gid) {
    uint64_t pids[35];
    int n = gathering_pids(gid, pids);
    Wr w = {0};
    w_u32(&w, (uint32_t)n);
    for (int i = 0; i < n; i++) w_u64(&w, pids[i]);
    rmc_reply(c, proto, call, method, &w);
    w_free(&w);
}

// A Ranking2 call: the bros35 server's for a game's own server (g_cfg.ranking_call), else (or when that can't be
// reached) this server's own
static uint32_t ranking_route(NexConn *c, uint32_t method, const uint8_t *body, size_t n, Wr *w) {
    if (g_cfg.ranking_call) {
        uint8_t *out = NULL;
        size_t on = 0;
        uint32_t err = 0;
        if (g_cfg.ranking_call(method, body, n, &out, &on, &err)) {
            if (!err && out) w_bytes(w, out, on);
            free(out);
            return err;
        }
    }
    return ranking_call(c->pid, method, body, n, w, c->ip);
}

// A game's report on its match (EndRound, EndRoundWithPartialReport: MatchmakeRefereeEndRoundParam {round,
// List<MatchmakeRefereePersonalRoundResult {pid, flag, win/loss, rating change, qBuffer, u8, u32}>}). Super Mario
// Bros. 35 puts each player's place in the u8 and the coins that player earned in the battle (collected, and the
// place's bonus - what goes into its coins: seen 2026-11-28, two wins of 3600 took 656 to 7856) in the u32. The
// player's own entry, in the round of its Coin Ranking event (StartRound: event 100), is its score there.
static void round_report(NexConn *c, const uint8_t *b, size_t n) {
    if (!c->round_event || n < 5 + 8 + 4) return;
    uint32_t count = rd32(b + 5 + 8);
    size_t at = 5 + 12;
    for (uint32_t i = 0; i < count && i < 64 && at + 5 <= n; i++) {
        size_t len = rd32(b + at + 1), e = at + 5;
        if (e + len > n || len < 8 + 12 + 2) break;
        uint64_t pid = (uint64_t)rd32(b + e) | (uint64_t)rd32(b + e + 4) << 32;
        size_t q = e + 20, ql = (size_t)b[q] | (size_t)b[q + 1] << 8;
        if (pid == c->pid && q + 2 + ql + 5 <= e + len) {
            uint8_t place = b[q + 2 + ql];
            uint32_t coins = rd32(b + q + 2 + ql + 1);
            LOG("[ranking] %s: player %llx's report: place %u, %u coins (event %u)\n", c->ip, (unsigned long long)pid,
                place, coins, c->round_event);
            // (as a PutScore: List<Ranking2ScoreData {misc 0, category: the event, score: the coins}>, uid)
            Wr ps = {0}, w = {0};
            w_u32(&ps, 1);
            size_t s = w_struct_begin(&ps, 0);
            w_u64(&ps, 0);
            w_u32(&ps, c->round_event);
            w_u32(&ps, coins);
            w_struct_end(&ps, s);
            w_u64(&ps, c->pid);
            ranking_route(c, 1, ps.b, ps.n, &w);
            w_free(&ps), w_free(&w);
            return;
        }
        at = e + len;
    }
}

static void handle_rmc(NexConn *c, const uint8_t *d, size_t n) {
    RmcMessage m;
    if (!rmc_parse(d, n, &m) || !m.request) return;
    Wr empty = {0};
    uint32_t arg_gid = m.body_len >= 4 ? rd32(m.body) : 0;
    if (g_cfg.trace_calls) {
        char hex[2 * 1200 + 1] = "";
        for (size_t i = 0; i < m.body_len && i < 1200; i++) snprintf(hex + 2 * i, 3, "%02x", m.body[i]);
        LOG("[nex] (trace) player %llx calls %d/%u, %zu bytes: %s\n", (unsigned long long)c->pid, m.protocol, m.method,
            m.body_len, hex);
    }
    if (m.protocol == 122) {  // Ranking2: Coin Ranking (ranking.c), or the bros35 server's for a game's own
        Wr w = {0};
        uint32_t e = ranking_route(c, m.method, m.body, m.body_len, &w);
        if (e) rmc_error(c, 122, m.call_id, e);
        else rmc_reply(c, 122, m.call_id, m.method, &w);
        w_free(&w);
        return;
    }
    switch (m.protocol << 16 | m.method) {
    case 10 << 16 | 6: auth_login(c, m.call_id, m.body, m.body_len); break;
    case 11 << 16 | 1: secure_register(c, m.call_id); break;
    case 110 << 16 | 2:    // AcquireNexUniqueIdWithPassword (a save that has none yet: a new game's first time online)
    case 110 << 16 | 5: {  // GetAssociatedNexUniqueIdWithMyPrincipalId: UniqueIdInfo {u64 id, u64 password}
        Wr w = {0};
        size_t at = w_struct_begin(&w, 0);
        w_u64(&w, c->pid);
        w_u64(&w, 0x5B17A35C0FFEEull);
        w_struct_end(&w, at);
        rmc_reply(c, 110, m.call_id, m.method, &w);
        w_free(&w);
        break;
    }
    case 110 << 16 | 3: case 110 << 16 | 4:  // AssociateNexUniqueId(s)WithMyPrincipalId: noted
        rmc_reply(c, 110, m.call_id, m.method, &empty);
        break;
    case 110 << 16 | 7: utility_integer_settings(c, m.call_id, arg_gid); break;
    case 109 << 16 | 40: auto_matchmake(c, m.call_id, m.body, m.body_len); break;
    case 21 << 16 | 15: {  // GetDetailedParticipants(gid): ParticipantDetails {pid, name, message, participants}
        uint64_t pids[35];
        int k = gathering_pids(arg_gid ? arg_gid : c->gid, pids);
        Wr w = {0};
        w_u32(&w, (uint32_t)k);
        for (int i = 0; i < k; i++) {
            size_t at = w_struct_begin(&w, 0);
            w_u64(&w, pids[i]);
            w_string(&w, "");
            w_string(&w, "");
            w_u16(&w, 1);
            w_struct_end(&w, at);
        }
        rmc_reply(c, 21, m.call_id, 15, &w);
        w_free(&w);
        break;
    }
    case 120 << 16 | 1: {  // StartRound: the round is the match (its id: the gathering's)
        // (MatchmakeRefereeStartRoundParam: header, category, gid, pids, report summary mode, event)
        if (m.body_len >= 5 + 12) {
            uint32_t count = rd32(m.body + 5 + 8);
            size_t at = 5 + 12 + (size_t)count * 8;
            c->round_category = rd32(m.body + 5);
            if (count <= 64 && at + 5 <= m.body_len) c->round_mode = m.body[at], c->round_event = rd32(m.body + at + 1);
        }
        Wr w = {0};
        w_u64(&w, c->gid);
        rmc_reply(c, 120, m.call_id, 1, &w);
        w_free(&w);
        break;
    }
    case 120 << 16 | 2: {  // GetStartRoundParam: MatchmakeRefereeStartRoundParam {category, gid, pids, mode, event}
        uint64_t pids[35];
        int k = gathering_pids(c->gid, pids);
        Wr w = {0};
        size_t at = w_struct_begin(&w, 0);
        w_u32(&w, c->round_category);
        w_u32(&w, c->gid);
        w_u32(&w, (uint32_t)k);
        for (int i = 0; i < k; i++) w_u64(&w, pids[i]);
        w_u8(&w, c->round_mode);
        w_u32(&w, c->round_event);
        w_struct_end(&w, at);
        rmc_reply(c, 120, m.call_id, 2, &w);
        w_free(&w);
        break;
    }
    case 120 << 16 | 3: case 120 << 16 | 4: case 120 << 16 | 5:  // EndRound(WithPartialReport / WithoutReport)
        if (m.method != 5) round_report(c, m.body, m.body_len);
        rmc_reply(c, 120, m.call_id, m.method, &empty);
        break;
    case 120 << 16 | 6: pid_list(c, 120, m.call_id, 6, c->gid); break;  // GetRoundParticipants
    // DeliverMessage: the lobby owner's message to its lobby (its participant count) - every game owns its lobby
    // here, so it goes back to its sender alone. DeliverMessageMultiTarget: to bots; neither is answered.
    case 27 << 16 | 1: rmc_request(c, 27, 1, m.body, m.body_len); break;
    case 27 << 16 | 2: break;
    case 109 << 16 | 1: rmc_reply(c, 109, m.call_id, 1, &empty); break;  // CloseParticipation(gid)
    case 50 << 16 | 1: {  // EndParticipation(gid, message) -> bool: the player leaves the lobby
        lobby_leave(c, false);
        Wr w = {0};
        w_u8(&w, 1);
        rmc_reply(c, 50, m.call_id, 1, &w);
        w_free(&w);
        break;
    }
    default:
        LOG("[nex] %s: call %d/%u isn't answered: an error for it\n", c->ip, m.protocol, m.method);
        rmc_error(c, m.protocol, m.call_id, 0x80010002);  // Core::NotImplemented
    }
}

void *nex_conn_thread(void *arg) {
    Accepted *a = arg;
    NexConn *c = calloc(1, sizeof *c);
    c->c = conn_start(a->s, a->peer);
    conn_limit(c->c, 100, 400, 64u << 10);  // (a game's calls: a few a second, in packets of up to 1.4 KB)
    free(a);
    c->refs = 1;
    pthread_mutex_init(&c->lk, NULL);
    c->seq = 1;
    conn_ip(c->c, c->ip, sizeof c->ip);
    char path[256] = "";
    if (!conn_ws_accept(c->c, path, sizeof path)) {
        conn_end(c->c);
        nex_unref(c);
        return NULL;
    }
    uint8_t *frag = NULL;
    size_t frag_len = 0;
    // (the game's last reliable data packet handled: one it sends again - our acknowledgement came late or not at
    // all - is acknowledged once more but not handled twice. A resent AutoMatchmake put a game in its lobby twice, and
    // its match was over before its players came: online error 2623-1011, 2026-11-28)
    bool have_seq = false;
    uint16_t last_seq = 0;
    unsigned resent = 0;
    const uint8_t *msg;
    size_t len;
    while (conn_recv(c->c, &msg, &len)) {
        PrudpPacket p;
        for (size_t at = 0, used; at < len && (used = prudp_parse(msg + at, len - at, &p)); at += used) {
            pthread_mutex_lock(&c->lk);
            c->my_port = p.dst_port, c->their_port = p.src_port, c->my_type = p.dst_type, c->their_type = p.src_type;
            pthread_mutex_unlock(&c->lk);
            if (p.flags & PRUDP_ACK || p.flags & PRUDP_MULTI_ACK) continue;  // (the game's acknowledgements)
            switch (p.type) {
            case PRUDP_SYN: {  // -> SYN/ACK: its supported functions back, and a connection signature
                have_seq = false;
                uint8_t opts[24];
                size_t ol = 0, fl = 0;
                const uint8_t *f = prudp_option(&p, 0, &fl);
                opts[ol++] = 0, opts[ol++] = 4;
                if (f && fl == 4) memcpy(opts + ol, f, 4);
                else memset(opts + ol, 0, 4);
                ol += 4;
                opts[ol++] = 1, opts[ol++] = 16;
                rand_bytes(opts + ol, 16);
                ol += 16;
                prudp_send(c, PRUDP_SYN, PRUDP_ACK, 0, 0, opts, ol, NULL, 0);
                break;
            }
            case PRUDP_CONNECT: {
                have_seq = false;
                uint8_t opts[6];
                size_t fl = 0;
                const uint8_t *f = prudp_option(&p, 0, &fl);
                opts[0] = 0, opts[1] = 4;
                if (f && fl == 4) memcpy(opts + 2, f, 4);
                else memset(opts + 2, 0, 4);
                prudp_send(c, PRUDP_CONNECT, PRUDP_ACK, p.seq, 0, opts, sizeof opts, NULL, 0);
                break;
            }
            case PRUDP_DATA:
                if (p.flags & PRUDP_NEED_ACK) prudp_send(c, PRUDP_DATA, PRUDP_ACK, p.seq, p.fragment, NULL, 0, NULL, 0);
                if (p.flags & PRUDP_RELIABLE) {
                    if (have_seq && (int16_t)(p.seq - last_seq) <= 0) {
                        if (++resent <= 3)
                            LOG("[nex] %s: player %llx's game sent packet %u again: acknowledged, not handled twice%s\n",
                                c->ip, (unsigned long long)c->pid, p.seq, resent == 3 ? " (no more of these lines)" : "");
                        break;
                    }
                    have_seq = true, last_seq = p.seq;
                }
                if (frag_len + p.payload_len > FRAG_MAX) { frag_len = 0; break; }
                frag = realloc(frag, frag_len + p.payload_len + 1);
                memcpy(frag + frag_len, p.payload, p.payload_len);
                frag_len += p.payload_len;
                if (p.fragment == 0) handle_rmc(c, frag, frag_len), frag_len = 0;
                break;
            case PRUDP_PING:
                if (p.flags & PRUDP_NEED_ACK) prudp_send(c, PRUDP_PING, PRUDP_ACK, p.seq, 0, NULL, 0, NULL, 0);
                break;
            case PRUDP_DISCONNECT:
                for (int i = 0; i < 3; i++) prudp_send(c, PRUDP_DISCONNECT, PRUDP_ACK, p.seq, 0, NULL, 0, NULL, 0);
                break;
            }
        }
    }
    free(frag);
    if (resent > 3) LOG("[nex] %s: player %llx's game sent %u packets again in all\n", c->ip, (unsigned long long)c->pid, resent);
    if (c->gid) lobby_leave(c, true);  // (still waiting in a lobby: it's gone)
    conn_end(c->c);
    nex_unref(c);
    return NULL;
}
