// Local NEX game-server & instant 1-player + 34-AI lobby hand-off (loopback only, zero network wait).
#include "match_internal.h"

#include <time.h>

#define SECURE_PID 2ull
#define FRAG_MAX   (256u << 10)

typedef struct NexConn {
    WsConn *c;
    _Atomic int refs;
    pthread_mutex_t lk;
    uint8_t my_port, their_port, my_type, their_type;
    uint16_t seq;
    uint64_t pid;
    uint32_t gid;
    uint32_t round_category, round_event;
    uint8_t round_mode;
} NexConn;

static void nex_ref(NexConn *c) { atomic_fetch_add(&c->refs, 1); }
static void nex_unref(NexConn *c) {
    if (!c || atomic_fetch_sub(&c->refs, 1) != 1) return;
    ws_conn_unref(c->c);
    pthread_mutex_destroy(&c->lk);
    free(c);
}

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
    if (n) ws_conn_send(c->c, buf, n);
}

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

static void rmc_send(NexConn *c, Wr *w) {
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

static void nex_notify(NexConn *c, uint64_t source, uint32_t type, uint64_t p1, uint64_t p2, const char *str,
                       uint64_t p3, const char *const *kv, int kv_n) {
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
            w_u8(&w, 4);
            w_string(&w, kv[i * 2 + 1]);
        }
    }
    w_struct_end(&w, at);
    rmc_request(c, 14, 1, w.b, w.n);
    w_free(&w);
}

// Instant 1-player lobby hand-off: the Switch binary drops the relay hand-off notification if it arrives before its
// AutoMatchmake reply has been processed, so wait 250 ms and then announce the relay URL + all 35 participants.
typedef struct {
    NexConn *c;
    uint32_t gid;
    char token[48];
    uint64_t bot_pids[34];
} Handoff;

static _Atomic uint32_t g_next_gid = 1000;

static void *handoff_thread(void *arg) {
    Handoff *h = arg;
    sleep_ms(250);
    if (local_match_is_active(h->gid)) {
        char url[100];
        snprintf(url, sizeof url, "wss://%s:443/%u", LOCAL_RELAY_IP_TEXT, h->gid);
        const char *kv[] = {"url", url, "token", h->token};
        nex_notify(h->c, RENDEZVOUS_PID, 200000, h->gid, 0, "", 0, kv, 2);
        nex_notify(h->c, h->c->pid, 3001, h->gid, h->c->pid, "", 1, NULL, 0);
        for (int b = 0; b < 34; b++)
            nex_notify(h->c, h->bot_pids[b], 3001, h->gid, h->bot_pids[b], "", 1, NULL, 0);
    }
    nex_unref(h->c);
    free(h);
    return NULL;
}

static void auth_login(NexConn *c, uint32_t call) {
    c->pid = LOCAL_PLAYER_PID;
    uint8_t source_key[32], session_key[32], inner[16];
    rand_bytes(source_key, sizeof source_key);
    rand_bytes(session_key, sizeof session_key);
    rand_bytes(inner, sizeof inner);
    Wr ticket = {0};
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
    snprintf(url, sizeof url, "prudp:/address=%s;port=60001;CID=1;PID=%llu;sid=1;stream=10;type=2", LOCAL_NEX_IP_TEXT,
             (unsigned long long)SECURE_PID);
    Wr w = {0};
    size_t at = w_struct_begin(&w, 1);
    w_u64(&w, c->pid);
    w_buffer(&w, ticket.b, ticket.n);
    w_string(&w, url);
    w_u64(&w, nex_now());
    w_string(&w, "bros35-local");
    w_string(&w, hex);
    w_struct_end(&w, at);
    rmc_reply(c, 10, call, 6, &w);
    w_free(&w), w_free(&ticket);
}

static void secure_register(NexConn *c, uint32_t call) {
    c->pid = LOCAL_PLAYER_PID;
    Wr w = {0};
    w_u32(&w, 0x00010001);
    w_u32(&w, 1);
    char url[200];
    snprintf(url, sizeof url, "prudp:/address=127.0.0.1;port=1;Pl=3;Tpt=2;natf=0;natm=0;pmp=0;sid=%u;upnp=0;PID=%llu;RVCID=1;type=3",
             c->their_port, (unsigned long long)c->pid);
    w_string(&w, url);
    rmc_reply(c, 11, call, 1, &w);
    w_free(&w);
}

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

static void auto_matchmake(NexConn *c, uint32_t call, const uint8_t *body, size_t n) {
    if (n < 5 + 5 + 21 + 5) { rmc_error(c, 109, call, 0x8001000A); return; }
    size_t g = 5;
    size_t glen = rd32_le(body + g + 1), m = g + 5 + glen;
    if (glen < 20 || m + 5 > n) { rmc_error(c, 109, call, 0x8001000A); return; }
    size_t mlen = rd32_le(body + m + 1);
    if (mlen > n || m + 5 + mlen > n) { rmc_error(c, 109, call, 0x8001000A); return; }
    const uint8_t *s = body + m + 5, *se = s + mlen;
    size_t k = 4;
#define NEED(x) do { if ((size_t)(se - s) < (x)) { rmc_error(c, 109, call, 0x8001000A); return; } } while (0)
    NEED(k + 4);
    k += 4 + 4 * (size_t)rd32_le(s + k);
    k += 1 + 4;
    NEED(k + 4);
    k += 4 + (size_t)rd32_le(s + k);
    size_t pc = k;
    k += 4 + 1;
    NEED(k + 4);
    k += 4 + (size_t)rd32_le(s + k);
    k += 4;
    size_t mp = k;
    NEED(mp + 5);
    size_t after_mp = mp + 5 + rd32_le(s + mp + 1);
    size_t after_time = after_mp + 8;
    NEED(after_time);
#undef NEED

    uint32_t gid = atomic_fetch_add(&g_next_gid, 1);
    c->gid = gid;
    uint8_t raw[24];
    rand_bytes(raw, sizeof raw);
    Handoff *h = calloc(1, sizeof *h);
    h->gid = gid;
    base64(raw, sizeof raw, h->token, sizeof h->token, true);
    local_match_create(gid, c->pid, h->token, h->bot_pids);

    Wr w = {0};
    w_bytes(&w, body + g, 5 + glen);
    uint8_t *gc = w.b + 5;
    memcpy(gc, &gid, 4), memcpy(gc + 4, &c->pid, 8), memcpy(gc + 12, &c->pid, 8);
    size_t mh = w_struct_begin(&w, s[-5]);
    w_bytes(&w, s, pc);
    w_u32(&w, 35);
    w_bytes(&w, s + pc + 4, 1);
    uint8_t key[32];
    rand_bytes(key, sizeof key);
    w_buffer(&w, key, sizeof key);
    w_bytes(&w, s + mp - 4, 4);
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

    nex_ref(c);
    h->c = c;
    pthread_t t;
    if (pthread_create(&t, NULL, handoff_thread, h) == 0) pthread_detach(t);
    else nex_unref(c), free(h);

    if (g_mcfg.on_lobby) g_mcfg.on_lobby();
}

static void round_report(NexConn *c, const uint8_t *b, size_t n) {
    if (!c->round_event || n < 5 + 8 + 4) return;
    uint32_t count = rd32_le(b + 5 + 8);
    size_t at = 5 + 12;
    for (uint32_t i = 0; i < count && i < 64 && at + 5 <= n; i++) {
        size_t len = rd32_le(b + at + 1), e = at + 5;
        if (e + len > n || len < 8 + 12 + 2) break;
        uint64_t pid = (uint64_t)rd32_le(b + e) | (uint64_t)rd32_le(b + e + 4) << 32;
        size_t q = e + 20, ql = (size_t)b[q] | (size_t)b[q + 1] << 8;
        if (pid == c->pid && q + 2 + ql + 5 <= e + len) {
            uint8_t place = b[q + 2 + ql];
            uint32_t coins = rd32_le(b + q + 2 + ql + 1);
            match_log("[ranking] local battle report: place %u, %u coins\n", place, coins);
            Wr ps = {0}, w = {0};
            w_u32(&ps, 1);
            size_t s = w_struct_begin(&ps, 0);
            w_u64(&ps, 0);
            w_u32(&ps, c->round_event);
            w_u32(&ps, coins);
            w_struct_end(&ps, s);
            w_u64(&ps, c->pid);
            ranking_call(c->pid, 1, ps.b, ps.n, &w);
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
    uint32_t arg_gid = m.body_len >= 4 ? rd32_le(m.body) : 0;
    if (!c->pid) c->pid = LOCAL_PLAYER_PID;
    if (m.protocol == 122) {
        Wr w = {0};
        uint32_t e = ranking_call(c->pid, m.method, m.body, m.body_len, &w);
        if (e) rmc_error(c, 122, m.call_id, e);
        else rmc_reply(c, 122, m.call_id, m.method, &w);
        w_free(&w);
        return;
    }
    switch (m.protocol << 16 | m.method) {
    case 10 << 16 | 6: auth_login(c, m.call_id); break;
    case 11 << 16 | 1: secure_register(c, m.call_id); break;
    case 110 << 16 | 2:
    case 110 << 16 | 5: {
        Wr w = {0};
        size_t at = w_struct_begin(&w, 0);
        w_u64(&w, c->pid);
        w_u64(&w, 0x5B17A35C0FFEEull);
        w_struct_end(&w, at);
        rmc_reply(c, 110, m.call_id, m.method, &w);
        w_free(&w);
        break;
    }
    case 110 << 16 | 3: case 110 << 16 | 4:
        rmc_reply(c, 110, m.call_id, m.method, &empty);
        break;
    case 110 << 16 | 7: utility_integer_settings(c, m.call_id, arg_gid); break;
    case 109 << 16 | 40: auto_matchmake(c, m.call_id, m.body, m.body_len); break;
    case 21 << 16 | 15: {
        uint64_t pids[35];
        int k = local_match_pids(arg_gid ? arg_gid : c->gid, pids);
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
    case 120 << 16 | 1: {
        if (m.body_len >= 5 + 12) {
            uint32_t count = rd32_le(m.body + 5 + 8);
            size_t at = 5 + 12 + (size_t)count * 8;
            c->round_category = rd32_le(m.body + 5);
            if (count <= 64 && at + 5 <= m.body_len) c->round_mode = m.body[at], c->round_event = rd32_le(m.body + at + 1);
        }
        Wr w = {0};
        w_u64(&w, c->gid);
        rmc_reply(c, 120, m.call_id, 1, &w);
        w_free(&w);
        break;
    }
    case 120 << 16 | 2: {
        uint64_t pids[35];
        int k = local_match_pids(c->gid, pids);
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
    case 120 << 16 | 3: case 120 << 16 | 4: case 120 << 16 | 5:
        if (m.method != 5) round_report(c, m.body, m.body_len);
        rmc_reply(c, 120, m.call_id, m.method, &empty);
        break;
    case 120 << 16 | 6: {
        uint64_t pids[35];
        int k = local_match_pids(c->gid, pids);
        Wr w = {0};
        w_u32(&w, (uint32_t)k);
        for (int i = 0; i < k; i++) w_u64(&w, pids[i]);
        rmc_reply(c, 120, m.call_id, 6, &w);
        w_free(&w);
        break;
    }
    case 27 << 16 | 1: rmc_request(c, 27, 1, m.body, m.body_len); break;
    case 27 << 16 | 2: break;
    case 109 << 16 | 1: rmc_reply(c, 109, m.call_id, 1, &empty); break;
    case 50 << 16 | 1: {
        uint32_t cancel_gid = arg_gid ? arg_gid : c->gid;
        if (cancel_gid) local_match_cancel(cancel_gid);
        Wr w = {0};
        w_u8(&w, 1);
        rmc_reply(c, 50, m.call_id, 1, &w);
        w_free(&w);
        break;
    }
    default:
        rmc_error(c, m.protocol, m.call_id, 0x80010002);
    }
}

void *nex_conn_thread(void *arg) {
    AcceptedLocal *a = arg;
    NexConn *c = calloc(1, sizeof *c);
    c->c = ws_conn_start(a->s);
    free(a);
    c->refs = 1;
    pthread_mutex_init(&c->lk, NULL);
    c->seq = 1;
    c->pid = LOCAL_PLAYER_PID;
    char path[256] = "";
    if (!ws_conn_accept(c->c, path, sizeof path)) {
        ws_conn_end(c->c);
        nex_unref(c);
        return NULL;
    }
    uint8_t *frag = NULL;
    size_t frag_len = 0;
    bool have_seq = false;
    uint16_t last_seq = 0;
    const uint8_t *msg;
    size_t len;
    while (ws_conn_recv(c->c, &msg, &len)) {
        PrudpPacket p;
        for (size_t at = 0, used; at < len && (used = prudp_parse(msg + at, len - at, &p)); at += used) {
            pthread_mutex_lock(&c->lk);
            c->my_port = p.dst_port, c->their_port = p.src_port, c->my_type = p.dst_type, c->their_type = p.src_type;
            pthread_mutex_unlock(&c->lk);
            if ((p.flags & PRUDP_ACK) || (p.flags & PRUDP_MULTI_ACK)) continue;
            switch (p.type) {
            case PRUDP_SYN: {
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
                    if (have_seq && (int16_t)(p.seq - last_seq) <= 0) break;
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
    if (c->gid) local_match_cancel_if_unjoined(c->gid);
    ws_conn_end(c->c);
    nex_unref(c);
    return NULL;
}
