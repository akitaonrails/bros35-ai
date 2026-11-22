// NEX wire formats: see nexwire.h.
#include "nexwire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef NEXWIRE_CODEC_ONLY  // (bros35-server builds the codecs alone: server/, docs/server.md)
#include "../rt.h"
#endif

// ---------------------------------------------------------------- WebSocket
void ws_reader_init(WsReader *r, bool expect_http) {
    memset(r, 0, sizeof *r);
    r->past_http = !expect_http;
}
void ws_reader_free(WsReader *r) {
    free(r->buf);
    free(r->msg);
    memset(r, 0, sizeof *r);
}
void ws_reader_feed(WsReader *r, const void *data, size_t n) {
    if (r->len + n > r->cap) {
        r->cap = (r->len + n) * 2 + 4096;
        r->buf = realloc(r->buf, r->cap);
    }
    memcpy(r->buf + r->len, data, n);
    r->len += n;
}
static void ws_consume(WsReader *r, size_t n) {
    memmove(r->buf, r->buf + n, r->len - n);
    r->len -= n;
}
bool ws_reader_next(WsReader *r, int *opcode, const uint8_t **data, size_t *n) {
    if (!r->past_http) {
        for (size_t i = 0; i + 3 < r->len; i++)
            if (!memcmp(r->buf + i, "\r\n\r\n", 4)) {
                ws_consume(r, i + 4);
                r->past_http = true;
                break;
            }
        if (!r->past_http) return false;
    }
    for (;;) {
        if (r->len < 2) return false;
        const uint8_t *b = r->buf;
        bool fin = b[0] & 0x80, masked = b[1] & 0x80;
        int op = b[0] & 15;
        uint64_t plen = b[1] & 127;
        size_t h = 2;
        if (plen == 126) {
            if (r->len < 4) return false;
            plen = (uint64_t)b[2] << 8 | b[3], h = 4;
        } else if (plen == 127) {
            if (r->len < 10) return false;
            plen = 0;
            for (int i = 0; i < 8; i++) plen = plen << 8 | b[2 + i];
            h = 10;
        }
        size_t mh = masked ? 4 : 0;
        if (r->len < h + mh + plen) return false;
        uint8_t *p = r->buf + h + mh;
        if (masked)
            for (uint64_t i = 0; i < plen; i++) p[i] ^= b[h + (i & 3)];
        // (a message from frames: the first has the opcode, continuations have 0)
        if (op != 0) r->msg_len = 0;
        if (r->msg_len + plen > r->msg_cap) r->msg_cap = (r->msg_len + plen) * 2 + 256, r->msg = realloc(r->msg, r->msg_cap);
        memcpy(r->msg + r->msg_len, p, plen);
        r->msg_len += plen;
        if (op != 0) r->msg_op = op;
        ws_consume(r, h + mh + plen);
        if (fin) {
            *opcode = r->msg_op;
            *data = r->msg;
            *n = r->msg_len;
            r->msg_len = 0;
            return true;
        }
    }
}
size_t ws_frame(uint8_t *out, int opcode, const void *data, size_t n) {
    size_t h = 0;
    out[h++] = (uint8_t)(0x80 | opcode);
    if (n < 126) out[h++] = (uint8_t)n;
    else if (n < 65536) out[h++] = 126, out[h++] = (uint8_t)(n >> 8), out[h++] = (uint8_t)n;
    else {
        out[h++] = 127;
        for (int i = 7; i >= 0; i--) out[h++] = (uint8_t)((uint64_t)n >> (i * 8));
    }
    memcpy(out + h, data, n);
    return h + n;
}

// ---------------------------------------------------------------- PRUDP Lite
size_t prudp_parse(const uint8_t *d, size_t n, PrudpPacket *p) {
    if (n < 12 || d[0] != 0x80) return 0;
    size_t ol = d[1], pl = (size_t)d[2] | (size_t)d[3] << 8;
    if (12 + ol + pl > n) return 0;
    memset(p, 0, sizeof *p);
    p->src_type = d[4] >> 4, p->dst_type = d[4] & 15;
    p->src_port = d[5], p->dst_port = d[6], p->fragment = d[7];
    uint16_t tf = (uint16_t)(d[8] | d[9] << 8);
    p->type = tf & 15, p->flags = tf >> 4;
    p->seq = (uint16_t)(d[10] | d[11] << 8);
    p->opts = d + 12, p->opts_len = ol;
    p->payload = d + 12 + ol, p->payload_len = pl;
    return 12 + ol + pl;
}
size_t prudp_build(uint8_t *out, size_t cap, const PrudpPacket *p) {
    size_t n = 12 + p->opts_len + p->payload_len;
    if (n > cap) return 0;
    out[0] = 0x80, out[1] = (uint8_t)p->opts_len;
    out[2] = (uint8_t)p->payload_len, out[3] = (uint8_t)(p->payload_len >> 8);
    out[4] = (uint8_t)(p->src_type << 4 | p->dst_type);
    out[5] = p->src_port, out[6] = p->dst_port, out[7] = p->fragment;
    uint16_t tf = (uint16_t)(p->flags << 4 | p->type);
    out[8] = (uint8_t)tf, out[9] = (uint8_t)(tf >> 8);
    out[10] = (uint8_t)p->seq, out[11] = (uint8_t)(p->seq >> 8);
    if (p->opts_len) memcpy(out + 12, p->opts, p->opts_len);
    if (p->payload_len) memcpy(out + 12 + p->opts_len, p->payload, p->payload_len);
    return n;
}
const uint8_t *prudp_option(const PrudpPacket *p, int id, size_t *len) {
    for (size_t i = 0; i + 2 <= p->opts_len;) {
        int oid = p->opts[i], ol = p->opts[i + 1];
        if (i + 2 + (size_t)ol > p->opts_len) break;
        if (oid == id) { if (len) *len = (size_t)ol; return p->opts + i + 2; }
        i += 2 + (size_t)ol;
    }
    return NULL;
}

// ---------------------------------------------------------------- RMC
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
bool rmc_parse(const uint8_t *d, size_t n, RmcMessage *m) {
    memset(m, 0, sizeof *m);
    if (n < 5) return false;
    size_t size = rd32(d);
    if (size + 4 > n || size < 1) return false;
    size_t k = 4;
    int proto = d[k++];
    m->request = proto & 0x80;
    proto &= 0x7F;
    if (proto == 0x7F) {
        if (k + 2 > n) return false;
        proto = d[k] | d[k + 1] << 8, k += 2;
    }
    m->protocol = proto;
    if (m->request) {
        if (k + 8 > size + 4) return false;
        m->call_id = rd32(d + k), m->method = rd32(d + k + 4), k += 8;
    } else {
        if (k + 1 > size + 4) return false;
        m->ok = d[k++] == 1;
        if (m->ok) {
            if (k + 8 > size + 4) return false;
            m->call_id = rd32(d + k), m->method = rd32(d + k + 4) & 0x7FFF, k += 8;
        } else {
            if (k + 8 > size + 4) return false;
            m->error = rd32(d + k), m->call_id = rd32(d + k + 4), k += 8;
        }
    }
    m->body = d + k, m->body_len = size + 4 - k;
    return true;
}

#ifndef NEXWIRE_CODEC_ONLY
// ---------------------------------------------------------------- traces
void nex_trace_init(NexTrace *t, int id) {
    memset(t, 0, sizeof *t);
    ws_reader_init(&t->ws[0], true);
    ws_reader_init(&t->ws[1], true);
    t->id = id;
}
void nex_trace_free(NexTrace *t) {
    ws_reader_free(&t->ws[0]);
    ws_reader_free(&t->ws[1]);
    free(t->frag[0]);
    free(t->frag[1]);
}

// (without a dump folder - the log of every online session - at most this many lines a session)
static _Atomic int g_trace_lines;
#define TRACE_LIGHT_MAX 500
static bool trace_quiet(const char *dump_dir) {
    if (dump_dir) return false;
    int k = ++g_trace_lines;
    if (k == TRACE_LIGHT_MAX) LOG("[nex] (more calls aren't logged this session)\n");
    return k >= TRACE_LIGHT_MAX;
}

static void trace_rmc(NexTrace *t, int dir, const uint8_t *d, size_t n, const char *dump_dir) {
    if (trace_quiet(dump_dir)) return;
    RmcMessage m;
    if (!rmc_parse(d, n, &m)) { LOG("[nex] #%d %s: %zu bytes, not RMC\n", t->id, dir ? "in " : "out", n); return; }
    static int seq;
    int k = ++seq;
    // (a notification, protocol 14: its type - after the structure header and the source - e.g. 200000 the relay
    // hand-off, 3001 a player joining, 116000 the round starting)
    if (m.request && m.protocol == 14 && m.body_len >= 17)
        LOG("[nex] #%d %s %04d notification %u (call %u)\n", t->id, dir ? "in " : "out", k, rd32(m.body + 13), m.call_id);
    else if (m.request) LOG("[nex] #%d %s %04d call %u: protocol %d method %u, %zu bytes\n", t->id, dir ? "in " : "out", k, m.call_id, m.protocol, m.method, m.body_len);
    else if (m.ok) LOG("[nex] #%d %s %04d reply %u: protocol %d method %u, %zu bytes\n", t->id, dir ? "in " : "out", k, m.call_id, m.protocol, m.method, m.body_len);
    else LOG("[nex] #%d %s %04d error %u: protocol %d, code 0x%08x\n", t->id, dir ? "in " : "out", k, m.call_id, m.protocol, m.error);
    // (never the login request: it carries the account's token)
    if (dump_dir && m.body_len && !(m.request && m.protocol == 10)) {
        char p[1100];
        snprintf(p, sizeof p, "%s/%04d_%s_p%d_m%u_%s.bin", dump_dir, k, dir ? "in" : "out", m.protocol, m.method,
                 m.request ? "req" : m.ok ? "ok" : "err");
        FILE *f = fopen(p, "wb");
        if (f) fwrite(m.body, 1, m.body_len, f), fclose(f);
    }
}

void nex_trace_feed(NexTrace *t, int dir, const void *data, size_t n, const char *dump_dir) {
    if (!t->ws[dir].past_http && t->ws[dir].len == 0) {  // (the upgrade: its request / status line and headers)
        const char *s = data;
        size_t k = 0, line = 0;
        while (k < n && k < 1500 && !(k + 3 < n && !memcmp(s + k, "\r\n\r\n", 4))) k++;
        while (line < k && s[line] != '\r' && s[line] != '\n') line++;
        // (the request / status line only: the headers may carry a token)
        if (!trace_quiet(dump_dir)) LOG("[nex] #%d %s http: %.*s\n", t->id, dir ? "in " : "out", (int)line, s);
        if (dump_dir) {
            char p[1100];
            snprintf(p, sizeof p, "%s/http_%d_%s.txt", dump_dir, t->id, dir ? "in" : "out");
            FILE *f = fopen(p, "wb");
            if (f) fwrite(data, 1, k, f), fclose(f);
        }
    }
    ws_reader_feed(&t->ws[dir], data, n);
    int op;
    const uint8_t *msg;
    size_t len;
    while (ws_reader_next(&t->ws[dir], &op, &msg, &len)) {
        if (op != 2) continue;
        PrudpPacket p;
        for (size_t at = 0, used; at < len && (used = prudp_parse(msg + at, len - at, &p)); at += used) {
            static const char *const names[] = {"SYN", "CONNECT", "DATA", "DISCONNECT", "PING", "?", "?", "?"};
            if (p.type != PRUDP_DATA || (p.flags & PRUDP_ACK) || (p.flags & PRUDP_MULTI_ACK)) {
                if (p.type != PRUDP_DATA && p.type != PRUDP_PING && !trace_quiet(dump_dir))
                    LOG("[nex] #%d %s %s%s port %d->%d seq %u, %zu option bytes, %zu payload bytes\n", t->id,
                        dir ? "in " : "out", names[p.type & 7], p.flags & PRUDP_ACK ? " ACK" : "", p.src_port,
                        p.dst_port, p.seq, p.opts_len, p.payload_len);
                continue;
            }
            // (fragments: id 1, 2, ... then 0 for the last)
            t->frag[dir] = realloc(t->frag[dir], t->frag_len[dir] + p.payload_len + 1);
            memcpy(t->frag[dir] + t->frag_len[dir], p.payload, p.payload_len);
            t->frag_len[dir] += p.payload_len;
            if (p.fragment == 0) {
                trace_rmc(t, dir, t->frag[dir], t->frag_len[dir], dump_dir);
                t->frag_len[dir] = 0;
            }
        }
    }
}
#endif  // NEXWIRE_CODEC_ONLY
