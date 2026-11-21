// Online play through Nextendo Network (nextendo.network), a community-run server for the Switch's online games,
// used with its OK. bros35 signs in to the player's Nextendo account as itself ("bros35/<version>"), keeps the
// session it gets (never the password), and hands the game what a Switch's account service would: the account's
// PID as the network account id, and an identity token carrying the account's signed NEX login token. The game's
// online host names are pointed at Nextendo's servers (runtime/services/net.c), and its TLS connections to them are
// checked against Nextendo's own certificate authority (runtime/services/ssl.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { NX_SIGNED_OUT = 0, NX_SIGNING_IN, NX_SIGNED_IN } NxState;

void nextendo_init(void);  // the saved sign-in (user/nextendo.dat), once at startup

// state now; username / pid / message may be NULL. message: the last sign-in's outcome in plain words ("" if none)
NxState nextendo_state(char *username, size_t un, uint64_t *pid, char *message, size_t mn);
bool nextendo_signed_in(void);

// Signs in on a thread of its own (the strings are copied and the password wiped); nextendo_state shows the outcome
void nextendo_sign_in_async(const char *email, const char *password);
// Signs in in the browser ("Sign in with Nextendo": the player signs in on nextendo.network, bros35 gets a one-time
// code back on a local port). Needs the app ID (Settings.nextendo_app_id).
void nextendo_sign_in_browser_async(void);
void nextendo_sign_out(void);

// For the game (runtime/services/acc.c): the network service account id (the Nextendo PID; 0 when signed out) and
// the identity token (a JWT with the NEX login token in its "nnex" claim; refreshed from the account server when
// it's old). false: signed out, or the sign-in expired.
uint64_t nextendo_account_id(void);
bool nextendo_id_token(char *out, size_t n);

// A self-hosted server the player chose to join (Settings.online_server, docs/selfhost-server.md): the game plays on
// it instead of Nextendo Network, online without a Nextendo account (the server accepts any login). true when set.
bool custom_server_active(void);
// A connection the game makes to ip_net:port (network order) that belongs to the custom server: true and the real
// address to connect to (the host's port for the initial game-server connection), plain (no TLS, as the server serves).
bool custom_server_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port);

// The address a host name the game looks up really goes to: Nintendo's online names go to Nextendo's servers.
// true and ip (dotted IPv4) for such a name; false for any other name (looked up as usual).
bool nextendo_redirect(const char *host, char *ip, size_t n);
// a name nextendo_redirect sends to Nextendo (its TLS is checked against Nextendo's authority, not the system's)
bool nextendo_is_online_name(const char *host);
// a GET of Nextendo's account API, naming bros35's app ID (runtime/net/tls.h HttpResp; free it with http_resp_free)
#include "tls.h"
bool nextendo_api_get(const char *path, HttpResp *r, char *err, size_t errn);
// Nextendo's certificate authority (PEM), learned at sign-in; NULL if it isn't known
const char *nextendo_ca_pem(void);

#ifdef __cplusplus
}
#endif
