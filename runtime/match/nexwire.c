// Local NEX wire codecs: WebSocket frames, PRUDP Lite packets, and RMC headers.
#include "nexwire.h"

#include <stdlib.h>
#include <string.h>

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
        if (op != 0) r->msg_len = 0;
        if (r->msg_len + plen > r->msg_cap) {
            r->msg_cap = (r->msg_len + plen) * 2 + 256;
            r->msg = realloc(r->msg, r->msg_cap);
        }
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
    if (n) memcpy(out + h, data, n);
    return h + n;
}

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
        if (oid == id) {
            if (len) *len = (size_t)ol;
            return p->opts + i + 2;
        }
        i += 2 + (size_t)ol;
    }
    return NULL;
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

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
