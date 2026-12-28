// caps:su / caps:u / caps:a / caps:ss / caps:c: the screenshot and album service. An empty album that takes
// everything: SetShimLibraryVersion and the like succeed, lists come back empty (zeroed output, count 0), saving a
// screenshot is accepted and dropped. (Smash: nn::album::EnsureAlbumAvailable on the World of Light map.)
#include "../ipc64.h"

static void caps(Service *s, IpcReq *req, IpcResp *resp) {
    static int nlog;
    if (nlog++ < 16) LOG("[caps] %s cmd %u (empty album)\n", s->name, req->cmd);
    for (int i = 0; i < req->nb; i++)  // (list / read outputs: nothing)
        if (req->b[i].addr && req->b[i].size) memset(G2H(req->b[i].addr), 0, req->b[i].size);
    for (int i = 0; i < req->nc; i++)
        if (req->c[i].addr && req->c[i].size) memset(G2H(req->c[i].addr), 0, req->c[i].size);
    memset(resp->data, 0, 16);  // (counts, sizes: 0)
    resp_size(resp, 16);
}

SERVICE("caps:su", caps_su) { caps(s, req, resp); }
SERVICE("caps:u", caps_u) { caps(s, req, resp); }
SERVICE("caps:a", caps_a) { caps(s, req, resp); }
SERVICE("caps:ss", caps_ss) { caps(s, req, resp); }
SERVICE("caps:c", caps_c) { caps(s, req, resp); }
