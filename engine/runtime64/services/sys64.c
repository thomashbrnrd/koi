// System services for an offline console with no microphone: nifm:u, nsd:u, bsd:u/s, ssl, fatal:u, erpt:c/r, psc:c,
// audin:u, ldn:u. The network is never available (as hle/net64.c's library-level nn::socket / nn::nifm: ENETDOWN, no
// connection); what a game asks about it is answered "not connected" instead of stopping the game with a missing
// service. Command numbers and layouts follow SwIPC, with Ryujinx / yuzu for the behaviour.
#include "../ipc64.h"

#define ENETDOWN_NX 50  // (the Switch's errno numbering follows FreeBSD)
#define EBADF_NX 9
// nifm: no internet connection (result 2110-xxxx; the code a game shows is "network unavailable").
#define NIFM_NO_NETWORK MAKE_RESULT(110, 300)
// ssl: the handshake can't happen without a network.
#define SSL_NO_NETWORK MAKE_RESULT(123, 4)

static void write_str(IpcBuf *b, const char *s) {
    if (!b || !b->size) return;
    memset(G2H(b->addr), 0, b->size);
    snprintf((char *)G2H(b->addr), (size_t)b->size, "%s", s);
}

// ------------------------------------------------------------------ nifm:u
static void nifm_request(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = 1; resp_size(resp, 4); break;  // GetRequestState: free (never accepted)
    case 1: resp->result = NIFM_NO_NETWORK; break;            // GetResult
    case 2:                                                   // GetSystemEventReadableHandles: two events
        resp->copy_handles[resp->ncopy++] = new_event_handle();
        resp->copy_handles[resp->ncopy++] = new_event_handle();
        break;
    case 21: memset(resp->data, 0, 8); resp_size(resp, 8); break;  // GetAppletInfo
    default: break;  // Cancel, Submit, SetRequirement, SetPersistent, SetConnectionConfirmationOption, ...: accepted
    }
}

static void nifm_scan_request(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) {  // Submit
    } else if (req->cmd == 1) {
        OUT(uint32_t, 0) = 1; resp_size(resp, 4);  // GetRequestState
    } else if (req->cmd == 2) {
        resp->result = NIFM_NO_NETWORK;
    }
}

static void nifm_general(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1: OUT(uint32_t, 0) = 1; resp_size(resp, 4); break;  // GetClientId (the ClientId struct)
    case 2: ipc_return_object(resp, service_new("IScanRequest", nifm_scan_request, NULL)); break;
    case 4: ipc_return_object(resp, service_new("IRequest", nifm_request, NULL)); break;  // CreateRequest
    case 5: case 12: case 15: resp->result = NIFM_NO_NETWORK; break;  // GetCurrentNetworkProfile / IpAddress / IpConfigInfo
    case 18:  // GetInternetConnectionStatus: {type, strength, status} = none, none, connecting-unknown
        memset(resp->data, 0, 3);
        resp_size(resp, 3);
        break;
    case 20: case 21: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // IsAny{Foreground,Internet}RequestAccepted
    case 3: case 16:  // ListNetworkProfiles / ...: none
        OUT(int32_t, 0) = 0; resp_size(resp, 4);
        break;
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}

SERVICE("csrng", csrng) {
    (void)s;
    if (req->cmd == 0 && req->nb) {  // GetRandomBytes
        uint8_t *p = G2H(req->b[0].addr);
        for (uint64_t i = 0; i < req->b[0].size; i++) p[i] = (uint8_t)os_random();
    }
    resp_size(resp, 0);
}

SERVICE("nifm:u", nifm_u) {
    (void)s;
    if (req->cmd == 4 || req->cmd == 5)  // CreateGeneralServiceOld / CreateGeneralService
        ipc_return_object(resp, service_new("IGeneralService", nifm_general, NULL));
}
SERVICE("nifm:s", nifm_s) { nifm_u(s, req, resp); }
SERVICE("nifm:a", nifm_a) { nifm_u(s, req, resp); }

// ------------------------------------------------------------------ ldn:u (local wireless play)
// No wireless here: Initialize fails as in airplane mode (yuzu's ResultAirplaneModeEnabled, 2203-0041), so a game
// shows its own "local wireless unavailable" message. Smash asks for it from its local wireless menus (it stopped
// there with a missing service, 2026-10-20).
#define LDN_AIRPLANE_MODE MAKE_RESULT(203, 41)

static void ldn_user(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetState: None (never initialized)
    case 3: OUT(uint16_t, 0) = 0; resp_size(resp, 2); break;  // GetDisconnectReason: none
    case 100: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;  // AttachStateChangeEvent
    case 104: case 207: case 209: case 401: break;  // SetWirelessControllerRestriction, accept policy / filter, Finalize
    default:  // Initialize (400), InitializeSystem2 (402) and every network command (info, scan, open, connect, ...)
        resp->result = LDN_AIRPLANE_MODE;
    }
}

SERVICE("ldn:u", ldn_u) {
    (void)s;
    if (req->cmd == 0)  // CreateUserLocalCommunicationService
        ipc_return_object(resp, service_new("IUserLocalCommunicationService", ldn_user, NULL));
}

// ------------------------------------------------------------------ nsd:u (name server settings: the retail "lp1")
SERVICE("nsd:u", nsd_u) {
    (void)s;
    switch (req->cmd) {
    case 10: write_str(out_buf(req, 0), "lp1"); break;                 // GetSettingName
    case 11: write_str(out_buf(req, 0), "lp1"); break;                 // GetEnvironmentIdentifier
    case 12: memset(resp->data, 0, 16); resp_size(resp, 16); break;    // GetDeviceId
    case 20: case 21: {                                                // Resolve / ResolveEx: names stay as they are
        IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
        if (in && out && out->size) {
            memset(G2H(out->addr), 0, out->size);
            memcpy(G2H(out->addr), G2H(in->addr), in->size < out->size ? in->size : out->size);
        }
        if (req->cmd == 21) { OUT(uint32_t, 0) = 0; resp_size(resp, 4); }
        break;
    }
    case 30: case 31: write_str(out_buf(req, 0), "e97b8a9d672e4ce4845ec6947cd66ef6"); break;  // GetNasServiceSetting(Ex)
    case 40: case 41: write_str(out_buf(req, 0), "e97b8a9d672e4ce4845ec6947cd66ef6-sb.baas.nintendo.com"); break;
    case 42: write_str(out_buf(req, 0), "api.accounts.nintendo.com"); break;
    case 50: memset(resp->data, 0, 0x10); resp_size(resp, 0x10); break;  // GetCurrentSetting
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}

// ------------------------------------------------------------------ bsd:u / bsd:s (every socket call: network down)
static void bsd_root(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: OUT(int32_t, 0) = 0; resp_size(resp, 4); break;  // RegisterClient
    case 1: break;                                            // StartMonitoring
    default:  // Socket, Select, Poll, Connect, Bind, Send/Recv, ...: {ret, errno}
        OUT(int32_t, 0) = -1;
        OUT(int32_t, 4) = req->cmd == 26 ? EBADF_NX : ENETDOWN_NX;  // (Close: there is no such descriptor)
        resp_size(resp, 8);
    }
}
SERVICE("bsd:u", bsd_u) { bsd_root(s, req, resp); }
SERVICE("bsd:s", bsd_s) { bsd_root(s, req, resp); }

// ------------------------------------------------------------------ ssl
static void ssl_connection(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 8: case 9: resp->result = SSL_NO_NETWORK; break;  // DoHandshake(GetServerCert)
    case 10: case 11: case 12: resp->result = SSL_NO_NETWORK; break;  // Read / Write / Pending
    case 17: case 18: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;  // GetIoctl... events
    default: resp_size(resp, 0x10);  // SetSocketDescriptor, SetHostName, SetVerifyOption, SetIoMode, ...
    }
}
static void ssl_context(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 2: ipc_return_object(resp, service_new("ISslConnection", ssl_connection, NULL)); break;  // CreateConnection
    case 3: OUT(int32_t, 0) = 0; resp_size(resp, 4); break;  // GetConnectionCount
    case 4: OUT(uint64_t, 0) = 1; resp_size(resp, 8); break; // ImportServerPki / ClientPki: a certificate id
    case 5: OUT(uint64_t, 0) = 1; resp_size(resp, 8); break;
    default: resp_size(resp, 0x10);
    }
}
SERVICE("ssl", ssl_root) {
    (void)s;
    switch (req->cmd) {
    case 0: ipc_return_object(resp, service_new("ISslContext", ssl_context, NULL)); break;  // CreateContext
    case 1: OUT(int32_t, 0) = 0; resp_size(resp, 4); break;  // GetContextCount
    case 2: OUT(uint32_t, 0) = 0; OUT(uint32_t, 4) = 0; resp_size(resp, 8); break;  // GetCertificates: none
    case 3: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetCertificateBufSize
    default: resp_size(resp, 0x10);  // SetInterfaceVersion, FlushSessionCache, ...
    }
}

// ------------------------------------------------------------------ fatal:u (the game gave up: the error screen)
SERVICE("fatal:u", fatal_u) {
    (void)s;
    if (req->cmd > 2) return;
    LOG("\n=== fatal:u ThrowFatal%s: error code 0x%x ===\n", req->cmd == 0 ? "" : req->cmd == 1 ? "WithPolicy" : "WithCpuContext",
        req->data_size >= 4 ? IN(uint32_t, 0) : 0);
    Cpu *c = kernel_current_cpu();
    if (c) rt_guest_backtrace(c);
    fflush(stderr);
    _Exit(5);
}
SERVICE("fatal:p", fatal_p) { (void)s; (void)req; (void)resp; }

// ------------------------------------------------------------------ erpt:c / erpt:r (error reports: dropped)
SERVICE("erpt:c", erpt_c) { (void)s; (void)req; resp_size(resp, 0x10); }  // SubmitContext, CreateReport, ...
SERVICE("erpt:r", erpt_r) { (void)s; (void)req; resp_size(resp, 0x10); }

// ------------------------------------------------------------------ psc:c (the power state machine)
SERVICE("psc:c", psc_c) {
    (void)s;
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;  // Initialize: the state-change event (never fires)
    case 2: break;                                                        // GetResult
    case 3: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;              // GetState
    default: resp_size(resp, 0x10);  // DispatchRequest, Cancel, PrintModuleInformation, ...
    }
}

// ------------------------------------------------------------------ audin:u (no microphone: a silent "BuiltInHeadset")
#define AUDIN_NAME "BuiltInHeadset"
#define AUDIN_QUEUE 16

typedef struct {
    KEvent *event;
    uint32_t ev_w, ev_r;
    bool started;
    struct { uint64_t tag, struct_addr; } q[AUDIN_QUEUE];  // appended, not yet released
    int nq;
} AudIn;

static void audin_signal(AudIn *a) {
    os_mutex_lock(&g_klock);
    kernel_signal(a->event);
    os_mutex_unlock(&g_klock);
}

static void audin_service(Service *s, IpcReq *req, IpcResp *resp) {
    AudIn *a = s->state;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = a->started ? 0 : 1; resp_size(resp, 4); break;  // GetAudioInState: 0 started, 1 stopped
    case 1: a->started = true; break;                                           // Start
    case 2: a->started = false; break;                                          // Stop
    case 3: case 7: {  // AppendAudioInBuffer(tag, A AudioInBuffer)
        IpcBuf *b = in_buf(req, 0);
        if (a->nq < AUDIN_QUEUE) {
            a->q[a->nq].tag = IN(uint64_t, 0);
            a->q[a->nq].struct_addr = b ? b->addr : 0;
            a->nq++;
        }
        audin_signal(a);  // (released at once: the next GetReleased finds it)
        break;
    }
    case 4: resp->copy_handles[resp->ncopy++] = a->ev_r; break;  // RegisterBufferEvent
    case 5: case 8: {  // GetReleasedAudioInBuffer: tags into B, silence into each buffer
        IpcBuf *b = out_buf(req, 0);
        uint32_t n = 0;
        while (a->nq && b && (uint64_t)(n + 1) * 8 <= b->size) {
            uint64_t *st = a->q[0].struct_addr ? (uint64_t *)G2H(a->q[0].struct_addr) : NULL;  // {next, samples, capacity, size, offset}
            if (st && st[1] && st[2]) {
                memset(G2H(st[1] + st[4]), 0, st[2] > st[4] ? st[2] - st[4] : 0);
                st[3] = st[2];
            }
            ((uint64_t *)G2H(b->addr))[n++] = a->q[0].tag;
            memmove(a->q, a->q + 1, --a->nq * sizeof a->q[0]);
        }
        OUT(uint32_t, 0) = n;
        resp_size(resp, 4);
        break;
    }
    case 6: case 9:  // ContainsAudioInBuffer(tag) / GetAudioInBufferCount
        if (req->cmd == 6) {
            uint8_t found = 0;
            for (int i = 0; i < a->nq; i++) found |= a->q[i].tag == IN(uint64_t, 0);
            OUT(uint8_t, 0) = found;
            resp_size(resp, 1);
        } else {
            OUT(uint32_t, 0) = (uint32_t)a->nq;
            resp_size(resp, 4);
        }
        break;
    case 11: OUT(float, 0) = 1.0f; resp_size(resp, 4); break;  // GetDeviceGain
    default: break;  // SetDeviceGain
    }
}

static void audin_list(IpcReq *req, IpcResp *resp) {
    IpcBuf *b = out_buf(req, 0);
    int n = 0;
    if (b && b->size >= 0x100) {
        write_str(b, AUDIN_NAME);
        n = 1;
    }
    OUT(int32_t, 0) = n;
    resp_size(resp, 4);
}

static void audin_open(IpcReq *req, IpcResp *resp) {
    AudIn *a = calloc(1, sizeof *a);
    a->event = kernel_create_event_pair(&a->ev_w, &a->ev_r);
    uint32_t rate = IN(uint32_t, 0);
    uint32_t channels = IN(uint16_t, 4);
    OUT(uint32_t, 0) = rate ? rate : 48000;       // the device's sample rate when 0 was asked
    OUT(uint32_t, 4) = channels ? channels : 2;   // channel count
    OUT(uint32_t, 8) = 2;                         // PcmFormat::Int16
    OUT(uint32_t, 12) = 1;                        // state: stopped
    resp_size(resp, 16);
    write_str(out_buf(req, 0), AUDIN_NAME);  // (the opened device's name)
    ipc_return_object(resp, service_new("IAudioIn", audin_service, a));
}

SERVICE("audin:u", audin_u) {
    (void)s;
    switch (req->cmd) {
    case 0: case 2: case 4: audin_list(req, resp); break;  // ListAudioIns / ...Auto / ...Auto2
    case 1: case 3: case 5: audin_open(req, resp); break;  // OpenAudioIn / ...Auto / ...Auto2
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}
