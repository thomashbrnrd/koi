// HIPC / CMIF messages for HLE services (runtime64; same structure as runtime/ipc.h, buffers are guest addresses).
#pragma once
#include "kernel64.h"

typedef struct {
    uint64_t addr, size;  // guest address
} IpcBuf;

typedef struct IpcReq {
    uint32_t type;  // 4 = request, 5 = control, 2 = close, 6/7 = with context
    uint32_t cmd;
    const uint8_t *data;  // payload after the SFCI header (host pointer into the message)
    uint32_t data_size;
    uint64_t pid;
    uint32_t copy_handles[8], move_handles[8];
    int ncopy, nmove;
    IpcBuf x[8], a[8], b[8], c[8];
    int nx, na, nb, nc;
    uint32_t domain_obj;
    uint32_t domain_in_objs[8];
    int ndomain_in;
    struct Service *in_objs[8];  // the objects the request passes in (a domain's ids resolved; NULL: none / not found)
} IpcReq;

typedef struct Service Service;

typedef struct IpcResp {
    uint32_t result;
    uint8_t data[0x200];
    uint32_t data_size;
    uint32_t copy_handles[8], move_handles[8];
    int ncopy, nmove;
    Service *objects[8];
    int nobjects;
} IpcResp;

typedef void (*ServiceHandler)(Service *s, IpcReq *req, IpcResp *resp);

struct Service {
    const char *name;
    ServiceHandler handler;
    void *state;
    int refs;
    void (*on_close)(Service *s);
};

typedef struct { Service *objs[256]; } Domain;

typedef struct {
    KObject obj;
    Service *svc;
    Domain *domain;
} KSession;

#undef IN  // (windows.h defines IN / OUT as empty annotations)
#undef OUT
#define IN(type, off) (*(const type *)(req->data + (off)))
#define OUT(type, off) (*(type *)(resp->data + (off)))
static inline void resp_size(IpcResp *resp, uint32_t n) { if (n > resp->data_size) resp->data_size = n; }

// Buffers may be sent as a pair (auto-select): use whichever one is non-empty.
static inline IpcBuf *out_buf(IpcReq *req, int i) {
    if (i < req->nb && req->b[i].size) return &req->b[i];
    if (i < req->nc && req->c[i].size) return &req->c[i];
    return i < req->nb ? &req->b[i] : i < req->nc ? &req->c[i] : NULL;
}
static inline IpcBuf *in_buf(IpcReq *req, int i) {
    if (i < req->na && req->a[i].size) return &req->a[i];
    if (i < req->nx && req->x[i].size) return &req->x[i];
    return i < req->na ? &req->a[i] : i < req->nx ? &req->x[i] : NULL;
}

#define RES_OK 0u
#define MAKE_RESULT(module, desc) ((uint32_t)(module) | ((uint32_t)(desc) << 9))

static inline uint32_t new_event_handle(void) {  // readable end of a fresh event
    uint32_t w, r;
    kernel_create_event_pair(&w, &r);
    return r;
}

Service *service_new(const char *name, ServiceHandler h, void *state);
Service *service_lookup(const char *name);
void ipc_return_object(IpcResp *resp, Service *s);
// A command this service doesn't handle (its default: case): reported - a red line kind per service and command, the
// first call's input and guest backtrace in the log (ipc64.c). The handler still answers it as it sees fit.
void ipc_report_unhandled(Service *s, IpcReq *req);

typedef struct { const char *name; ServiceHandler handler; } ServiceDef;
#define SERVICE(sname, fn)                                                                  \
    static void fn(Service *s, IpcReq *req, IpcResp *resp);                                 \
    __attribute__((used, RT_SECTION(svc))) static const ServiceDef                          \
        HLE_CAT(svc_def_, __LINE__) = {sname, fn};                                          \
    static void fn(Service *s, IpcReq *req, IpcResp *resp)
