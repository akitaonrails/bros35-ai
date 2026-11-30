// In-process local match loopback for 35-Player Battle (offline, single human + up to 34 local AI opponents).
// All Nintendo online hostnames redirect to 10.53.53.1 / 10.53.53.2, which runtime/services/net.c maps to ephemeral
// 127.0.0.1 sockets inside this process. No external network connections or TLS are ever used.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOCAL_NEX_IP        0x0135350Au  // 10.53.53.1 (in_addr network byte order): local NEX login & matchmaking
#define LOCAL_RELAY_IP      0x0235350Au  // 10.53.53.2: local Eagle match relay
#define LOCAL_NEX_IP_TEXT   "10.53.53.1"
#define LOCAL_RELAY_IP_TEXT "10.53.53.2"

#define LOCAL_PLAYER_PID    0xB200000001ull
#define RPC_TILE_DEATH_ID   100

void net_host_init(void);
bool local_is_nintendo_host(const char *host);
bool local_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port);

// Starts the local loopback listeners explicitly (used by unit tests; in game, local_map_connect starts it once).
bool match_host_start(const char *data_dir, uint16_t *nex_port_out, uint16_t *relay_port_out);

// Guest-side tile observation, spectating, and Discord status hooks (guest_tiles.c).
typedef struct AiGuestSyncState AiGuestSyncState;
void bots_hooks_init(void);
bool bots_battle_presence(int *left, int *kos, bool *watching, bool *over);
void bots_relay_connecting(void);
bool bots_guest_read(int id, AiGuestSyncState *out, int32_t *out_queued_packets, uint64_t now_ms);

typedef struct {
    int http;
    uint8_t hdr[14];
    int hn, need;
    uint64_t left;
    bool frag;
} RelayTap;

size_t bots_relay_sent(RelayTap *t, const uint8_t *p, size_t n, uint8_t *out, size_t outn);

#ifdef __cplusplus
}
#endif
