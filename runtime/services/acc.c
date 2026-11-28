// acc:u0 (one local user) and the preselected-user launch parameter.
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "../settings.h"
#include "../kernel.h"
#include <pthread.h>

const uint8_t g_user_id[16] = {0x4c, 0x41, 0x52, 0x65, 0x63, 0x6f, 0x6d, 0x70, 0x01, 0, 0, 0, 0, 0, 0, 0x01};

static void write_uid_list(IpcReq *req) {
    IpcBuf *c = out_buf(req, 0);
    if (!c) return;
    memset((void *)(uintptr_t)c->addr, 0, c->size);
    if (c->size >= 16) memcpy((void *)(uintptr_t)c->addr, g_user_id, 16);
}

static void profile(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 1: {  // Get / GetBase -> ProfileBase {uid, u64 timestamp, nickname[0x21]}
        memset(resp->data, 0, 0x38);
        memcpy(resp->data, g_user_id, 16);
        *(uint64_t *)(resp->data + 16) = 1600000000;
        // the nickname: the player's name setting (Settings > Gameplay > Player name; up to 10 characters, which fit
        // the 0x21 bytes as UTF-8)
        snprintf((char *)resp->data + 24, 0x21, "%s", g_settings.player_name[0] ? g_settings.player_name : "Player");
        resp_size(resp, 0x38);
        if (req->cmd == 0 && out_buf(req, 0)) memset((void *)(uintptr_t)out_buf(req, 0)->addr, 0, out_buf(req, 0)->size);
        break;
    }
    case 10: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetImageSize
    case 11: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // LoadImage
    default: LOG("[acc] IProfile cmd %u (ok)\n", req->cmd);
    }
}

// IAsyncContext: the account service's work done at once
static void async_context(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    static int seen[128];
    if (req->cmd < 128 && !seen[req->cmd]++) LOG("[acc] async context: cmd %u\n", req->cmd);
    switch (req->cmd) {
    case 0: {  // GetSystemEvent: signaled (it's done)
        uint32_t w, r;
        KEvent *e = kernel_create_event_pair(&w, &r);
        pthread_mutex_lock(&g_klock);
        kernel_signal(e);
        pthread_mutex_unlock(&g_klock);
        resp->copy_handles[resp->ncopy++] = r;
        break;
    }
    case 1: break;                                            // Cancel
    case 2: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;   // HasDone
    case 3: break;                                            // GetResult
    case 100: OUT(uint32_t, 0) = 1; resp_size(resp, 4); break;  // GetNetworkServiceLicenseKind: 1 subscribed
    default: LOG("[acc] IAsyncContext cmd %u (ok)\n", req->cmd);
    }
}

// The network service account (online play, runtime/net/online.h): always there - a bros35 server and the bot
// matches' own server take any login. Its id is 0 (the servers tell players apart themselves), its identity token a
// stand-in.
#define ACC_RESULT(desc) (124u | (uint32_t)(desc) << 9)  // (module 124: account)
static void manager(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    static int seen[256];
    if (req->cmd < 256 && !seen[req->cmd]++) LOG("[acc] network account: cmd %u\n", req->cmd);
    switch (req->cmd) {
    case 0: break;  // CheckAvailability (a bros35 server or the bot matches' own: available either way)
    case 1: OUT(uint64_t, 0) = 0; resp_size(resp, 8); break;  // GetAccountId
    case 2: case 170:  // EnsureIdTokenCacheAsync, LoadNetworkServiceLicenseKindAsync
        ipc_return_object(resp, service_new("IAsyncContext", async_context, NULL));
        break;
    case 3: case 4: {  // LoadIdTokenCache(Deprecated)(out buffer) -> u32 size
        IpcBuf *b = out_buf(req, 0);
        static char tok[4096];
        // (a bros35 server and the local one take any; it carries the player's Wait for players for the server's
        // lobby: server/nex.c login_wait)
        bool ok = true;
        // (";players=1": Bot matches: Players only - the server's lobby starts with real players only, no bots:
        // server/nex.c login_players)
        // (";id=": the player's secret id - the same account every session: runtime/net/online.c)
        extern const char *online_player_id(void);
        const char *pid = online_player_id();
        snprintf(tok, sizeof tok, "bros35-match;wait=%d%s%s%s", g_settings.match_wait,
                 g_settings.bot_matches == BOTS_PLAYERS ? ";players=1" : "", pid ? ";id=" : "", pid ? pid : "");
        size_t n = ok ? strlen(tok) : 0;
        if (b && b->size) {
            memset((void *)(uintptr_t)b->addr, 0, b->size);
            if (n && n < b->size) memcpy((void *)(uintptr_t)b->addr, tok, n);
        }
        if (!ok) resp->result = ACC_RESULT(280);
        LOG("[acc] identity token %s (%zu bytes)\n", ok ? (b && n < b->size ? "given" : "too big for the buffer") : "not available", n);
        OUT(uint32_t, 0) = (uint32_t)n;
        resp_size(resp, 4);
        break;
    }
    case 130: {  // GetNintendoAccountUserResourceCacheForApplication: C NasUserBase (0x68), B resource cache -> u64
        if (req->nc && req->c[0].size >= 0x68) {
            uint8_t *nas = (uint8_t *)(uintptr_t)req->c[0].addr;
            memset(nas, 0, 0x68);
            memcpy(nas, "2000-01-01", 10);  // (birthday: an adult's, nothing gated)
        }
        if (req->nb && req->b[0].size && req->b[0].addr) memset((void *)(uintptr_t)req->b[0].addr, 0, req->b[0].size);
        OUT(uint64_t, 0) = 0;
        resp_size(resp, 8);
        break;
    }
    case 160: break;  // StoreOpenContext
    default: LOG("[acc] IManagerForApplication cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

SERVICE("acc:u0", acc_u0) {
    (void)s;
    switch (req->cmd) {
    case 0: OUT(int32_t, 0) = 1; resp_size(resp, 4); break;  // GetUserCount
    case 1: OUT(uint8_t, 0) = !memcmp(req->data, g_user_id, 16); resp_size(resp, 1); break;
    case 2: case 3: case 141: write_uid_list(req); break;  // ListAllUsers / ListOpenUsers / ListQualifiedUsers
    // The users the system opened for the game before it started (nn::account::PopOpenUsers: Super Mario Bros. 35
    // takes its user this way, and with none its save data has no owner and nn::fs::EnsureSaveData aborts)
    // LoadOpenContext(uid) -> IManagerForApplication, as GetBaasAccountManagerForApplication: the user handle keeps
    // it, and the online calls (EnsureNetworkServiceAccountAvailable, the identity token) go through it
    case 130: ipc_return_object(resp, service_new("IManagerForApplication", manager, NULL)); break;
    case 131: write_uid_list(req); break;  // ListOpenContextStoredUsers
    case 4: case 51: memcpy(resp->data, g_user_id, 16); resp_size(resp, 16); break;  // GetLastOpenedUser
    case 5: ipc_return_object(resp, service_new("IProfile", profile, NULL)); break;
    case 50: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 100: case 140: break;  // InitializeApplicationInfo
    case 101: ipc_return_object(resp, service_new("IManagerForApplication", manager, NULL)); break;
    case 150: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // IsUserAccountSwitchLocked
    default: LOG("[acc] acc:u0 cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}
