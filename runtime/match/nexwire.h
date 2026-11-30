// Local NEX wire formats (Nintendo Switch NEX over WebSocket): WebSocket frames carrying PRUDP Lite packets carrying
// RMC calls. Used by runtime/match/ to answer the game's local 35-Player Battle session on 127.0.0.1.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *buf;
    size_t len, cap;
    bool past_http;
    uint8_t *msg;
    size_t msg_len, msg_cap;
    int msg_op;
} WsReader;

void ws_reader_init(WsReader *r, bool expect_http);
void ws_reader_free(WsReader *r);
void ws_reader_feed(WsReader *r, const void *data, size_t n);
bool ws_reader_next(WsReader *r, int *opcode, const uint8_t **data, size_t *n);
size_t ws_frame(uint8_t *out, int opcode, const void *data, size_t n);

enum { PRUDP_SYN = 0, PRUDP_CONNECT = 1, PRUDP_DATA = 2, PRUDP_DISCONNECT = 3, PRUDP_PING = 4 };
enum { PRUDP_ACK = 0x001, PRUDP_RELIABLE = 0x002, PRUDP_NEED_ACK = 0x004, PRUDP_HAS_SIZE = 0x008, PRUDP_MULTI_ACK = 0x200 };

typedef struct {
    uint8_t src_type, dst_type, src_port, dst_port, fragment;
    uint16_t type, flags, seq;
    const uint8_t *opts;
    size_t opts_len;
    const uint8_t *payload;
    size_t payload_len;
} PrudpPacket;

size_t prudp_parse(const uint8_t *data, size_t n, PrudpPacket *p);
size_t prudp_build(uint8_t *out, size_t cap, const PrudpPacket *p);
const uint8_t *prudp_option(const PrudpPacket *p, int id, size_t *len);

typedef struct {
    bool request;
    int protocol;
    uint32_t call_id, method;
    bool ok;
    uint32_t error;
    const uint8_t *body;
    size_t body_len;
} RmcMessage;

bool rmc_parse(const uint8_t *data, size_t n, RmcMessage *m);

#ifdef __cplusplus
}
#endif
