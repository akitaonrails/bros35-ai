// bros35-server: WebSocket connections (see srv.h). The game speaks WebSocket to both servers: NEX inside binary
// messages, one PRUDP Lite packet each, and the relay's eagle packets, one a message.
#include "match.h"  // (srv.h, and the runs and habits games fetch)

#include <ctype.h>

#define QUEUE_MAX (4u << 20)  // (bytes waiting for a player that doesn't take them: past this, it's dropped)
#define MSG_MAX (1u << 20)    // (the largest message taken from a player)

typedef struct Msg { struct Msg *next; size_t n; uint8_t d[]; } Msg;

struct Conn {
    hsock s;
    char peer[64];
    pthread_mutex_t lk;
    pthread_cond_t cv;
    Msg *head, *tail;
    size_t queued;
    bool closing, broken;
    _Atomic int refs;
    pthread_t writer;
    bool writer_on;
    WsReader rd;
    // (what it may send: conn_limit)
    size_t max_msg;
    double rate, burst, tokens;
    uint64_t tokens_ms, dropped;
    // (its traffic, for the log at its end: WebSocket bytes and messages each way)
    uint64_t start_ms, in_bytes, in_msgs;
    _Atomic uint64_t out_bytes, out_msgs;
};

static bool send_all(hsock s, const uint8_t *p, size_t n) {
    while (n) {
        int k = (int)send(s, (const char *)p, (int)(n > 65536 ? 65536 : n), SEND_FLAGS);
        if (k <= 0) return false;
        p += k, n -= (size_t)k;
    }
    return true;
}

static void *writer_thread(void *arg) {
    Conn *c = arg;
    pthread_mutex_lock(&c->lk);
    for (;;) {
        while (!c->head && !c->closing && !c->broken) pthread_cond_wait(&c->cv, &c->lk);
        if (c->broken || !c->head) break;  // (closing, everything sent)
        Msg *m = c->head;
        c->head = m->next;
        if (!c->head) c->tail = NULL;
        c->queued -= m->n;
        pthread_mutex_unlock(&c->lk);
        bool ok = send_all(c->s, m->d, m->n);
        c->out_bytes += m->n;
        c->out_msgs++;
        free(m);
        pthread_mutex_lock(&c->lk);
        if (!ok) { c->broken = true; break; }
    }
    while (c->head) {
        Msg *m = c->head;
        c->head = m->next;
        free(m);
    }
    c->tail = NULL, c->queued = 0;
    bool broken = c->broken;
    pthread_mutex_unlock(&c->lk);
    if (broken) shutdown(c->s, SHUT_BOTH);  // (the reader sees the end)
    return NULL;
}

static void set_recv_timeout(hsock s, int seconds) {
#ifdef _WIN32
    DWORD rt = (DWORD)seconds * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rt, sizeof rt);
#else
    struct timeval rt = {seconds, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof rt);
#endif
}

void conn_limit(Conn *c, int per_s, int burst, size_t max_msg) {
    c->rate = per_s, c->burst = c->tokens = burst, c->tokens_ms = mono_ms();
    c->max_msg = max_msg;
}

Conn *conn_start(hsock s, const char *peer) {
    Conn *c = calloc(1, sizeof *c);
    c->s = s;
    snprintf(c->peer, sizeof c->peer, "%s", peer);
    pthread_mutex_init(&c->lk, NULL);
    pthread_cond_init(&c->cv, NULL);
    c->refs = 1;
    c->start_ms = mono_ms();
    c->max_msg = MSG_MAX;
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    // A send that can't go out in 15 s is a lost connection (and the writer must not hang on it); so is a WebSocket
    // upgrade that hasn't come in 15 s (later: 90 s without a word, conn_ws_accept)
    set_recv_timeout(s, 15);
#ifdef _WIN32
    DWORD st = 15000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&st, sizeof st);
#else
    struct timeval st = {15, 0};
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &st, sizeof st);
#endif
#ifdef SO_NOSIGPIPE  // (macOS: no MSG_NOSIGNAL - a player gone mid-send mustn't end the program)
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    ws_reader_init(&c->rd, false);
    c->writer_on = pthread_create(&c->writer, NULL, writer_thread, c) == 0;
    if (!c->writer_on) {
        LOG("[net] no thread for %s's connection\n", peer);
        c->broken = true;
    }
    return c;
}

const char *conn_peer(const Conn *c) { return c->peer; }
void conn_ip(const Conn *c, char *out, size_t n) {
    snprintf(out, n, "%s", c->peer);
    char *colon = strrchr(out, ':');
    if (colon) *colon = 0;
}

void conn_ref(Conn *c) { atomic_fetch_add(&c->refs, 1); }
void conn_unref(Conn *c) {
    if (!c || atomic_fetch_sub(&c->refs, 1) != 1) return;
    ws_reader_free(&c->rd);
    pthread_mutex_destroy(&c->lk);
    pthread_cond_destroy(&c->cv);
    free(c);
}

static void enqueue(Conn *c, Msg *m) {
    pthread_mutex_lock(&c->lk);
    if (c->closing || c->broken) {
        pthread_mutex_unlock(&c->lk);
        free(m);
        return;
    }
    if (c->queued + m->n > QUEUE_MAX) {  // (a player that stopped reading: it's dropped, the others go on)
        c->broken = true;
        pthread_cond_signal(&c->cv);
        pthread_mutex_unlock(&c->lk);
        free(m);
        LOG("[net] %s doesn't take what is sent to it: dropped\n", c->peer);
        shutdown(c->s, SHUT_BOTH);
        return;
    }
    m->next = NULL;
    if (c->tail) c->tail->next = m;
    else c->head = m;
    c->tail = m;
    c->queued += m->n;
    pthread_cond_signal(&c->cv);
    pthread_mutex_unlock(&c->lk);
}

static void send_frame(Conn *c, int opcode, const void *d, size_t n) {
    Msg *m = malloc(sizeof *m + n + 10);
    m->n = ws_frame(m->d, opcode, d, n);
    enqueue(c, m);
}
void conn_send(Conn *c, const void *d, size_t n) { send_frame(c, 2, d, n); }
void conn_send_close(Conn *c) {
    static const uint8_t bye[2] = {0x03, 0xE8};  // (1000: normal)
    send_frame(c, 8, bye, sizeof bye);
}

void conn_end(Conn *c) {
    pthread_mutex_lock(&c->lk);
    c->closing = true;
    pthread_cond_signal(&c->cv);
    pthread_mutex_unlock(&c->lk);
    if (c->writer_on) pthread_join(c->writer, NULL);
    shutdown(c->s, SHUT_BOTH);
    sock_close(c->s);
    double s = (double)(mono_ms() - c->start_ms) / 1000.0;
    LOG("[net] %s closed after %.0f s: in %.1f KB (%llu messages), out %.1f KB (%llu messages)\n", c->peer, s,
        (double)c->in_bytes / 1024.0, (unsigned long long)c->in_msgs, (double)c->out_bytes / 1024.0,
        (unsigned long long)c->out_msgs);
}

// a header's value in an HTTP request (case-insensitive name)
static bool header(const char *req, const char *name, char *out, size_t n) {
    size_t nl = strlen(name);
    for (const char *line = strstr(req, "\r\n"); line && line[2]; line = strstr(line + 2, "\r\n")) {
        const char *h = line + 2;
        size_t i = 0;
        while (i < nl && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)name[i])) i++;
        if (i < nl || h[nl] != ':') continue;
        h += nl + 1;
        while (*h == ' ') h++;
        size_t k = 0;
        while (h[k] && h[k] != '\r' && k + 1 < n) out[k] = h[k], k++;
        out[k] = 0;
        return true;
    }
    return false;
}

bool conn_ws_accept(Conn *c, char *path, size_t pn) {
    char req[8192];
    size_t n = 0;
    while (n < sizeof req - 1) {
        int k = (int)recv(c->s, req + n, (int)(sizeof req - 1 - n), 0);
        if (k <= 0) return false;
        n += (size_t)k;
        req[n] = 0;
        char *end = strstr(req, "\r\n\r\n");
        if (!end) continue;
        size_t used = (size_t)(end + 4 - req);
        end[2] = 0;  // (the headers alone)
        char key[128] = "", proto[64] = "", p[256] = "";
        if (!strncmp(req, "GET /status ", 12) && !header(req, "Sec-WebSocket-Key", key, sizeof key)) {
            // A bros35 game asking whether anyone is waiting for a match here (its Bot matches setting, Auto:
            // runtime/net/online.c online_server_waiting) - answered, then closed
            char body[64], resp[256];
            int bl = snprintf(body, sizeof body, "{\"waiting\":%d}", lobby_waiting());
            int rl = snprintf(resp, sizeof resp,
                              "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\n"
                              "Connection: close\r\n\r\n%s", bl, body);
            send(c->s, resp, rl, SEND_FLAGS);
            return false;
        }
        if (!strncmp(req, "POST /runs ", 11) && !header(req, "Sec-WebSocket-Key", key, sizeof key)) {
            // A bros35 game sending a run its player made in a bot match on that computer (runtime/net/localnex.c):
            // checked and kept like the runs played here (ghosts.c ghosts_upload) - answered, then closed
            char cl[32] = "", why[120] = "", ip[64];
            long want = header(req, "Content-Length", cl, sizeof cl) ? strtol(cl, NULL, 10) : -1;
            int status = 400;
            conn_ip(c, ip, sizeof ip);
            char *colon = strrchr(ip, ':');
            if (colon) *colon = 0;  // (the address alone: its port changes every time)
            if (want < 0 || want > 256 * 1024) snprintf(why, sizeof why, "no length, or too big");
            else {
                char *body = malloc((size_t)want + 1);
                size_t have = n - used < (size_t)want ? n - used : (size_t)want;
                if (body) memcpy(body, req + used, have);
                while (body && have < (size_t)want) {
                    int k2 = (int)recv(c->s, body + have, (int)((size_t)want - have), 0);
                    if (k2 <= 0) break;
                    have += (size_t)k2;
                }
                if (!body || have < (size_t)want) snprintf(why, sizeof why, "cut short");
                else status = ghosts_upload(body, have, ip, why, sizeof why);
                free(body);
            }
            char resp[300];
            int rl = snprintf(resp, sizeof resp, "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\n"
                              "Connection: close\r\n\r\n%s", status, status == 200 ? "OK" : status == 429 ? "Too Many Requests"
                              : "Bad Request", strlen(why), why);
            send(c->s, resp, rl, SEND_FLAGS);
            return false;
        }
        if (!strncmp(req, "POST /ranking/", 14) && !header(req, "Sec-WebSocket-Key", key, sizeof key)) {
            // A bros35 game's own server handing on its player's Coin Ranking call (runtime/net/localnex.c): the
            // player is the one its game's secret id names (server.h pid_of_id) - answered, then closed
            unsigned method = 0;
            char id[40] = "", cl[32] = "", ip[64], resp[200];
            const char *q = strstr(req, "?id=");
            if (q) snprintf(id, sizeof id, "%.32s", q + 4);
            sscanf(req + 14, "%u", &method);
            long want = header(req, "Content-Length", cl, sizeof cl) ? strtol(cl, NULL, 10) : -1;
            uint64_t pid = pid_of_id(id);
            conn_ip(c, ip, sizeof ip);
            char *colon = strrchr(ip, ':');
            if (colon) *colon = 0;
            uint32_t err = 0x8001000A;  // (Core::InvalidArgument)
            Wr w = {0};
            char *body = want >= 0 && want <= 16384 && pid && ranking_http_allowed(ip) ? malloc((size_t)want + 1) : NULL;
            if (body) {
                size_t have = n - used < (size_t)want ? n - used : (size_t)want;
                memcpy(body, req + used, have);
                while (have < (size_t)want) {
                    int k2 = (int)recv(c->s, body + have, (int)((size_t)want - have), 0);
                    if (k2 <= 0) break;
                    have += (size_t)k2;
                }
                if (have == (size_t)want) err = ranking_call(pid, method, (const uint8_t *)body, have, &w, ip);
                free(body);
            }
            int rl = err ? snprintf(resp, sizeof resp, "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\n"
                                    "Content-Length: 8\r\nConnection: close\r\n\r\n%08x", err)
                         : snprintf(resp, sizeof resp, "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                                    "Content-Length: %zu\r\nConnection: close\r\n\r\n", w.n);
            send(c->s, resp, rl, SEND_FLAGS);
            for (size_t at = 0; !err && at < w.n;) {
                int k2 = (int)send(c->s, (const char *)w.b + at, (int)(w.n - at), SEND_FLAGS);
                if (k2 <= 0) break;
                at += (size_t)k2;
            }
            w_free(&w);
            return false;
        }
        bool runs = !strncmp(req, "GET /runs ", 10), habits = !strncmp(req, "GET /habits ", 12);
        if ((runs || habits) && !header(req, "Sec-WebSocket-Key", key, sizeof key)) {
            // A bros35 game fetching what its own bot matches play by (runtime/net/localnex.c): the players' recorded
            // runs (ghosts.c ghosts_bundle) or their habits (habits.c) - answered, then closed. Only input and
            // numbers: no names, no accounts.
            size_t bl = 0;
            char *body = runs ? ghosts_bundle(&bl) : habits_text(&bl);
            char head[200];
            int hl = snprintf(head, sizeof head,
                              "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", bl);
            const char *parts[2] = {head, body ? body : ""};
            size_t lens[2] = {(size_t)hl, body ? bl : 0};
            for (int k = 0; k < 2; k++)
                for (size_t at = 0; at < lens[k];) {
                    int w = (int)send(c->s, parts[k] + at, (int)(lens[k] - at > 65536 ? 65536 : lens[k] - at), SEND_FLAGS);
                    if (w <= 0) { k = 2; break; }
                    at += (size_t)w;
                }
            LOG("[net] %s fetched the %s (%.0f KB)\n", c->peer, runs ? "recorded runs" : "players' habits", (double)bl / 1024.0);
            free(body);
            return false;
        }
        if (strncmp(req, "GET ", 4) || !header(req, "Sec-WebSocket-Key", key, sizeof key)) return false;
        sscanf(req + 4, "%255s", p);
        snprintf(path, pn, "%s", p);
        if (header(req, "Sec-WebSocket-Protocol", proto, sizeof proto)) {
            char *comma = strchr(proto, ',');
            if (comma) *comma = 0;
        }
        char cat[256];
        snprintf(cat, sizeof cat, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
        uint8_t sha[20];
        sha1(cat, strlen(cat), sha);
        char accept[40];
        base64(sha, 20, accept, sizeof accept, false);
        char resp[400];
        int rl = snprintf(resp, sizeof resp,
                          "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                          "Sec-WebSocket-Accept: %s\r\n%s%s%s\r\n",
                          accept, proto[0] ? "Sec-WebSocket-Protocol: " : "", proto, proto[0] ? "\r\n" : "");
        Msg *m = malloc(sizeof *m + (size_t)rl);
        m->n = (size_t)rl;
        memcpy(m->d, resp, (size_t)rl);
        enqueue(c, m);
        if (n > used) ws_reader_feed(&c->rd, req + used, n - used);
        // A player gone quiet: the game pings both servers every few seconds, so 90 s without a word is a lost
        // connection
        set_recv_timeout(c->s, 90);
        return true;
    }
    return false;
}

bool conn_recv(Conn *c, const uint8_t **d, size_t *n) {
    for (;;) {
        int op;
        if (ws_reader_next(&c->rd, &op, d, n)) {
            if (op == 8) return false;
            if (c->rate > 0) {  // (more than a game sends: the rest is dropped, and a flood ends the connection)
                uint64_t now = mono_ms();
                c->tokens += (double)(now - c->tokens_ms) * c->rate / 1000.0;
                if (c->tokens > c->burst) c->tokens = c->burst;
                c->tokens_ms = now;
                if (c->tokens < 1) {
                    if (c->dropped++ % 500 == 0) LOG("[net] %s sends too much: messages dropped\n", c->peer);
                    if (c->dropped > 5000) return false;
                    continue;
                }
                c->tokens -= 1;
            }
            if (op == 9) { send_frame(c, 10, *d, *n); continue; }  // (ping -> pong)
            if (op == 1 || op == 2) {
                c->in_msgs++;
                return true;
            }
            continue;
        }
        if (c->rd.len > c->max_msg || c->rd.msg_len > c->max_msg) {
            LOG("[net] %s sent a message too large: dropped\n", c->peer);
            return false;
        }
        char buf[8192];
        int k = (int)recv(c->s, buf, sizeof buf, 0);
        if (k <= 0) return false;
        ws_reader_feed(&c->rd, buf, (size_t)k);
        c->in_bytes += (uint64_t)k;
    }
}
