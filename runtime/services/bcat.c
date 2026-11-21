// bcat:u - Nintendo's data delivery (BCAT: news and event files a game downloads in the background). Online, the game
// asks it to sync; nothing is delivered on a PC: every sync finishes at once with an empty delivery cache.
#include <pthread.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "../kernel.h"

#define BCAT_NOT_FOUND (122u | 2u << 9)  // (2122-0002: no such file or directory)

static uint32_t signaled_event(void) {
    uint32_t w, r;
    KEvent *e = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_klock);
    kernel_signal(e);
    pthread_mutex_unlock(&g_klock);
    return r;
}

// IDeliveryCacheProgressService: done (status 9), no error, nothing transferred
static void progress(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = signaled_event(); break;  // GetEvent
    case 1: {                                                             // GetImpl (0x200 bytes)
        IpcBuf *o = out_buf(req, 0);
        if (o && o->addr && o->size >= 8) {
            memset((void *)(uintptr_t)o->addr, 0, o->size);
            ST32(o->addr, 9);  // Done
        }
        break;
    }
    }
}

static void bcat_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 10100: case 10101:  // RequestSyncDeliveryCache(WithDirectoryName)
        ipc_return_object(resp, service_new("IDeliveryCacheProgressService", progress, NULL));
        break;
    default: break;  // (cancel, clear, settings: accepted)
    }
}

static void file_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) resp->result = BCAT_NOT_FOUND;  // Open
    else OUT(uint64_t, 0) = 0, resp_size(resp, 8);  // (Read / GetSize / GetDigest: nothing)
}
static void dir_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) resp->result = BCAT_NOT_FOUND;  // Open
    else OUT(uint32_t, 0) = 0, resp_size(resp, 4);  // Read / GetCount: none
}
static void storage_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: ipc_return_object(resp, service_new("IDeliveryCacheFileService", file_service, NULL)); break;
    case 1: ipc_return_object(resp, service_new("IDeliveryCacheDirectoryService", dir_service, NULL)); break;
    case 10: OUT(uint32_t, 0) = 0, resp_size(resp, 4); break;  // EnumerateDeliveryCacheDirectory: none
    }
}

SERVICE("bcat:u", bcat_u) {
    (void)s;
    switch (req->cmd) {
    case 0: ipc_return_object(resp, service_new("IBcatService", bcat_service, NULL)); break;
    case 1: case 2: ipc_return_object(resp, service_new("IDeliveryCacheStorageService", storage_service, NULL)); break;
    default: LOG("[bcat] cmd %u (ok)\n", req->cmd);
    }
}
