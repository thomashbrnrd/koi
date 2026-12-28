// friend:u / friend:a: an offline console's friends service - no friends, no blocked users, no notifications;
// presence and play-history updates are accepted and dropped.
#include "../ipc64.h"

static void friend_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;  // GetCompletionEvent
    case 10100: case 10101: case 10400: case 10500: case 20101: case 20102: case 20103:  // the list queries: empty
        OUT(int32_t, 0) = 0;
        resp_size(resp, 4);
        break;
    default: resp_size(resp, 0x10);  // (presence, play history, declarations, ...: accepted)
    }
}

static void notification_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;  // GetEvent
    case 2: resp->result = MAKE_RESULT(121, 0x3000 >> 0 & 0x1FFF); break;  // Pop: nothing to pop
    default: break;  // Clear
    }
}

static void friend_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("IFriendService", friend_service, NULL));
    else if (req->cmd == 1) ipc_return_object(resp, service_new("INotificationService", notification_service, NULL));
    else if (req->cmd == 2) ipc_return_object(resp, service_new("IDaemonSuspendSessionService", friend_service, NULL));
}
SERVICE("friend:u", friend_u) { friend_root(s, req, resp); }
SERVICE("friend:a", friend_a) { friend_root(s, req, resp); }

// ---- bcat:u: background-delivered data (Smash's spirit board events). Offline: syncs finish at once with
// nothing new, and the delivery cache storage is empty.
#define BCAT_NOT_FOUND MAKE_RESULT(122, 2)
static void bcat_progress(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) resp->copy_handles[resp->ncopy++] = new_event_handle();  // GetEvent
    else if (req->cmd == 1) {  // GetImpl: DeliveryCacheProgressImpl, status 9 = done, result 0
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 8) { memset(G2H(b->addr), 0, b->size); ST32(b->addr, 9); }
    }
}
static void bcat_file(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) resp->result = BCAT_NOT_FOUND;  // Open: no such file
    else resp_size(resp, 8);
}
static void bcat_directory(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) resp->result = BCAT_NOT_FOUND;  // Open: no such directory
    else { OUT(int32_t, 0) = 0; resp_size(resp, 4); }  // Read / GetCount: nothing
}
static void bcat_storage(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: ipc_return_object(resp, service_new("IDeliveryCacheFileService", bcat_file, NULL)); break;
    case 1: ipc_return_object(resp, service_new("IDeliveryCacheDirectoryService", bcat_directory, NULL)); break;
    case 10: OUT(int32_t, 0) = 0; resp_size(resp, 4); break;  // EnumerateDeliveryCacheDirectory: none
    }
}
static void bcat_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 10100 || req->cmd == 10101)  // RequestSyncDeliveryCache(WithDirectoryName)
        ipc_return_object(resp, service_new("IDeliveryCacheProgressService", bcat_progress, NULL));
    else resp_size(resp, 0x10);
}
static void bcat_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("IBcatService", bcat_service, NULL));
    else if (req->cmd == 1 || req->cmd == 2)
        ipc_return_object(resp, service_new("IDeliveryCacheStorageService", bcat_storage, NULL));
}
SERVICE("bcat:u", bcat_u) { bcat_root(s, req, resp); }
SERVICE("bcat:a", bcat_a) { bcat_root(s, req, resp); }
