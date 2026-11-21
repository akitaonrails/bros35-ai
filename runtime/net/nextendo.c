// Nextendo Network sign-in and identity: see nextendo.h.
#include "nextendo.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <SDL3/SDL.h>

#include "../paths.h"
#include "../rt.h"
#include "../settings.h"
#include "localnex.h"
#include "tls.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#define sock_close_l closesocket
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#define sock_close_l close
#endif

#define API_HOST "nextendo.network"
#define SERVER_NAME "nex.nextendo.network"  // the game servers (and the account's game-facing services)
#define NAT_NAME "nat.nextendo.network"     // the NAT check's second address
// (the name whose certificate chain carries Nextendo's certificate authority; any of theirs would do)
#define CA_PROBE_SNI "e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com"
#define NEX_TOKEN_REFRESH (7 * 24 * 3600)  // the NEX token lasts 30 days; a fresh one is asked for after 7
#define GAME_VERSION "1.0.2"               // (the only one: Setup builds from it)

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static NxState g_state;
static char g_user[64], g_msg[200];
static char g_token[1024], g_nex[1024];  // the session (refreshes the NEX token) and the NEX login token
static char g_refresh[1024];             // (a browser sign-in: renews the session)
static uint64_t g_pid;
static int64_t g_nex_time;
static char *g_ca;

// ---------------------------------------------------------------- the saved sign-in (user/nextendo.dat)
// (LARECOMP_NEXTENDO_DIR: another folder for them - test runs use a copy of the player's sign-in)
static const char *nx_dir(void) { const char *d = getenv("LARECOMP_NEXTENDO_DIR"); return d && *d ? d : rt_data_root(); }
static void dat_path(char *p, size_t n) { snprintf(p, n, "%s/nextendo.dat", nx_dir()); }
static void ca_path(char *p, size_t n) { snprintf(p, n, "%s/nextendo_ca.pem", nx_dir()); }

// On Windows the file is encrypted for this Windows user (DPAPI): the session in it is the account's key
static bool protect(const char *in, size_t n, char **out, size_t *on, bool encrypt) {
#ifdef _WIN32
    DATA_BLOB a = {(DWORD)n, (BYTE *)in}, b = {0};
    BOOL ok = encrypt ? CryptProtectData(&a, L"bros35 Nextendo sign-in", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &b)
                      : CryptUnprotectData(&a, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &b);
    if (!ok) return false;
    *out = malloc(b.cbData + 1);
    memcpy(*out, b.pbData, b.cbData);
    (*out)[b.cbData] = 0;
    *on = b.cbData;
    SecureZeroMemory(b.pbData, b.cbData);
    LocalFree(b.pbData);
    return true;
#else
    (void)encrypt;
    *out = malloc(n + 1);
    memcpy(*out, in, n);
    (*out)[n] = 0;
    *on = n;
    return true;
#endif
}

static void wipe(void *p, size_t n) {
    volatile unsigned char *v = p;
    while (n--) *v++ = 0;
}

static void save_locked(void) {
    char p[1100];
    dat_path(p, sizeof p);
    if (g_state != NX_SIGNED_IN) { remove(p); return; }
    char plain[3800];
    int len = snprintf(plain, sizeof plain, "pid=%llu\nusername=%s\ntoken=%s\nrefresh=%s\nnex_token=%s\nnex_time=%lld\n",
                       (unsigned long long)g_pid, g_user, g_token, g_refresh, g_nex, (long long)g_nex_time);
    char *enc;
    size_t en;
    if (len > 0 && protect(plain, (size_t)len, &enc, &en, true)) {
        FILE *f = fopen(p, "wb");
        if (f) fwrite(enc, 1, en, f), fclose(f);
#ifndef _WIN32
        chmod(p, 0600);
#endif
        wipe(enc, en);
        free(enc);
    }
    wipe(plain, sizeof plain);
}

static void field(const char *text, const char *key, char *out, size_t n) {
    char pat[32];
    snprintf(pat, sizeof pat, "\n%s=", key);
    const char *p = strstr(text, pat);
    if (!p) { out[0] = 0; return; }
    p += strlen(pat);
    size_t k = 0;
    while (p[k] && p[k] != '\n' && k + 1 < n) k++;
    memcpy(out, p, k);
    out[k] = 0;
}

// (test: LARECOMP_NEXTENDO_PROBE=1 - the account API's public status and Nextendo's certificate authority, no account)
static void probe(void) {
    HttpResp r;
    char err[200];
    if (https_request("GET", API_HOST, "/api/site-config", NULL, NULL, NULL, NULL, &r, err, sizeof err)) {
        LOG("[nextendo] probe: site-config HTTP %d, %zu bytes: %.120s\n", r.status, r.len, r.body);
        http_resp_free(&r);
    } else LOG("[nextendo] probe: site-config failed: %s\n", err);
    char *ca = tls_fetch_root_pem(SERVER_NAME, CA_PROBE_SNI, err, sizeof err);
    LOG("[nextendo] probe: certificate authority %s\n", ca ? "found" : err);
    free(ca);
    char ip[64];
    nextendo_redirect("g12345678-lp1.s.n.srv.nintendo.net", ip, sizeof ip);
    LOG("[nextendo] probe: game server names go to %s\n", ip);
    char tok[4096];
    bool had = g_state == NX_SIGNED_IN;
    if (!had) g_state = NX_SIGNED_IN, snprintf(g_nex, sizeof g_nex, "nx2.test"), g_nex_time = (int64_t)time(NULL);
    LOG("[nextendo] probe: identity token %s\n", nextendo_id_token(tok, sizeof tok) ? "made" : "failed");
    if (!had) g_state = NX_SIGNED_OUT, g_nex[0] = 0;
}

void nextendo_init(void) {
    if (getenv("LARECOMP_NEXTENDO_PROBE")) probe();
    char p[1100];
    ca_path(p, sizeof p);
    FILE *f = fopen(p, "rb");
    if (f) {
        char buf[8192];
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        if (strstr(buf, "BEGIN CERTIFICATE")) g_ca = strdup(buf);
    }
    dat_path(p, sizeof p);
    f = fopen(p, "rb");
    if (!f) { LOG("[nextendo] not signed in\n"); return; }
    char enc[8192];
    size_t n = fread(enc, 1, sizeof enc, f);
    fclose(f);
    char *plain;
    size_t pn;
    if (!protect(enc, n, &plain, &pn, false)) { LOG("[nextendo] the saved sign-in couldn't be read: signed out\n"); return; }
    char *text = malloc(pn + 2);
    text[0] = '\n';
    memcpy(text + 1, plain, pn + 1);
    char num[32];
    pthread_mutex_lock(&g_lock);
    field(text, "pid", num, sizeof num);
    g_pid = strtoull(num, NULL, 10);
    field(text, "username", g_user, sizeof g_user);
    field(text, "token", g_token, sizeof g_token);
    field(text, "refresh", g_refresh, sizeof g_refresh);
    field(text, "nex_token", g_nex, sizeof g_nex);
    field(text, "nex_time", num, sizeof num);
    g_nex_time = strtoll(num, NULL, 10);
    g_state = g_pid && g_nex[0] ? NX_SIGNED_IN : NX_SIGNED_OUT;
    pthread_mutex_unlock(&g_lock);
    wipe(plain, pn), free(plain);
    wipe(text, pn + 2), free(text);
    LOG("[nextendo] %s%s\n", g_state == NX_SIGNED_IN ? "signed in (saved sign-in)" : "not signed in",
        g_state == NX_SIGNED_IN && !g_ca ? "; Nextendo's certificate authority isn't known yet" : "");
}

NxState nextendo_state(char *username, size_t un, uint64_t *pid, char *message, size_t mn) {
    pthread_mutex_lock(&g_lock);
    NxState s = g_state;
    if (username) snprintf(username, un, "%s", g_user);
    if (pid) *pid = g_pid;
    if (message) snprintf(message, mn, "%s", g_msg);
    pthread_mutex_unlock(&g_lock);
    return s;
}

// (test: LARECOMP_NEXTENDO_UNLINKED=1 - online without an account, as Nextendo's emulator presents a profile that
// isn't linked to one: account id 0xcafe and no account proof; their server refuses the login. The way to the server
// - lookups, connections, TLS, the game's login request - can be tried without anyone's account.)
static bool test_unlinked(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_NEXTENDO_UNLINKED") != NULL;
    return v;
}

bool nextendo_signed_in(void) { return test_unlinked() || nextendo_state(NULL, 0, NULL, NULL, 0) == NX_SIGNED_IN; }

void nextendo_sign_out(void) {
    pthread_mutex_lock(&g_lock);
    g_state = NX_SIGNED_OUT;
    wipe(g_token, sizeof g_token), wipe(g_nex, sizeof g_nex), wipe(g_refresh, sizeof g_refresh);
    g_pid = 0, g_user[0] = 0;
    snprintf(g_msg, sizeof g_msg, "Signed out.");
    save_locked();
    pthread_mutex_unlock(&g_lock);
    LOG("[nextendo] signed out\n");
}

// ---------------------------------------------------------------- tiny JSON readers (the account API's flat answers)
static const char *json_find(const char *j, const char *key) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(j, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != ':') return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}
static bool json_s(const char *j, const char *key, char *out, size_t n) {
    const char *p = json_find(j, key);
    out[0] = 0;
    if (!p || *p != '"') return false;
    p++;
    size_t k = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'u') {  // (the names are ASCII; anything else becomes '?')
                unsigned v = (unsigned)strtoul((char[5]){p[0], p[1], p[2], p[3], 0}, NULL, 16);
                p += 4;
                c = v < 0x80 ? (char)v : '?';
            } else if (c == 'n') c = '\n';
        }
        if (k + 1 < n) out[k++] = c;
    }
    out[k] = 0;
    return true;
}
static uint64_t json_u(const char *j, const char *key) {
    const char *p = json_find(j, key);
    if (!p) return 0;
    if (*p == '"') p++;
    return strtoull(p, NULL, 10);
}
static bool json_b(const char *j, const char *key) {
    const char *p = json_find(j, key);
    return p && !strncmp(p, "true", 4);
}
// a JSON string literal of s (quotes and backslashes escaped; control characters dropped)
static void json_quote(const char *s, char *out, size_t n) {
    size_t k = 0;
    if (k + 1 < n) out[k++] = '"';
    for (; *s && k + 3 < n; s++) {
        if ((unsigned char)*s < 0x20) continue;
        if (*s == '"' || *s == '\\') out[k++] = '\\';
        out[k++] = *s;
    }
    if (k + 1 < n) out[k++] = '"';
    out[k] = 0;
}

static const char *status_words(int st) {
    switch (st) {
    case 400: return "Nextendo didn't accept the request.";
    case 401: return "Wrong email or password.";
    case 403: return "Nextendo says this account is disabled.";
    case 429: return "Too many tries: wait a few minutes and try again.";
    default: return st >= 500 ? "Nextendo's server is having trouble: try again later." : "Nextendo refused the sign-in.";
    }
}

// ---------------------------------------------------------------- the account API
// Every request names bros35's application id (Settings > Gameplay > Online > App ID, from
// nextendo.network/developers): the account API refuses requests from applications it doesn't know.
static bool api(const char *method, const char *path, const char *bearer, const char *ctype, const char *body,
                HttpResp *r, char *err, size_t errn) {
    char h[160] = "";
    if (g_settings.nextendo_app_id[0]) snprintf(h, sizeof h, "X-Nextendo-Client-Id: %s\r\n", g_settings.nextendo_app_id);
    return https_request(method, API_HOST, path, bearer, h[0] ? h : NULL, ctype, body, r, err, errn);
}

// the words for a refusal: Nextendo's reason (French) told in English where it's one bros35 knows
static void refusal(int status, const char *why, char *msg, size_t n) {
    snprintf(msg, n, "%s", status_words(status));
    if (strstr(why, "enregistr") || strstr(why, "client_id") || strstr(why, "Application inconnue"))
        snprintf(msg, n, "%s", g_settings.nextendo_app_id[0]
                                   ? "Nextendo doesn't know this app ID: check it on nextendo.network/developers."
                                   : "Nextendo needs bros35's app ID first: register bros35 on nextendo.network/developers "
                                     "and put its ID in App ID above.");
    else if (status == 401 && strstr(why, "e-mail"))
        snprintf(msg, n, "Sign in with your account's email address, not its user name.");
}

static void url_enc(const char *s, char *out, size_t n) {
    static const char hex[] = "0123456789ABCDEF";
    size_t k = 0;
    for (; *s && k + 4 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            out[k++] = (char)c;
        else out[k++] = '%', out[k++] = hex[c >> 4], out[k++] = hex[c & 15];
    }
    out[k] = 0;
}
static void url_dec(const char *s, size_t len, char *out, size_t n) {
    size_t k = 0;
    for (size_t i = 0; i < len && k + 1 < n; i++) {
        if (s[i] == '%' && i + 2 < len) {
            char h[3] = {s[i + 1], s[i + 2], 0};
            out[k++] = (char)strtoul(h, NULL, 16), i += 2;
        } else out[k++] = s[i] == '+' ? ' ' : s[i];
    }
    out[k] = 0;
}
// the value of name in a query string (a=1&b=2)
static void query_get(const char *q, const char *name, char *out, size_t n) {
    out[0] = 0;
    size_t nl = strlen(name);
    for (const char *p = q; p && *p;) {
        const char *amp = strchr(p, '&'), *end = amp ? amp : p + strlen(p);
        if ((size_t)(end - p) > nl && !strncmp(p, name, nl) && p[nl] == '=') { url_dec(p + nl + 1, (size_t)(end - p - nl - 1), out, n); return; }
        p = amp ? amp + 1 : NULL;
    }
}

// a GET of the account API (with bros35's app ID), for other parts of bros35
bool nextendo_api_get(const char *path, HttpResp *r, char *err, size_t errn) {
    return api("GET", path, NULL, NULL, NULL, r, err, errn);
}

// ---------------------------------------------------------------- sign-in (both ways end here)
static void signed_in(uint64_t pid, const char *user, const char *token, const char *refresh, const char *nex,
                      const char *msg, const char *how) {
    // Nextendo's certificate authority: the game's TLS connections to its servers are checked against it
    char cerr[200];
    char *ca = tls_fetch_root_pem(SERVER_NAME, CA_PROBE_SNI, cerr, sizeof cerr);
    if (ca) {
        char p[1100];
        ca_path(p, sizeof p);
        FILE *f = fopen(p, "wb");
        if (f) fputs(ca, f), fclose(f);
    } else LOG("[nextendo] Nextendo's certificate authority wasn't found (%s): its servers' certificates won't be checked\n", cerr);
    pthread_mutex_lock(&g_lock);
    if (ca) free(g_ca), g_ca = ca;
    g_state = NX_SIGNED_IN;
    g_pid = pid;
    snprintf(g_user, sizeof g_user, "%s", user);
    snprintf(g_token, sizeof g_token, "%s", token);
    snprintf(g_refresh, sizeof g_refresh, "%s", refresh ? refresh : "");
    snprintf(g_nex, sizeof g_nex, "%s", nex);
    g_nex_time = (int64_t)time(NULL);
    snprintf(g_msg, sizeof g_msg, "%s", msg);
    save_locked();
    pthread_mutex_unlock(&g_lock);
    LOG("[nextendo] signed in %s (Nextendo account %llu)%s\n", how, (unsigned long long)pid, msg[0] ? "; email not confirmed" : "");
}
static void sign_in_failed(const char *msg) {
    pthread_mutex_lock(&g_lock);
    g_state = NX_SIGNED_OUT;
    snprintf(g_msg, sizeof g_msg, "%s", msg);
    pthread_mutex_unlock(&g_lock);
    LOG("[nextendo] sign-in failed: %s\n", msg);
}
static void signing_in(const char *msg) {
    pthread_mutex_lock(&g_lock);
    g_state = NX_SIGNING_IN;
    snprintf(g_msg, sizeof g_msg, "%s", msg);
    pthread_mutex_unlock(&g_lock);
}

// ---- with email and password (POST /api/login)
typedef struct { char email[256], password[256]; } Creds;

static void *sign_in_thread(void *arg) {
    Creds *c = arg;
    char qe[600], qp[600], body[1300], err[200];
    {   // (the email without spaces around it, as typed or pasted; the password exactly as given)
        char *e = c->email;
        while (*e == ' ' || *e == '\t') e++;
        memmove(c->email, e, strlen(e) + 1);
        for (size_t n = strlen(c->email); n && (c->email[n - 1] == ' ' || c->email[n - 1] == '\t' || c->email[n - 1] == '\r' || c->email[n - 1] == '\n');)
            c->email[--n] = 0;
    }
    // (what was sent, without what it says: lengths and kinds of characters)
    size_t pl = strlen(c->password), nonascii = 0, spaces = 0;
    for (const char *p = c->password; *p; p++) nonascii += (unsigned char)*p >= 0x80, spaces += *p == ' ';
    LOG("[nextendo] signing in with email: email %zu characters%s, password %zu bytes%s%s, app ID %s\n", strlen(c->email),
        strchr(c->email, '@') ? " with an @" : " WITHOUT an @", pl, nonascii ? " (non-ASCII in it)" : "",
        spaces ? " (spaces in it)" : "", g_settings.nextendo_app_id[0] ? "set" : "not set");
    json_quote(c->email, qe, sizeof qe);
    json_quote(c->password, qp, sizeof qp);
    snprintf(body, sizeof body, "{\"login\":%s,\"password\":%s}", qe, qp);
    wipe(c, sizeof *c), free(c);
    wipe(qp, sizeof qp);
    HttpResp r;
    bool got = api("POST", "/api/login", NULL, NULL, body, &r, err, sizeof err);
    wipe(body, sizeof body);
    char msg[220] = "";
    char token[1024] = "", nex[1024] = "", user[64] = "";
    uint64_t pid = 0;
    bool ok = false;
    if (!got) snprintf(msg, sizeof msg, "Couldn't reach Nextendo: %s.", err);
    else if (r.status != 200) {
        char why[300] = "";
        json_s(r.body, "error", why, sizeof why);
        refusal(r.status, why, msg, sizeof msg);
        LOG("[nextendo] sign-in refused (HTTP %d): %s\n", r.status, why[0] ? why : "(no reason given)");
    } else {
        json_s(r.body, "token", token, sizeof token);
        json_s(r.body, "nex_token", nex, sizeof nex);
        json_s(r.body, "username", user, sizeof user);
        pid = json_u(r.body, "pid");
        if (strncmp(nex, "nx2.", 4) || !pid) snprintf(msg, sizeof msg, "Nextendo's answer wasn't understood.");
        else {
            ok = true;
            if (!json_b(r.body, "email_verified"))
                snprintf(msg, sizeof msg, "Signed in, but online play needs your email confirmed: open the link Nextendo sent.");
        }
    }
    if (got) wipe(r.body, r.len), http_resp_free(&r);
    if (ok) signed_in(pid, user, token, NULL, nex, msg, "with email");
    else sign_in_failed(msg);
    wipe(token, sizeof token), wipe(nex, sizeof nex);
    return NULL;
}

void nextendo_sign_in_async(const char *email, const char *password) {
    Creds *c = calloc(1, sizeof *c);
    snprintf(c->email, sizeof c->email, "%s", email);
    snprintf(c->password, sizeof c->password, "%s", password);
    signing_in("Signing in...");
    pthread_t t;
    if (pthread_create(&t, NULL, sign_in_thread, c) == 0) pthread_detach(t);
    else sign_in_thread(c);
}

// ---- in the browser ("Sign in with Nextendo": OAuth 2.0 with PKCE and a loopback redirect, as their own
// emulator does): the player signs in on nextendo.network; bros35 only gets a one-time code, which it trades for
// the account's tokens. bros35 never sees the password.
#define OAUTH_SCOPES "identity game.matchmaking"

// The token answer: the NEX login token straight in it (what their emulator gets), else asked for with the
// access token. Returns true with pid / user / nex filled.
static bool tokens_to_identity(const char *access, uint64_t *pid, char *user, size_t un, char *nex, size_t nn, char *msg, size_t mn) {
    HttpResp r;
    char err[200];
    if (!*pid) {
        if (!api("GET", "/api/me", access, NULL, NULL, &r, err, sizeof err)) { snprintf(msg, mn, "Couldn't reach Nextendo: %s.", err); return false; }
        if (r.status == 200) *pid = json_u(r.body, "pid"), json_s(r.body, "username", user, un);
        LOG("[nextendo] account details: HTTP %d\n", r.status);
        http_resp_free(&r);
    }
    if (strncmp(nex, "nx2.", 4)) {
        if (!api("GET", "/api/nex-token", access, NULL, NULL, &r, err, sizeof err)) { snprintf(msg, mn, "Couldn't reach Nextendo: %s.", err); return false; }
        char why[300] = "";
        if (r.status == 200) json_s(r.body, "nex_token", nex, nn);
        else json_s(r.body, "error", why, sizeof why);
        LOG("[nextendo] online token: HTTP %d%s%s\n", r.status, why[0] ? ": " : "", why);
        wipe(r.body, r.len), http_resp_free(&r);
    }
    if (!*pid) { snprintf(msg, mn, "Nextendo signed you in but didn't say which account: try again."); return false; }
    if (strncmp(nex, "nx2.", 4)) {
        snprintf(msg, mn, "Nextendo signed you in, but didn't give bros35 online play: check that the app has the "
                          "game.matchmaking permission on nextendo.network/developers, or ask Nextendo to allow it.");
        return false;
    }
    return true;
}

static void *browser_thread(void *arg) {
    (void)arg;
    char msg[300] = "";
    const char *id = g_settings.nextendo_app_id;
    // the one-time verifier and its challenge, and a state to match the answer with
    unsigned char rnd[48], sum[32];
    char verifier[80], challenge[64], state[40];
    if (!tls_random(rnd, sizeof rnd)) { sign_in_failed("Couldn't start the sign-in (no random numbers)."); return NULL; }
    b64url(rnd, 32, verifier, sizeof verifier);
    b64url(rnd + 32, 16, state, sizeof state);
    tls_sha256(verifier, strlen(verifier), sum);
    b64url(sum, 32, challenge, sizeof challenge);
    // where the browser comes back: this PC only, any free port
    net_host_init();
#ifdef _WIN32
    SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
#else
    int ls = socket(AF_INET, SOCK_STREAM, 0);
#endif
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000001);
    socklen_t al = sizeof a;
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 4) || getsockname(ls, (struct sockaddr *)&a, &al)) {
        sign_in_failed("Couldn't open a local port for the sign-in.");
        return NULL;
    }
    char redirect[64], er[200], ei[200], es[200], url[1400];
    snprintf(redirect, sizeof redirect, "http://127.0.0.1:%u/callback", ntohs(a.sin_port));
    url_enc(redirect, er, sizeof er), url_enc(id, ei, sizeof ei), url_enc(OAUTH_SCOPES, es, sizeof es);
    snprintf(url, sizeof url,
             "https://" API_HOST "/oauth/authorize?response_type=code&client_id=%s&redirect_uri=%s&scope=%s&state=%s"
             "&code_challenge=%s&code_challenge_method=S256",
             ei, er, es, state, challenge);
    signing_in("Finish signing in in your browser...");
    LOG("[nextendo] signing in in the browser (back to 127.0.0.1:%u)\n", ntohs(a.sin_port));
    if (!SDL_OpenURL(url)) {
        LOG("[nextendo] the browser didn't open: %s\n", SDL_GetError());
        sign_in_failed("Couldn't open your browser.");
        sock_close_l(ls);
        return NULL;
    }
    // the browser's visit to /callback (other visits - a favicon, a browser's early connection - are turned away)
    char code[512] = "", got_state[128] = "", oerr[128] = "";
    time_t until = time(NULL) + 300;
    bool answered = false;
    while (!answered && time(NULL) < until) {
#ifdef _WIN32
        WSAPOLLFD p = {ls, POLLRDNORM, 0};
        int pr = WSAPoll(&p, 1, 1000);
#else
        struct pollfd p = {ls, POLLIN, 0};
        int pr = poll(&p, 1, 1000);
#endif
        if (pr <= 0) continue;
        struct sockaddr_in ca;
        socklen_t cl = sizeof ca;
#ifdef _WIN32
        SOCKET cs = accept(ls, (struct sockaddr *)&ca, &cl);
        if (cs == INVALID_SOCKET) continue;
        DWORD ms = 5000;
        setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
#else
        int cs = accept(ls, (struct sockaddr *)&ca, &cl);
        if (cs < 0) continue;
        struct timeval tv = {5, 0};
        setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
        char req[4096];
        int n = 0, got;
        while (n < (int)sizeof req - 1 && (got = (int)recv(cs, req + n, (int)sizeof req - 1 - n, 0)) > 0) {
            n += got;
            req[n] = 0;
            if (strstr(req, "\r\n\r\n")) break;
        }
        req[n > 0 ? n : 0] = 0;
        const char *path = !strncmp(req, "GET ", 4) ? req + 4 : NULL;
        bool cb = path && !strncmp(path, "/callback", 9);
        if (cb) {
            char *sp = strchr((char *)path, ' ');
            if (sp) *sp = 0;
            const char *q = strchr(path, '?');
            if (q) {
                query_get(q + 1, "code", code, sizeof code);
                query_get(q + 1, "state", got_state, sizeof got_state);
                query_get(q + 1, "error", oerr, sizeof oerr);
            }
            answered = true;
        }
        bool good = cb && code[0] && !oerr[0] && !strcmp(got_state, state);
        char page[900];
        int pl = snprintf(page, sizeof page,
                          "<!doctype html><html><head><meta charset=\"utf-8\"><title>bros35</title></head>"
                          "<body style=\"font-family:sans-serif;background:#1d1a2e;color:#fff;text-align:center;padding-top:15vh\">"
                          "<h1>%s</h1><p>%s</p></body></html>",
                          !cb ? "Not found" : good ? "Signed in" : "The sign-in didn't work",
                          !cb ? "" : good ? "You can close this tab and go back to bros35."
                                          : "Go back to bros35: it says what happened.");
        char head[200];
        int hl = snprintf(head, sizeof head, "HTTP/1.1 %s\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %d\r\n"
                                             "Connection: close\r\n\r\n", cb ? "200 OK" : "404 Not Found", pl);
        send(cs, head, hl, 0);
        send(cs, page, pl, 0);
        sock_close_l(cs);
    }
    sock_close_l(ls);
    if (!answered) { sign_in_failed("The browser sign-in timed out (5 minutes): try again."); return NULL; }
    if (oerr[0]) {
        LOG("[nextendo] browser sign-in: Nextendo answered \"%s\"\n", oerr);
        sign_in_failed(!strcmp(oerr, "access_denied") ? "You declined the sign-in in the browser." : "Nextendo refused the sign-in: see the browser.");
        return NULL;
    }
    if (strcmp(got_state, state) || !code[0]) { sign_in_failed("The browser's answer didn't match this sign-in: try again."); return NULL; }
    // the code for the tokens
    char ec[600], ev[200], body[2000], err[200];
    url_enc(code, ec, sizeof ec), url_enc(verifier, ev, sizeof ev);
    snprintf(body, sizeof body, "grant_type=authorization_code&client_id=%s&code=%s&redirect_uri=%s&code_verifier=%s", ei, ec, er, ev);
    HttpResp r;
    bool got = api("POST", "/oauth/token", NULL, "application/x-www-form-urlencoded", body, &r, err, sizeof err);
    if (got && r.status == 404) {  // (their own emulator uses the /api path)
        http_resp_free(&r);
        got = api("POST", "/api/oauth/token", NULL, "application/x-www-form-urlencoded", body, &r, err, sizeof err);
    }
    wipe(body, sizeof body), wipe(ec, sizeof ec), wipe(code, sizeof code);
    if (!got) { snprintf(msg, sizeof msg, "Couldn't reach Nextendo: %s.", err); sign_in_failed(msg); return NULL; }
    char access[1024] = "", refresh[1024] = "", nex[1024] = "", user[64] = "", why[300] = "";
    uint64_t pid = 0;
    if (r.status == 200) {
        json_s(r.body, "access_token", access, sizeof access);
        json_s(r.body, "refresh_token", refresh, sizeof refresh);
        json_s(r.body, "nex_token", nex, sizeof nex);
        json_s(r.body, "username", user, sizeof user);
        pid = json_u(r.body, "pid");
    } else if (!json_s(r.body, "error_description", why, sizeof why)) json_s(r.body, "error", why, sizeof why);
    LOG("[nextendo] browser sign-in: token exchange HTTP %d (%s%s%s%s)%s%s\n", r.status, access[0] ? "access token" : "no access token",
        refresh[0] ? ", refresh token" : "", nex[0] ? ", online token" : "", pid ? ", account" : "", why[0] ? ": " : "", why);
    int status = r.status;
    wipe(r.body, r.len), http_resp_free(&r);
    bool ok = false;
    if (status != 200) refusal(status, why, msg, sizeof msg);
    else if (!access[0] && strncmp(nex, "nx2.", 4)) snprintf(msg, sizeof msg, "Nextendo's answer wasn't understood.");
    else ok = tokens_to_identity(access, &pid, user, sizeof user, nex, sizeof nex, msg, sizeof msg);
    if (ok) signed_in(pid, user, access, refresh, nex, "", "in the browser");
    else sign_in_failed(msg);
    wipe(access, sizeof access), wipe(refresh, sizeof refresh), wipe(nex, sizeof nex);
    return NULL;
}

void nextendo_sign_in_browser_async(void) {
    if (!g_settings.nextendo_app_id[0]) {
        sign_in_failed("Put bros35's app ID in App ID first (register bros35 on nextendo.network/developers).");
        return;
    }
    signing_in("Opening your browser...");
    pthread_t t;
    if (pthread_create(&t, NULL, browser_thread, NULL) == 0) pthread_detach(t);
    else browser_thread(NULL);
}

// ---------------------------------------------------------------- the game's identity
uint64_t nextendo_account_id(void) {
    if (test_unlinked()) return 0xcafe;
    uint64_t pid;
    return nextendo_state(NULL, 0, &pid, NULL, 0) == NX_SIGNED_IN ? pid : 0;
}

// a fresh NEX login token, when the one kept is a week old: asked for with the session (an email sign-in) or the
// access token (a browser sign-in, renewed with its refresh token when refused). The kept one lasts 30 days: only
// when it's that old and no new one comes is the player signed out.
static bool renew_access(char *token, size_t n) {
    char refresh[1024], body[2000], ei[200], er[1100], err[200];
    pthread_mutex_lock(&g_lock);
    snprintf(refresh, sizeof refresh, "%s", g_refresh);
    pthread_mutex_unlock(&g_lock);
    if (!refresh[0] || !g_settings.nextendo_app_id[0]) return false;
    url_enc(g_settings.nextendo_app_id, ei, sizeof ei), url_enc(refresh, er, sizeof er);
    snprintf(body, sizeof body, "grant_type=refresh_token&client_id=%s&refresh_token=%s", ei, er);
    HttpResp r;
    bool got = api("POST", "/oauth/token", NULL, "application/x-www-form-urlencoded", body, &r, err, sizeof err);
    wipe(body, sizeof body), wipe(er, sizeof er), wipe(refresh, sizeof refresh);
    if (!got) return false;
    char access[1024] = "", newref[1024] = "";
    if (r.status == 200) json_s(r.body, "access_token", access, sizeof access), json_s(r.body, "refresh_token", newref, sizeof newref);
    LOG("[nextendo] session renewal: HTTP %d\n", r.status);
    wipe(r.body, r.len), http_resp_free(&r);
    if (!access[0]) return false;
    pthread_mutex_lock(&g_lock);
    snprintf(g_token, sizeof g_token, "%s", access);
    if (newref[0]) snprintf(g_refresh, sizeof g_refresh, "%s", newref);
    save_locked();
    pthread_mutex_unlock(&g_lock);
    snprintf(token, n, "%s", access);
    wipe(access, sizeof access), wipe(newref, sizeof newref);
    return true;
}

static void refresh_nex_token(void) {
    char token[1024];
    pthread_mutex_lock(&g_lock);
    int64_t age = (int64_t)time(NULL) - g_nex_time;
    bool stale = g_state == NX_SIGNED_IN && age > NEX_TOKEN_REFRESH;
    snprintf(token, sizeof token, "%s", g_token);
    pthread_mutex_unlock(&g_lock);
    if (!stale) { wipe(token, sizeof token); return; }
    HttpResp r;
    char err[200], nex[1024] = "";
    int status = 0;
    for (int attempt = 0; attempt < 2 && !nex[0]; attempt++) {
        if (!token[0] || !api("GET", "/api/nex-token", token, NULL, NULL, &r, err, sizeof err)) break;
        status = r.status;
        if (r.status == 200) json_s(r.body, "nex_token", nex, sizeof nex);
        wipe(r.body, r.len), http_resp_free(&r);
        if (status != 401 || attempt || !renew_access(token, sizeof token)) break;
    }
    wipe(token, sizeof token);
    pthread_mutex_lock(&g_lock);
    if (!strncmp(nex, "nx2.", 4)) {
        snprintf(g_nex, sizeof g_nex, "%s", nex);
        g_nex_time = (int64_t)time(NULL);
        save_locked();
        LOG("[nextendo] NEX token renewed\n");
    } else if (age > 29 * 24 * 3600) {
        g_state = NX_SIGNED_OUT;
        snprintf(g_msg, sizeof g_msg, "Your Nextendo sign-in expired: sign in again.");
        save_locked();
        LOG("[nextendo] the sign-in expired (HTTP %d): signed out\n", status);
    } else LOG("[nextendo] the NEX token wasn't renewed (HTTP %d): the kept one is used\n", status);
    pthread_mutex_unlock(&g_lock);
    wipe(nex, sizeof nex);
}

static void rand_hex(char *out, int bytes) {
    static const char h[] = "0123456789abcdef";
    for (int i = 0; i < bytes; i++) {
        unsigned v = (unsigned)rand() ^ (unsigned)(rand() << 7);
        out[i * 2] = h[(v >> 4) & 15], out[i * 2 + 1] = h[v & 15];
    }
    out[bytes * 2] = 0;
}

bool nextendo_id_token(char *out, size_t n) {
    refresh_nex_token();
    char nex[1024];
    pthread_mutex_lock(&g_lock);
    bool in = g_state == NX_SIGNED_IN || test_unlinked();
    snprintf(nex, sizeof nex, "%s", test_unlinked() ? "" : g_nex);
    pthread_mutex_unlock(&g_lock);
    if (!in) return false;
    static bool seeded;
    if (!seeded) srand((unsigned)time(NULL) ^ (unsigned)(uintptr_t)&seeded), seeded = true;
    // The claims a Switch's account service gives a game (Ryujinx's set): the game passes the token on in its NEX
    // login, and Nextendo's server reads the account proof from "nnex". Signed with a throwaway key: bros35 has no
    // key of Nintendo's or Nextendo's.
    char sub[33], di[33], did[33], jti[33];
    rand_hex(sub, 16), rand_hex(di, 16), rand_hex(did, 16), rand_hex(jti, 16);
    long long now = (long long)time(NULL);
    char payload[2600];
    snprintf(payload, sizeof payload,
             "{\"sub\":\"%s\",\"aud\":\"ed9e2f05d286f7b8\",\"iss\":\"https://e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com\","
             "\"iat\":%lld,\"nbf\":%lld,\"exp\":%lld,"
             "\"jku\":\"https://e0d67c509fb203858ebcb2fe3f88c2aa.baas.nintendo.com/1.0.0/certificates\","
             "\"jti\":\"%.8s-%.4s-%.4s-%.4s-%.12s\",\"di\":\"%s\",\"sn\":\"XAW10000000000\",\"bs:did\":\"%s\",\"hm\":true,"
             "%s%s%s\"tv\":\"" GAME_VERSION "\",\"client\":\"bros35\"}",
             sub, now, now, now + 3 * 3600, jti, jti + 8, jti + 12, jti + 16, jti + 20, di, did,
             nex[0] ? "\"nnex\":\"" : "", nex, nex[0] ? "\"," : "");
    bool ok = jwt_rs256("{\"alg\":\"RS256\",\"typ\":\"JWT\",\"kid\":\"bros35\"}", payload, out, n);
    wipe(nex, sizeof nex), wipe(payload, sizeof payload);
    if (!ok) LOG("[nextendo] the identity token couldn't be made\n");
    return ok;
}

// ---------------------------------------------------------------- where Nintendo's names go
static bool ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    if (a < b) return false;
    for (size_t i = 0; i < b; i++)
        if ((s[a - b + i] | 0x20) != (suffix[i] | 0x20)) return false;
    return true;
}

bool nextendo_is_online_name(const char *host) {
    if (!host || !*host) return false;
    static const char *const doms[] = {".nintendo.net", ".nintendo.com", ".nintendowifi.net", ".nintendo.co.jp"};
    for (size_t i = 0; i < sizeof doms / sizeof *doms; i++)
        if (ends_with(host, doms[i])) return true;
    return false;
}

typedef struct { char ip[64]; time_t expires; } Resolved;

static bool resolve_cached(const char *name, Resolved *c) {
    time_t now = time(NULL);
    if (c->ip[0] && now < c->expires) return true;
    net_host_init();
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    if (getaddrinfo(name, NULL, &hints, &res) == 0 && res) {
        struct sockaddr_in *sa = (struct sockaddr_in *)res->ai_addr;
        char ip[64];
        inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof ip);
        if (strcmp(ip, c->ip)) LOG("[net] %s is %s\n", name, ip);
        snprintf(c->ip, sizeof c->ip, "%s", ip);
        c->expires = now + 600;
        freeaddrinfo(res);
        return true;
    }
    LOG("[net] %s couldn't be looked up%s\n", name, c->ip[0] ? ": the address found before is used" : "");
    c->expires = now + 30;
    return c->ip[0] != 0;
}

// ---------------------------------------------------------------- a self-hosted server (docs/selfhost-server.md)
#define CUSTOM_SERVER_DEFAULT_PORT HOST_NEX_PORT  // a host binds HOST_NEX_PORT, so that is the joiner's default

// joining a self-hosted server: a server is configured and we are not ourselves hosting (host overrides join)
bool custom_server_active(void) { return !g_settings.host_online && g_settings.online_server[0] != 0; }

// host and port from Settings.online_server ("host" or "host:port"); port defaults to CUSTOM_SERVER_DEFAULT_PORT
static void custom_server_parts(char *host, size_t hn, uint16_t *port) {
    snprintf(host, hn, "%s", g_settings.online_server);
    *port = CUSTOM_SERVER_DEFAULT_PORT;
    char *colon = strrchr(host, ':');
    if (colon) {
        *colon = 0;
        int p = atoi(colon + 1);
        if (p > 0 && p < 65536) *port = (uint16_t)p;
    }
}

// the custom server's IPv4 (network order), resolved and cached; 0 if it can't be looked up
static uint32_t custom_server_ip(void) {
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    static Resolved c;
    static char last[128];
    char host[128];
    uint16_t port;
    custom_server_parts(host, sizeof host, &port);
    struct in_addr lit;
    uint32_t ip = 0;
    pthread_mutex_lock(&lk);
    if (strcmp(last, host)) { c.ip[0] = 0, c.expires = 0; snprintf(last, sizeof last, "%s", host); }
    if (inet_pton(AF_INET, host, &lit) == 1) ip = lit.s_addr;
    else if (resolve_cached(host, &c) && inet_pton(AF_INET, c.ip, &lit) == 1) ip = lit.s_addr;
    pthread_mutex_unlock(&lk);
    return ip;
}

bool custom_server_map_connect(uint32_t ip_net, uint16_t port, uint32_t *real_ip, uint16_t *real_port) {
    if (!custom_server_active()) return false;
    char host[128];
    uint16_t hp;
    custom_server_parts(host, sizeof host, &hp);
    uint32_t cip = custom_server_ip();
    // The host advertises its game server and relay as 10.53.53.1 / 10.53.53.2 in the station and relay URLs (the same
    // addresses the in-process bot server uses). Send those to the configured host: the NEX / secure server on its
    // port, the relay on the next one (localnex.h HOST_RELAY_PORT = HOST_NEX_PORT + 1). All plain (no TLS).
    if (ip_net == LOCAL_NEX_IP && cip) { *real_ip = cip; *real_port = htons(hp); return true; }
    if (ip_net == LOCAL_RELAY_IP && cip) { *real_ip = cip; *real_port = htons((uint16_t)(hp + 1)); return true; }
    if (cip && ip_net == cip) {  // the initial game-server name resolved straight to the host (nextendo_redirect)
        *real_ip = cip;
        *real_port = ntohs(port) == 443 ? htons(hp) : port;  // :443 websocket -> the host's port
        return true;
    }
    return false;
}

bool nextendo_redirect(const char *host, char *ip, size_t n) {
    if (!nextendo_is_online_name(host)) return false;
    if (custom_server_active()) {  // a self-hosted server: the game's online names all go to it
        uint32_t cip = custom_server_ip();
        if (cip) inet_ntop(AF_INET, &cip, ip, (socklen_t)n);
        else snprintf(ip, n, "0.0.0.0");
        return true;
    }
    if (!strncmp(host, "g21f12900-", 10)) local_match_decide();  // (the game server: a new online session)
    if (local_match_active()) {  // (a bot match: the local game server)
        snprintf(ip, n, "%s", LOCAL_NEX_IP_TEXT);
        return true;
    }
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    static Resolved server, nat;
    bool is_nat = !strncmp(host, "nncs2-", 6);
    pthread_mutex_lock(&lk);
    Resolved *c = is_nat ? &nat : &server;
    bool ok = resolve_cached(is_nat ? NAT_NAME : SERVER_NAME, c);
    if (ok) snprintf(ip, n, "%s", c->ip);
    pthread_mutex_unlock(&lk);
    if (!ok) snprintf(ip, n, "0.0.0.0");
    return true;
}

const char *nextendo_ca_pem(void) { return g_ca; }
