// The local game server for bot matches: Super Mario Bros. 35's online servers played inside bros35 (no network).
// A NEX server (login, matchmaking) and an eagle relay, reached at private addresses the socket layer routes here
// (runtime/services/net.c); the 34 other players are bots (runtime/net/bots.c).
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

// Hosting a server for friends (Settings.host_online, docs/selfhost-server.md): the game server and relay bind to all
// interfaces on these fixed ports, so joiners know where to connect. A joiner's online_server names the host and the
// NEX port; its relay is the next port (nextendo.c custom_server_map_connect follows the host's advertised 10.53.53.x).
#define HOST_NEX_PORT 42400
#define HOST_RELAY_PORT 42401

// a bot match is what the game's online mode plays now (instead of Nextendo Network)
bool local_match_active(void);
// decides it for the online session starting now (the game looking up its game server)
void local_match_decide(void);

// a connection to ip_net:port (network order address) goes to a local server: true and the real address
// (127.0.0.1, the server's port, network order) to connect to
bool local_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port);

// the relay's side of a session (runtime/net/bots.c): every message the game's relay connection sends
typedef struct LocalRelay LocalRelay;
void local_relay_send_rpc(LocalRelay *r, int from_node, int rpc_id, const uint8_t *payload, size_t n);

#ifdef __cplusplus
}
#endif
