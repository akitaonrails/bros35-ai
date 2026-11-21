// TLS on the host (OpenSSL): the account API's HTTPS requests, the identity token's signature, and the trust anchor
// for the game's own TLS connections to the online servers (runtime/services/ssl.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// false on a build without OpenSSL: nothing online works then (the game sees no network)
bool tls_available(void);

// Sockets on this host (Winsock started once); every network user calls it first
void net_host_init(void);
// this PC's IPv4 address on the route to the online servers, as in_addr's s_addr (network order); 0 if none
uint32_t net_local_ipv4(void);

typedef struct {
    int status;  // the HTTP status (0: no answer)
    char *body;  // NUL-terminated, malloc'd
    size_t len;
} HttpResp;

// One HTTPS request to https://host/path (port 443), checked against the system's certificate store and the host's
// name. body: a JSON body (POST) or NULL (GET); bearer: an Authorization token or NULL. false: no answer (err says
// why, in plain words). The request names bros35 and its version as the client.
bool https_json(const char *method, const char *host, const char *path, const char *bearer, const char *body,
                HttpResp *r, char *err, size_t errn);
// the same with more: extra header lines ("Name: value\r\n" each, or NULL) and the body's type (NULL: JSON)
bool https_request(const char *method, const char *host, const char *path, const char *bearer, const char *extra,
                   const char *ctype, const char *body, HttpResp *r, char *err, size_t errn);
void http_resp_free(HttpResp *r);

// header.payload.signature (RS256) of two JSON texts, signed with a throwaway RSA key made at the first call (no key
// of anyone's: a server that checks the signature against a published key will not accept it)
bool jwt_rs256(const char *header_json, const char *payload_json, char *out, size_t n);

// The self-signed root at the end of the chain host:443 shows for the name sni, as PEM (malloc'd); NULL if it shows
// none. (Used once, at sign-in, to learn the online service's own certificate authority.)
char *tls_fetch_root_pem(const char *host, const char *sni, char *err, size_t errn);

// random bytes (OpenSSL's generator) and SHA-256: the browser sign-in's one-time verifier (PKCE)
bool tls_random(void *out, size_t n);
bool tls_sha256(const void *in, size_t n, unsigned char out[32]);

// base64url without padding
size_t b64url(const unsigned char *in, size_t n, char *out, size_t outn);

#ifdef __cplusplus
}
#endif
