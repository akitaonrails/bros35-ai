// The online game server's wire formats (Nintendo's NEX on the Switch): WebSocket frames carrying PRUDP "Lite"
// packets carrying RMC calls. Used to read a session (LARECOMP_NEX_TRACE) and by the local game server for bot
// matches (runtime/net/localnex.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- WebSocket: a byte stream in, whole messages out (the HTTP upgrade before the first frame is skipped)
typedef struct {
    uint8_t *buf;
    size_t len, cap;
    bool past_http;   // (the upgrade request / answer is behind)
    uint8_t *msg;     // a message being put together from continuation frames
    size_t msg_len, msg_cap;
    int msg_op;       // (its opcode, from its first frame)
} WsReader;
void ws_reader_init(WsReader *r, bool expect_http);
void ws_reader_free(WsReader *r);
void ws_reader_feed(WsReader *r, const void *data, size_t n);
// the next whole message (binary or text); its bytes stay valid until the next call. false: none complete yet.
// *opcode: 1 text, 2 binary, 8 close, 9 ping, 10 pong
bool ws_reader_next(WsReader *r, int *opcode, const uint8_t **data, size_t *n);
// a frame (FIN, unmasked: a server's) of opcode around data; returns its length (out needs n + 10)
size_t ws_frame(uint8_t *out, int opcode, const void *data, size_t n);

// ---- PRUDP Lite packets
enum { PRUDP_SYN = 0, PRUDP_CONNECT = 1, PRUDP_DATA = 2, PRUDP_DISCONNECT = 3, PRUDP_PING = 4 };
enum { PRUDP_ACK = 0x001, PRUDP_RELIABLE = 0x002, PRUDP_NEED_ACK = 0x004, PRUDP_HAS_SIZE = 0x008, PRUDP_MULTI_ACK = 0x200 };
typedef struct {
    uint8_t src_type, dst_type, src_port, dst_port, fragment;
    uint16_t type, flags, seq;
    const uint8_t *opts;  // packet-specific data (options)
    size_t opts_len;
    const uint8_t *payload;
    size_t payload_len;
} PrudpPacket;
// one packet from data; returns its size (0: not a whole Lite packet)
size_t prudp_parse(const uint8_t *data, size_t n, PrudpPacket *p);
// a packet into out (cap bytes); returns its size
size_t prudp_build(uint8_t *out, size_t cap, const PrudpPacket *p);
// an option's value in a packet's options (NULL if absent)
const uint8_t *prudp_option(const PrudpPacket *p, int id, size_t *len);

// ---- RMC
typedef struct {
    bool request;
    int protocol;
    uint32_t call_id, method;
    bool ok;            // (a response: success)
    uint32_t error;     // (a failed response)
    const uint8_t *body;
    size_t body_len;
} RmcMessage;
bool rmc_parse(const uint8_t *data, size_t n, RmcMessage *m);

// ---- a session reader for traces: both directions of one connection, fragments put back together
typedef struct {
    WsReader ws[2];
    uint8_t *frag[2];
    size_t frag_len[2];
    int id;
} NexTrace;
void nex_trace_init(NexTrace *t, int id);
void nex_trace_free(NexTrace *t);
// bytes the game sent (dir 0) or received (dir 1): RMC calls go to the log and, with dir set, to files there
void nex_trace_feed(NexTrace *t, int dir, const void *data, size_t n, const char *dump_dir);

#ifdef __cplusplus
}
#endif
