// Unit, lifecycle, and live-loopback integration tests for runtime/match/ (offline local match host, NEX/Eagle codecs, ranking).
#include "match/match_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#endif

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            exit(1);                                                                  \
        }                                                                             \
    } while (0)

static void test_crypto_and_domains(void) {
    CHECK(crypto_selftest());
    CHECK(local_is_nintendo_host("g21f12900-lp1.s.n.srv.nintendo.net"));
    CHECK(local_is_nintendo_host("e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com"));
    CHECK(!local_is_nintendo_host("example.com"));
    CHECK(!local_is_nintendo_host(""));
    CHECK(!local_is_nintendo_host(NULL));
    printf("PASS  crypto vectors and Nintendo domain filter\n");
}

static void test_ws_and_prudp_codecs(void) {
    uint8_t big[300], wire[320];
    for (int i = 0; i < 300; i++) big[i] = (uint8_t)(i * 7 + 3);
    size_t wn = ws_frame(wire, 2, big, sizeof big);
    CHECK(wn == 304);

    WsReader r;
    ws_reader_init(&r, true);
    const char *http = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n";
    ws_reader_feed(&r, http, strlen(http));
    ws_reader_feed(&r, wire, wn);
    int op = 0;
    const uint8_t *out = NULL;
    size_t on = 0;
    CHECK(ws_reader_next(&r, &op, &out, &on));
    CHECK(op == 2 && on == sizeof big && !memcmp(out, big, sizeof big));

    uint8_t mframe[10] = {0x82, 0x84, 0x12, 0x34, 0x56, 0x78, 't' ^ 0x12, 'e' ^ 0x34, 's' ^ 0x56, 't' ^ 0x78};
    ws_reader_feed(&r, mframe, sizeof mframe);
    CHECK(ws_reader_next(&r, &op, &out, &on));
    CHECK(op == 2 && on == 4 && !memcmp(out, "test", 4));
    ws_reader_free(&r);

    uint8_t opts[] = {0, 4, 0xde, 0xad, 0xbe, 0xef};
    uint8_t payload[] = {1, 2, 3, 4, 5};
    PrudpPacket p = {
        .src_type = 0xa, .dst_type = 0x1, .src_port = 15, .dst_port = 1,
        .type = PRUDP_DATA, .flags = PRUDP_RELIABLE | PRUDP_NEED_ACK, .seq = 42,
        .opts = opts, .opts_len = sizeof opts, .payload = payload, .payload_len = sizeof payload
    };
    uint8_t pbuf[64];
    size_t pn = prudp_build(pbuf, sizeof pbuf, &p);
    CHECK(pn == 12 + sizeof opts + sizeof payload);
    PrudpPacket parsed = {0};
    CHECK(prudp_parse(pbuf, pn, &parsed) == pn);
    CHECK(parsed.seq == 42 && parsed.src_port == 15 && parsed.payload_len == 5);
    size_t olen = 0;
    const uint8_t *ov = prudp_option(&parsed, 0, &olen);
    CHECK(ov && olen == 4 && ov[0] == 0xde && ov[3] == 0xef);
    printf("PASS  WebSocket and PRUDP Lite codecs\n");
}

static void test_eagle_bitstream(void) {
    Bw w = {0};
    bw_put(&w, 17, 7);
    bw_put(&w, 30, 5);
    for (int f = 0; f < 30; f++) bw_put(&w, (uint64_t)(f * 3) & 0x3f, 6);
    Br r = {w.b, bw_len(&w), 0};
    CHECK(br_get(&r, 7) == 17);
    CHECK(br_get(&r, 5) == 30);
    for (int f = 0; f < 30; f++) CHECK(br_get(&r, 6) == ((uint64_t)(f * 3) & 0x3f));
    bw_free(&w);
    printf("PASS  Eagle MSB bitstream RPC packing\n");
}

static void client_ws_send(hsock s, const void *data, size_t n) {
    uint8_t frame[2048];
    size_t h = 0;
    frame[h++] = 0x82;
    if (n < 126) frame[h++] = (uint8_t)(0x80 | n);
    else {
        frame[h++] = 0x80 | 126;
        frame[h++] = (uint8_t)(n >> 8);
        frame[h++] = (uint8_t)n;
    }
    uint8_t mask[4] = {0xAA, 0x55, 0xCC, 0x33};
    memcpy(frame + h, mask, 4), h += 4;
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++) frame[h + i] = p[i] ^ mask[i & 3];
    size_t total = h + n, sent = 0;
    while (sent < total) {
        int k = (int)send(s, (const char *)frame + sent, (int)(total - sent), SEND_FLAGS);
        CHECK(k > 0);
        sent += (size_t)k;
    }
}

static bool client_ws_recv_prudp(hsock s, WsReader *ws, PrudpPacket *out_pkt) {
    for (;;) {
        int op;
        const uint8_t *msg;
        size_t len;
        while (ws_reader_next(ws, &op, &msg, &len)) {
            if (op == 2 && prudp_parse(msg, len, out_pkt)) return true;
        }
        uint8_t buf[2048];
        int k = (int)recv(s, (char *)buf, sizeof buf, 0);
        if (k <= 0) return false;
        ws_reader_feed(ws, buf, (size_t)k);
    }
}

static void client_send_rmc(hsock s, uint16_t seq, uint8_t proto, uint32_t call_id, uint32_t method,
                            const uint8_t *body, size_t body_len) {
    Wr rmc = {0};
    w_u32(&rmc, (uint32_t)(1 + 8 + body_len));
    w_u8(&rmc, (uint8_t)(proto | 0x80));
    w_u32(&rmc, call_id);
    w_u32(&rmc, method);
    if (body_len) w_bytes(&rmc, body, body_len);
    PrudpPacket p = {
        .src_type = 0xa, .dst_type = 0x1, .src_port = 1, .dst_port = 1,
        .type = PRUDP_DATA, .flags = PRUDP_RELIABLE | PRUDP_NEED_ACK | PRUDP_HAS_SIZE,
        .seq = seq, .fragment = 0, .payload = rmc.b, .payload_len = rmc.n
    };
    uint8_t buf[1500];
    size_t n = prudp_build(buf, sizeof buf, &p);
    CHECK(n > 0);
    client_ws_send(s, buf, n);
    w_free(&rmc);
}

static void make_test_temp_dir(char *out, size_t outn) {
#ifdef _WIN32
    char tmp[260] = ".";
    GetTempPathA(sizeof tmp, tmp);
    snprintf(out, outn, "%sbros35_match_test_%u", tmp, (unsigned)mono_ms());
    _mkdir(out);
#else
    snprintf(out, outn, "/tmp/bros35_match_test_XXXXXX");
    CHECK(mkdtemp(out) != NULL);
#endif
}

static void remove_test_dir(const char *dir) {
#ifdef _WIN32
    _rmdir(dir);
#else
    rmdir(dir);
#endif
}

static hsock connect_nex_client(uint16_t nex_port, WsReader *ws) {
    hsock s = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(s != BAD_SOCK);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000001);
    a.sin_port = htons(nex_port);
    CHECK(connect(s, (struct sockaddr *)&a, sizeof a) == 0);

    const char *upg =
        "GET / HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    CHECK(send(s, upg, (int)strlen(upg), SEND_FLAGS) == (int)strlen(upg));
    ws_reader_init(ws, true);

    uint8_t syn_opts[] = {0, 4, 1, 0, 0, 0};
    PrudpPacket syn = {.src_type = 0xa, .dst_type = 0x1, .src_port = 1, .dst_port = 1, .type = PRUDP_SYN,
                       .opts = syn_opts, .opts_len = sizeof syn_opts};
    uint8_t pbuf[256];
    client_ws_send(s, pbuf, prudp_build(pbuf, sizeof pbuf, &syn));
    PrudpPacket pkt = {0};
    CHECK(client_ws_recv_prudp(s, ws, &pkt));
    CHECK(pkt.type == PRUDP_SYN && (pkt.flags & PRUDP_ACK));

    PrudpPacket con = {.src_type = 0xa, .dst_type = 0x1, .src_port = 1, .dst_port = 1, .type = PRUDP_CONNECT, .seq = 1,
                       .opts = syn_opts, .opts_len = sizeof syn_opts};
    client_ws_send(s, pbuf, prudp_build(pbuf, sizeof pbuf, &con));
    CHECK(client_ws_recv_prudp(s, ws, &pkt));
    CHECK(pkt.type == PRUDP_CONNECT && (pkt.flags & PRUDP_ACK));
    return s;
}

static void test_live_loopback_nex_and_ranking(void) {
    char dir[320];
    make_test_temp_dir(dir, sizeof dir);

    uint16_t nex_port = 0, relay_port = 0;
    g_mcfg.log_line = NULL;
    CHECK(match_host_start(dir, &nex_port, &relay_port));
    CHECK(nex_port > 0 && relay_port > 0 && nex_port != relay_port);

    WsReader ws;
    hsock s = connect_nex_client(nex_port, &ws);
    PrudpPacket pkt = {0};
    RmcMessage rmc = {0};

    // NEX Auth Login (protocol 10, method 6)
    client_send_rmc(s, 1, 10, 101, 6, (const uint8_t *)"bros35-local", 12);
    do { CHECK(client_ws_recv_prudp(s, &ws, &pkt)); } while (pkt.type != PRUDP_DATA || (pkt.flags & PRUDP_ACK));
    CHECK(rmc_parse(pkt.payload, pkt.payload_len, &rmc));
    CHECK(!rmc.request && rmc.ok && rmc.protocol == 10 && rmc.call_id == 101 && rmc.method == 6);

    // NEX Ranking2 PutScore (protocol 122, method 1: 2450 coins in category 100)
    Wr ps = {0};
    w_u32(&ps, 1);
    size_t st = w_struct_begin(&ps, 0);
    w_u64(&ps, 0);
    w_u32(&ps, 100);
    w_u32(&ps, 2450);
    w_struct_end(&ps, st);
    w_u64(&ps, LOCAL_PLAYER_PID);
    client_send_rmc(s, 2, 122, 102, 1, ps.b, ps.n);
    w_free(&ps);
    do { CHECK(client_ws_recv_prudp(s, &ws, &pkt)); } while (pkt.type != PRUDP_DATA || (pkt.flags & PRUDP_ACK));
    CHECK(rmc_parse(pkt.payload, pkt.payload_len, &rmc));
    CHECK(!rmc.request && rmc.ok && rmc.protocol == 122 && rmc.call_id == 102);

    // NEX Ranking2 GetEstimateMyScoreRank (protocol 122, method 11) -> rank 1, score 2450
    Wr est = {0};
    st = w_struct_begin(&est, 0);
    w_u32(&est, 100);
    w_u8(&est, 0);
    w_struct_end(&est, st);
    client_send_rmc(s, 3, 122, 103, 11, est.b, est.n);
    w_free(&est);
    do { CHECK(client_ws_recv_prudp(s, &ws, &pkt)); } while (pkt.type != PRUDP_DATA || (pkt.flags & PRUDP_ACK));
    CHECK(rmc_parse(pkt.payload, pkt.payload_len, &rmc));
    CHECK(!rmc.request && rmc.ok && rmc.protocol == 122 && rmc.call_id == 103 && rmc.body_len >= 17);
    CHECK(rd32_le(rmc.body + 5) == 1);
    CHECK(rd32_le(rmc.body + 13) == 2450);

    sock_close(s);
    ws_reader_free(&ws);

    char rpath[512];
    snprintf(rpath, sizeof rpath, "%s/ranking.txt", dir);
    struct stat sb;
    CHECK(stat(rpath, &sb) == 0 && sb.st_size > 0);
    remove(rpath);
    remove_test_dir(dir);
    printf("PASS  live 127.0.0.1 NEX WebSocket handshake, login, and Coin Ranking round-trip\n");
}

static bool client_ws_recv_msg(hsock s, WsReader *ws, const uint8_t **out_msg, size_t *out_len) {
    for (;;) {
        int op;
        while (ws_reader_next(ws, &op, out_msg, out_len)) {
            if (op == 2) return true;
        }
        uint8_t buf[4096];
        int k = (int)recv(s, (char *)buf, sizeof buf, 0);
        if (k <= 0) return false;
        ws_reader_feed(ws, buf, (size_t)k);
    }
}

static void client_send_eg_rpc(hsock s, int from_node, int rpc, const Bw *payload) {
    Bw pkt = {0};
    bw_put(&pkt, 2, 2);
    bw_put(&pkt, (uint64_t)rpc, 8);
    bw_put(&pkt, (uint64_t)from_node, EG_N);
    for (int i = 0; i < EG_M; i++) bw_put(&pkt, i >= 1 && i <= 35, 1);
    bw_align(&pkt);
    uint64_t now = mono_ms();
    for (int i = 0; i < 8; i++) bw_put(&pkt, (now >> (56 - 8 * i)) & 0xFF, 8);
    size_t plen = bw_len(payload);
    for (size_t i = 0; i < plen; i++) bw_put(&pkt, payload->b[i], 8);
    client_ws_send(s, pkt.b, bw_len(&pkt));
    bw_free(&pkt);
}

static hsock connect_and_login_relay(uint16_t relay_port, uint32_t gid, const char *tok, WsReader *ws) {
    hsock s = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(s != BAD_SOCK);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000001);
    a.sin_port = htons(relay_port);
    CHECK(connect(s, (struct sockaddr *)&a, sizeof a) == 0);

    char upg[256];
    snprintf(upg, sizeof upg,
             "GET /match/%u HTTP/1.1\r\n"
             "Host: 127.0.0.1\r\n"
             "Upgrade: websocket\r\n"
             "Connection: Upgrade\r\n"
             "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
             "Sec-WebSocket-Version: 13\r\n\r\n",
             gid);
    CHECK(send(s, upg, (int)strlen(upg), SEND_FLAGS) == (int)strlen(upg));

    ws_reader_init(ws, true);
    const uint8_t *msg;
    size_t len;
    CHECK(client_ws_recv_msg(s, ws, &msg, &len));  // EG_ACCEPTED

    Bw login = {0};
    bw_put(&login, 0, 2);
    bw_put(&login, EG_LOGIN, 8);
    bw_put(&login, 1, EG_N);
    bw_align(&login);
    bw_put(&login, 1, 7);
    bw_put(&login, 1, 1);
    bw_put(&login, strlen(tok) + 1, 8);
    for (size_t i = 0; i <= strlen(tok); i++) bw_put(&login, (uint8_t)tok[i], 8);
    client_ws_send(s, login.b, bw_len(&login));
    bw_free(&login);
    CHECK(client_ws_recv_msg(s, ws, &msg, &len));  // EG_LOGIN_RESULT

    Bw rdy = {0};
    bw_put(&rdy, 0, 2);
    bw_put(&rdy, EG_READY, 8);
    bw_put(&rdy, 1, EG_N);
    bw_align(&rdy);
    client_ws_send(s, rdy.b, bw_len(&rdy));
    bw_free(&rdy);
    CHECK(client_ws_recv_msg(s, ws, &msg, &len));  // EG_NODE
    return s;
}

static void send_human_join(hsock s) {
    Bw j = {0};
    bw_put(&j, 34, 7);
    bw_put(&j, 0, 8);
    bw_put(&j, 100, 32);
    bw_put(&j, 0, 1);
    bw_put(&j, LOCAL_PLAYER_PID, 64);
    for (int i = 0; i < 33; i++) bw_put(&j, i < 6 ? (uint8_t)"Player"[i] : 0, 8);
    bw_put(&j, 10, 16);
    bw_put(&j, 0, 16);
    bw_put(&j, 0, 2);
    bw_put(&j, 0, 1);
    client_send_eg_rpc(s, 1, RPC_JOIN, &j);
    bw_free(&j);
}

static void test_live_35_player_ai_battle_relay(void) {
    uint16_t nex_port = 0, relay_port = 0;
    CHECK(match_host_start(NULL, &nex_port, &relay_port));

    g_mcfg.bots_fast = true;
    g_mcfg.seed = 0x202635ull;

    uint64_t bot_pids[34] = {0};
    const char *tok = "local-relay-test-token";
    CHECK(local_match_create(777, LOCAL_PLAYER_PID, tok, bot_pids) == 34);
    CHECK(bot_pids[0] != 0);

    WsReader ws;
    hsock s = connect_and_login_relay(relay_port, 777, tok, &ws);
    send_human_join(s);

    const uint8_t *msg;
    size_t len;
    int bot_joins = 0, got_start = 0;
    while (!got_start && client_ws_recv_msg(s, &ws, &msg, &len)) {
        Br r = {msg, len, 0};
        br_get(&r, 2);
        int type = (int)br_get(&r, 8);
        int src = (int)br_get(&r, EG_N);
        if (type == RPC_JOIN && src != 1) bot_joins++;
        if (type == RPC_START) got_start = 1;
    }
    CHECK(bot_joins == 34 && got_start == 1);

    {
        Bw inp = {0};
        bw_put(&inp, 34, 7);
        bw_put(&inp, 1, 5);
        bw_put(&inp, 0, 6);
        client_send_eg_rpc(s, 1, RPC_INPUT, &inp);
        bw_free(&inp);

        Bw atk = {0};
        bw_put(&atk, 34, 7);
        bw_put(&atk, 1ull << 0, 35);
        bw_put(&atk, 11, 32);  // Spiny
        bw_put(&atk, 0, 5);
        client_send_eg_rpc(s, 1, RPC_ATTACK, &atk);
        bw_free(&atk);
    }

    int bot_inputs = 0, bot_targets = 0, bot_attacks = 0, bot_kos = 0;
    while (bot_kos < 34 && client_ws_recv_msg(s, &ws, &msg, &len)) {
        Br r = {msg, len, 0};
        br_get(&r, 2);
        int type = (int)br_get(&r, 8);
        int src = (int)br_get(&r, EG_N);
        if (src == 1) continue;
        if (type == RPC_INPUT) bot_inputs++;
        else if (type == RPC_TARGET) bot_targets++;
        else if (type == RPC_ATTACK) bot_attacks++;
        else if (type == RPC_DEAD) bot_kos++;
    }

    CHECK(bot_inputs >= 34);
    CHECK(bot_targets >= 34);
    CHECK(bot_attacks > 0);
    CHECK(bot_kos == 34);

    sock_close(s);
    ws_reader_free(&ws);
    g_mcfg.bots_fast = false;

    for (int i = 0; i < 20 && local_match_count() > 0; i++) {
        sleep_ms(15);
        local_match_tick_all();
    }
    CHECK(local_match_count() == 0);
    printf("PASS  live 35-player Eagle relay match (34 AI joins, %d inputs, %d targets, %d attacks, 34 KOs, clean GC)\n",
           bot_inputs, bot_targets, bot_attacks);
}

static void test_match_lifecycle_and_cancellation(void) {
    uint16_t nex_port = 0, relay_port = 0;
    CHECK(match_host_start(NULL, &nex_port, &relay_port));
    local_match_cancel_all();
    for (int i = 0; i < 20 && local_match_count() > 0; i++) {
        sleep_ms(15);
        local_match_tick_all();
    }
    CHECK(local_match_count() == 0);

    // 1. Lobby cancellation via NEX EndParticipation (protocol 50, method 1)
    uint64_t bot_pids[34] = {0};
    CHECK(local_match_create(881, LOCAL_PLAYER_PID, "cancel-tok-1", bot_pids) == 34);
    CHECK(local_match_is_active(881));

    WsReader nex_ws;
    hsock ns = connect_nex_client(nex_port, &nex_ws);
    Wr body = {0};
    w_u32(&body, 881);
    client_send_rmc(ns, 1, 50, 201, 1, body.b, body.n);
    w_free(&body);
    PrudpPacket pkt = {0};
    do { CHECK(client_ws_recv_prudp(ns, &nex_ws, &pkt)); } while (pkt.type != PRUDP_DATA || (pkt.flags & PRUDP_ACK));
    RmcMessage rmc = {0};
    CHECK(rmc_parse(pkt.payload, pkt.payload_len, &rmc) && rmc.ok && rmc.protocol == 50);
    CHECK(!local_match_is_active(881));
    local_match_tick_all();
    CHECK(local_match_count() == 0);
    sock_close(ns);
    ws_reader_free(&nex_ws);

    // 2. Mid-handshake client disconnect aborts handshake_thread cleanly with zero leaked sessions
    CHECK(local_match_create(882, LOCAL_PLAYER_PID, "cancel-tok-2", bot_pids) == 34);
    WsReader rws;
    hsock rs = connect_and_login_relay(relay_port, 882, "cancel-tok-2", &rws);
    send_human_join(rs);
    sleep_ms(40);  // mid-handshake
    sock_close(rs);
    ws_reader_free(&rws);
    for (int i = 0; i < 20 && local_match_count() > 0; i++) {
        sleep_ms(15);
        local_match_tick_all();
    }
    CHECK(local_match_count() == 0);

    // 3. Mid-battle local_match_cancel_all() (in-place reboot / quit while 34 AI bots simulate) + immediate next match
    CHECK(local_match_create(883, LOCAL_PLAYER_PID, "cancel-tok-3", bot_pids) == 34);
    rs = connect_and_login_relay(relay_port, 883, "cancel-tok-3", &rws);
    send_human_join(rs);
    const uint8_t *msg;
    size_t len;
    int got_start = 0;
    while (!got_start && client_ws_recv_msg(rs, &rws, &msg, &len)) {
        Br r = {msg, len, 0};
        br_get(&r, 2);
        if ((int)br_get(&r, 8) == RPC_START) got_start = 1;
    }
    CHECK(got_start == 1);
    {
        Bw inp = {0};
        bw_put(&inp, 34, 7);
        bw_put(&inp, 1, 5);
        bw_put(&inp, 0, 6);
        client_send_eg_rpc(rs, 1, RPC_INPUT, &inp);
        bw_free(&inp);
    }
    sleep_ms(50);  // bots_sim_thread is actively stepping all 34 bots
    uint64_t t0 = mono_ms();
    local_match_cancel_all();
    for (int i = 0; i < 20 && local_match_count() > 0; i++) {
        sleep_ms(15);
        local_match_tick_all();
    }
    uint64_t elapsed = mono_ms() - t0;
    CHECK(local_match_count() == 0);
    CHECK(elapsed < 200);
    sock_close(rs);
    ws_reader_free(&rws);

    // Verify clean state for subsequent match creation right after reboot/cancel
    CHECK(local_match_create(884, LOCAL_PLAYER_PID, "cancel-tok-4", bot_pids) == 34);
    CHECK(local_match_is_active(884));
    local_match_cancel(884);
    local_match_tick_all();
    CHECK(local_match_count() == 0);

    printf("PASS  lifecycle & cancellation stress (lobby cancel, mid-handshake abort, mid-battle reset in %llums, 0 leaks)\n",
           (unsigned long long)elapsed);
}

int main(void) {
    test_crypto_and_domains();
    test_ws_and_prudp_codecs();
    test_eagle_bitstream();
    test_live_loopback_nex_and_ranking();
    test_live_35_player_ai_battle_relay();
    test_match_lifecycle_and_cancellation();
    printf("all local match tests passed\n");
    return 0;
}
