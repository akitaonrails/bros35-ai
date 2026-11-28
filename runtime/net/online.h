// Online play: 35-Player Battle on a bros35 server (bros35-server, docs/server.md; Settings.online_server, by default
// ONLINE_SERVER_DEFAULT) or against bots on this computer - with the setting blank, or as Bot matches has it for the
// session (runtime/net/localnex.h local_match_decide). The
// game's online host names (Nintendo's) are pointed there (runtime/services/net.c); every connection is plain: the
// servers serve no TLS. (Nextendo Network's sign-in was here until 2026-11-27: gone, the bros35 server instead.)
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Sockets on this host (Winsock started once); every network user calls it first
void net_host_init(void);
// this PC's IPv4 address on the route out, as in_addr's s_addr (network order); 0 if none
uint32_t net_local_ipv4(void);

// A bros35 server is set (Settings.online_server)
bool online_server_set(void);
// This online session plays on it (set, and Bot matches didn't send it to bots on this computer: localnex.c)
bool custom_server_active(void);
// How many players wait for a match on it now (its status answer): -2 it can't be reached, -1 it doesn't say
int online_server_waiting(void);
// An HTTP GET of its (/status, /runs, /habits): the body (malloc'd, NUL-terminated), NULL if it can't be reached or
// doesn't answer 200; at most max bytes
char *online_server_get(const char *path, size_t *len, int connect_ms, int wait_ms, size_t max);
// The player's secret id for bros35 servers (32 hex digits, made once, kept next to bros35.ini) and the account
// number servers make of it (server/server.h pid_of_id) - the same every session: its place in Coin Ranking
const char *online_player_id(void);
uint64_t online_player_pid(void);
// any request (GET, POST with body), the answer whatever its status (*status: its HTTP status)
char *online_server_request(const char *method, const char *path, const void *body, size_t bn, size_t *len,
                            int *status, int connect_ms, int wait_ms, size_t max);
// A connection the game makes to ip_net:port (network order) that belongs to the bros35 server: true and the real
// address to connect to (the server's port for the initial game-server connection), plain (no TLS, as it serves).
bool custom_server_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port);

// The address a host name the game looks up really goes to: Nintendo's online names go to the bros35 server, or to
// the game's own server on this computer (bot matches). true and ip (dotted IPv4) for such a name; false for any
// other name (looked up as usual).
bool online_redirect(const char *host, char *ip, size_t n);
// a name online_redirect takes (Nintendo's online services)
bool online_is_game_name(const char *host);

#ifdef __cplusplus
}
#endif
