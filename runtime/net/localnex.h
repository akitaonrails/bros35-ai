// The game's own server for bot matches: Super Mario Bros. 35's online servers played inside bros35 (no network) -
// bros35-server's core (server/, docs/server.md) on this computer, reached at private addresses the socket layer
// routes here (runtime/services/net.c). The 34 other players are the server's bots; runtime/net/bots.c is the game's
// side of a match against them.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOCAL_NEX_IP 0x0135350Au    // 10.53.53.1 (in_addr order): the game server (login + matchmaking)
#define LOCAL_RELAY_IP 0x0235350Au  // 10.53.53.2: the relay
#define LOCAL_NEX_IP_TEXT "10.53.53.1"
#define LOCAL_RELAY_IP_TEXT "10.53.53.2"

// A bros35 server (bros35-server, docs/server.md; Settings.online_server): its game server listens on this port by
// default and its relay on the next one. It advertises the same 10.53.53.x addresses as the game's own, which
// nextendo.c custom_server_map_connect sends to it.
#define SERVER_DEFAULT_PORT 42400

// a bot match is what the game's online mode plays now (instead of Nextendo Network)
bool local_match_active(void);
// decides it for the online session starting now (the game looking up its game server)
void local_match_decide(void);

// a connection to ip_net:port (network order address) goes to the game's own server: true and the real address
// (127.0.0.1, the server's port, network order) to connect to
bool local_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port);

// ---- the game's side of a server's match (runtime/net/bots.c)
#define RPC_TILE_DEATH_ID 100  // (server/match.h RPC_TILE_DEATH: a replaying bot died in its tile)
void bots_relay_connecting(void);  // (the game opens a relay connection: a new match)
// The bytes the game's relay connection just sent (plain WebSocket, a bros35 server's): out gets frames of bros35's
// own to send right after them, when some are due and the stream is between frames -> their length (0: none)
// (http: how much of the upgrade request's blank line was seen - 4: past it; frag: inside a message in pieces)
typedef struct { int http; uint8_t hdr[14]; int hn, need; uint64_t left; bool frag; } RelayTap;
size_t bots_relay_sent(RelayTap *t, const uint8_t *p, size_t n, uint8_t *out, size_t outn);

#ifdef __cplusplus
}
#endif
