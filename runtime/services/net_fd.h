// The game's sockets as runtime/services/net.c keeps them, for its TLS connections (runtime/services/ssl.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Sock Sock;

// a reference to the socket behind guest descriptor fd (NULL if none); released with net_sock_put
Sock *net_sock_get(int fd);
void net_sock_put(Sock *so);
// its host socket (SOCKET / int)
intptr_t net_sock_handle(Sock *so);
// connected to a local server (a bot match): its TLS is plain bytes
bool net_sock_plain(Sock *so);
bool net_sock_relay(Sock *so);  // (plain, to a bros35 server's relay: runtime/net/bots.c bots_relay_sent)
// the host name it was connected to, as the game looked it up ("" if not known)
void net_sock_host(Sock *so, char *out, size_t n);
// waits until it can be read (or written); false on timeout (ms, -1 = none). Host sockets are always non-blocking.
bool net_sock_wait(Sock *so, bool write, int ms);
// the name the game last looked up for an address (network order), if any
bool net_name_of_ip(uint32_t ip_net_order, char *out, size_t n);
