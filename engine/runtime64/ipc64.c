// IPC message parsing / serialization and session management (adapted from runtime/ipc.c).
// A service without an HLE implementation, or a command a service doesn't handle, doesn't stop the game: it is
// answered (missing_handler: success, zeroed outputs) and reported - the red line gets a kind per service and command
// ("unimplemented service: <name> cmd <n>"), which nx.py run / play list at the end and every F10 snapshot keeps,
// and the log gets the first call's input and guest backtrace. So a run shows every service call a game makes that
// nothing implements. NX_STRICT_SERVICES=1: a missing service stops the game at its first request instead (exit 4).
#include "ipc64.h"

#include "nvn/redline.h"

RT_SECTION_BOUNDS(ServiceDef, svc)  // (SERVICE entries: svc_start .. svc_stop)

// Each (kind of report, service, command) once: the red line's kind name ("<what><service> cmd <n>": the red line
// keeps the pointer) and how often it was called.
#define NUNHANDLED 512
static struct { char *kind; int calls; } unhandled[NUNHANDLED];
static int nunhandled;
static OsMutex unhandled_lock = OS_MUTEX_INIT;

// Report one call (red line; the log and guest backtrace on the first); returns how many came before it.
static int report(Service *s, IpcReq *req, const char *what) {
    char k[160];
    snprintf(k, sizeof k, "%s%s cmd %u", what, s->name, req->cmd);
    os_mutex_lock(&unhandled_lock);
    int i = 0;
    while (i < nunhandled && strcmp(unhandled[i].kind, k)) i++;
    if (i == nunhandled && nunhandled < NUNHANDLED) unhandled[nunhandled++].kind = strdup(k);
    const char *kind = i < nunhandled ? unhandled[i].kind : "unimplemented service command (table full)";
    int calls = i < nunhandled ? unhandled[i].calls++ : 1;
    os_mutex_unlock(&unhandled_lock);
    redline(kind, "in %u bytes, buffers x%d a%d b%d c%d, handles copy %d move %d (call %d)", req->data_size, req->nx,
            req->na, req->nb, req->nc, req->ncopy, req->nmove, calls + 1);
    if (!calls) {
        LOG("[ipc] %s: answered with zeroes (in %u bytes, buffers x%d a%d b%d c%d, handles copy %d move %d), input:", k,
            req->data_size, req->nx, req->na, req->nb, req->nc, req->ncopy, req->nmove);
        for (uint32_t j = 0; j < req->data_size && j < 64; j += 4) LOG(" %08x", *(const uint32_t *)(req->data + j));
        LOG("\n");
        Cpu *c = kernel_current_cpu();
        if (c) rt_guest_backtrace(c);
    }
    return calls;
}

void ipc_report_unhandled(Service *s, IpcReq *req) { report(s, req, "unhandled service command: "); }

// A service nothing implements: success and zeroed outputs. Its first two calls of each command also get an object
// (another such service: "Create...Service" commands hand one out, and a client given none aborts) and an event
// handle (commands that hand out an event); a client that wants neither ignores them, and later calls get only the
// zeroes, so a command polled every frame doesn't pile up handles.
static void missing_handler(Service *s, IpcReq *req, IpcResp *resp) {
    if (ENV("NX_STRICT_SERVICES")) {
        LOG("\n=== first request to a service without an implementation (NX_STRICT_SERVICES) ===\n");
        LOG("service '%s', command %u, %u bytes of input, buffers x%d a%d b%d c%d, handles copy %d move %d\n", s->name,
            req->cmd, req->data_size, req->nx, req->na, req->nb, req->nc, req->ncopy, req->nmove);
        Cpu *c = kernel_current_cpu();
        if (c) rt_guest_backtrace(c);
        fflush(stderr);
        _Exit(4);
    }
    int calls = report(s, req, "unimplemented service: ");
    resp->result = 0;
    resp_size(resp, 0x40);
    if (calls < 2) {
        char name[96];
        snprintf(name, sizeof name, "%s#obj", s->name);
        ipc_return_object(resp, service_new(name, missing_handler, NULL));
        resp->copy_handles[resp->ncopy++] = new_event_handle();
    }
}

Service *service_new(const char *name, ServiceHandler h, void *state) {
    Service *s = calloc(1, sizeof *s);
    s->name = strdup(name);
    s->handler = h;
    s->state = state;
    return s;
}

Service *service_lookup(const char *name) {
    const ServiceDef *d = svc_start, *stop = svc_stop;
    __asm__("" : "+r"(d), "+r"(stop));
    for (; d < stop; d++)
        if (d->name && !strcmp(d->name, name)) return service_new(name, d->handler, NULL);
    LOG("[ipc] service '%s' has no HLE implementation\n", name);
    return service_new(name, missing_handler, NULL);
}

void ipc_return_object(IpcResp *resp, Service *s) { resp->objects[resp->nobjects++] = s; }

static uint32_t session_new(Service *s) {
    KSession *k = calloc(1, sizeof *k);
    k->obj.type = KOBJ_SESSION;
    k->svc = s;
    s->refs++;
    return kernel_new_handle(&k->obj);
}

static void service_release(Service *s) {
    if (s && --s->refs == 0 && s->on_close) s->on_close(s);
}

uint32_t ipc_connect_named_port(const char *name) {
    LOG("[ipc] ConnectToNamedPort('%s')\n", name);
    if (!strcmp(name, "sm:")) return session_new(service_lookup("sm:"));
    return 0;
}

// ------------------------------------------------------------------ sm:
SERVICE("sm:", sm_handler) {
    (void)s;
    switch (req->cmd) {
    case 0:  // RegisterClient
        break;
    case 1: {  // GetServiceHandle(name)
        char name[9] = {0};
        memcpy(name, req->data, 8);
        LOG("[sm] GetService %s\n", name);
        ipc_return_object(resp, service_lookup(name));
        break;
    }
    default:
        LOG("[sm] unknown cmd %u\n", req->cmd);
    }
}

// ------------------------------------------------------------------ message codec
// A/B descriptor: size low, address low, then address bits 32-35 (28-31) and 36-38 (2-4) with the size's high bits
static uint64_t buf_addr(const uint32_t *w) {
    return w[1] | ((uint64_t)(w[2] >> 28) << 32) | ((uint64_t)((w[2] >> 2) & 7) << 36);
}
static uint64_t buf_size(const uint32_t *w) { return w[0] | ((uint64_t)((w[2] >> 24) & 0xF) << 32); }

int ipc_handle_request(Cpu *c, uint32_t handle, uint64_t msg_addr) {
    (void)c;
    KObject *o = handle_get(handle);
    if (!o || o->type != KOBJ_SESSION) {
        LOG("[ipc] SendSyncRequest on bad handle %x\n", handle);
        return 0xE401;
    }
    KSession *sess = (KSession *)o;
    uint32_t *msg = G2H(msg_addr);
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = msg[0] & 0xFFFF;
    int nx = (msg[0] >> 16) & 0xF, na = (msg[0] >> 20) & 0xF, nb = (msg[0] >> 24) & 0xF;
    uint32_t raw_words = msg[1] & 0x3FF;
    uint32_t cflags = (msg[1] >> 10) & 0xF;
    uint32_t *p = msg + 2;
    if (msg[1] & 0x80000000u) {
        uint32_t hd = *p++;
        if (hd & 1) { req.pid = p[0] | ((uint64_t)p[1] << 32); p += 2; }
        req.ncopy = (hd >> 1) & 0xF;
        req.nmove = (hd >> 5) & 0xF;
        for (int i = 0; i < req.ncopy; i++) req.copy_handles[i] = *p++;
        for (int i = 0; i < req.nmove; i++) req.move_handles[i] = *p++;
    }
    for (int i = 0; i < nx; i++, p += 2) {
        // X: counter, address bits 36-38 (6-8) and 32-35 (12-15), size; then address low
        req.x[i].addr = g2h(p[1] | ((uint64_t)((p[0] >> 12) & 0xF) << 32) | ((uint64_t)((p[0] >> 6) & 7) << 36));
        req.x[i].size = p[0] >> 16;
    }
    req.nx = nx;
    for (int i = 0; i < na; i++, p += 3) {
        req.a[i].size = buf_size(p);
        req.a[i].addr = g2h(buf_addr(p));
    }
    req.na = na;
    for (int i = 0; i < nb; i++, p += 3) {
        req.b[i].size = buf_size(p);
        req.b[i].addr = g2h(buf_addr(p));
    }
    req.nb = nb;
    uint32_t *raw = p;
    // raw data is aligned to 16 bytes relative to the message start
    uint32_t *aligned = (uint32_t *)((uint8_t *)msg + (((uint8_t *)raw - (uint8_t *)msg + 15) & ~15));
    if (cflags >= 2) {
        uint32_t *cdesc = raw + raw_words;
        int ncd = cflags == 2 ? 1 : (int)cflags - 2;
        for (int i = 0; i < ncd; i++) {
            req.c[i].addr = g2h(cdesc[2 * i] | ((uint64_t)(cdesc[2 * i + 1] & 0xFFFF) << 32));
            req.c[i].size = cdesc[2 * i + 1] >> 16;
        }
        req.nc = ncd;
    }

    if (req.type == 2) {  // close
        if (!sess->domain) service_release(sess->svc);
        return 0;
    }
    uint8_t *payload = (uint8_t *)aligned;
    bool dom = false, tipc = false;
    if (req.type == 15) {  // TIPC close
        service_release(sess->svc);
        return 0;
    }
    if (req.type >= 16) {
        // TIPC (newer SDKs' sm:, totk): the command is the message type - 16, the raw data follows the descriptors
        // unaligned and without SFCI; the reply's raw data is the result then the output
        tipc = true;
        req.cmd = req.type - 16;
        req.data = (uint8_t *)raw;
        req.data_size = raw_words * 4;
        sess->svc->handler(sess->svc, &req, &resp);
        static const char *trace = (const char *)1;
        if (trace == (const char *)1) trace = getenv("NX_TRACE_IPC");
        if (trace && (!strcmp(trace, "1") || strstr(sess->svc->name, trace)))
            LOG("[ipc] %s tipc cmd %u -> %x\n", sess->svc->name, req.cmd, resp.result);
    } else if (req.type == 4 || req.type == 6) {
        if (sess->domain) {
            dom = true;
            uint8_t dcmd = payload[0];
            uint8_t nin = payload[1];
            uint16_t dsize = *(uint16_t *)(payload + 2);
            req.domain_obj = *(uint32_t *)(payload + 4);
            if (dcmd == 2) {  // close object
                if (req.domain_obj < 256) {
                    Service *d = sess->domain->objs[req.domain_obj];
                    sess->domain->objs[req.domain_obj] = NULL;
                    service_release(d);
                }
                goto write_response;
            }
            req.ndomain_in = nin;
            for (int i = 0; i < nin && i < 8; i++) {
                req.domain_in_objs[i] = *(uint32_t *)(payload + 16 + dsize + 4 * i);
                req.in_objs[i] = req.domain_in_objs[i] < 256 ? sess->domain->objs[req.domain_in_objs[i]] : NULL;
            }
            payload += 16;
        }
        if (memcmp(payload, "SFCI", 4)) {
            LOG("[ipc] bad SFCI magic on %s (domain=%d):", sess->svc->name, sess->domain != NULL);
            for (int i = 0; i < 24; i++) LOG(" %08x", msg[i]);
            LOG("\n");
        }
        req.cmd = *(uint32_t *)(payload + 8);
        req.data = payload + 16;
        req.data_size = raw_words * 4 > 32 ? raw_words * 4 - 32 : 0;
        Service *target = sess->svc;
        if (sess->domain) {
            target = req.domain_obj < 256 ? sess->domain->objs[req.domain_obj] : NULL;
            if (!target) { LOG("[ipc] domain object %u missing\n", req.domain_obj); return 0xE401; }
        }
        target->handler(target, &req, &resp);
        // NX_TRACE_IPC=1: every request (service, command, result) - what a game polls; =<text>: the services whose
        // name has it (IFile: the save files only, without slowing everything down)
        static const char *trace = (const char *)1;
        if (trace == (const char *)1) trace = getenv("NX_TRACE_IPC");
        if (trace && (!strcmp(trace, "1") || strstr(target->name, trace)))
            LOG("[ipc] %s cmd %u -> %x (t %llx)\n", target->name, req.cmd, resp.result, (unsigned long long)c->tpidrro);
    } else if (req.type == 5 || req.type == 7) {  // control
        req.cmd = *(uint32_t *)(payload + 8);
        switch (req.cmd) {
        case 0:  // ConvertCurrentObjectToDomain
            sess->domain = calloc(1, sizeof(Domain));
            sess->domain->objs[1] = sess->svc;
            resp_size(&resp, 4);
            *(uint32_t *)resp.data = 1;
            break;
        case 2: case 4: {  // CloneCurrentObject(Ex)
            uint32_t h = session_new(sess->svc);
            ((KSession *)handle_get(h))->domain = sess->domain;
            resp.move_handles[resp.nmove++] = h;
            break;
        }
        case 3:  // QueryPointerBufferSize
            *(uint16_t *)resp.data = 0x8000;
            resp_size(&resp, 4);
            break;
        default:
            LOG("[ipc] control cmd %u on %s\n", req.cmd, sess->svc->name);
        }
    } else {
        LOG("[ipc] message type %u\n", req.type);
    }

write_response:;
    uint32_t domain_out[8];
    int ndomain_out = 0;
    for (int i = 0; i < resp.nobjects; i++) {
        if (dom) {
            int id = 1;
            while (id < 256 && sess->domain->objs[id]) id++;
            sess->domain->objs[id] = resp.objects[i];
            resp.objects[i]->refs++;
            domain_out[ndomain_out++] = id;
        } else {
            resp.move_handles[resp.nmove++] = session_new(resp.objects[i]);
        }
    }
    memset(msg, 0, 0x100);
    uint32_t *w = msg;
    int has_handles = resp.ncopy || resp.nmove;
    if (tipc) {
        w[0] = req.type;
        w[1] = (1 + (resp.data_size + 3) / 4) | (has_handles ? 0x80000000u : 0);
        uint32_t *q = w + 2;
        if (has_handles) {
            *q++ = (resp.ncopy << 1) | (resp.nmove << 5);
            for (int i = 0; i < resp.ncopy; i++) *q++ = resp.copy_handles[i];
            for (int i = 0; i < resp.nmove; i++) *q++ = resp.move_handles[i];
        }
        q[0] = resp.result;
        memcpy(q + 1, resp.data, resp.data_size);
        return 0;
    }
    uint32_t payload_words = 4 + (resp.data_size + 3) / 4;  // SFCO header + data
    if (dom) payload_words += 4 + ndomain_out;
    w[0] = 0;
    w[1] = (payload_words + 4) | (has_handles ? 0x80000000u : 0);  // (+ alignment padding)
    uint32_t *q = w + 2;
    if (has_handles) {
        *q++ = (resp.ncopy << 1) | (resp.nmove << 5);
        for (int i = 0; i < resp.ncopy; i++) *q++ = resp.copy_handles[i];
        for (int i = 0; i < resp.nmove; i++) *q++ = resp.move_handles[i];
    }
    uint32_t *out = (uint32_t *)((uint8_t *)msg + (((uint8_t *)q - (uint8_t *)msg + 15) & ~15));
    if (dom) {
        out[0] = ndomain_out;
        out += 4;
    }
    memcpy(out, "SFCO", 4);
    out[1] = 0;
    out[2] = resp.result;
    out[3] = 0;
    memcpy(out + 4, resp.data, resp.data_size);
    if (dom)
        for (int i = 0; i < ndomain_out; i++) out[4 + (resp.data_size + 3) / 4 + i] = domain_out[i];
    return 0;
}
